// ============================================================================
// alfred_core.cpp - Motor central de Alfred
// ============================================================================
// Orquesta: query -> cache LRU -> LLM
// ============================================================================
#include "alfred/alfred_core.h"
#include "alfred/config.h"
#include "alfred/inference_config_validation.h"
#include "alfred/paths.h"
#include "alfred/logger.h"
#include "alfred/gpu_manager.h"
#include "alfred/db_manager.h"
#include "alfred/conversation_manager.h"
#include "alfred/string_utils.h"
#include "alfred/token_accountant.h"
#include "alfred/tone.h"

#include "llama.h"

#include <chrono>
#include <filesystem>
#include <algorithm>
#include <regex>
#include <vector>
#include <future>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <cstdlib>

namespace alfred {
namespace { std::optional<json> profile_identity(const std::string& model_path); }


AlfredCore::AlfredCore()
    : llm_(std::make_unique<LLMEngine>()) {}

AlfredCore::~AlfredCore() {
    stop_idle_monitor();
}

bool AlfredCore::initialize() {
    log_info("=== Inicializando Alfred Core ===");
    auto& cfg = get_config();

    // 1. Detectar GPU en paralelo con la lectura de settings de DB
    log_info("Paso 1/2: Detectando GPU (en paralelo con DB)...");
    auto gpu_future = std::async(std::launch::async, []() {
        GPUManager::instance().detect();
    });

    // 2. Cargar modelo LLM
    log_info("Paso 2/2: Configurando modelo LLM...");
    {
        // Determinar ruta del modelo
        auto& db = DBManager::instance();
        auto last_llm = db.get_model_setting("last_used_model");
        const std::filesystem::path models_dir(cfg.models_dir);
        auto safe_existing_model = [&](const std::filesystem::path& candidate) -> std::string {
            std::error_code ec;
            const auto base = std::filesystem::weakly_canonical(models_dir, ec);
            if (ec) return {};
            const auto resolved = std::filesystem::weakly_canonical(candidate, ec);
            if (ec) return {};
            const auto relative = resolved.lexically_relative(base);
            if (relative.empty() || *relative.begin() == ".." || *relative.begin() == ".") return {};
            if (!std::filesystem::is_regular_file(resolved, ec) || ec) return {};
            return resolved.string();
        };
        std::string llm_path;
        if (last_llm && !last_llm->empty()) {
            const std::filesystem::path saved(*last_llm);
            cfg.llm_model_file = saved.filename().string();
            // Respetar subdirectorios solo si la ruta sigue dentro del directorio.
            llm_path = safe_existing_model(saved.is_absolute() ? saved : models_dir / saved);
        }
        if (llm_path.empty() && !cfg.llm_model_file.empty())
            llm_path = safe_existing_model(models_dir / std::filesystem::path(cfg.llm_model_file).filename());

        // Los registros antiguos invalidos conservan el valor predeterminado.
        std::unordered_map<std::string, std::string> saved_inference_settings;
        for (const auto& name : inference_setting_names()) {
            auto value = db.get_app_setting(name);
            if (value) saved_inference_settings.emplace(name, *value);
        }
        std::vector<std::string> invalid_inference_settings;
        restore_inference_settings(cfg, saved_inference_settings, invalid_inference_settings);
        for (const auto& name : invalid_inference_settings)
            log_warn("Ajuste de inferencia invalido restaurado con valor predeterminado: " + name);

        // Estos ajustes no forman parte del endpoint de configuracion del modelo.
        if (auto value = db.get_app_setting("model_idle_timeout_sec")) {
            try { cfg.model_idle_timeout_sec = std::stoi(*value); } catch (...) {}
        }
        if (auto value = db.get_app_setting("model_warmup"))
            cfg.model_warmup = (*value == "true" || *value == "1");

        // Esperar deteccion de GPU antes de cargar modelo
        gpu_future.wait();
        auto& gpu = GPUManager::instance();
        if (gpu.has_cuda()) {
            log_info(gpu.status_report());
        } else {
            log_warn("Sin GPU CUDA - usando CPU para inferencia");
        }

        if (llm_path.empty() || !std::filesystem::exists(llm_path)) {
            log_warn("Sin modelo LLM configurado. Usa la UI para descargar y seleccionar uno.");
        } else if (cfg.model_lazy_load) {
            { std::lock_guard<std::mutex> lock(model_load_mutex_); pending_model_path_ = llm_path; }
            log_info("Modelo configurado para carga lazy: " + llm_path);
        } else {
            { std::lock_guard<std::mutex> lock(model_load_mutex_); pending_model_path_ = llm_path; }
            // Carga inmediata (comportamiento legacy)
            lifecycle_.set_loading();
            const auto load_config = build_llm_config(llm_path);
            const auto profile_before_load = profile_identity(llm_path);
            if (!llm_->load_model(load_config)) {
                log_error("Error cargando modelo LLM");
            } else {
                if (warmup_model()) save_verified_profile(load_config, profile_before_load);
            }
            lifecycle_.set_idle_now();
        }

        // Arrancar monitor de inactividad en ambos modos
        start_idle_monitor();
    }

    // Cargar perfil de usuario desde DB
    auto& db = DBManager::instance();
    auto name = db.get_user_setting("user_name");
    if (name) cfg.user_name = *name;
    auto age = db.get_user_setting("user_age");
    if (age) cfg.user_age = *age;
    auto occupation = db.get_user_setting("user_occupation");
    if (occupation) cfg.user_occupation = *occupation;
    auto about = db.get_user_setting("about_user");
    if (about) cfg.about_user = *about;

    // Cargar personalizacion del asistente desde DB
    if (auto v = db.get_user_setting("assistant_name");      v && !v->empty()) cfg.assistant_name      = *v;
    if (auto v = db.get_user_setting("response_tone");       v && !v->empty()) cfg.response_tone       = *v;
    if (auto v = db.get_user_setting("custom_instructions"); v)                cfg.custom_instructions = *v;

    initialized_ = true;
    log_info("=== Alfred Core inicializado correctamente ===");
    return true;
}

// ============================================================================
// Lazy loading del modelo
// ============================================================================
LLMConfig AlfredCore::build_llm_config(const std::string& model_path, int gpu_layers_override) {
    AppConfig cfg;
    {
        std::lock_guard<std::mutex> lock(inference_settings_mutex());
        cfg = copy_inference_settings(get_config());
    }
    LLMConfig c;
    c.model_path      = model_path;
    c.n_ctx           = cfg.n_ctx;
    c.n_gpu_layers    = gpu_layers_override >= 0 ? gpu_layers_override : cfg.n_gpu_layers;
    c.configured_gpu_layers = cfg.n_gpu_layers;
    c.n_batch         = cfg.n_batch;
    c.n_ubatch        = cfg.n_ubatch;
    c.n_threads       = cfg.n_threads;
    c.n_threads_batch = cfg.n_threads_batch;
    c.flash_attn      = cfg.flash_attn;
    c.offload_kqv     = cfg.offload_kqv;
    c.use_mmap        = cfg.use_mmap;
    c.use_mlock       = cfg.use_mlock;
    c.cache_type_k    = cfg.cache_type_k;
    c.cache_type_v    = cfg.cache_type_v;
    c.temperature     = cfg.temperature;
    c.top_p           = cfg.top_p;
    c.top_k           = cfg.top_k;
    c.min_p           = cfg.min_p;
    c.repeat_penalty  = cfg.repeat_penalty;
    c.repeat_last_n   = cfg.repeat_last_n;
    c.max_tokens      = cfg.max_tokens;
    c.seed            = cfg.seed;
    return c;
}

void AlfredCore::apply_sampling_config(const AppConfig& config) {
    std::lock_guard<std::mutex> lock(model_load_mutex_);
    LLMConfig sampling;
    sampling.temperature = config.temperature;
    sampling.top_p = config.top_p;
    sampling.top_k = config.top_k;
    sampling.min_p = config.min_p;
    sampling.repeat_penalty = config.repeat_penalty;
    sampling.repeat_last_n = config.repeat_last_n;
    sampling.max_tokens = config.max_tokens;
    llm_->apply_sampling_config(sampling);
}

bool AlfredCore::warmup_model(const std::atomic<bool>* cancel) {
    if (cancel && cancel->load()) return false;
    if (!llm_->is_loaded()) return false;
    if (!get_config().model_warmup) return false;

    log_info("Ejecutando warm-up del modelo...");
    auto start = std::chrono::steady_clock::now();

    auto r = llm_->warmup(cancel);

    auto ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
    if (r.success) {
        log_info("Warm-up completado en " + std::to_string(static_cast<int>(ms)) + "ms");
    } else {
        log_warn("Warm-up fallo: " + r.error);
    }
    return r.success && !(cancel && cancel->load());
}

namespace {
// Huella acotada para identificar perfiles, no una verificacion criptografica.
uint64_t profile_hash(const char* bytes, size_t count, uint64_t hash = 14695981039346656037ULL) {
    for (size_t i = 0; i < count; ++i) {
        hash ^= static_cast<unsigned char>(bytes[i]);
        hash *= 1099511628211ULL;
    }
    return hash;
}
std::string profile_hex(uint64_t value) {
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << value;
    return out.str();
}
std::optional<json> profile_identity(const std::string& model_path) {
    try {
        constexpr size_t sample_size = 65536;
        std::error_code ec;
        const std::filesystem::path path(model_path);
        const auto size = std::filesystem::file_size(path, ec);
        if (ec || size == 0) return std::nullopt;
        const auto modified = std::filesystem::last_write_time(path, ec);
        if (ec) return std::nullopt;
        std::ifstream file(path, std::ios::binary);
        if (!file) return std::nullopt;
        std::vector<char> buffer(sample_size);
        const auto first = static_cast<std::streamsize>(std::min<uintmax_t>(size, sample_size));
        if (!file.read(buffer.data(), first)) return std::nullopt;
        uint64_t hash = profile_hash(buffer.data(), static_cast<size_t>(first));
        if (size > sample_size) {
            const auto tail = static_cast<std::streamsize>(std::min<uintmax_t>(size - sample_size, sample_size));
            file.seekg(-tail, std::ios::end);
            if (!file || !file.read(buffer.data(), tail)) return std::nullopt;
            hash = profile_hash(buffer.data(), static_cast<size_t>(tail), hash);
        }
        if (std::filesystem::file_size(path, ec) != size || ec) return std::nullopt;
        if (std::filesystem::last_write_time(path, ec) != modified || ec) return std::nullopt;
        const auto gpu = GPUManager::instance().info();
        std::string cpu;
#ifdef _WIN32
        char* cpu_value = nullptr;
        size_t cpu_size = 0;
        if (_dupenv_s(&cpu_value, &cpu_size, "PROCESSOR_IDENTIFIER") == 0 && cpu_value) {
            cpu = cpu_value;
            std::free(cpu_value);
        }
#else
        if (const char* cpu_value = std::getenv("PROCESSOR_IDENTIFIER")) cpu = cpu_value;
#ifdef __linux__
        if (cpu.empty()) {
            std::ifstream info("/proc/cpuinfo");
            std::string line;
            while (std::getline(info, line)) {
                const auto colon = line.find(':');
                if (colon == std::string::npos) continue;
                const auto key = line.substr(0, colon);
                if (key.find("model name") == std::string::npos && key.find("Hardware") == std::string::npos)
                    continue;
                const auto first = line.find_first_not_of(" \t", colon + 1);
                if (first != std::string::npos) cpu = line.substr(first);
                if (!cpu.empty()) break;
            }
        }
#endif
#endif
        // Sin identidad CPU estable no se afirma que el perfil corresponda al equipo.
        if (cpu.empty()) return std::nullopt;
        if (gpu.available && (gpu.device_name.empty() || gpu.device_name == "NVIDIA CUDA GPU" || gpu.device_count != 1))
            return std::nullopt;
        return json{{"name", path.filename().string()}, {"size", size}, {"sample", profile_hex(hash)},
                    {"cpu", cpu}, {"threads", std::thread::hardware_concurrency()},
                    {"gpu_available", gpu.available}, {"gpu_name", gpu.available ? gpu.device_name : ""},
                    {"gpu_count", gpu.available ? gpu.device_count : 0},
                    {"gpu_total_vram_mb", gpu.available && gpu.vram_known ? json(gpu.total_vram_mb) : json(nullptr)},
                    {"gpu_compute_major", gpu.available && gpu.compute_capability_major > 0 ? json(gpu.compute_capability_major) : json(nullptr)},
                    {"gpu_compute_minor", gpu.available && gpu.compute_capability_major > 0 ? json(gpu.compute_capability_minor) : json(nullptr)}};
    } catch (const std::exception&) {
        return std::nullopt;
    }
}
std::string profile_key(const json& identity) {
    const auto canonical = identity.dump();
    return "verified_profile_v1_" + profile_hex(profile_hash(canonical.data(), canonical.size()));
}
json profile_settings(const LLMConfig& c) {
    return {{"n_ctx", c.n_ctx}, {"n_gpu_layers", c.n_gpu_layers}, {"n_batch", c.n_batch},
            {"n_ubatch", c.n_ubatch}, {"n_threads", c.n_threads}, {"n_threads_batch", c.n_threads_batch},
            {"flash_attn", c.flash_attn}, {"offload_kqv", c.offload_kqv}, {"use_mmap", c.use_mmap},
            {"use_mlock", c.use_mlock}, {"cache_type_k", c.cache_type_k}, {"cache_type_v", c.cache_type_v},
            {"temperature", c.temperature}, {"top_p", c.top_p}, {"top_k", c.top_k}, {"min_p", c.min_p},
            {"repeat_penalty", c.repeat_penalty}, {"repeat_last_n", c.repeat_last_n},
            {"max_tokens", c.max_tokens}, {"seed", c.seed}};
}
}

void AlfredCore::save_verified_profile(const LLMConfig& config, const std::optional<json>& identity_before_load) {
    try {
        if (!identity_before_load) return;
        const auto identity = profile_identity(config.model_path);
        if (!identity || *identity != *identity_before_load) return;
        json settings = profile_settings(config);
        AppConfig candidate;
        std::unordered_map<std::string, std::string> ignored;
        std::string error;
        if (!validate_inference_settings(AppConfig{}, settings, candidate, ignored, error)) return;
        const json record = {{"schema_version", 1}, {"identity", *identity}, {"settings", settings}};
        DBManager::instance().set_model_setting(profile_key(*identity), record.dump());
    } catch (const std::exception&) {
        log_warn("No se pudo guardar el perfil verificado del modelo");
    }
}

std::optional<json> AlfredCore::verified_profile(const std::string& model_path) {
    try {
        const auto identity = profile_identity(model_path);
        if (!identity) return std::nullopt;
        const auto stored = DBManager::instance().get_model_setting(profile_key(*identity));
        if (!stored) return std::nullopt;
        const auto record = json::parse(*stored);
        if (!record.is_object() || record.value("schema_version", 0) != 1 ||
            !record.contains("identity") || record.at("identity") != *identity ||
            !record.contains("settings") || !record.at("settings").is_object()) return std::nullopt;
        const auto& settings = record.at("settings");
        AppConfig candidate;
        std::unordered_map<std::string, std::string> ignored;
        std::string error;
        if (!validate_inference_settings(AppConfig{}, settings, candidate, ignored, error)) return std::nullopt;
        // No devolver campos extra de un registro manipulado.
        json clean = json::object();
        for (const auto& [key, value] : ignored) clean[key] = settings.at(key);
        if (clean.size() != profile_settings(LLMConfig{}).size()) return std::nullopt;
        return json{{"schema_version", 1}, {"settings", clean}};
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

void AlfredCore::ensure_model_loaded(const std::atomic<bool>* cancel) {
    std::unique_lock<std::mutex> lock(model_load_mutex_, std::defer_lock);
    if (cancel) {
        while (!lock.try_lock()) {
            if (cancel->load()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    } else {
        lock.lock();
    }
    if (cancel && cancel->load()) return;
    bool loaded = false;
    if (cancel) {
        std::string ignored_name;
        while (!llm_->try_get_status(loaded, ignored_name)) {
            if (cancel->load()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    } else {
        loaded = llm_->is_loaded();
    }
    if ((cancel && cancel->load()) || loaded || pending_model_path_.empty()) return;

    lifecycle_.set_loading();
    auto end_loading = [this](void*) { lifecycle_.set_idle_now(); };
    std::unique_ptr<void, decltype(end_loading)> loading_guard(this, end_loading);
    log_info("Cargando modelo en demanda: " + pending_model_path_);
    auto& gpu = GPUManager::instance();
    gpu.refresh();
    if (cancel && cancel->load()) return;

    std::error_code ec;
    auto fsize = std::filesystem::file_size(pending_model_path_, ec);
    size_t model_mb = ec ? 0 : static_cast<size_t>(fsize / (1024 * 1024));

    int requested_layers;
    { std::lock_guard<std::mutex> lock(inference_settings_mutex()); requested_layers = get_config().n_gpu_layers; }
    std::vector<int> attempts = {requested_layers};
    if (requested_layers > 0) {
        attempts.push_back(gpu.optimal_gpu_layers(model_mb));
        attempts.push_back(0);
    }
    int tried = -9999;
    bool attempted_gpu = false;

    log_info("Loading model: " + pending_model_path_);
    log_info("Requested GPU layers (config): " + std::to_string(requested_layers));

    for (int layers : attempts) {
        if (cancel && cancel->load()) return;
        if (layers > 0 && !gpu.has_cuda()) continue;
        if (layers == tried) continue;
        tried = layers;

        if (layers > 0) {
            attempted_gpu = true;
        }

        log_info("Intentando carga lazy con n_gpu_layers=" + std::to_string(layers));
        const auto load_config = build_llm_config(pending_model_path_, layers);
        const auto profile_before_load = profile_identity(pending_model_path_);
        if (llm_->load_model(load_config, cancel)) {
            if (layers == 0 && attempted_gpu) {
                log_warn("Falling back to CPU due to error en carga GPU previa");
            }
            if (warmup_model(cancel)) save_verified_profile(load_config, profile_before_load);
            return;
        }

        if (cancel && cancel->load()) return;
        log_warn("Fallo carga lazy con n_gpu_layers=" + std::to_string(layers) +
                 " | Motivo: " + llm_->last_error());
        llm_->unload_model();
    }
    log_error("Error en carga lazy del modelo LLM: " + llm_->last_error());
}

void AlfredCore::start_idle_monitor() {
    stop_monitor_ = false;
    idle_monitor_thread_ = std::thread([this]() {
        while (!stop_monitor_.load()) {
            // Despertamos por (a) transicion del lifecycle o (b) timeout de 5s.
            // Esto evita spin loops de 1s cuando el modelo esta idle muchas horas.
            lifecycle_.wait_for(std::chrono::seconds(5),
                [this]{ return stop_monitor_.load(); });
            if (stop_monitor_.load()) break;

            const int timeout = get_config().model_idle_timeout_sec;
            if (timeout <= 0) continue;

            std::lock_guard<std::mutex> lock(model_load_mutex_);
            if (!llm_->is_loaded()) continue;

            // Solo descarga si estado == IDLE, in_flight == 0 y se cumplio el
            // timeout de inactividad. Durante PROCESSING esto devuelve false
            // y nunca se interrumpe una inferencia en curso.
            if (!lifecycle_.can_unload(timeout)) continue;

            log_info("Modelo IDLE >= " + std::to_string(timeout) +
                     "s, descargando recursos...");
            llm_->unload_model();
        }
    });
}

void AlfredCore::stop_idle_monitor() {
    stop_monitor_ = true;
    lifecycle_.notify();   // despertar monitor para que vea stop_monitor_
    if (idle_monitor_thread_.joinable())
        idle_monitor_thread_.join();
}

// ============================================================================
// Prompt building
// ============================================================================
std::string AlfredCore::resolve_system_prompt(const std::string& template_str) {
    return apply_user_profile(template_str);
}

std::string AlfredCore::apply_user_profile(const std::string& prompt) {
    auto& cfg = get_config();
    std::string result = prompt;

    const std::string assistant = cfg.assistant_name.empty() ? "Alfred" : cfg.assistant_name;
    const ToneSpec tone = resolve_tone(cfg.response_tone);

    replace_all(result, "{ASSISTANT_NAME}", assistant);
    replace_all(result, "{USER_NAME}", cfg.user_name.empty() ? "Usuario" : cfg.user_name);
    replace_all(result, "{USER_AGE}", cfg.user_age.empty() ? "No especificada" : cfg.user_age);
    replace_all(result, "{USER_OCCUPATION}", cfg.user_occupation.empty() ? "No especificada" : cfg.user_occupation);
    replace_all(result, "{ABOUT_USER}", cfg.about_user.empty() ? "No especificado" : cfg.about_user);
    replace_all(result, "{DATETIME}", get_current_datetime());
    replace_all(result, "{TONE_DIRECTIVE}", tone.directive);
    replace_all(result, "{CUSTOM_INSTRUCTIONS}",
                cfg.custom_instructions.empty() ? "(ninguna)" : cfg.custom_instructions);
    bool thinking_enabled;
    { std::lock_guard<std::mutex> lock(inference_settings_mutex()); thinking_enabled = cfg.thinking_enabled; }
    replace_all(result, "{THINKING_TOKEN}", thinking_enabled ? "<|think|>\n" : "");

    return result;
}

std::string AlfredCore::build_prompt(const std::string& template_str,
                                      const std::string& context,
                                      const std::string& question) {
    std::string prompt = apply_user_profile(template_str);
    replace_all(prompt, "{context}", context);
    replace_all(prompt, "{input}", question);
    return prompt;
}

// ============================================================================
// Generacion de respuestas
// ============================================================================
QueryResult AlfredCore::generate_response(
    const std::string& question, const std::string& conversation_context, bool has_attachments) {
    QueryResult result;

    if (!llm_->is_loaded()) {
        result.answer = "Error: Modelo LLM no cargado. "
                       "Coloca un modelo GGUF en la carpeta de modelos.";
        result.is_error = true;
        return result;
    }

    std::string prompt = build_prompt(PROMPT_TEMPLATE_NO_DOCUMENTS,
                                       conversation_context, question);

    auto llm_result = llm_->generate(prompt, has_attachments);

    if (llm_result.success) {
        result.answer = extract_final_response_text(llm_result.text);
    } else {
        result.error_code = llm_result.error_code;
        result.answer = "Error generando respuesta: " + llm_result.error;
        result.is_error = true;
    }

    return result;
}

// ============================================================================
// Cache LRU de respuestas (stateless)
// ============================================================================
size_t AlfredCore::cache_key(const std::string& question) const {
    // Clave = hash(modelo + parametros de sampling + pregunta). Cambiar de
    // modelo o de temperatura invalida entradas anteriores implicitamente.
    AppConfig cfg;
    { std::lock_guard<std::mutex> lock(inference_settings_mutex()); cfg = copy_inference_settings(get_config()); }
    std::string material = llm_ ? llm_->model_name() : "";
    material += "|t=" + std::to_string(cfg.temperature);
    material += "|p=" + std::to_string(cfg.top_p);
    material += "|k=" + std::to_string(cfg.top_k);
    material += "|m=" + std::to_string(cfg.max_tokens);
    material += "|q=" + question;
    return std::hash<std::string>{}(material);
}

std::optional<std::string> AlfredCore::cache_lookup(size_t key) {
    const auto& cfg = get_config();
    if (cfg.query_cache_max <= 0) return std::nullopt;

    std::lock_guard<std::mutex> lk(cache_mutex_);
    auto it = query_cache_.find(key);
    if (it == query_cache_.end()) return std::nullopt;

    // Expiracion por TTL.
    auto age = std::chrono::steady_clock::now() - it->second.stored_at;
    if (std::chrono::duration_cast<std::chrono::seconds>(age).count()
            > cfg.query_cache_ttl_seconds) {
        query_cache_lru_.erase(it->second.lru_it);
        query_cache_.erase(it);
        return std::nullopt;
    }

    // Marcar como usado recientemente (mover al frente).
    query_cache_lru_.erase(it->second.lru_it);
    query_cache_lru_.push_front(key);
    it->second.lru_it = query_cache_lru_.begin();
    return it->second.answer;
}

void AlfredCore::cache_store(size_t key, const std::string& answer) {
    const auto& cfg = get_config();
    if (cfg.query_cache_max <= 0 || answer.empty()) return;

    std::lock_guard<std::mutex> lk(cache_mutex_);
    auto [it, inserted] = query_cache_.try_emplace(
        key, CacheEntry{answer, std::chrono::steady_clock::now(), query_cache_lru_.end()});
    if (inserted) {
        query_cache_lru_.push_front(key);
        it->second.lru_it = query_cache_lru_.begin();
    } else {
        it->second.answer = answer;
        it->second.stored_at = std::chrono::steady_clock::now();
        query_cache_lru_.erase(it->second.lru_it);
        query_cache_lru_.push_front(key);
        it->second.lru_it = query_cache_lru_.begin();
    }

    // Evicts LRU hasta respetar la capacidad.
    while (query_cache_.size() > static_cast<size_t>(cfg.query_cache_max)
            && !query_cache_lru_.empty()) {
        size_t victim = query_cache_lru_.back();
        query_cache_lru_.pop_back();
        query_cache_.erase(victim);
    }
}

// ============================================================================
// Query principal
// ============================================================================
QueryResult AlfredCore::query(const std::string& question,
                               const std::string& conversation_id, bool has_attachments) {
    // Cache solo para queries sin conversacion (deterministas respecto a la
    // entrada). Con historial la respuesta depende del contexto acumulado.
    const bool cacheable = conversation_id.empty() && !has_attachments;
    size_t key = 0;
    if (cacheable) {
        key = cache_key(question);
        if (auto hit = cache_lookup(key)) {
            QueryResult cached;
            cached.answer = *hit;
            cached.from_cache = true;
            return cached;
        }
    }

    ensure_model_loaded();

    ModelLifecycle::Scope scope(lifecycle_);

    auto start = std::chrono::steady_clock::now();
    QueryResult result;

    // 1. Obtener contexto de conversacion: truncado por tokens reales contra
    //    el tokenizer del modelo cargado.
    std::string conversation_context;
    if (!conversation_id.empty() && llm_->is_loaded()) {
        const int context_max = llm_->context_length();
        int reserved;
        { std::lock_guard<std::mutex> lock(inference_settings_mutex()); reserved = get_config().max_tokens; }
        const int safety      = 128;

        int system_toks   = llm_->count_tokens(resolve_system_prompt(PROMPT_TEMPLATE_NO_DOCUMENTS));
        int question_toks = llm_->count_tokens(question);
        if (system_toks   < 0) system_toks   = 512;
        if (question_toks < 0) question_toks = static_cast<int>(question.size()) / 4;

        const int history_budget = context_max - reserved - system_toks - question_toks - safety;
        if (history_budget > 0) {
            auto msgs = ConversationManager::instance()
                .select_history_within_budget(conversation_id, *llm_, history_budget);
            conversation_context = ConversationManager::format_messages_as_context(msgs);
        }
    }

    // 2. Generar respuesta
    result = generate_response(question, conversation_context, has_attachments);

    auto end = std::chrono::steady_clock::now();
    result.total_time_ms = std::chrono::duration<double, std::milli>(end - start).count();

    // Guardar en cache solo respuestas validas de queries stateless.
    if (cacheable && !result.is_error && !result.answer.empty()) {
        cache_store(key, result.answer);
    }

    return result;
}

// ============================================================================
// Query con streaming de tokens (SSE)
// ============================================================================
QueryResult AlfredCore::query_streaming(const std::string& question,
                                        StartedCallback on_started,
                                        TokenStreamCallback on_token,
                                        const std::string& conversation_id, bool has_attachments) {
    uint64_t my_id = next_request_id_.fetch_add(1);
    auto my_cancel = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lk(requests_mutex_);
        active_cancel_flags_[my_id] = my_cancel;
    }

    // RAII tambien retira el registro si el callback o la generacion lanzan.
    auto cleanup_active = [this, my_id](void*) {
        std::lock_guard<std::mutex> lk(requests_mutex_);
        active_cancel_flags_.erase(my_id);
    };
    std::unique_ptr<void, decltype(cleanup_active)> request_guard(
        my_cancel.get(), cleanup_active);
    auto start = std::chrono::steady_clock::now();
    if (on_started) on_started(my_id);

    QueryResult result;
    ensure_model_loaded(my_cancel.get());
    result.metrics.load_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (my_cancel->load()) { result.cancelled = true; result.metrics.queue_ms = result.metrics.load_ms; return result; }
    // Esperar turno antes de llamar al tokenizer: sus getters internos usan
    // el mismo mutex que la generacion y no admiten cancelacion por si solos.
    std::unique_lock<std::mutex> execution(streaming_execution_mutex_, std::defer_lock);
    while (!execution.try_lock()) {
        if (my_cancel->load()) { result.cancelled = true; result.metrics.queue_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); return result; }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    result.metrics.queue_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (my_cancel->load()) { result.cancelled = true; return result; }
    ModelLifecycle::Scope scope(lifecycle_);

    // 1. Construir contexto de conversacion
    std::string conversation_context;
    if (!conversation_id.empty() && llm_->is_loaded()) {
        const int context_max = llm_->context_length();
        int reserved;
        { std::lock_guard<std::mutex> lock(inference_settings_mutex()); reserved = get_config().max_tokens; }
        const int safety      = 128;

        int system_toks   = llm_->count_tokens(resolve_system_prompt(PROMPT_TEMPLATE_NO_DOCUMENTS));
        int question_toks = llm_->count_tokens(question);
        if (system_toks   < 0) system_toks   = 512;
        if (question_toks < 0) question_toks = static_cast<int>(question.size()) / 4;

        const int history_budget = context_max - reserved - system_toks - question_toks - safety;
        if (history_budget > 0) {
            auto msgs = ConversationManager::instance()
                .select_history_within_budget(conversation_id, *llm_, history_budget);
            conversation_context = ConversationManager::format_messages_as_context(msgs);
        }
    }

    // 3. Generar con streaming
    if (my_cancel->load()) { result.cancelled = true; return result; }
    if (!llm_->is_loaded()) {
        result.answer = "Error: Modelo LLM no cargado. "
                        "Coloca un modelo GGUF en la carpeta de modelos.";
        result.is_error = true;
        result.error_code = "model_unavailable";
        auto end = std::chrono::steady_clock::now();
        result.total_time_ms = std::chrono::duration<double, std::milli>(end - start).count();
        return result;
    }

    std::string prompt = build_prompt(PROMPT_TEMPLATE_NO_DOCUMENTS, conversation_context, question);

    std::string raw_output;
    std::string emitted;
    Utf8StreamBuffer utf8;
    size_t scanned_size = 0;
    std::optional<std::chrono::steady_clock::time_point> last_scan;
    bool stream_interrupted = false;

    auto emit_visible = [&](bool final) -> bool {
        if (!on_token || my_cancel->load()) return !my_cancel->load();
        const auto now = std::chrono::steady_clock::now();
        if (!final && last_scan && raw_output.size() - scanned_size < 256 &&
            now - *last_scan < std::chrono::milliseconds(32))
            return true;
        last_scan = now;
        scanned_size = raw_output.size();
        const std::string_view prefix = final ? std::string_view(raw_output) : complete_stream_marker_prefix(raw_output);
        std::string visible = extract_final_response_text(std::string(prefix));
        // Un delimitador tardio puede cambiar la parte visible. Solo el
        // terminal puede reemplazar texto ya enviado; nunca concatenar una rama distinta.
        if (visible.size() <= emitted.size() || !visible.starts_with(emitted)) return true;
        const std::string delta = visible.substr(emitted.size());
        if (result.metrics.first_content_ms < 0)
            result.metrics.first_content_ms = std::chrono::duration<double, std::milli>(now - start).count();
        if (!on_token(delta)) { stream_interrupted = true; return false; }
        emitted = std::move(visible);
        return true;
    };
    auto wrapped_cb = [&](const std::string& token) -> bool {
        if (my_cancel->load()) return false;
        raw_output += utf8.append(token);
        return emit_visible(false);
    };

    auto llm_result = llm_->generate_streaming(prompt, wrapped_cb, my_cancel.get(), has_attachments);
    result.metrics.tokenize_ms = llm_result.tokenize_time_ms;
    result.metrics.prefill_ms = llm_result.prefill_time_ms;
    result.metrics.decode_ms = llm_result.decode_time_ms;
    result.metrics.first_token_ms = llm_result.first_token_time_ms;
    result.metrics.decode_tokens_per_second = llm_result.decode_tokens_per_second;
    result.metrics.tokens_prompt = llm_result.tokens_prompt;
    result.metrics.tokens_generated = llm_result.tokens_generated;
    result.metrics.tokens_reused = llm_result.tokens_reused;
    const bool was_cancelled = my_cancel->load();

    raw_output += utf8.append({}, true);
    if (raw_output.empty() && !llm_result.text.empty()) raw_output = utf8.append(llm_result.text, true);
    if (!was_cancelled && !stream_interrupted) emit_visible(true);
    result.answer = extract_final_response_text(raw_output);
    result.cancelled = was_cancelled;
    result.interrupted = stream_interrupted;
    if ((!llm_result.success || result.answer.empty()) && !was_cancelled && !stream_interrupted) {
        result.is_error = true;
        result.error_code = llm_result.error_code.empty() ? "generation_failed" : llm_result.error_code;
    }

    auto end = std::chrono::steady_clock::now();
    result.total_time_ms = std::chrono::duration<double, std::milli>(end - start).count();

    return result;
}

AlfredCore::AgentResult AlfredCore::query_agent_streaming(
    const std::string& question,
    const std::vector<ToolSpec>& tools,
    const std::vector<ToolResult>& tool_results,
    StartedCallback on_started,
    TokenStreamCallback on_token,
    ToolCallStreamCallback on_tool_call,
    const std::string& conversation_id, bool has_attachments) {
    uint64_t my_id = next_request_id_.fetch_add(1);
    auto my_cancel = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lk(requests_mutex_);
        active_cancel_flags_[my_id] = my_cancel;
    }

    auto cleanup_active = [this, my_id](void*) {
        std::lock_guard<std::mutex> lk(requests_mutex_);
        active_cancel_flags_.erase(my_id);
    };
    std::unique_ptr<void, decltype(cleanup_active)> request_guard(my_cancel.get(), cleanup_active);
    const auto start = std::chrono::steady_clock::now();
    if (on_started) on_started(my_id);

    AgentResult result;
    ensure_model_loaded(my_cancel.get());
    result.metrics.load_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (my_cancel->load()) { result.cancelled = true; result.metrics.queue_ms = result.metrics.load_ms; return result; }
    // Esperar turno antes de llamar al tokenizer: sus getters internos usan
    // el mismo mutex que la generacion y no admiten cancelacion por si solos.
    std::unique_lock<std::mutex> execution(streaming_execution_mutex_, std::defer_lock);
    while (!execution.try_lock()) {
        if (my_cancel->load()) { result.cancelled = true; result.metrics.queue_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); return result; }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    result.metrics.queue_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (my_cancel->load()) { result.cancelled = true; return result; }
    ModelLifecycle::Scope scope(lifecycle_);

    if (!llm_->is_loaded()) {
        result.answer = "Error: Modelo LLM no cargado. "
                        "Coloca un modelo GGUF en la carpeta de modelos.";
        result.is_error = true;
        if (on_token) on_token(result.answer);
        const auto end = std::chrono::steady_clock::now();
        result.total_time_ms =
            std::chrono::duration<double, std::milli>(end - start).count();
        return result;
    }

    std::string conversation_context;
    if (!conversation_id.empty()) {
        const int context_max = llm_->context_length();
        int reserved;
        { std::lock_guard<std::mutex> lock(inference_settings_mutex()); reserved = get_config().max_tokens; }
        const int safety = 256;

        int system_toks =
            llm_->count_tokens(resolve_system_prompt(PROMPT_TEMPLATE_NO_DOCUMENTS));
        int question_toks = llm_->count_tokens(question);
        if (system_toks < 0) system_toks = 512;
        if (question_toks < 0)
            question_toks = static_cast<int>(question.size()) / 4;

        const int history_budget =
            context_max - reserved - system_toks - question_toks - safety;
        if (history_budget > 0) {
            auto messages = ConversationManager::instance()
                .select_history_within_budget(
                    conversation_id, *llm_, history_budget);
            conversation_context =
                ConversationManager::format_messages_as_context(messages);
        }
    }

    std::string agent_context = format_tools_section(tools);
    if (!conversation_context.empty()) {
        agent_context += "\n";
        agent_context += conversation_context;
    }
    agent_context += format_tool_results_section(tool_results);

    const std::string effective_question = !question.empty()
        ? question
        : "Analyze the tool results above and continue the task. Use another "
          "tool if needed, otherwise answer the user directly.";
    const std::string prompt = build_prompt(
        PROMPT_TEMPLATE_NO_DOCUMENTS, agent_context, effective_question);

    ToolCallParser parser;
    Utf8StreamBuffer utf8;
    bool stream_ok = true;
    std::string raw_visible_output;
    size_t emitted_chars = 0;

    auto emit_text = [&](const std::string& clean) {
        if (clean.empty() || !stream_ok) return;
        raw_visible_output += clean;
        const std::string filtered =
            extract_final_response_text(raw_visible_output);
        if (filtered.size() <= emitted_chars) return;

        const std::string delta = filtered.substr(emitted_chars);
        emitted_chars = filtered.size();
        result.answer += delta;
        if (on_token && result.metrics.first_content_ms < 0)
            result.metrics.first_content_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (on_token && !on_token(delta)) {
            stream_ok = false;
            my_cancel->store(true);
        }
    };

    auto emit_tool_call = [&](const ToolCall& call) {
        if (!stream_ok) return;
        result.tool_calls.push_back(call);
        if (on_tool_call && !on_tool_call(call)) {
            stream_ok = false;
            my_cancel->store(true);
        }
    };

    auto wrapped_cb = [&](const std::string& token) -> bool {
        if (my_cancel->load() || !stream_ok) return false;
        parser.feed(utf8.append(token), emit_text, emit_tool_call);
        return stream_ok && !my_cancel->load();
    };

    const auto llm_result = llm_->generate_streaming(prompt, wrapped_cb, my_cancel.get(), has_attachments);
    parser.feed(utf8.append({}, true), emit_text, emit_tool_call);
    parser.flush(emit_text, emit_tool_call);
    result.answer = extract_final_response_text(raw_visible_output);

    result.metrics.tokenize_ms = llm_result.tokenize_time_ms;
    result.metrics.prefill_ms = llm_result.prefill_time_ms;
    result.metrics.decode_ms = llm_result.decode_time_ms;
    result.metrics.first_token_ms = llm_result.first_token_time_ms;
    result.metrics.decode_tokens_per_second = llm_result.decode_tokens_per_second;
    result.metrics.tokens_prompt = llm_result.tokens_prompt;
    result.metrics.tokens_generated = llm_result.tokens_generated;
    result.metrics.tokens_reused = llm_result.tokens_reused;
    result.cancelled = my_cancel->load();
    if (!llm_result.success && !result.cancelled) {
        result.answer += "Error generando respuesta: " + llm_result.error;
        result.is_error = true;
        result.error_code = llm_result.error_code;
    }
    result.answer = extract_final_response_text(result.answer);

    const auto end = std::chrono::steady_clock::now();
    result.total_time_ms =
        std::chrono::duration<double, std::milli>(end - start).count();
    return result;
}

bool AlfredCore::cancel_query(uint64_t request_id) {
    std::lock_guard<std::mutex> lk(requests_mutex_);
    if (active_cancel_flags_.empty()) return false;

    if (request_id == 0) {
        // Sin id: cancelar todos los requests activos.
        for (auto& [id, flag] : active_cancel_flags_) {
            flag->store(true);
        }
        log_info("Cancelacion solicitada para todos los requests activos ("
                 + std::to_string(active_cancel_flags_.size()) + ")");
        return true;
    }

    auto it = active_cancel_flags_.find(request_id);
    if (it == active_cancel_flags_.end()) return false;
    it->second->store(true);
    log_info("Cancelacion solicitada para request_id=" + std::to_string(request_id));
    return true;
}

void AlfredCore::unload_current_model() {
    std::lock_guard<std::mutex> lock(model_load_mutex_);
    if (llm_->is_loaded()) {
        // Rechaza descarga manual mientras se esta generando: evita cortar
        // una respuesta del usuario. El cliente puede reintentar al terminar.
        if (lifecycle_.state() == ModelState::PROCESSING) {
            log_warn("unload_current_model() ignorado: modelo en PROCESSING");
            return;
        }
        log_info("Descargando modelo manualmente para liberar recursos...");
        llm_->unload_model();
        lifecycle_.set_idle_now();
    }
}

ModelChangeResult AlfredCore::change_model(const std::string& model_path) {
    log_info("Cambiando modelo LLM a: " + model_path);
    ModelChangeResult result;

    std::lock_guard<std::mutex> lock(model_load_mutex_);

    // No permitir cambio de modelo mientras hay inferencia en curso.
    if (lifecycle_.state() == ModelState::PROCESSING) {
        result.success = false;
        result.error   = "No se puede cambiar el modelo mientras se genera una respuesta. "
                         "Espera a que termine o cancela la peticion actual.";
        log_warn(result.error);
        return result;
    }

    lifecycle_.set_loading();
    llm_->unload_model();

    auto& gpu = GPUManager::instance();
    gpu.refresh();  // Refrescar VRAM actual antes de decidir

    std::error_code ec;
    auto fsize = std::filesystem::file_size(model_path, ec);
    size_t model_mb = ec ? 0 : static_cast<size_t>(fsize / (1024 * 1024));

    // Estrategia escalonada: full GPU -> parcial -> CPU
    int requested_layers;
    { std::lock_guard<std::mutex> lock(inference_settings_mutex()); requested_layers = get_config().n_gpu_layers; }
    std::vector<int> attempts = {requested_layers};
    if (requested_layers > 0) {
        attempts.push_back(gpu.optimal_gpu_layers(model_mb));
        attempts.push_back(0);
    }
    int used_layers = -1;
    bool attempted_gpu = false;

    log_info("Loading model: " + model_path);
    log_info("Requested GPU layers (config): " + std::to_string(requested_layers));

    LLMConfig loaded_config;
    std::optional<json> loaded_identity;
    for (int layers : attempts) {
        // Saltar si no hay CUDA y layers > 0
        if (layers > 0 && !gpu.has_cuda()) continue;
        // Saltar duplicados (ej: optimal ya era 99 o 0)
        if (layers == used_layers) continue;

        log_info("Intentando cargar modelo con gpu_layers=" + std::to_string(layers) + "...");
        if (layers > 0) {
            attempted_gpu = true;
        }
        llm_->unload_model();
        const auto load_config = build_llm_config(model_path, layers);
        const auto profile_before_load = profile_identity(model_path);
        result.success = llm_->load_model(load_config);
        if (result.success) { loaded_config = load_config; loaded_identity = profile_before_load; }
        used_layers = layers;

        if (result.success) {
            if (layers == 0 && attempted_gpu) {
                log_warn("Falling back to CPU due to error en carga GPU previa");
            }
            if (layers == 0 && requested_layers > 0) {
                result.warning = attempted_gpu
                    ? "La carga con GPU fallo. El modelo se cargo en CPU."
                    : "La aceleracion GPU no esta disponible. El modelo se cargo en CPU.";
                log_warn(result.warning);
            } else if (layers > 0 && layers != requested_layers) {
                result.warning = "Se cargo con un ajuste de GPU reducido tras fallar la carga inicial.";
                log_info(result.warning);
            }
            break;
        } else {
            log_warn("Fallo carga de modelo con gpu_layers=" + std::to_string(layers) +
                     " | Motivo: " + llm_->last_error());
        }
    }

    if (result.success) {
        pending_model_path_ = model_path;
        DBManager::instance().set_model_setting("last_used_model", model_path);
        TokenAccountant::instance().clear();   // distinto tokenizer
        if (warmup_model()) save_verified_profile(loaded_config, loaded_identity);
        lifecycle_.set_idle_now();
    } else {
        result.error = llm_->last_error();
        lifecycle_.set_idle_now();
    }

    return result;
}

std::optional<bool> AlfredCore::has_configured_model() {
    bool loaded = false;
    std::string model_name;
    const bool status_available = llm_->try_get_status(loaded, model_name);
    if (status_available && loaded) return true;
    std::string pending;
    {
        std::unique_lock<std::mutex> lock(model_load_mutex_, std::try_to_lock);
        if (!lock) return std::nullopt;
        pending = pending_model_path_;
    }
    if (!pending.empty()) {
        std::error_code ec;
        const bool exists = std::filesystem::exists(pending, ec);
        if (ec) return std::nullopt;
        if (exists) {
            const bool regular = std::filesystem::is_regular_file(pending, ec);
            if (ec) return std::nullopt;
            if (regular) return true;
        }
    }
    // Sin informacion del motor no se puede afirmar que no exista modelo activo.
    if (!status_available) return std::nullopt;
    return false;
}

json AlfredCore::get_stats() {
    json stats;
    stats["initialized"]            = initialized_;
    const auto configured = has_configured_model();
    stats["model_configured"] = configured ? json(*configured) : json(nullptr);

    bool loaded = false;
    std::string model_name;
    if (llm_->try_get_status(loaded, model_name)) {
        stats["model_loaded"] = loaded;
        stats["llm_model"]    = model_name;
    } else {
        // Evitar bloqueo del endpoint /health durante inferencia.
        stats["model_loaded"] = (lifecycle_.state() != ModelState::IDLE) || (lifecycle_.in_flight() > 0);
        stats["llm_model"]    = "";
        stats["llm_status_busy"] = true;
    }

    stats["model_idle_timeout_sec"] = get_config().model_idle_timeout_sec;
    stats["model_lazy_load"]        = get_config().model_lazy_load;
    switch (lifecycle_.state()) {
        case ModelState::IDLE:       stats["model_state"] = "idle"; break;
        case ModelState::LOADING:    stats["model_state"] = "loading"; break;
        case ModelState::PROCESSING: stats["model_state"] = "processing"; break;
    }
    stats["in_flight_requests"]     = lifecycle_.in_flight();
    stats["gpu"]                    = json::parse(GPUManager::instance().status_json());
    return stats;
}

LLMEngine& AlfredCore::llm() { return *llm_; }
bool AlfredCore::is_initialized() const { return initialized_; }

} // namespace alfred
