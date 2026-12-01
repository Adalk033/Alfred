// ============================================================================
// alfred_core.h - Motor central de Alfred
// ============================================================================
// Orquesta: query -> conversacion -> LLM
// ============================================================================
#pragma once

#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <atomic>
#include <thread>
#include <chrono>
#include <unordered_map>
#include <optional>
#include <nlohmann/json.hpp>

#include "alfred/llm_engine.h"
#include "alfred/model_lifecycle.h"
#include "alfred/tool_protocol.h"

namespace alfred {

using json = nlohmann::json;
struct AppConfig;

struct StreamingMetrics {
    double queue_ms = -1.0;
    double load_ms = -1.0;
    double first_content_ms = -1.0;
    double tokenize_ms = -1.0;
    double prefill_ms = -1.0;
    double decode_ms = -1.0;
    double first_token_ms = -1.0;
    double decode_tokens_per_second = 0.0;
    int tokens_prompt = 0;
    int tokens_generated = 0;
    int tokens_reused = 0;
    int context_tokens = 0;
    int max_tokens = 0;
};

struct QueryResult {
    GenerationStatus termination;
    std::string answer;
    std::string reasoning;
    bool from_cache = false;
    bool cancelled = false;         // true si el usuario cancelo el streaming
    bool is_error = false;          // true si la generacion fallo (no persistir)
    bool interrupted = false;       // el receptor dejo de aceptar tokens
    std::string error_code;
    StreamingMetrics metrics;
    double total_time_ms = 0.0;
};

struct ModelChangeResult {
    bool success = false;
    std::string error;              // vacio si exito
    std::string warning;            // advertencia opcional (ej: fallback a CPU)
};

class AlfredCore {
public:
    AlfredCore();
    ~AlfredCore();

    // Inicializar todos los componentes (GPU, LLM)
    bool initialize();

    // Query principal - el punto de entrada para todas las consultas
    QueryResult query(const std::string& question,
                      const std::string& conversation_id = "", bool has_attachments = false);

    // Callbacks para query_streaming
    using StartedCallback = std::function<void(uint64_t request_id)>;
    using TokenStreamCallback = std::function<bool(const std::string& token)>;

    // Query con streaming de tokens. Llama on_started con el id antes de generar
    // (permite a la UI registrar el id para cancelar). on_token recibe cada
    // fragmento generado. Devuelve QueryResult con resultado final;
    // result.cancelled=true si fue interrumpido.
    QueryResult query_streaming(const std::string& question,
                                 StartedCallback on_started,
                                 TokenStreamCallback on_token,
                                 const std::string& conversation_id = "", bool has_attachments = false,
                                 const std::function<bool()>& consumer_alive = {});

    // Cancela un query streaming en curso. Si request_id == 0, cancela el
    // activo sin importar id. Devuelve true si habia algo que cancelar.
    bool cancel_query(uint64_t request_id = 0);

    // Query agentico para clientes que ejecutan tools localmente (por ejemplo,
    // la extension de VS Code). Alfred solo decide y serializa tool calls; el
    // cliente conserva el control, sandbox y aprobaciones de cada escritura.
    using ToolCallStreamCallback = std::function<bool(const ToolCall&)>;

    struct AgentResult : QueryResult {
        std::vector<ToolCall> tool_calls;
        std::string transcript;
    };

    AgentResult query_agent_streaming(
        const std::string& question,
        const std::vector<ToolSpec>& tools,
        const std::vector<ToolResult>& tool_results,
        StartedCallback on_started,
        TokenStreamCallback on_token,
        ToolCallStreamCallback on_tool_call,
        const std::string& conversation_id = "", bool has_attachments = false,
        const std::function<bool()>& consumer_alive = {}, std::optional<int64_t> revision = std::nullopt);

    // Cambiar modelo LLM
    ModelChangeResult change_model(const std::string& model_path);

    // Coordina aplicacion de muestreo con carga y warm-up.
    void apply_sampling_config(const AppConfig& config);

    // Perfil verificado para el archivo y hardware actuales; no carga el modelo.
    std::optional<json> verified_profile(const std::string& model_path);

    // Descargar modelo actual (liberar GPU/RAM)
    void unload_current_model();

    // Estadisticas generales
    json get_stats();


    // Acceso a componentes
    LLMEngine& llm();
    bool is_initialized() const;
    ModelLifecycle& lifecycle() { return lifecycle_; }
    ModelState model_state() const { return lifecycle_.state(); }
    std::optional<bool> has_configured_model();

    // Resuelve el template del system prompt sustituyendo perfil de usuario,
    // tono y custom_instructions. Uso publico: token accounting coherente
    // con lo que realmente se envia al modelo.
    std::string resolve_system_prompt(const std::string& template_str);
    ChatRequest make_chat_request(const std::string& question, const std::string& conversation_id,
                                  bool has_attachments);

private:
    std::unique_ptr<LLMEngine> llm_;

    bool initialized_ = false;

    // Cancelacion de streaming: cada request registra su propio flag de
    // cancelacion en un mapa (un flag global permitia que un request B
    // concurrente anulara la cancelacion pendiente de A).
    std::atomic<uint64_t> next_request_id_{1};
    std::mutex requests_mutex_;
    // Serializa consultas streaming antes del acceso al tokenizer/motor.
    std::mutex streaming_execution_mutex_;
    std::unordered_map<uint64_t, std::shared_ptr<std::atomic<bool>>> active_cancel_flags_;

    struct AgentTurn {
        ChatRequest request;
        std::string conversation_id;
        std::string model_name;
        std::vector<ToolCall> pending;
        json transcript = json::array();
        std::optional<int64_t> revision;
        std::chrono::steady_clock::time_point issued;
        int rounds = 0;
    };
    std::mutex agent_mutex_;
    std::unordered_map<std::string, AgentTurn> agent_turns_;
    QueryResult run_chat(const ChatRequest& request, StartedCallback on_started,
                         TokenStreamCallback on_token, const std::function<bool()>& consumer_alive,
                         std::vector<ToolCall>* tool_calls = nullptr, std::string* model_name = nullptr);

    // Sustituir variables de perfil de usuario en prompt
    std::string apply_user_profile(const std::string& prompt, bool include_clock = true);

    // --- Lazy loading del modelo ---
    std::string             pending_model_path_;       // ruta del modelo a cargar en demanda
    std::mutex              model_load_mutex_;          // protege carga/descarga concurrente del modelo
    std::thread             idle_monitor_thread_;       // hilo que vigila inactividad
    std::atomic<bool>       stop_monitor_{ false };     // senal de parada para el hilo monitor
    ModelLifecycle          lifecycle_;                 // maquina de estados IDLE/LOADING/PROCESSING

    LLMConfig build_llm_config(const std::string& model_path, int gpu_layers_override = -1);
    void ensure_model_loaded(const std::atomic<bool>* cancel = nullptr);   // carga el modelo si no esta cargado
    bool warmup_model(const std::atomic<bool>* cancel = nullptr);
    void save_verified_profile(const LLMConfig& config, const std::optional<json>& identity_before_load);          // genera 1 token tras carga para compilar kernels CUDA
    void start_idle_monitor();    // arranca el hilo monitor
    void stop_idle_monitor();     // para y une el hilo monitor
};

} // namespace alfred
