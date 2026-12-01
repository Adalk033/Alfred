// ============================================================================
// endpoints.cpp - Handlers de endpoints HTTP REST
// ============================================================================
// Equivalente a: OldProject/backend/core/endpoints/*
// ============================================================================
#include "alfred/sse_heartbeat.h"
#include "alfred/endpoints.h"
#include "alfred/alfred_core.h"
#include "alfred/conversation_manager.h"
#include "alfred/db_manager.h"
#include "alfred/gpu_manager.h"
#include "alfred/encryption.h"
#include "alfred/config.h"
#include "alfred/inference_config_validation.h"
#include "alfred/paths.h"
#include "alfred/logger.h"
#include "alfred/string_utils.h"
#include "alfred/token_accountant.h"
#include "alfred/pdf_extractor.h"
#include "alfred/tool_protocol.h"

#include <nlohmann/json.hpp>
#include <filesystem>
#include <chrono>
#include <algorithm>
#include <cstdint>
#include <climits>
#include <thread>

namespace alfred {

using json = nlohmann::json;

// Helper: parsear JSON del body con manejo de errores
static bool parse_body(const httplib::Request& req, httplib::Response& res, json& out) {
    if (req.body.empty()) {
        res.status = 400;
        res.set_content(R"({"error":"Body vacio"})", "application/json");
        return false;
    }
    try {
        out = json::parse(req.body);
        return true;
    } catch (const json::parse_error& e) {
        res.status = 400;
        json err;
        err["error"] = "JSON invalido";
        err["byte"] = e.byte;
        res.set_content(err.dump(), "application/json");
        return false;
    }
}

// Helper: respuesta JSON exitosa
static void json_ok(httplib::Response& res, const json& data) {
    res.status = 200;
    res.set_content(data.dump(), "application/json");
}

// Helper: respuesta de error
static void json_error(httplib::Response& res, int status, const std::string& msg) {
    res.status = status;
    json err;
    err["error"] = msg;
    res.set_content(err.dump(), "application/json");
}

// Helper: extraer path param
static std::string path_param(const httplib::Request& req, const std::string& name) {
    auto it = req.path_params.find(name);
    if (it != req.path_params.end()) return it->second;
    return "";
}

// Helper: parsear parametro entero de query string con clamping de rango
// Retorna false (y escribe error 400) si el valor no es un entero valido
static bool get_int_param(const httplib::Request& req, httplib::Response& res,
                           const std::string& name, int& out, int min_val, int max_val) {
    if (!req.has_param(name)) return true;
    try {
        out = std::stoi(req.get_param_value(name));
    } catch (const std::exception&) {
        json_error(res, 400, "Parametro '" + name + "' invalido (debe ser un entero)");
        return false;
    }
    out = std::max(min_val, std::min(max_val, out));
    return true;
}

// ============================================================================
// Root y salud
// ============================================================================
void handle_root(const httplib::Request& /*req*/, httplib::Response& res) {
    json data;
    data["name"] = "Alfred";
    data["version"] = ALFRED_VERSION;
    data["status"] = "running";
#if defined(ALFRED_CUDA_ENABLED) && ALFRED_CUDA_ENABLED
    data["engine"] = "llama.cpp + CUDA";
#else
    data["engine"] = "llama.cpp + CPU";
#endif
    json_ok(res, data);
}

void handle_health(const httplib::Request& /*req*/, httplib::Response& res,
                   AlfredCore& core) {
    json data;
    data["status"] = core.is_initialized() ? "healthy" : "initializing";
    data["stats"] = core.get_stats();
    json_ok(res, data);
}

// Diagnostico deliberadamente limitado a campos locales no sensibles.
static void handle_diagnostics_report(httplib::Response& res, AlfredCore& core) {
    const auto hardware = GPUManager::instance().memory_snapshot();
    const auto gpu_info = GPUManager::instance().info();
    auto safe_label = [](const std::string& value) -> json {
        if (value.empty() || value.size() > 128 ||
            std::any_of(value.begin(), value.end(), [](unsigned char c) {
                return c < 32 || c == 127 || c == '/' || c == '\\' || c == ':';
            })) return nullptr;
        try {
            json label = value;
            (void)label.dump(); // Rechazar UTF-8 invalido en vez de fallar el informe.
            return label;
        } catch (const json::exception&) {
            return nullptr;
        }
    };
    auto optional_number = [](const std::optional<uint64_t>& value) -> json {
        return value ? json(*value) : json(nullptr);
    };
    const unsigned int logical_threads = std::thread::hardware_concurrency();
    json report = {
        {"version", ALFRED_VERSION},
#if defined(ALFRED_CUDA_ENABLED) && ALFRED_CUDA_ENABLED
        {"variant", "cuda"},
#else
        {"variant", "cpu"},
#endif
        {"cpu_logical_threads", logical_threads ? json(logical_threads) : json(nullptr)},
        {"gpu", {
            {"available", hardware.gpu_available},
            {"device_count", hardware.gpu_count},
            {"device_name", safe_label(gpu_info.device_name)},
            {"total_vram_bytes", optional_number(hardware.gpu_total_bytes)},
            {"free_vram_bytes", optional_number(hardware.gpu_free_bytes)}
        }},
        {"ram", {
            {"total_bytes", optional_number(hardware.ram_total_bytes)},
            {"available_bytes", optional_number(hardware.ram_available_bytes)}
        }},
        {"model", nullptr}
    };

    // No esperamos el mutex del motor: un informe durante inferencia sigue disponible.
    bool loaded = false;
    std::string name;
    if (core.llm().try_get_status(loaded, name)) {
        if (!loaded) {
            report["model"] = {{"loaded", false}, {"name", nullptr}, {"runtime", nullptr}};
        } else if (const auto runtime = core.llm().try_runtime_info()) {
            bool still_loaded = false;
            std::string current_name;
            if (core.llm().try_get_status(still_loaded, current_name) &&
                still_loaded && current_name == name) {
                const auto separator = name.find_last_of("/\\");
                if (separator != std::string::npos) name.erase(0, separator + 1);
                report["model"] = {
                    {"loaded", true},
                    {"name", safe_label(name)},
                    {"runtime", {
                        {"mode", runtime->mode == "cpu" || runtime->mode == "gpu_requested"
                            ? json(runtime->mode) : json(nullptr)},
                        {"n_ctx", runtime->n_ctx},
                        {"n_batch", runtime->n_batch},
                        {"n_ubatch", runtime->n_ubatch},
                        {"gpu_layers_requested", runtime->gpu_layers_requested},
                        {"gpu_layers_estimated", runtime->gpu_layers_estimated}
                    }}
                };
            }
        }
    }
    json_ok(res, report);
}

// ============================================================================
// Query
// ============================================================================

static bool valid_attachment_name(const std::string& name) {
    return !name.empty() && name.size() <= 255 && name != "." && name != ".." &&
           name.find_first_of("/\\:") == std::string::npos &&
           std::none_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

// Se comparte entre query y presupuesto para que reciban exactamente el mismo
// texto, sin recortar silenciosamente los archivos aceptados.
static bool build_attached_question(const json& body, const std::string& question,
                                    std::string& full_question, httplib::Response& res,
                                    std::string* attachment_names_json = nullptr) {
    full_question = question;
    if (body.contains("remember_attachment_names") && !body["remember_attachment_names"].is_boolean()) {
        json_error(res, 400, "remember_attachment_names debe ser booleano"); return false;
    }
    if (!body.contains("attached_files") || body["attached_files"].is_null()) return true;
    const auto& files = body["attached_files"];
    if (!files.is_array() || files.size() > 5) {
        json_error(res, 400, "Se permiten hasta cinco archivos de texto"); return false;
    }
    constexpr size_t max_file = 25u * 1024 * 1024;
    constexpr size_t max_total = 40u * 1024 * 1024;
    size_t total = 0;
    std::string context;
    const bool remember_names = attachment_names_json && body.value("remember_attachment_names", false);
    json names = json::array();
    for (const auto& file : files) {
        if (!file.is_object() || !file.contains("name") || !file["name"].is_string() ||
            !file.contains("content") || !file["content"].is_string()) {
            json_error(res, 400, "Adjunto invalido: se requieren nombre y contenido de texto"); return false;
        }
        if (file.contains("type") && (!file["type"].is_string() ||
            (file["type"] != "text" && file["type"] != "text/plain"))) {
            json_error(res, 400, "Solo se admiten adjuntos de texto"); return false;
        }
        const auto& name = file["name"].get_ref<const std::string&>();
        const auto& content = file["content"].get_ref<const std::string&>();
        if (!valid_attachment_name(name)) {
            json_error(res, 400, "Nombre de adjunto invalido"); return false;
        }
        if (content.size() > max_file || content.size() > max_total - total) {
            json_error(res, 400, "Adjuntos exceden el limite de texto permitido"); return false;
        }
        total += content.size();
        if (std::any_of(content.begin(), content.end(), [](unsigned char c) {
            return (c < 32 && c != '\n' && c != '\r' && c != '\t') || c == 127;
        })) { json_error(res, 400, "El adjunto contiene datos binarios o ilegibles"); return false; }
        // El texto Base64 arbitrario es indistinguible de texto literal;
        // solo rechazamos datos binarios cuyo formato se reconoce.
        const bool data_uri = content.rfind("data:", 0) == 0 && content.find(";base64,") != std::string::npos;
        const bool encoded_pdf = content.rfind("JVBERi0", 0) == 0;
        const bool encoded_zip = content.rfind("UEsDB", 0) == 0 ||
                                 content.rfind("UEsFB", 0) == 0 ||
                                 content.rfind("UEsHC", 0) == 0;
        if (data_uri || encoded_pdf || encoded_zip) {
            json_error(res, 400, "No se admiten adjuntos binarios ni datos codificados reconocidos"); return false;
        }
        context += "\n--- Contenido de " + name + " ---\n" + content + "\n--- Fin de " + name + " ---\n";
        if (remember_names) names.push_back(name);
    }
    if (!files.empty()) {
        full_question = "Contexto de archivos adjuntos:\n" + context;
        if (!question.empty()) full_question += "\n\nPregunta del usuario: " + question;
        if (remember_names) *attachment_names_json = names.dump();
    }
    return true;
}

static void add_termination(json& payload, const GenerationStatus& termination) {
    payload["termination_reason"] = generation_end_name(termination.end);
    if (termination.terminal_token) payload["terminal_token"] = *termination.terminal_token;
    if (!termination.prompt_format.empty()) payload["prompt_format"] = termination.prompt_format;
    if (!termination.diagnostics.is_null()) payload["inference_diagnostics"] = termination.diagnostics;
}

void handle_query(const httplib::Request& req, httplib::Response& res,
                  AlfredCore& core) {
    json body;
    if (!parse_body(req, res, body)) return;

    std::string question = body.value("question", "");
    if (question.empty()) {
        json_error(res, 400, "Campo 'question' requerido");
        return;
    }

    std::string full_question;
    if (!build_attached_question(body, question, full_question, res)) return;

    log_info("Consulta recibida");

    const bool has_attachments = body.contains("attached_files") && body["attached_files"].is_array() && !body["attached_files"].empty();
    auto result = core.query(full_question, "", has_attachments);
    if (result.error_code == "attachment_context_exceeded") {
        res.status = 422;
        res.set_content(json{{"error", result.answer}, {"error_code", result.error_code}}.dump(), "application/json");
        return;
    }

    json data;
    data["answer"] = result.answer;
    add_termination(data, result.termination);
    data["reasoning"] = result.reasoning;
    data["status"] = result.is_error ? "error" : generation_truncated(result.termination.end) ? "truncated" : "completed";
    if (!result.error_code.empty()) data["error_code"] = result.error_code;
    data["from_cache"] = result.from_cache;
    data["time_ms"] = result.total_time_ms;
    json_ok(res, data);
}

// ============================================================================
static json streaming_metrics_json(const StreamingMetrics& m) {
    auto time_or_null = [](double value) -> json { return value >= 0.0 ? json(value) : json(nullptr); };
    return {
        {"queue_ms", time_or_null(m.queue_ms)},
        {"load_ms", time_or_null(m.load_ms)},
        {"first_content_ms", time_or_null(m.first_content_ms)},
        {"tokenize_ms", time_or_null(m.tokenize_ms)},
        {"prefill_ms", time_or_null(m.prefill_ms)},
        {"decode_ms", time_or_null(m.decode_ms)},
        {"first_token_ms", time_or_null(m.first_token_ms)},
        {"decode_tokens_per_second", m.decode_tokens_per_second},
        {"tokens_prompt", m.tokens_prompt},
        {"tokens_generated", m.tokens_generated},
        {"tokens_reused", m.tokens_reused},
        {"context_tokens", m.context_tokens}, {"max_tokens", m.max_tokens},
        {"effective_max_tokens", std::max(0, std::min(m.max_tokens, m.context_tokens - m.tokens_prompt))},
        {"context_remaining_tokens", std::max(0, m.context_tokens - m.tokens_prompt - m.tokens_generated)},
        {"generation_budget_shared", "reasoning_content_tool_arguments"}
    };
}

static bool parse_history_messages(const json& input, std::vector<ConversationMessage>& messages) {
    if (!input.is_array()) return false;
    messages.reserve(input.size());
    for (const auto& item : input) {
        if (!item.is_object() || !item.contains("role") || !item["role"].is_string() ||
            !item.contains("content") || !item["content"].is_string()) return false;
        ConversationMessage message;
        message.role = item["role"].get<std::string>();
        message.content = item["content"].get<std::string>();
        if ((message.role != "user" && message.role != "assistant") || message.content.empty()) return false;
        if (item.contains("attachment_names")) {
            const auto& names = item["attachment_names"];
            if (message.role != "user" || !names.is_array() || names.size() > 5 ||
                !std::all_of(names.begin(), names.end(), [](const json& name) {
                    return name.is_string() && valid_attachment_name(name.get_ref<const std::string&>());
                })) return false;
            message.attachment_names_json = names.dump();
        }
        messages.push_back(std::move(message));
    }
    return true;
}

// Query con streaming (SSE)
// ============================================================================

// Helper: serializa un evento SSE.
static std::string sse_event(const std::string& type, const json& payload) {
    const std::string serialized = payload.dump(-1, ' ', false, json::error_handler_t::replace);
    std::string out;
    out.reserve(64 + serialized.size());
    out += "event: ";
    out += type;
    out += "\n";
    out += "data: ";
    out += serialized;
    out += "\n\n";
    return out;
}

// Implementacion compartida entre /query/stream y /conversations/:id/query/stream.
// `conv_id` vacio para /query/stream.
static void run_query_stream(const httplib::Request& req,
                              httplib::Response& res,
                              AlfredCore& core,
                              const std::string& conv_id) {
    json body;
    if (!parse_body(req, res, body)) return;

    std::string question = body.value("question", "");
    if (question.empty()) {
        json_error(res, 400, "Campo 'question' requerido");
        return;
    }

    std::string full_question;
    std::string attachment_names_json = "[]";
    if (!build_attached_question(body, question, full_question, res, &attachment_names_json)) return;

    std::optional<int64_t> expected_revision;
    if (body.contains("expected_revision")) {
        const auto& value = body["expected_revision"];
        if (!value.is_number_integer() || (value.is_number_unsigned() && value.get<uint64_t>() > INT64_MAX)) {
            json_error(res, 400, "expected_revision debe ser entero no negativo"); return;
        }
        const auto parsed = value.get<int64_t>();
        if (parsed < 0) { json_error(res, 400, "expected_revision debe ser entero no negativo"); return; }
        expected_revision = parsed;
    }
    int64_t user_revision = MESSAGE_CONVERSATION_NOT_FOUND;
    try {
        if (body.contains("history_prefix")) {
            if (conv_id.empty() || !expected_revision) { json_error(res, 400, "history_prefix requiere conversacion y expected_revision"); return; }
            std::vector<ConversationMessage> messages;
            if (!parse_history_messages(body["history_prefix"], messages)) { json_error(res, 400, "history_prefix invalido"); return; }
            ConversationMessage question_message;
            question_message.role = "user";
            question_message.content = question;
            question_message.attachment_names_json = attachment_names_json;
            messages.push_back(std::move(question_message));
            const auto replacement = DBManager::instance().replace_messages(conv_id, *expected_revision, messages);
            if (replacement.status == ReplaceMessagesStatus::not_found) { json_error(res, 404, "Conversacion no encontrada"); return; }
            if (replacement.status == ReplaceMessagesStatus::conflict) { json_error(res, 409, "Revision de conversacion obsoleta"); return; }
            user_revision = replacement.revision;
        } else if (!conv_id.empty()) {
            user_revision = ConversationManager::instance().add_message(
                conv_id, "user", question, "", expected_revision, attachment_names_json);
            if (user_revision == MESSAGE_CONVERSATION_NOT_FOUND) { json_error(res, 404, "Conversacion no encontrada"); return; }
            if (user_revision == MESSAGE_REVISION_CONFLICT) { json_error(res, 409, "Revision de conversacion obsoleta"); return; }
        }
    } catch (const std::exception&) {
        json_error(res, 500, "No se pudo guardar el turno"); return;
    }
    log_info("Consulta en streaming recibida");

    res.set_header("Cache-Control", "no-cache");
    res.set_header("Connection", "keep-alive");
    res.set_header("X-Accel-Buffering", "no");

    const bool has_attachments = body.contains("attached_files") && body["attached_files"].is_array() && !body["attached_files"].empty();
    const bool attachment_names_saved = user_revision >= 0 && attachment_names_json != "[]";

    res.set_chunked_content_provider(
        "text/event-stream",
        [&core, captured_full = std::move(full_question), captured_conv_id = conv_id,
         user_revision, has_attachments, attachment_names_saved]
        (size_t /*offset*/, httplib::DataSink& sink) -> bool {
            bool stream_alive = true;
            SseHeartbeat heartbeat;
            auto consumer_alive = [&] {
                if (!stream_alive || (sink.is_writable && !sink.is_writable())) return false;
                stream_alive = heartbeat.poll([&](std::string_view comment) {
                    return sink.write(comment.data(), comment.size());
                });
                return stream_alive;
            };
            auto write_event = [&sink, &stream_alive](const std::string& evt, const json& data) -> bool {
                std::string out = sse_event(evt, data);
                stream_alive = stream_alive && sink.write(out.data(), out.size());
                return stream_alive;
            };

            auto on_started = [&](uint64_t request_id) {
                json data = {{"request_id", request_id}, {"user_turn_saved", user_revision >= 0}};
                write_event("start", data);
            };

            auto on_token = [&](const std::string& tok) -> bool {
                if (sink.is_writable && !sink.is_writable()) { stream_alive = false; return false; }
                json data = {{"text", tok}};
                return write_event("token", data);
            };

            QueryResult result;
            std::string status = "completed";
            std::string error_code;
            int64_t final_revision = user_revision;
            try {
                result = core.query_streaming(captured_full, on_started, on_token, captured_conv_id, has_attachments,
                    consumer_alive);
                if (sink.is_writable && !sink.is_writable()) stream_alive = false;
                if (!stream_alive || result.interrupted) status = "interrupted";
                else if (result.cancelled) status = "cancelled";
                else if (result.is_error) {
                    status = "error";
                    error_code = result.error_code.empty() ? "generation_failed" : result.error_code;
                } else if (generation_truncated(result.termination.end)) status = "truncated";
            } catch (const std::exception&) {
                status = "error";
                error_code = "generation_failed";
            } catch (...) {
                status = "error";
                error_code = "generation_failed";
            }

            if (!captured_conv_id.empty() && stream_alive && status == "completed" && generation_finished(result.termination.end) && !result.answer.empty()) {
                try {
                    final_revision = ConversationManager::instance().add_message(
                        captured_conv_id, "assistant", result.answer, "structured_chat", user_revision);
                    if (final_revision == MESSAGE_REVISION_CONFLICT || final_revision == MESSAGE_CONVERSATION_NOT_FOUND) {
                        status = "error";
                        error_code = "conversation_conflict";
                    }
                } catch (const std::exception&) {
                    status = "error";
                    error_code = "persistence_failed";
                    final_revision = MESSAGE_REVISION_CONFLICT;
                } catch (...) {
                    status = "error";
                    error_code = "persistence_failed";
                    final_revision = MESSAGE_REVISION_CONFLICT;
                }
            }
            // En cancelacion o error, la pregunta puede seguir
            // siendo la ultima escritura, sin leer ni descifrar todo el historial.
            if (!captured_conv_id.empty() && final_revision == user_revision && stream_alive) {
                try {
                    const auto current = DBManager::instance().get_conversation_revision(captured_conv_id);
                    if (!current || *current != user_revision) {
                        final_revision = MESSAGE_REVISION_CONFLICT;
                        if (status == "completed") { status = "error"; error_code = "conversation_conflict"; }
                    }
                } catch (...) {
                    final_revision = MESSAGE_REVISION_CONFLICT;
                    if (status == "completed") { status = "error"; error_code = "persistence_failed"; }
                }
            }
            json done_payload;
            done_payload["answer"] = result.answer;
            done_payload["reasoning"] = result.reasoning;
            add_termination(done_payload, result.termination);
            done_payload["from_cache"] = result.from_cache;
            done_payload["cancelled"] = result.cancelled;
            done_payload["time_ms"] = result.total_time_ms;
            done_payload["metrics"] = streaming_metrics_json(result.metrics);
            done_payload["sse_heartbeats"] = heartbeat.count();
            done_payload["status"] = status;
            done_payload["user_turn_saved"] = user_revision >= 0;
            done_payload["attachment_names_saved"] = attachment_names_saved && final_revision >= 0;
            if (!error_code.empty()) done_payload["error_code"] = error_code;
            if (!captured_conv_id.empty()) {
                done_payload["conversation_id"] = captured_conv_id;
                if (stream_alive && final_revision >= 0) done_payload["revision"] = final_revision;
            }
            if (stream_alive) write_event("done", done_payload);
            sink.done();
            return true;
        });
}

void handle_query_stream(const httplib::Request& req, httplib::Response& res,
                          AlfredCore& core) {
    run_query_stream(req, res, core, "");
}

void handle_conversation_query_stream(const httplib::Request& req, httplib::Response& res,
                                       AlfredCore& core) {
    std::string conv_id = path_param(req, "id");
    if (conv_id.empty()) {
        json_error(res, 400, "ID de conversacion requerido");
        return;
    }
    run_query_stream(req, res, core, conv_id);
}

void handle_query_cancel(const httplib::Request& req, httplib::Response& res,
                          AlfredCore& core) {
    uint64_t request_id = 0;
    if (!req.body.empty()) {
        json body;
        if (parse_body(req, res, body)) {
            if (body.contains("request_id") && body["request_id"].is_number_unsigned()) {
                request_id = body["request_id"].get<uint64_t>();
            }
        } else {
            return;  // parse_body ya escribio el error
        }
    }

    bool cancelled = core.cancel_query(request_id);
    json data;
    data["cancelled"] = cancelled;
    data["request_id"] = request_id;
    json_ok(res, data);
}

// ============================================================================
// Query agentico (las tools se ejecutan en el cliente, no en el backend)
// ============================================================================
static std::vector<ToolSpec> parse_tools(const json& value) {
    std::vector<ToolSpec> tools;
    if (!value.is_array()) return tools;
    tools.reserve((std::min)(value.size(), static_cast<size_t>(128)));
    for (const auto& item : value) {
        if (tools.size() >= 128) break;
        if (!item.is_object()) continue;
        ToolSpec tool;
        tool.name = item.value("name", std::string{});
        if (tool.name.empty()) continue;
        tool.description = item.value("description", std::string{});
        tool.input_schema = item.contains("input_schema")
            ? item["input_schema"] : json::object();
        tools.push_back(std::move(tool));
    }
    return tools;
}

static std::vector<ToolResult> parse_tool_results(const json& value) {
    std::vector<ToolResult> results;
    if (!value.is_array()) return results;
    results.reserve((std::min)(value.size(), static_cast<size_t>(128)));
    for (const auto& item : value) {
        if (results.size() >= 128) break;
        if (!item.is_object()) continue;
        ToolResult result;
        result.id = item.value("id", std::string{});
        if (item.contains("content")) {
            const auto& content = item["content"];
            result.content =
                content.is_string() ? content.get<std::string>() : content.dump();
        }
        result.is_error = item.value("is_error", false);
        if (result.id.empty() && result.content.empty()) continue;
        results.push_back(std::move(result));
    }
    return results;
}

void handle_query_agent_stream(const httplib::Request& req,
                               httplib::Response& res,
                               AlfredCore& core) {
    json body;
    if (!parse_body(req, res, body)) return;

    const std::string question =
        body.contains("question") && body["question"].is_string()
            ? body["question"].get<std::string>() : std::string{};
    const std::string conversation_id =
        body.contains("conversation_id") && body["conversation_id"].is_string()
            ? body["conversation_id"].get<std::string>() : std::string{};
    auto tools = body.contains("tools")
        ? parse_tools(body["tools"]) : std::vector<ToolSpec>{};
    auto tool_results = body.contains("tool_results")
        ? parse_tool_results(body["tool_results"]) : std::vector<ToolResult>{};

    if (question.empty() && tool_results.empty()) {
        json_error(res, 400,
            "Campo 'question' requerido salvo continuaciones con 'tool_results'");
        return;
    }

    std::string full_question;
    std::string attachment_names_json;
    if (!build_attached_question(body, question, full_question, res, &attachment_names_json)) return;

    const auto expected_revision = conversation_id.empty() ? std::nullopt
        : DBManager::instance().get_conversation_revision(conversation_id);
    if (!conversation_id.empty() && !expected_revision) { json_error(res, 404, "Conversacion no encontrada"); return; }
    auto user_revision = expected_revision;
    if (!conversation_id.empty() && !question.empty() && tool_results.empty()) {
        user_revision = ConversationManager::instance().add_message(
            conversation_id, "user", question, "", expected_revision, attachment_names_json);
        if (*user_revision < 0) { json_error(res, 409, "Revision de conversacion obsoleta"); return; }
    }

    log_info("Consulta de agente recibida | tools=" + std::to_string(tools.size()) +
             " | tool_results=" + std::to_string(tool_results.size()));

    res.set_header("Cache-Control", "no-cache");
    res.set_header("Connection", "keep-alive");
    res.set_header("X-Accel-Buffering", "no");

    res.set_chunked_content_provider(
        "text/event-stream",
        [&core,
         captured_question = std::move(full_question),
         captured_conversation_id = conversation_id,
         has_attachments = body.contains("attached_files") && body["attached_files"].is_array() && !body["attached_files"].empty(),
         captured_tools = std::move(tools),
         captured_results = std::move(tool_results), user_revision]
        (size_t /*offset*/, httplib::DataSink& sink) -> bool {
            bool stream_alive = true;
            SseHeartbeat heartbeat;
            auto consumer_alive = [&] {
                if (!stream_alive || (sink.is_writable && !sink.is_writable())) return false;
                stream_alive = heartbeat.poll([&](std::string_view comment) {
                    return sink.write(comment.data(), comment.size());
                });
                return stream_alive;
            };
            auto write_event = [&](const std::string& event,
                                   const json& data) -> bool {
                if (sink.is_writable && !sink.is_writable()) return false;
                const std::string output = sse_event(event, data);
                return sink.write(output.data(), output.size());
            };

            auto on_started = [&](uint64_t request_id) {
                stream_alive =
                    write_event("start", json{{"request_id", request_id}});
            };
            auto on_token = [&](const std::string& token) -> bool {
                if (!stream_alive) return false;
                stream_alive = write_event("token", json{{"text", token}});
                return stream_alive;
            };
            auto on_tool_call = [&](const ToolCall& call) -> bool {
                if (!stream_alive) return false;
                stream_alive = write_event("tool_call", {
                    {"id", call.id},
                    {"name", call.name},
                    {"arguments", call.arguments},
                });
                return stream_alive;
            };

            AlfredCore::AgentResult result;
            try {
                result = core.query_agent_streaming(
                    captured_question, captured_tools, captured_results, on_started, on_token, on_tool_call,
                    captured_conversation_id, has_attachments,
                    consumer_alive, user_revision);
                if (stream_alive && user_revision && generation_finished(result.termination.end) &&
                    !result.is_error && !result.answer.empty() && result.tool_calls.empty() &&
                    (!sink.is_writable || sink.is_writable())) {
                    const auto revision = DBManager::instance().add_message(
                        captured_conversation_id, "assistant", result.answer, "structured_chat", user_revision,
                        "[]", result.transcript);
                    if (revision < 0) {
                        result.is_error = true;
                        result.error_code = "conversation_conflict";
                    }
                }
            } catch (const std::exception&) {
                result.is_error = true;
                result.error_code = "generation_failed";
            }

            json tool_calls = json::array();
            for (const auto& call : result.tool_calls) {
                tool_calls.push_back({
                    {"id", call.id},
                    {"name", call.name},
                    {"arguments", call.arguments},
                });
            }

            json done = {
                {"answer", result.answer},
                {"reasoning", result.reasoning},
                {"cancelled", result.cancelled},
                {"time_ms", result.total_time_ms},
                {"metrics", streaming_metrics_json(result.metrics)},
                {"tool_calls", std::move(tool_calls)},
                {"finish_reason", result.cancelled ? "cancelled" : result.interrupted ? "interrupted" : result.is_error ? "error" :
                    (generation_truncated(result.termination.end) ? "length" :
                     result.tool_calls.empty() ? "stop" : "tool_calls")},
            };
            done["sse_heartbeats"] = heartbeat.count();
            add_termination(done, result.termination);
            if (!result.error_code.empty()) done["error_code"] = result.error_code;
            if (!captured_conversation_id.empty())
                done["conversation_id"] = captured_conversation_id;

            if (stream_alive) write_event("done", done);
            sink.done();
            return true;
        });
}

// ============================================================================
// Seguridad
// ============================================================================
void handle_encryption_status(const httplib::Request& /*req*/, httplib::Response& res) {
    auto& enc = Encryption::instance();
    json data;
    data["enabled"] = enc.is_enabled();
    data["has_key"] = enc.has_key();
    data["supported"] = enc.is_supported();
    data["status"] = enc.status();
    json_ok(res, data);
}

void handle_encryption_key(const httplib::Request& req, httplib::Response& res) {
    json body;
    if (!parse_body(req, res, body)) return;

    std::string key = body.value("key", "");
    if (key.empty()) { json_error(res, 400, "Campo 'key' requerido"); return; }

    if (key.size() < 16) {
        json_error(res, 400, "La clave debe tener al menos 16 caracteres");
        return;
    }

    json_error(res, 409, "La rotacion de clave no esta disponible; restaura el archivo de clave original");
}

void handle_encryption_setup(const httplib::Request& req, httplib::Response& res) {
    json body;
    if (!parse_body(req, res, body)) return;

    bool enable = body.value("enabled", false);
    std::string key = body.value("key", "");

    auto& enc = Encryption::instance();
    if (!key.empty()) {
        json_error(res, 409, "La rotacion de clave no esta disponible");
        return;
    }
    if (enable && (!enc.is_supported() || !enc.has_key())) {
        json_error(res, 409, "No hay clave de cifrado disponible");
        return;
    }
    try {
        DBManager::instance().set_encryption_enabled(enable);
    } catch (const std::exception&) {
        json_error(res, 500, "No se pudo guardar la configuracion de cifrado");
        return;
    }

    json_ok(res, {{"status", enable ? "enabled" : "disabled"}});
}

// ============================================================================
// Settings de app
// ============================================================================
void handle_get_setting(const httplib::Request& req, httplib::Response& res) {
    std::string key = path_param(req, "key");
    if (key.empty()) { json_error(res, 400, "Clave requerida"); return; }

    auto value = DBManager::instance().get_app_setting(key);
    if (!value) { json_error(res, 404, "Setting no encontrado"); return; }

    json data;
    data["key"] = key;
    data["value"] = *value;
    json_ok(res, data);
}

void handle_set_setting(const httplib::Request& req, httplib::Response& res) {
    json body;
    if (!parse_body(req, res, body)) return;

    std::string key = body.value("key", "");
    std::string value = body.value("value", "");
    if (key.empty()) { json_error(res, 400, "Campo 'key' requerido"); return; }

    const auto& inference_names = inference_setting_names();
    if (std::find(inference_names.begin(), inference_names.end(), key) != inference_names.end()) {
        json_error(res, 400, "Use /models/config para ajustes de inferencia");
        return;
    }
    DBManager::instance().set_app_setting(key, value);

    auto& cfg = get_config();
    if (key == "model_idle_timeout_sec") {
        try { cfg.model_idle_timeout_sec = std::stoi(value); } catch (const std::exception&) {}
    } else if (key == "model_lazy_load") {
        cfg.model_lazy_load = (value == "true" || value == "1");
    }

    json_ok(res, {{"status", "saved"}});
}

// ============================================================================
// User settings
// ============================================================================
void handle_get_user_settings(const httplib::Request& /*req*/, httplib::Response& res) {
    auto settings = DBManager::instance().get_all_user_settings();
    json data = json::object();
    for (const auto& [key, value] : settings) {
        data[key] = value;
    }
    json_ok(res, data);
}

void handle_get_user_setting(const httplib::Request& req, httplib::Response& res) {
    std::string key = path_param(req, "key");
    if (key.empty()) { json_error(res, 400, "Clave requerida"); return; }

    auto value = DBManager::instance().get_user_setting(key);
    if (!value) { json_error(res, 404, "Setting no encontrado"); return; }

    json data;
    data["key"] = key;
    data["value"] = *value;
    json_ok(res, data);
}

void handle_set_user_setting(const httplib::Request& req, httplib::Response& res) {
    json body;
    if (!parse_body(req, res, body)) return;

    std::string key = body.value("key", "");
    std::string value = body.value("value", "");
    if (key.empty()) { json_error(res, 400, "Campo 'key' requerido"); return; }

    if (key == "response_language" && (value.empty() || value.size() > 48 ||
        value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ -") != std::string::npos)) {
        json_error(res, 400, "response_language requiere auto o un nombre de idioma de hasta 48 caracteres ASCII");
        return;
    }
    DBManager::instance().set_user_setting(key, value);

    // Actualizar config en runtime si es perfil de usuario o personalizacion
    auto& cfg = get_config();
    if (key == "user_name") cfg.user_name = value;
    else if (key == "user_age") cfg.user_age = value;
    else if (key == "user_occupation") cfg.user_occupation = value;
    else if (key == "about_user") cfg.about_user = value;
    else if (key == "assistant_name")
        cfg.assistant_name = value.empty() ? std::string{"Alfred"} : value;
    else if (key == "response_tone")
        cfg.response_tone = value.empty() ? std::string{"professional"} : value;
    else if (key == "custom_instructions")
        cfg.custom_instructions = value;
    else if (key == "response_language") cfg.response_language = value;

    json_ok(res, {{"status", "saved"}});
}

void handle_delete_user_setting(const httplib::Request& req, httplib::Response& res) {
    std::string key = path_param(req, "key");
    if (key.empty()) { json_error(res, 400, "Clave requerida"); return; }

    DBManager::instance().delete_user_setting(key);

    // Mantener el perfil activo en sincronia con los valores persistidos.
    auto& cfg = get_config();
    if (key == "user_name")                 cfg.user_name.clear();
    else if (key == "user_age")             cfg.user_age.clear();
    else if (key == "user_occupation")      cfg.user_occupation.clear();
    else if (key == "about_user")           cfg.about_user.clear();
    else if (key == "assistant_name")       cfg.assistant_name = "Alfred";
    else if (key == "response_tone")       cfg.response_tone  = "professional";
    else if (key == "custom_instructions") cfg.custom_instructions.clear();
    else if (key == "response_language")    cfg.response_language = "auto";

    json_ok(res, {{"status", "deleted"}});
}

// ============================================================================
// GPU
// ============================================================================
void handle_gpu_status(const httplib::Request& /*req*/, httplib::Response& res) {
    auto& gpu = GPUManager::instance();
    try {
        json data = json::parse(gpu.status_json());
        json_ok(res, data);
    } catch (const json::parse_error&) {
        json_error(res, 500, "Error obteniendo estado de GPU");
    }
}

void handle_gpu_report(const httplib::Request& /*req*/, httplib::Response& res) {
    auto& gpu = GPUManager::instance();
    json data;
    data["report"] = gpu.status_report();
    data["has_cuda"] = gpu.has_cuda();
    json_ok(res, data);
}

// ============================================================================
// Modelos
// ============================================================================

// Helper: valida que un nombre de modelo no pueda escapar del directorio de
// modelos. httplib decodifica percent-encoding despues del match de ruta,
// asi que "..%2f" llega aqui como "../": rechazamos separadores, "..",
// unidades (:) y nombres vacios.
static bool is_safe_model_name(const std::string& name) {
    if (name.empty()) return false;
    if (name.find('/') != std::string::npos) return false;
    if (name.find('\\') != std::string::npos) return false;
    if (name.find("..") != std::string::npos) return false;
    if (name.find(':') != std::string::npos) return false;
    return true;
}

// Helper: true si `candidate` queda dentro de `base` tras canonizar ambas.
static bool path_within_dir(const std::filesystem::path& candidate,
                            const std::filesystem::path& base) {
    std::error_code ec;
    auto canon_candidate = std::filesystem::weakly_canonical(candidate, ec);
    if (ec) return false;
    auto canon_base = std::filesystem::weakly_canonical(base, ec);
    if (ec) return false;
    auto rel = canon_candidate.lexically_relative(canon_base);
    if (rel.empty()) return false;
    auto first = rel.begin()->string();
    return first != ".." && first != ".";
}

// Solo archivos GGUF del primer nivel, como los devueltos por /models.
static bool is_listed_model_path(const std::filesystem::path& candidate,
                                 const std::filesystem::path& base) {
    const auto name = candidate.filename().string();
    if (!is_safe_model_name(name) || to_lower(candidate.extension().string()) != ".gguf") return false;
    if (!path_within_dir(candidate, base)) return false;
    std::error_code ec;
    const auto canonical_file = std::filesystem::weakly_canonical(candidate, ec);
    if (ec) return false;
    const auto canonical_base = std::filesystem::weakly_canonical(base, ec);
    if (ec) return false;
    const auto relative = canonical_file.lexically_relative(canonical_base);
    return !relative.empty() && !relative.has_parent_path();
}

static json model_fit_json(const ModelFitEstimate& estimate) {
    const bool overflow = estimate.estimated_memory_bytes &&
        *estimate.estimated_memory_bytes > static_cast<uint64_t>(INT64_MAX);
    auto reasons = estimate.reasons;
    if (overflow && std::find(reasons.begin(), reasons.end(), "estimate_overflow") == reasons.end())
        reasons.push_back("estimate_overflow");
    json result = {{"assessment", overflow ? "unknown" : estimate.assessment},
                   {"mode", overflow ? "unknown" : estimate.mode}, {"reason_codes", reasons}};
    result["estimated_memory_bytes"] = estimate.estimated_memory_bytes && !overflow
        ? json(*estimate.estimated_memory_bytes) : json(nullptr);
    return result;
}

static json hardware_memory_json(const HardwareMemorySnapshot& hardware) {
    json result = {{"gpu_available", hardware.gpu_available}, {"gpu_count", hardware.gpu_count}};
    result["gpu_total_bytes"] = hardware.gpu_total_bytes ? json(*hardware.gpu_total_bytes) : json(nullptr);
    result["gpu_free_bytes"] = hardware.gpu_free_bytes ? json(*hardware.gpu_free_bytes) : json(nullptr);
    result["ram_total_bytes"] = hardware.ram_total_bytes ? json(*hardware.ram_total_bytes) : json(nullptr);
    result["ram_available_bytes"] = hardware.ram_available_bytes ? json(*hardware.ram_available_bytes) : json(nullptr);
    return result;
}

static int configured_context_length() {
    std::lock_guard<std::mutex> lock(inference_settings_mutex());
    return get_config().n_ctx;
}

void handle_estimate_model(const httplib::Request& req, httplib::Response& res) {
    json body;
    if (!parse_body(req, res, body)) return;
    if (!body.is_object()) { json_error(res, 400, "Se requiere un objeto JSON"); return; }
    uint64_t model_size = 0;
    if (body.contains("model_size_bytes") && !body["model_size_bytes"].is_null()) {
        const auto& value = body["model_size_bytes"];
        if (!value.is_number_integer() ||
            (value.is_number_unsigned() && value.get<uint64_t>() > static_cast<uint64_t>(INT64_MAX))) {
            json_error(res, 400, "model_size_bytes debe ser un entero positivo"); return;
        }
        const auto parsed = value.get<int64_t>();
        if (parsed <= 0) { json_error(res, 400, "model_size_bytes debe ser un entero positivo"); return; }
        model_size = static_cast<uint64_t>(parsed);
    }
    int n_ctx = configured_context_length();
    if (body.contains("n_ctx")) {
        const auto& value = body["n_ctx"];
        if (!value.is_number_integer() ||
            (value.is_number_unsigned() && value.get<uint64_t>() > 131072)) {
            json_error(res, 400, "n_ctx debe estar entre 512 y 131072"); return;
        }
        const auto parsed = value.get<int64_t>();
        if (parsed < 512 || parsed > 131072) { json_error(res, 400, "n_ctx debe estar entre 512 y 131072"); return; }
        n_ctx = static_cast<int>(parsed);
    }
    auto& gpu = GPUManager::instance();
    gpu.refresh();
    const auto hardware = gpu.memory_snapshot();
    json_ok(res, {{"estimate", model_fit_json(estimate_model_fit(hardware, model_size, n_ctx))},
                  {"hardware", hardware_memory_json(hardware)}});
}

void handle_list_models(const httplib::Request& /*req*/, httplib::Response& res) {
    auto& cfg = get_config();
    std::string models_dir = cfg.models_dir;

    json data = json::array();
    auto& gpu = GPUManager::instance();
    gpu.refresh();
    const auto hardware = gpu.memory_snapshot();
    const int n_ctx = configured_context_length();

    if (std::filesystem::exists(models_dir)) {
        for (const auto& entry : std::filesystem::directory_iterator(models_dir)) {
            if (entry.is_regular_file() && is_listed_model_path(entry.path(), models_dir)) {
                auto size_bytes = entry.file_size();
                double size_gb = static_cast<double>(size_bytes) / (1024.0 * 1024.0 * 1024.0);

                data.push_back({
                    {"name", entry.path().filename().string()},
                    {"path", entry.path().string()},
                    {"size_bytes", size_bytes},
                    {"size_gb", std::round(size_gb * 100.0) / 100.0},
                    {"estimate", model_fit_json(estimate_model_fit(hardware, size_bytes, n_ctx))}
                });
            }
        }
    }

    json_ok(res, data);
}

void handle_change_model(const httplib::Request& req, httplib::Response& res,
                          AlfredCore& core) {
    json body;
    if (!parse_body(req, res, body)) return;

    std::string model_path = body.value("model_path", "");
    if (model_path.empty()) {
        std::string model_name = body.value("model_name", "");
        if (!model_name.empty()) {
            if (!is_safe_model_name(model_name)) {
                json_error(res, 400, "Nombre de modelo invalido");
                return;
            }
            // Resolver nombre relativo
            model_path = get_config().models_dir + "/" + model_name;
        }
    }

    if (model_path.empty()) {
        json_error(res, 400, "Campo 'model_path' o 'model_name' requerido");
        return;
    }

    // Los modelos solo se cargan desde el directorio de modelos: evita que
    // un request manipulado apunte a rutas arbitrarias del sistema.
    const std::filesystem::path candidate(model_path);
    if (!is_safe_model_name(candidate.filename().string()) ||
        to_lower(candidate.extension().string()) != ".gguf" ||
        !path_within_dir(candidate, get_config().models_dir)) {
        json_error(res, 400, "El modelo debe ser un archivo GGUF dentro del directorio de modelos");
        return;
    }

    if (!std::filesystem::exists(model_path)) {
        json_error(res, 404, "Modelo no encontrado: " + model_path);
        return;
    }

    if (!std::filesystem::is_regular_file(model_path)) {
        json_error(res, 400, "El modelo debe ser un archivo regular");
        return;
    }

    log_info("Cambiando modelo a: " + model_path);
    auto result = core.change_model(model_path);

    if (result.success) {
        json data = {{"status", "changed"}, {"model", model_path}};
        if (!result.warning.empty())
            data["warning"] = result.warning;
        json_ok(res, data);
    } else {
        json_error(res, 500, result.error.empty() ? "Error cambiando modelo" : result.error);
    }
}

void handle_model_status(const httplib::Request& /*req*/, httplib::Response& res,
                          AlfredCore& core) {
    json data;
    bool loaded = false;
    std::string model_name;
    const bool available = core.llm().try_get_status(loaded, model_name);
    // Durante inferencia hay un modelo activo aunque el engine este ocupado.
    if (!available) loaded = core.model_state() == ModelState::PROCESSING;
    data["llm_loaded"] = loaded;
    data["llm_model"] = model_name;
    data["status_busy"] = !available;
    data["chat"] = available && loaded ? core.llm().chat_capabilities() : json(nullptr);
    const auto configured = core.has_configured_model();
    data["model_configured"] = configured ? json(*configured) : json(nullptr);
    data["models_dir"] = get_config().models_dir;
    const auto runtime = available ? core.llm().try_runtime_info() : std::nullopt;
    if (runtime) {
        data["runtime"] = {
            {"n_ctx", runtime->n_ctx}, {"n_batch", runtime->n_batch},
            {"max_tokens", runtime->max_tokens},
            {"n_ubatch", runtime->n_ubatch},
            {"gpu_layers_requested", runtime->gpu_layers_requested},
            {"gpu_layers_estimated", runtime->gpu_layers_estimated},
            {"mode", runtime->mode}, {"fallback_reason", runtime->fallback_reason}
        };
    } else {
        data["runtime"] = nullptr;
    }
    json_ok(res, data);
}

static void handle_verified_model_profile(const httplib::Request& req, httplib::Response& res,
                                          AlfredCore& core) {
    const auto name = req.get_param_value("model_name");
    if (!is_safe_model_name(name) || to_lower(std::filesystem::path(name).extension().string()) != ".gguf") {
        json_error(res, 400, "Nombre de modelo GGUF invalido");
        return;
    }
    const auto model_path = std::filesystem::path(get_config().models_dir) / name;
    std::error_code ec;
    if (!path_within_dir(model_path, get_config().models_dir) || !std::filesystem::is_regular_file(model_path, ec)) {
        json_error(res, 404, "Modelo no encontrado");
        return;
    }
    const auto profile = core.verified_profile(model_path.string());
    json_ok(res, {{"profile", profile ? *profile : json(nullptr)}});
}

void handle_delete_model(const httplib::Request& req, httplib::Response& res,
                          AlfredCore& core) {
    std::string name = path_param(req, "name");
    if (name.empty()) {
        json_error(res, 400, "Nombre del modelo requerido");
        return;
    }

    if (!is_safe_model_name(name) || to_lower(std::filesystem::path(name).extension().string()) != ".gguf") {
        json_error(res, 400, "Nombre de modelo invalido");
        return;
    }

    // Construir ruta completa y verificar que no escape del directorio
    std::string model_path = get_config().models_dir + "/" + name;
    if (!is_listed_model_path(model_path, get_config().models_dir)) {
        json_error(res, 400, "Nombre de modelo invalido");
        return;
    }

    if (!std::filesystem::exists(model_path)) {
        json_error(res, 404, "Modelo no encontrado: " + name);
        return;
    }

    if (!std::filesystem::is_regular_file(model_path)) {
        json_error(res, 400, "El modelo debe ser un archivo regular");
        return;
    }

    // No permitir eliminar el modelo actualmente cargado
    if (core.llm().is_loaded() && core.llm().model_name() == name) {
        json_error(res, 409, "No se puede eliminar el modelo que esta cargado actualmente. Cambia a otro modelo primero.");
        return;
    }

    // Eliminar el archivo
    std::error_code ec;
    std::filesystem::remove(model_path, ec);
    if (ec) {
        json_error(res, 500, "Error eliminando modelo: " + ec.message());
        return;
    }

    log_info("Modelo eliminado: " + name);
    json_ok(res, {{"status", "deleted"}, {"model", name}});
}

// ============================================================================
// Descargar modelo (liberar recursos)
// ============================================================================
void handle_unload_model(const httplib::Request& /*req*/, httplib::Response& res,
                          AlfredCore& core) {
    try {
        if (core.model_state() == ModelState::PROCESSING) {
            json_error(res, 409,
                "No se puede descargar el modelo mientras se genera una respuesta.");
            return;
        }

        bool was_loaded = core.llm().is_loaded();
        core.unload_current_model();
        bool still_loaded = core.llm().is_loaded();

        json data;
        if (!was_loaded) {
            data["status"] = "already_unloaded";
        } else if (still_loaded) {
            data["status"] = "busy";
            data["message"] = "El modelo sigue cargado; reintenta en unos segundos.";
        } else {
            data["status"] = "unloaded";
        }
        json_ok(res, data);
    } catch (const std::exception& e) {
        log_error(std::string("Error en /models/unload: ") + e.what());
        json_error(res, 500, "Error interno al descargar modelo");
    } catch (...) {
        log_error("Error desconocido en /models/unload");
        json_error(res, 500, "Error interno al descargar modelo");
    }
}

// ============================================================================
// Configuracion del modelo LLM
// ============================================================================
void handle_get_model_config(const httplib::Request& /*req*/, httplib::Response& res) {
    AppConfig cfg;
    {
        std::lock_guard<std::mutex> lock(inference_settings_mutex());
        cfg = copy_inference_settings(get_config());
    }
    json data;
    data["n_ctx"]        = cfg.n_ctx;
    data["n_gpu_layers"] = cfg.n_gpu_layers;
    data["n_batch"]      = cfg.n_batch;
    data["n_threads"]    = cfg.n_threads;
    data["temperature"]  = cfg.temperature;
    data["top_p"]        = cfg.top_p;
    data["max_tokens"]   = cfg.max_tokens;
    data["seed"]         = cfg.seed;

    // Tuning avanzado
    data["n_ubatch"]        = cfg.n_ubatch;
    data["n_threads_batch"] = cfg.n_threads_batch;
    data["flash_attn"]      = cfg.flash_attn;
    data["offload_kqv"]     = cfg.offload_kqv;
    data["use_mmap"]        = cfg.use_mmap;
    data["use_mlock"]       = cfg.use_mlock;
    data["cache_type_k"]    = cfg.cache_type_k;
    data["cache_type_v"]    = cfg.cache_type_v;
    data["top_k"]           = cfg.top_k;
    data["min_p"]           = cfg.min_p;
    data["repeat_penalty"]  = cfg.repeat_penalty;
    data["repeat_last_n"]   = cfg.repeat_last_n;
    data["thinking_enabled"] = cfg.thinking_enabled;

    json_ok(res, data);
}

void handle_set_model_config(const httplib::Request& req, httplib::Response& res,
                              AlfredCore& core) {
    json body;
    if (!parse_body(req, res, body)) return;

    std::lock_guard<std::mutex> writer_lock(inference_settings_writer_mutex());
    AppConfig cfg;
    {
        std::lock_guard<std::mutex> lock(inference_settings_mutex());
        cfg = copy_inference_settings(get_config());
    }
    AppConfig candidate;
    std::unordered_map<std::string, std::string> settings;
    std::string error;
    if (!validate_inference_settings(cfg, body, candidate, settings, error)) {
        json_error(res, 400, error);
        return;
    }
    const bool needs_reload = candidate.n_ctx != cfg.n_ctx ||
        candidate.n_gpu_layers != cfg.n_gpu_layers || candidate.n_batch != cfg.n_batch ||
        candidate.n_threads != cfg.n_threads || candidate.n_ubatch != cfg.n_ubatch ||
        candidate.n_threads_batch != cfg.n_threads_batch || candidate.flash_attn != cfg.flash_attn ||
        candidate.offload_kqv != cfg.offload_kqv || candidate.use_mmap != cfg.use_mmap ||
        candidate.use_mlock != cfg.use_mlock || candidate.cache_type_k != cfg.cache_type_k ||
        candidate.cache_type_v != cfg.cache_type_v || candidate.seed != cfg.seed;
    {
        // DB no toma este mutex; no se mantiene durante llamadas al motor.
        std::lock_guard<std::mutex> lock(inference_settings_mutex());
        try {
            DBManager::instance().set_app_settings(settings);
        } catch (const std::exception&) {
            log_error("No se pudo guardar la configuracion del modelo");
            json_error(res, 500, "No se pudo guardar la configuracion del modelo");
            return;
        }
        apply_inference_settings(get_config(), candidate);
    }
    cfg = std::move(candidate);
    core.apply_sampling_config(cfg);

    json data;
    data["status"] = "saved";
    data["needs_reload"] = needs_reload;
    json_ok(res, data);
}

// ============================================================================
// Auto-tune de parametros de inferencia
// ============================================================================
void handle_autotune(const httplib::Request& req, httplib::Response& res,
                      AlfredCore& core) {
    auto& gpu = GPUManager::instance();
    gpu.refresh();
    const auto hardware = gpu.memory_snapshot();
    uint64_t model_bytes = 0;
    if (req.has_param("model_path")) {
        const std::filesystem::path path(req.get_param_value("model_path"));
        if (!is_safe_model_name(path.filename().string()) ||
            to_lower(path.extension().string()) != ".gguf" ||
            !path_within_dir(path, get_config().models_dir)) {
            json_error(res, 400, "El modelo debe estar dentro del directorio de modelos"); return;
        }
        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        if (ec) { json_error(res, 500, "No se puede acceder al modelo"); return; }
        if (!exists) { json_error(res, 404, "Modelo no encontrado"); return; }
        const bool regular = std::filesystem::is_regular_file(path, ec);
        if (ec) { json_error(res, 500, "No se puede acceder al modelo"); return; }
        if (!regular) { json_error(res, 400, "El modelo debe ser un archivo regular"); return; }
        const auto size = std::filesystem::file_size(path, ec);
        if (ec) { json_error(res, 500, "No se pudo leer el tamano del modelo"); return; }
        model_bytes = size;
    } else if (core.llm().is_loaded()) {
        const std::string model_name = core.llm().model_name();
        if (is_safe_model_name(model_name)) {
            const std::filesystem::path path = std::filesystem::path(get_config().models_dir) / model_name;
            std::error_code ec;
            if (path_within_dir(path, get_config().models_dir) && std::filesystem::is_regular_file(path, ec) && !ec) {
                const auto size = std::filesystem::file_size(path, ec);
                if (!ec) model_bytes = size;
            }
        }
    }
    const size_t model_mb = static_cast<size_t>(model_bytes / (1024 * 1024));
    const auto settings = gpu.auto_tune(model_mb, hardware);

    json data;
    data["n_ctx"]        = settings.n_ctx;
    data["n_gpu_layers"] = settings.n_gpu_layers;
    data["n_batch"]      = settings.n_batch;
    data["n_ubatch"]     = settings.n_ubatch;
    data["n_threads"]    = settings.n_threads;
    data["max_tokens"]   = settings.max_tokens;
    data["flash_attn"]   = settings.flash_attn;
    data["offload_kqv"]  = settings.offload_kqv;
    data["cache_type_k"] = settings.cache_type_k;
    data["cache_type_v"] = settings.cache_type_v;

    // Info de hardware detectado
    json hw = hardware_memory_json(hardware);
    hw["gpu_available"]  = settings.gpu_available;
    hw["vram_total_mb"]  = settings.vram_total_mb;
    hw["vram_free_mb"]   = settings.vram_free_mb;
    hw["cpu_cores"]      = settings.cpu_cores;
    hw["device_name"]    = gpu.info().device_name;
    hw["model_size_mb"]  = model_mb;
    data["hardware"]     = hw;
    data["estimate"] = model_fit_json(estimate_model_fit(hardware, model_bytes, settings.n_ctx));

    json_ok(res, data);
}

// ============================================================================
// Tokens
// ============================================================================
void handle_token_count(const httplib::Request& req, httplib::Response& res,
                        AlfredCore& core) {
    json body;
    if (!parse_body(req, res, body)) return;

    std::string text = body.value("text", std::string{});
    int n = core.llm().count_tokens(text);
    if (n < 0) {
        // Sin modelo cargado: fallback heuristico 1 token ~ 4 chars.
        n = static_cast<int>(text.size()) / 4;
        json data;
        data["tokens"]   = n;
        data["estimate"] = true;
        data["warning"]  = "Modelo no cargado, usando estimacion aproximada.";
        json_ok(res, data);
        return;
    }
    json data;
    data["tokens"]   = n;
    data["estimate"] = false;
    json_ok(res, data);
}

void handle_token_budget(const httplib::Request& req, httplib::Response& res,
                         AlfredCore& core) {
    std::string conv_id;
    std::string draft;
    json body = json::object();

    // POST evita el limite de longitud de URI cuando el borrador es grande.
    // GET se conserva por compatibilidad con clientes anteriores.
    if (!req.body.empty()) {
        if (!parse_body(req, res, body)) return;
        if (!body.is_object()) { json_error(res, 400, "Body invalido"); return; }
        conv_id = body.value("conversation_id", std::string{});
        draft   = body.value("draft", std::string{});
    } else {
        conv_id = req.has_param("conversation_id")
                    ? req.get_param_value("conversation_id") : "";
        draft = req.has_param("draft") ? req.get_param_value("draft") : "";
    }

    std::string full_draft;
    if (!build_attached_question(body, draft, full_draft, res)) return;
    const bool tokenizer_available = core.llm().is_loaded();
    int context_max         = core.llm().context_length();
    int reserved_for_reply;
    { std::lock_guard<std::mutex> lock(inference_settings_mutex()); reserved_for_reply = get_config().max_tokens; }

    std::string system_prompt = core.resolve_system_prompt(PROMPT_TEMPLATE_NO_DOCUMENTS);

    std::vector<ConversationMessage> history;
    if (!conv_id.empty()) {
        history = ConversationManager::instance().get_history(conv_id, 200);
    }

    std::vector<FileTokenInfo> files;
    std::vector<ToolSpec> budget_tools;
    std::string tools_text;
    if (body.contains("tools")) {
        const auto& specs = body["tools"];
        if (!specs.is_array() || specs.size() > 128 || std::any_of(specs.begin(), specs.end(), [](const json& item) {
            return !item.is_object() || !item.contains("name") || !item["name"].is_string() || item["name"].get<std::string>().empty() ||
                (item.contains("description") && !item["description"].is_string()) ||
                (item.contains("input_schema") && !item["input_schema"].is_object() && !item["input_schema"].is_boolean());
        })) {
            json_error(res, 400, "tools requiere hasta 128 definiciones validas");
            return;
        }
        budget_tools = parse_tools(specs);
        tools_text = specs.dump();
    }

    auto budget = TokenAccountant::instance().compute(
        core.llm(), context_max, reserved_for_reply,
        system_prompt, history, tools_text, files, full_draft);

    auto response = budget.to_json();
    response["adjuntos_exceden_contexto"] = nullptr;
    response["tokenizer_disponible"] = tokenizer_available && core.llm().is_loaded();
    auto chat_request = core.make_chat_request(full_draft, conv_id, false);
    chat_request.tools = budget_tools;
    if (body.contains("tools")) response["tools_count"] = budget_tools.size();
    if (const int exact = tokenizer_available ? core.llm().count_chat_tokens(chat_request) : -1; exact >= 0) {
        response["prompt_tokens_rendered"] = exact;
        response["total_tokens_usados"] = exact;
        response["generation_tokens_available"] = std::max<int>(0, context_max - exact);
        response["porcentaje_usado"] = context_max > 0
            ? 100.0 * (static_cast<double>(exact) + reserved_for_reply) / context_max : 0.0;
        if (body.contains("attached_files")) {
            int required = exact;
            if (static_cast<int64_t>(required) + reserved_for_reply > context_max && !chat_request.history.empty()) {
                chat_request.history.clear();
                required = core.llm().count_chat_tokens(chat_request);
            }
            if (required >= 0) {
                response["adjuntos_exceden_contexto"] = static_cast<int64_t>(required) + reserved_for_reply > context_max;
            }
        }
    }

    json_ok(res, response);
}

// ============================================================================
// Archivos (extraccion de texto desde PDFs)
// ============================================================================
void handle_extract_pdf(const httplib::Request& req, httplib::Response& res,
                        AlfredCore& core) {
    // Dos modos:
    //  1) multipart/form-data con campo "file"
    //  2) JSON body { "filename": "...", "data_base64": "..." }
    std::string filename;
    std::vector<uint8_t> bytes;

    if (req.form.has_file("file")) {
        const auto f = req.form.get_file("file");
        filename = f.filename;
        bytes.assign(f.content.begin(), f.content.end());
    } else {
        json body;
        if (!parse_body(req, res, body)) return;
        filename = body.value("filename", std::string{"documento.pdf"});
        std::string b64 = body.value("data_base64", std::string{});
        if (b64.empty()) {
            json_error(res, 400, "Falta 'file' (multipart) o 'data_base64' (JSON)");
            return;
        }
        // Decodificar base64
        auto b64_value = [](char c) -> int {
            if (c >= 'A' && c <= 'Z') return c - 'A';
            if (c >= 'a' && c <= 'z') return c - 'a' + 26;
            if (c >= '0' && c <= '9') return c - '0' + 52;
            if (c == '+') return 62;
            if (c == '/') return 63;
            return -1;
        };
        bytes.reserve(b64.size() * 3 / 4);
        int bits = 0;
        uint32_t acc = 0;
        for (char c : b64) {
            if (c == '=' || c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
            int v = b64_value(c);
            if (v < 0) { json_error(res, 400, "base64 invalido"); return; }
            acc = (acc << 6) | v;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                bytes.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
            }
        }
    }

    if (bytes.size() < 4 ||
        !(bytes[0] == 0x25 && bytes[1] == 0x50 && bytes[2] == 0x44 && bytes[3] == 0x46)) {
        json_error(res, 400, "El archivo no parece ser un PDF (cabecera %PDF ausente)");
        return;
    }

    const bool page_chunks = req.has_param("page_chunks") && req.get_param_value("page_chunks") == "1";
    auto pdf = PdfExtractor::extract_from_bytes(bytes.data(), bytes.size(),
                                                page_chunks ? nullptr : &core.llm(), 800, 80, page_chunks);
    if (!pdf.ok) {
        json_error(res, 422, "Error extrayendo PDF: " + pdf.error);
        return;
    }

    json data;
    data["filename"]         = filename;
    data["pages"]            = pdf.pages;
    data["total_tokens"]     = pdf.total_tokens;
    data["text"]             = pdf.full_text();
    json chunks = json::array();
    for (const auto& c : pdf.chunks) {
        chunks.push_back({
            {"page_start", c.page_start},
            {"page_end",   c.page_end},
            {"tokens",     c.tokens},
            {"text",       c.text},
        });
    }
    data["chunks"] = chunks;
    json_ok(res, data);
}

// ============================================================================
// Conversaciones
// ============================================================================
void handle_create_conversation(const httplib::Request& req, httplib::Response& res) {
    json body;
    if (!req.body.empty()) {
        if (!parse_body(req, res, body)) return;
    }

    std::string title = body.is_null() ? "" : body.value("title", "");
    auto& cm = ConversationManager::instance();
    std::string id = cm.create_conversation(title);

    json data;
    data["id"] = id;
    data["title"] = title.empty() ? "Nueva conversacion" : title;
    res.status = 201;
    res.set_content(data.dump(), "application/json");
}

void handle_list_conversations(const httplib::Request& req, httplib::Response& res) {
    int limit = 50, offset = 0;
    if (!get_int_param(req, res, "limit",  limit,  1, 500)) return;
    if (!get_int_param(req, res, "offset", offset, 0, INT_MAX)) return;

    const std::string title_query = req.has_param("q") ? req.get_param_value("q") : "";
    auto conversations = ConversationManager::instance().list_conversations(limit, offset, title_query);

    json data = json::array();
    for (const auto& conv : conversations) {
        data.push_back({
            {"id", conv.id},
            {"title", conv.title},
            {"created_at", conv.created_at},
            {"updated_at", conv.updated_at}
        });
    }
    json_ok(res, data);
}

void handle_get_conversation(const httplib::Request& req, httplib::Response& res) {
    std::string id = path_param(req, "id");
    if (id.empty()) { json_error(res, 400, "ID requerido"); return; }

    auto snapshot = DBManager::instance().get_conversation_snapshot(id);
    if (!snapshot) { json_error(res, 404, "Conversacion no encontrada"); return; }
    const auto* conv = &snapshot->thread;
    const auto& messages = snapshot->messages;

    json data;
    data["id"] = conv->id;
    data["title"] = conv->title;
    data["created_at"] = conv->created_at;
    data["updated_at"] = conv->updated_at;
    data["revision"] = snapshot->revision;

    json msgs = json::array();
    for (const auto& m : messages) {
        const bool structured = m.metadata == "structured_chat";
        std::string content = m.role == "assistant" && !structured
            ? extract_final_response_text(m.content) : m.content;
        json message = {
            {"id", m.id},
            {"role", m.role},
            {"content", content},
            {"structured_response", structured},
            {"timestamp", m.timestamp}
        };
        if (m.role == "user" && !m.attachment_names_json.empty()) {
            auto names = json::parse(m.attachment_names_json, nullptr, false);
            if (names.is_array() && !names.empty()) message["attachment_names"] = std::move(names);
        }
        msgs.push_back(std::move(message));
    }
    data["messages"] = msgs;
    json_ok(res, data);
}

void handle_update_conversation_title(const httplib::Request& req, httplib::Response& res) {
    std::string id = path_param(req, "id");
    if (id.empty()) { json_error(res, 400, "ID requerido"); return; }

    json body;
    if (!parse_body(req, res, body)) return;

    std::string title = body.value("title", "");
    if (title.empty()) { json_error(res, 400, "Campo 'title' requerido"); return; }

    if (!ConversationManager::instance().update_title(id, title)) {
        json_error(res, 404, "Conversacion no encontrada");
        return;
    }
    json_ok(res, {{"status", "updated"}});
}

void handle_delete_conversation(const httplib::Request& req, httplib::Response& res) {
    std::string id = path_param(req, "id");
    if (id.empty()) { json_error(res, 400, "ID requerido"); return; }

    try {
        ConversationManager::instance().delete_conversation(id);
        json_ok(res, {{"status", "deleted"}});
    } catch (const std::exception& e) {
        log_error("Error eliminando conversacion: " + std::string(e.what()));
        json_error(res, 500, "No se pudo eliminar la conversacion");
    }
}

void handle_delete_conversations_bulk(const httplib::Request& req, httplib::Response& res) {
    json body;
    if (!parse_body(req, res, body)) return;

    if (!body.contains("ids") || !body["ids"].is_array()) {
        json_error(res, 400, "Campo 'ids' requerido (array)");
        return;
    }

    std::vector<std::string> ids;
    ids.reserve(body["ids"].size());

    for (const auto& it : body["ids"]) {
        if (!it.is_string()) {
            json_error(res, 400, "Todos los IDs deben ser string");
            return;
        }
        std::string id = it.get<std::string>();
        if (!id.empty()) ids.push_back(id);
    }

    if (ids.empty()) {
        json_error(res, 400, "No hay IDs validos para eliminar");
        return;
    }

    try {
        int deleted = ConversationManager::instance().delete_conversations(ids);
        json_ok(res, {
            {"status", "deleted"},
            {"requested", ids.size()},
            {"deleted", deleted}
        });
    } catch (const std::exception& e) {
        log_error("Error en borrado masivo de conversaciones: " + std::string(e.what()));
        json_error(res, 500, "No se pudo completar el borrado masivo");
    }
}

void handle_add_message(const httplib::Request& req, httplib::Response& res) {
    std::string id = path_param(req, "id");
    if (id.empty()) { json_error(res, 400, "ID de conversacion requerido"); return; }

    json body;
    if (!parse_body(req, res, body)) return;

    std::string role = body.value("role", "");
    std::string content = body.value("content", "");

    if (role.empty() || content.empty()) {
        json_error(res, 400, "Campos 'role' y 'content' requeridos");
        return;
    }

    if (role == "assistant") {
        content = extract_final_response_text(content);
    }
    const auto revision = ConversationManager::instance().add_message(id, role, content);
    if (revision == MESSAGE_CONVERSATION_NOT_FOUND) { json_error(res, 404, "Conversacion no encontrada"); return; }
    res.status = 201;
    res.set_content(R"({"status":"created"})", "application/json");
}

void handle_replace_messages(const httplib::Request& req, httplib::Response& res) {
    const std::string id = path_param(req, "id");
    if (id.empty()) { json_error(res, 400, "ID requerido"); return; }
    json body;
    if (!parse_body(req, res, body)) return;
    if (!body.is_object() || !body.contains("expected_revision") ||
        !body["expected_revision"].is_number_integer() ||
        (body["expected_revision"].is_number_unsigned() && body["expected_revision"].get<uint64_t>() > INT64_MAX) ||
        !body.contains("messages") || !body["messages"].is_array()) {
        json_error(res, 400, "Se requieren expected_revision y messages validos"); return;
    }
    const int64_t expected = body["expected_revision"].get<int64_t>();
    if (expected < 0) { json_error(res, 400, "Revision invalida"); return; }
    std::vector<ConversationMessage> messages;
    if (!parse_history_messages(body["messages"], messages)) { json_error(res, 400, "Mensaje invalido"); return; }
    const auto result = DBManager::instance().replace_messages(id, expected, messages);
    if (result.status == ReplaceMessagesStatus::not_found) { json_error(res, 404, "Conversacion no encontrada"); return; }
    if (result.status == ReplaceMessagesStatus::conflict) { json_error(res, 409, "Revision de conversacion obsoleta"); return; }
    json_ok(res, {{"revision", result.revision}});
}

void handle_clear_messages(const httplib::Request& req, httplib::Response& res) {
    std::string id = path_param(req, "id");
    if (id.empty()) { json_error(res, 400, "ID requerido"); return; }

    ConversationManager::instance().clear_messages(id);
    json_ok(res, {{"status", "cleared"}});
}

void handle_conversation_query(const httplib::Request& req, httplib::Response& res,
                                AlfredCore& core) {
    std::string conv_id = path_param(req, "id");
    if (conv_id.empty()) { json_error(res, 400, "ID de conversacion requerido"); return; }

    json body;
    if (!parse_body(req, res, body)) return;

    std::string question = body.value("question", "");
    if (question.empty()) { json_error(res, 400, "Campo 'question' requerido"); return; }

    std::string full_question;
    std::string attachment_names_json;
    if (!build_attached_question(body, question, full_question, res, &attachment_names_json)) return;

    const auto user_revision = ConversationManager::instance().add_message(
        conv_id, "user", question, "", std::nullopt, attachment_names_json);
    if (user_revision == MESSAGE_CONVERSATION_NOT_FOUND) { json_error(res, 404, "Conversacion no encontrada"); return; }

    const bool has_attachments = body.contains("attached_files") && body["attached_files"].is_array() && !body["attached_files"].empty();
    auto result = core.query(full_question, conv_id, has_attachments);
    if (result.error_code == "attachment_context_exceeded") {
        res.status = 422;
        res.set_content(json{{"error", result.answer}, {"error_code", result.error_code}, {"user_turn_saved", true}}.dump(), "application/json");
        return;
    }

    if (!result.is_error && generation_finished(result.termination.end) && !result.answer.empty()) {
        const auto revision = ConversationManager::instance().add_message(
            conv_id, "assistant", result.answer, "structured_chat", user_revision);
        if (revision == MESSAGE_REVISION_CONFLICT) { json_error(res, 409, "Revision de conversacion obsoleta"); return; }
        if (revision == MESSAGE_CONVERSATION_NOT_FOUND) { json_error(res, 404, "Conversacion no encontrada"); return; }
    }

    json data;
    data["answer"] = result.answer;
    add_termination(data, result.termination);
    data["reasoning"] = result.reasoning;
    data["status"] = result.is_error ? "error" : generation_truncated(result.termination.end) ? "truncated" : "completed";
    if (!result.error_code.empty()) data["error_code"] = result.error_code;
    data["from_cache"] = result.from_cache;
    data["time_ms"] = result.total_time_ms;
    data["conversation_id"] = conv_id;
    json_ok(res, data);
}

// ============================================================================
// Registro de todos los endpoints
// ============================================================================
void register_all_endpoints(httplib::Server& server, AlfredCore& core) {
    // Root y salud
    server.Get("/", [](const httplib::Request& req, httplib::Response& res) {
        handle_root(req, res);
    });
    server.Get("/health", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_health(req, res, core);
    });

    server.Get("/diagnostics/report", [&core](const httplib::Request&, httplib::Response& res) {
        handle_diagnostics_report(res, core);
    });

    // Query
    server.Post("/query", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_query(req, res, core);
    });
    server.Post("/query/stream", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_query_stream(req, res, core);
    });
    server.Post("/query/cancel", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_query_cancel(req, res, core);
    });
    server.Post("/query/agent/stream", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_query_agent_stream(req, res, core);
    });

    // Conversaciones
    server.Post("/conversations", [](const httplib::Request& req, httplib::Response& res) {
        handle_create_conversation(req, res);
    });
    server.Get("/conversations", [](const httplib::Request& req, httplib::Response& res) {
        handle_list_conversations(req, res);
    });
    server.Get("/conversations/:id", [](const httplib::Request& req, httplib::Response& res) {
        handle_get_conversation(req, res);
    });
    server.Put("/conversations/:id/title", [](const httplib::Request& req, httplib::Response& res) {
        handle_update_conversation_title(req, res);
    });
    server.Delete("/conversations/:id", [](const httplib::Request& req, httplib::Response& res) {
        handle_delete_conversation(req, res);
    });
    server.Post("/conversations/delete-bulk", [](const httplib::Request& req, httplib::Response& res) {
        handle_delete_conversations_bulk(req, res);
    });
    server.Post("/conversations/:id/messages", [](const httplib::Request& req, httplib::Response& res) {
        handle_add_message(req, res);
    });
    server.Put("/conversations/:id/messages", [](const httplib::Request& req, httplib::Response& res) {
        handle_replace_messages(req, res);
    });
    server.Delete("/conversations/:id/messages", [](const httplib::Request& req, httplib::Response& res) {
        handle_clear_messages(req, res);
    });
    server.Post("/conversations/:id/query", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_conversation_query(req, res, core);
    });
    server.Post("/conversations/:id/query/stream", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_conversation_query_stream(req, res, core);
    });

    // Seguridad
    server.Get("/encryption/status", [](const httplib::Request& req, httplib::Response& res) {
        handle_encryption_status(req, res);
    });
    server.Post("/encryption/key", [](const httplib::Request& req, httplib::Response& res) {
        handle_encryption_key(req, res);
    });
    server.Post("/encryption/setup", [](const httplib::Request& req, httplib::Response& res) {
        handle_encryption_setup(req, res);
    });

    // Settings
    server.Get("/settings/:key", [](const httplib::Request& req, httplib::Response& res) {
        handle_get_setting(req, res);
    });
    server.Post("/settings", [](const httplib::Request& req, httplib::Response& res) {
        handle_set_setting(req, res);
    });

    // User settings
    server.Get("/user/settings", [](const httplib::Request& req, httplib::Response& res) {
        handle_get_user_settings(req, res);
    });
    server.Get("/user/settings/:key", [](const httplib::Request& req, httplib::Response& res) {
        handle_get_user_setting(req, res);
    });
    server.Post("/user/settings", [](const httplib::Request& req, httplib::Response& res) {
        handle_set_user_setting(req, res);
    });
    server.Delete("/user/settings/:key", [](const httplib::Request& req, httplib::Response& res) {
        handle_delete_user_setting(req, res);
    });

    // GPU
    server.Get("/gpu/status", [](const httplib::Request& req, httplib::Response& res) {
        handle_gpu_status(req, res);
    });
    server.Get("/gpu/report", [](const httplib::Request& req, httplib::Response& res) {
        handle_gpu_report(req, res);
    });

    // Modelos
    server.Get("/models", [](const httplib::Request& req, httplib::Response& res) {
        handle_list_models(req, res);
    });
    server.Post("/models/estimate", [](const httplib::Request& req, httplib::Response& res) {
        handle_estimate_model(req, res);
    });
    server.Post("/models/change", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_change_model(req, res, core);
    });
    server.Get("/models/status", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_model_status(req, res, core);
    });
    server.Get("/models/verified-profile", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_verified_model_profile(req, res, core);
    });
    server.Delete("/models/:name", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_delete_model(req, res, core);
    });
    server.Post("/models/unload", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_unload_model(req, res, core);
    });
    server.Get("/models/config", [](const httplib::Request& req, httplib::Response& res) {
        handle_get_model_config(req, res);
    });
    server.Post("/models/config", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_set_model_config(req, res, core);
    });
    server.Get("/models/autotune", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_autotune(req, res, core);
    });

    // Tokens
    server.Post("/tokens/count", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_token_count(req, res, core);
    });
    server.Get("/tokens/budget", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_token_budget(req, res, core);
    });
    server.Post("/tokens/budget", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_token_budget(req, res, core);
    });

    // Archivos
    server.Post("/files/extract-pdf", [&core](const httplib::Request& req, httplib::Response& res) {
        handle_extract_pdf(req, res, core);
    });

    log_info("Endpoints registrados");
}

} // namespace alfred
