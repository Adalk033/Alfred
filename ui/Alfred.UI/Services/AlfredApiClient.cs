using System.Net.Http.Json;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;
using Alfred.UI.Models;

namespace Alfred.UI.Services;

/// <summary>
/// Cliente HTTP para comunicarse con el backend REST de Alfred (localhost:8000).
/// </summary>
public sealed partial class AlfredApiClient : IDisposable
{
    private readonly HttpClient _http;
    private readonly string _baseUrl;
    private object? _lastQueryDiagnostic;
    private static readonly JsonSerializerOptions JsonOptions = new()
    {
        PropertyNameCaseInsensitive = true
    };

    public AlfredApiClient(string host = "127.0.0.1", int port = 8000, string? authToken = null)
    {
        _baseUrl = $"http://{host}:{port}";
        _http = new HttpClient
        {
            BaseAddress = new Uri(_baseUrl),
            Timeout = Timeout.InfiniteTimeSpan   // cada metodo controla su propio timeout via CTS
        };
        // Token de sesion compartido con el backend (X-Alfred-Token). Todas
        // las peticiones lo llevan por defecto; /health lo ignora.
        if (!string.IsNullOrEmpty(authToken))
            _http.DefaultRequestHeaders.Add("X-Alfred-Token", authToken);
    }

    // ========================================================================
    // Salud
    // ========================================================================

    public async Task<bool> IsHealthyAsync()
    {
        var health = await GetHealthAsync();
        return health?.Status == "healthy";
    }

    public async Task<HealthResponse?> GetHealthAsync()
    {
        return await GetAsync<HealthResponse>("/health", 5);
    }

    public async Task<JsonObject> GetDiagnosticReportAsync()
    {
        var backend = await GetAsync<JsonElement>("/diagnostics/report", 5);
        return new JsonObject
        {
            ["report_version"] = 1,
            ["desktop"] = new JsonObject
            {
                ["architecture"] = RuntimeInformation.ProcessArchitecture.ToString(),
                ["logical_processors"] = Environment.ProcessorCount
            },
            ["backend"] = FilterDiagnosticBackend(backend),
            ["last_desktop_query"] = JsonSerializer.SerializeToNode(Volatile.Read(ref _lastQueryDiagnostic))
        };
    }

    private static JsonObject? FilterDiagnosticBackend(JsonElement source)
    {
        if (source.ValueKind != JsonValueKind.Object) return null;

        var backend = DiagnosticValues(source, "cpu_logical_threads");
        string? version = DiagnosticLabel(source, "version");
        if (Version.TryParse(version, out var parsedVersion)) backend["version"] = parsedVersion.ToString();
        string? variant = DiagnosticLabel(source, "variant");
        if (variant is "cpu" or "cuda") backend["variant"] = variant;

        if (source.TryGetProperty("gpu", out var gpu) && gpu.ValueKind == JsonValueKind.Object)
        {
            var gpuSummary = DiagnosticValues(gpu, "available", "device_count", "total_vram_bytes", "free_vram_bytes");
            gpuSummary["device_name"] = DiagnosticLabel(gpu, "device_name");
            backend["gpu"] = gpuSummary;
        }
        if (source.TryGetProperty("ram", out var ram) && ram.ValueKind == JsonValueKind.Object)
            backend["ram"] = DiagnosticValues(ram, "total_bytes", "available_bytes");

        backend["model"] = null;
        if (source.TryGetProperty("model", out var model) && model.ValueKind == JsonValueKind.Object)
        {
            var modelSummary = DiagnosticValues(model, "loaded");
            modelSummary["name"] = DiagnosticLabel(model, "name");
            modelSummary["runtime"] = null;
            if (model.TryGetProperty("runtime", out var runtime) && runtime.ValueKind == JsonValueKind.Object)
            {
                var runtimeSummary = DiagnosticValues(runtime, "n_ctx", "n_batch", "n_ubatch",
                    "gpu_layers_requested", "gpu_layers_estimated");
                string? mode = DiagnosticLabel(runtime, "mode");
                if (mode is "cpu" or "gpu_requested") runtimeSummary["mode"] = mode;
                modelSummary["runtime"] = runtimeSummary;
            }
            backend["model"] = modelSummary;
        }
        return backend;
    }

    private static JsonObject DiagnosticValues(JsonElement source, params string[] fields)
    {
        var result = new JsonObject();
        foreach (string field in fields)
            if (source.TryGetProperty(field, out var value) && value.ValueKind is
                JsonValueKind.Number or JsonValueKind.True or JsonValueKind.False or JsonValueKind.Null)
                result[field] = JsonNode.Parse(value.GetRawText());
        return result;
    }

    private static string? DiagnosticLabel(JsonElement source, string key)
    {
        if (!source.TryGetProperty(key, out var value) || value.ValueKind != JsonValueKind.String) return null;
        string? label = value.GetString();
        return label is { Length: > 0 and <= 128 } &&
            !label.Any(c => char.IsControl(c) || c is '/' or '\\' or ':') ? label : null;
    }

    private QueryResponse RecordQueryDiagnostic(QueryResponse result)
    {
        var metrics = new Dictionary<string, double>();
        if (result.Metrics.ValueKind == JsonValueKind.Object)
        {
            foreach (string key in new[] { "queue_ms", "load_ms", "first_content_ms", "tokenize_ms",
                "prefill_ms", "decode_ms", "first_token_ms", "decode_tokens_per_second", "tokens_generated" })
            {
                if (result.Metrics.TryGetProperty(key, out var value) && value.ValueKind == JsonValueKind.Number &&
                    value.TryGetDouble(out double number) && double.IsFinite(number) && number >= 0)
                    metrics[key] = number;
            }
        }

        string status = result.Status is "completed" or "cancelled" or "error" or "interrupted"
            ? result.Status : "unknown";
        string? errorCode = result.ErrorCode switch
        {
            "attachment_context_exceeded" or "invalid_attachments" or "model_unavailable" or
                "conversation_conflict" or "persistence_failed" or "generation_failed" => result.ErrorCode,
            { Length: 8 } code when code.StartsWith("http_", StringComparison.Ordinal) &&
                int.TryParse(code.AsSpan(5), out int http) && http is >= 400 and <= 599 => code,
            _ => null
        };
        Volatile.Write(ref _lastQueryDiagnostic, new
        {
            status,
            error_code = errorCode,
            duration_ms = double.IsFinite(result.TimeMs) && result.TimeMs > 0 ? result.TimeMs : (double?)null,
            metrics
        });
        return result;
    }

    // ========================================================================
    // Query
    // ========================================================================

    public async Task<QueryResponse?> SendQueryAsync(string question)
    {
        var request = new QueryRequest { Question = question };
        return await PostAsync<QueryResponse>("/query", request, 180);
    }

    public async Task<QueryResponse?> SendQueryWithAttachmentAsync(
        string question,
        List<AttachedFileData>? attachedFiles = null)
    {
        var request = new QueryWithAttachmentRequest
        {
            Question = question,
            AttachedFiles = attachedFiles
        };
        return await PostAsync<QueryResponse>("/query", request, 180);
    }

    public async Task<QueryResponse> SendQueryStreamingAsync(
        string question,
        string? conversationId,
        List<AttachedFileData>? attachedFiles,
        Action<long> onStarted,
        Action<string> onToken,
        CancellationToken cancellationToken,
        long? expectedRevision = null,
        List<HistoryMessage>? historyPrefix = null,
        Action<bool?>? onUserTurnSaved = null,
        bool rememberAttachmentNames = false)
    {
        string endpoint = string.IsNullOrEmpty(conversationId)
            ? "/query/stream"
            : $"/conversations/{conversationId}/query/stream";

        object request = attachedFiles != null && attachedFiles.Count > 0
            ? new QueryWithAttachmentRequest
            {
                Question = question,
                ExpectedRevision = expectedRevision,
                HistoryPrefix = historyPrefix,
                AttachedFiles = attachedFiles,
                RememberAttachmentNames = rememberAttachmentNames
            }
            : (object)new QueryRequest { Question = question, ExpectedRevision = expectedRevision, HistoryPrefix = historyPrefix };

        using var httpReq = new HttpRequestMessage(HttpMethod.Post, endpoint)
        {
            Content = ToJsonContent(request)
        };
        httpReq.Headers.Accept.Add(new System.Net.Http.Headers.MediaTypeWithQualityHeaderValue("text/event-stream"));

        try
        {
            // ConfigureAwait(false) en todos los awaits de I/O: el loop SSE no debe
            // reanudar continuaciones en el hilo de UI (lo congelaria mientras
            // esperamos tokens del backend). Los callbacks onStarted/onToken ya
            // hacen marshalling explicito via DispatcherQueue.TryEnqueue.
            using var response = await _http.SendAsync(httpReq,
                HttpCompletionOption.ResponseHeadersRead, cancellationToken)
                .ConfigureAwait(false);
            if (!response.IsSuccessStatusCode)
            {
                System.Diagnostics.Debug.WriteLine($"[AlfredAPI] Stream HTTP status {(int)response.StatusCode}");
                if (response.StatusCode == System.Net.HttpStatusCode.Conflict)
                    return RecordQueryDiagnostic(new QueryResponse { RevisionConflict = true, Status = "error", ErrorCode = "conversation_conflict", UserTurnSaved = false });
                var failure = new QueryResponse
                {
                    Status = "error",
                    ErrorCode = $"http_{(int)response.StatusCode}",
                    UserTurnSaved = (int)response.StatusCode is >= 400 and < 500 and not 408 ? false : null
                };
                if (attachedFiles is { Count: > 0 } && response.StatusCode == System.Net.HttpStatusCode.RequestEntityTooLarge)
                    failure.ErrorMessage = "La consulta con adjuntos supera el límite de envío. Reduce el tamaño de los archivos y vuelve a intentar.";
                else if (response.Content.Headers.ContentType?.MediaType == "application/json")
                {
                    try
                    {
                        var details = await response.Content.ReadFromJsonAsync<QueryResponse>(JsonOptions, cancellationToken)
                            .ConfigureAwait(false);
                        failure.ErrorCode = details?.ErrorCode ?? failure.ErrorCode;
                        failure.ErrorMessage = details?.ErrorMessage;
                        failure.UserTurnSaved = details?.UserTurnSaved ?? failure.UserTurnSaved;
                    }
                    catch (JsonException) { /* Conservar el estado HTTP si el servidor no ofrece detalles JSON. */ }
                }
                return RecordQueryDiagnostic(failure);
            }

            using var stream = await response.Content.ReadAsStreamAsync(cancellationToken)
                .ConfigureAwait(false);
            using var reader = new System.IO.StreamReader(stream, Encoding.UTF8);

            string? currentEvent = null;
            var dataBuffer = new StringBuilder();

            // Nota: NO usar reader.EndOfStream como condicion del loop. Es una
            // propiedad sincrona que bloquea el hilo haciendo I/O sobre el stream
            // subyacente cuando el buffer esta vacio. ReadLineAsync ya retorna
            // null al alcanzar EOF, asi que basta con eso.
            while (true)
            {
                cancellationToken.ThrowIfCancellationRequested();
                var line = await reader.ReadLineAsync(cancellationToken)
                    .ConfigureAwait(false);
                if (line == null) break;

                if (line.Length == 0)
                {
                    // Fin de un evento SSE: despachar
                    if (currentEvent != null && dataBuffer.Length > 0)
                    {
                        var json = dataBuffer.ToString();
                        try
                        {
                            using var doc = JsonDocument.Parse(json);
                            switch (currentEvent)
                            {
                                case "start":
                                    if (doc.RootElement.TryGetProperty("user_turn_saved", out var savedEl)
                                        && (savedEl.ValueKind == JsonValueKind.True || savedEl.ValueKind == JsonValueKind.False))
                                        onUserTurnSaved?.Invoke(savedEl.GetBoolean());
                                    if (doc.RootElement.TryGetProperty("request_id", out var idEl)
                                        && idEl.TryGetInt64(out var id))
                                    {
                                        onStarted?.Invoke(id);
                                    }
                                    break;
                                case "token":
                                    if (doc.RootElement.TryGetProperty("text", out var txtEl))
                                    {
                                        var tok = txtEl.GetString();
                                        if (!string.IsNullOrEmpty(tok))
                                            onToken?.Invoke(tok);
                                    }
                                    break;
                                case "done":
                                    if (JsonSerializer.Deserialize<QueryResponse>(json, JsonOptions) is { } terminal)
                                        return RecordQueryDiagnostic(terminal);
                                    break;
                            }
                        }
                        catch (JsonException ex)
                        {
                            System.Diagnostics.Debug.WriteLine($"[AlfredAPI] SSE parse error at byte {ex.BytePositionInLine}");
                        }
                    }
                    currentEvent = null;
                    dataBuffer.Clear();
                    continue;
                }

                if (line.StartsWith("event:", StringComparison.Ordinal))
                {
                    currentEvent = line.Substring(6).Trim();
                }
                else if (line.StartsWith("data:", StringComparison.Ordinal))
                {
                    if (dataBuffer.Length > 0) dataBuffer.Append('\n');
                    dataBuffer.Append(line.AsSpan(5).TrimStart());
                }
                // Ignorar comentarios (":") y otros campos no usados
            }
        }
        catch (OperationCanceledException)
        {
            // Cancelacion por parte del usuario: propagada para que el caller
            // sepa que debe limpiar el estado.
            RecordQueryDiagnostic(new QueryResponse { Status = "interrupted" });
            throw;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine($"[AlfredAPI] Stream exception: {ex.GetType().Name}");
        }

        return RecordQueryDiagnostic(new QueryResponse { Status = "interrupted" });
    }

    /// <summary>
    /// Solicita al backend cancelar el query streaming en curso.
    /// Si request_id es 0, cancela el activo sin importar id.
    /// </summary>
    public async Task<bool> CancelQueryAsync(long requestId)
    {
        if (requestId <= 0) return false;
        try
        {
            using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(5));
            using var response = await _http.PostAsync("/query/cancel",
                ToJsonContent(new { request_id = requestId }), cts.Token);
            if (!response.IsSuccessStatusCode) return false;
            using var doc = JsonDocument.Parse(await response.Content.ReadAsStringAsync(cts.Token));
            return doc.RootElement.TryGetProperty("cancelled", out var cancelled)
                && cancelled.ValueKind == JsonValueKind.True;
        }
        catch
        {
            return false;
        }
    }

    // ========================================================================
    // Modelos
    // ========================================================================

    public async Task<List<ModelInfo>> ListModelsAsync()
    {
        return await GetAsync<List<ModelInfo>>("/models", 10) ?? [];
    }

    public async Task<ModelStatus?> GetModelStatusAsync()
    {
        return await GetAsync<ModelStatus>("/models/status", 10);
    }

    public async Task<(bool Success, string Error)> DeleteModelAsync(string modelName)
    {
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(30));
        try
        {
            using var response = await _http.DeleteAsync(
                $"/models/{Uri.EscapeDataString(modelName)}", cts.Token);
            if (response.IsSuccessStatusCode)
                return (true, "");

            var body = await response.Content.ReadAsStringAsync(cts.Token);
            try
            {
                using var doc = JsonDocument.Parse(body);
                if (doc.RootElement.TryGetProperty("error", out var err))
                    return (false, err.GetString() ?? "Error desconocido");
            }
            catch { }

            return (false, $"Error del servidor (HTTP {(int)response.StatusCode})");
        }
        catch (Exception ex)
        {
            return (false, ex.Message);
        }
    }

    public async Task<(bool Success, string Error, string Warning)> ChangeModelAsync(string modelPath)
    {
        using var response = await PostRawAsync(
            "/models/change", new { model_path = modelPath }, 300);
        if (response == null)
            return (false, "No se pudo conectar con el backend", "");

        var body = "";
        try { body = await response.Content.ReadAsStringAsync(); } catch { }

        if (response.IsSuccessStatusCode)
        {
            // Extraer warning si existe
            try
            {
                using var doc = JsonDocument.Parse(body);
                if (doc.RootElement.TryGetProperty("warning", out var warn))
                    return (true, "", warn.GetString() ?? "");
            }
            catch { }
            return (true, "", "");
        }

        // Leer detalle del error del backend
        try
        {
            using var doc = JsonDocument.Parse(body);
            if (doc.RootElement.TryGetProperty("error", out var err))
                return (false, err.GetString() ?? "Error desconocido", "");
        }
        catch { /* JSON invalido */ }

        return (false, $"Error del servidor (HTTP {(int)response.StatusCode})", "");
    }

    /// <summary>
    /// Descargar el modelo actual para liberar GPU/RAM.
    /// </summary>
    public async Task<(bool Success, bool Busy, string Message)> UnloadModelAsync()
    {
        using var response = await PostRawAsync("/models/unload", new { }, 30);
        if (response == null)
            return (false, false, "No se pudo conectar con el backend");

        string body = "";
        try { body = await response.Content.ReadAsStringAsync(); } catch { }

        if (!response.IsSuccessStatusCode)
        {
            try
            {
                using var doc = JsonDocument.Parse(body);
                if (doc.RootElement.TryGetProperty("error", out var err))
                    return (false, false, err.GetString() ?? "No se pudo detener el modelo");
            }
            catch { }
            return (false, false, $"Error del servidor (HTTP {(int)response.StatusCode})");
        }

        try
        {
            using var doc = JsonDocument.Parse(body);
            string status = doc.RootElement.TryGetProperty("status", out var st)
                ? (st.GetString() ?? "")
                : "";

            return status switch
            {
                "unloaded" => (true, false, "Modelo descargado. GPU/RAM liberados."),
                "already_unloaded" => (true, false, "El modelo ya estaba descargado."),
                "busy" => (false, true, "El modelo esta ocupado. Espera a que termine la respuesta y reintenta."),
                _ => (true, false, "Solicitud completada."),
            };
        }
        catch
        {
            return (true, false, "Modelo descargado.");
        }
    }

    /// <summary>
    /// Obtener la configuracion actual del modelo LLM.
    /// </summary>
    public async Task<ModelConfig?> GetModelConfigAsync()
    {
        return await GetAsync<ModelConfig>("/models/config", 10);
    }

    public Task<VerifiedModelProfileResponse?> GetVerifiedModelProfileAsync(string modelName)
    {
        return GetAsync<VerifiedModelProfileResponse>(
            $"/models/verified-profile?model_name={Uri.EscapeDataString(modelName)}", 10);
    }

    /// <summary>
    /// Guardar configuracion del modelo LLM. Retorna si requiere recargar el modelo.
    /// </summary>
    public async Task<(bool Success, bool NeedsReload, string? Error)> SetModelConfigAsync(ModelConfig config)
    {
        using var response = await PostRawAsync("/models/config", config, 15);
        if (response == null)
            return (false, false, "No se pudo conectar con el servicio. Vuelve a intentarlo.");
        if (!response.IsSuccessStatusCode)
        {
            if (response.StatusCode == System.Net.HttpStatusCode.BadRequest)
            {
                try
                {
                    using var doc = JsonDocument.Parse(await response.Content.ReadAsStringAsync());
                    if (doc.RootElement.TryGetProperty("error", out var error)
                        && error.ValueKind == JsonValueKind.String
                        && !string.IsNullOrWhiteSpace(error.GetString()))
                        return (false, false, error.GetString());
                }
                catch { }
            }
            return (false, false, "No se pudo guardar la configuración. Vuelve a intentarlo.");
        }
        try
        {
            var body = await response.Content.ReadAsStringAsync();
            var result = JsonSerializer.Deserialize<ModelConfigSaveResponse>(body, JsonOptions);
            if (result != null) return (true, result.NeedsReload, null);
        }
        catch { }
        return (false, false, "No se pudo confirmar el resultado. Comprueba la configuración antes de continuar.");
    }

    /// <summary>
    /// Obtener parametros de inferencia auto-tuneados segun hardware detectado.
    /// Opcionalmente recibe model_path para ajustar al modelo especifico.
    /// </summary>
    public Task<ModelEstimateResponse?> EstimateModelAsync(long? modelSizeBytes = null, int? nCtx = null)
    {
        var request = new Dictionary<string, object?> { ["model_size_bytes"] = modelSizeBytes };
        if (nCtx.HasValue) request["n_ctx"] = nCtx.Value;
        return PostAsync<ModelEstimateResponse>("/models/estimate", request, 15);
    }

    public async Task<AutoTuneResult?> GetAutoTuneAsync(string? modelPath = null)
    {
        string endpoint = "/models/autotune";
        if (!string.IsNullOrEmpty(modelPath))
            endpoint += $"?model_path={Uri.EscapeDataString(modelPath)}";
        return await GetAsync<AutoTuneResult>(endpoint, 15);
    }

    // ========================================================================
    // Tokens
    // ========================================================================

    public async Task<PdfExtractResponse?> ExtractPdfAsync(string filename, byte[] bytes, bool pageChunks = false)
    {
        var payload = new
        {
            filename,
            data_base64 = Convert.ToBase64String(bytes),
        };
        string route = pageChunks ? "/files/extract-pdf?page_chunks=1" : "/files/extract-pdf";
        return await PostAsync<PdfExtractResponse>(route, payload, 60);
    }

    public async Task<TokenBudget?> GetTokenBudgetAsync(string? conversationId = null, string? draft = null,
        IReadOnlyList<AttachedFileData>? attachedFiles = null)
    {
        // El borrador puede ser grande. Enviarlo en la query string provocaba
        // HTTP 414 y desactivaba silenciosamente el medidor de contexto.
        return await PostAsync<TokenBudget>("/tokens/budget", new
        {
            conversation_id = conversationId ?? "",
            draft = draft ?? "",
            attached_files = attachedFiles ?? [],
        }, 10);
    }

    // ========================================================================
    // Conversaciones
    // ========================================================================

    public async Task<ConversationThread?> CreateConversationAsync(string title = "")
    {
        return await PostAsync<ConversationThread>("/conversations", new { title });
    }

    public async Task<List<ConversationThread>> ListConversationsAsync(int limit = 50, int offset = 0)
    {
        return await GetConversationsPageAsync(limit, offset) ?? [];
    }

    public async Task<List<ConversationThread>?> GetConversationsPageAsync(int limit, int offset,
        string? query = null)
    {
        string endpoint = $"/conversations?limit={limit}&offset={offset}";
        if (!string.IsNullOrWhiteSpace(query)) endpoint += $"&q={Uri.EscapeDataString(query)}";
        return await GetAsync<List<ConversationThread>>(endpoint);
    }

    // El resultado conserva el conflicto para que la UI no vuelva a intentar
    // usando una revisión que no corresponde al historial visible.
    public async Task<(long? Revision, int Status)> ReplaceConversationMessagesAsync(
        string id, long expectedRevision, List<HistoryMessage> messages)
    {
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(15));
        try
        {
            using var response = await _http.PutAsync($"/conversations/{id}/messages",
                ToJsonContent(new { expected_revision = expectedRevision,
                    messages }), cts.Token);
            if (!response.IsSuccessStatusCode) return (null, (int)response.StatusCode);
            using var doc = JsonDocument.Parse(await response.Content.ReadAsStringAsync(cts.Token));
            if (doc.RootElement.TryGetProperty("revision", out var value) && value.TryGetInt64(out var revision))
                return (revision, (int)response.StatusCode);
            return (null, 0);
        }
        catch { return (null, 0); }
    }

    public async Task<ConversationDetail?> GetConversationAsync(string id)
    {
        return await GetAsync<ConversationDetail>($"/conversations/{id}");
    }

    public async Task<bool> UpdateConversationTitleAsync(string id, string title)
    {
        return await PutAsync($"/conversations/{id}/title", new { title });
    }

    public async Task<bool> DeleteConversationAsync(string id)
    {
        return await DeleteAsync($"/conversations/{id}");
    }

    public async Task<(int Requested, int Deleted)> DeleteConversationsBulkAsync(List<string> ids)
    {
        if (ids == null || ids.Count == 0)
            return (0, 0);

        using var response = await PostRawAsync(
            "/conversations/delete-bulk", new { ids }, 120);
        if (response == null || !response.IsSuccessStatusCode)
            return (ids.Count, 0);

        try
        {
            var body = await response.Content.ReadAsStringAsync();
            using var doc = JsonDocument.Parse(body);
            int requested = doc.RootElement.TryGetProperty("requested", out var reqEl) && reqEl.TryGetInt32(out var req)
                ? req
                : ids.Count;
            int deleted = doc.RootElement.TryGetProperty("deleted", out var delEl) && delEl.TryGetInt32(out var del)
                ? del
                : 0;
            return (requested, deleted);
        }
        catch
        {
            return (ids.Count, 0);
        }
    }

    public async Task<bool> ClearConversationAsync(string id)
    {
        return await DeleteAsync($"/conversations/{id}/messages");
    }

    /// <summary>
    /// Persistir un mensaje en una conversacion existente sin disparar inferencia.
    /// Usado para reconstruir la historia tras edit/regenerate o cambio de variante.
    /// </summary>
    public async Task<bool> AddMessageAsync(string id, string role, string content)
    {
        using var response = await PostRawAsync($"/conversations/{id}/messages",
            new { role, content }, 15);
        return response?.IsSuccessStatusCode ?? false;
    }

    public async Task<List<ConversationThread>> SearchConversationsAsync(string query)
    {
        return await GetConversationsPageAsync(200, 0, query) ?? [];
    }

    // ========================================================================
    // GPU
    // ========================================================================

    public async Task<GpuStatus?> GetGpuStatusAsync()
    {
        return await GetAsync<GpuStatus>("/gpu/status", 10);
    }

    public async Task<GpuReport?> GetGpuReportAsync()
    {
        return await GetAsync<GpuReport>("/gpu/report", 10);
    }

    // ========================================================================
    // Settings de usuario
    // ========================================================================

    public async Task<Dictionary<string, string>> GetUserSettingsAsync()
    {
        return await GetAsync<Dictionary<string, string>>("/user/settings") ?? [];
    }

    public async Task<string?> GetUserSettingAsync(string key)
    {
        var item = await GetAsync<SettingItem>($"/user/settings/{key}");
        return item?.Value;
    }

    public async Task<bool> SetUserSettingAsync(string key, string value)
    {
        using var response = await PostRawAsync("/user/settings", new { key, value });
        return response?.IsSuccessStatusCode ?? false;
    }

    public async Task<bool> DeleteUserSettingAsync(string key)
    {
        return await DeleteAsync($"/user/settings/{key}");
    }

    // ========================================================================
    // Seguridad y cifrado
    // ========================================================================

    public async Task<EncryptionStatus?> GetEncryptionStatusAsync()
    {
        return await GetAsync<EncryptionStatus>("/encryption/status", 10);
    }

    public async Task<bool> SetupEncryptionAsync(bool enabled, string key = "")
    {
        using var response = await PostRawAsync("/encryption/setup", new { enabled, key });
        return response?.IsSuccessStatusCode ?? false;
    }

    // ========================================================================
    // App Settings
    // ========================================================================

    public async Task<string?> GetAppSettingAsync(string key)
    {
        var item = await GetAsync<SettingItem>($"/settings/{key}");
        return item?.Value;
    }

    public async Task<bool> SetAppSettingAsync(string key, string value)
    {
        using var response = await PostRawAsync("/settings", new { key, value });
        return response?.IsSuccessStatusCode ?? false;
    }

    // ========================================================================
    // Helpers HTTP internos
    // ========================================================================

    private async Task<T?> GetAsync<T>(string endpoint, int timeoutSec = 15)
    {
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(timeoutSec));
        try
        {
            using var response = await _http.GetAsync(endpoint, cts.Token);
            if (!response.IsSuccessStatusCode) return default;
            var json = await response.Content.ReadAsStringAsync(cts.Token);
            return JsonSerializer.Deserialize<T>(json, JsonOptions);
        }
        catch (OperationCanceledException)
        {
            System.Diagnostics.Debug.WriteLine($"[AlfredAPI] Timeout GET {endpoint}");
            return default;
        }
        catch (HttpRequestException ex)
        {
            System.Diagnostics.Debug.WriteLine($"[AlfredAPI] Conexion GET {endpoint}: {ex.Message}");
            return default;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine($"[AlfredAPI] Error GET {endpoint}: {ex.Message}");
            return default;
        }
    }

    private async Task<T?> PostAsync<T>(string endpoint, object body, int timeoutSec = 15)
    {
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(timeoutSec));
        try
        {
            using var response = await _http.PostAsync(
                endpoint, ToJsonContent(body), cts.Token);
            if (!response.IsSuccessStatusCode) return default;
            var json = await response.Content.ReadAsStringAsync(cts.Token);
            return JsonSerializer.Deserialize<T>(json, JsonOptions);
        }
        catch (OperationCanceledException)
        {
            System.Diagnostics.Debug.WriteLine($"[AlfredAPI] Timeout POST {endpoint}");
            return default;
        }
        catch (HttpRequestException ex)
        {
            System.Diagnostics.Debug.WriteLine($"[AlfredAPI] Conexion POST {endpoint}: {ex.Message}");
            return default;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine($"[AlfredAPI] Error POST {endpoint}: {ex.Message}");
            return default;
        }
    }

    private async Task<HttpResponseMessage?> PostRawAsync(string endpoint, object body, int timeoutSec = 15)
    {
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(timeoutSec));
        try
        {
            return await _http.PostAsync(endpoint, ToJsonContent(body), cts.Token);
        }
        catch (OperationCanceledException)
        {
            System.Diagnostics.Debug.WriteLine($"[AlfredAPI] Timeout POST {endpoint}");
            return null;
        }
        catch
        {
            return null;
        }
    }

    private async Task<bool> PutAsync(string endpoint, object body, int timeoutSec = 15)
    {
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(timeoutSec));
        try
        {
            using var response = await _http.PutAsync(
                endpoint, ToJsonContent(body), cts.Token);
            return response.IsSuccessStatusCode;
        }
        catch
        {
            return false;
        }
    }

    private async Task<bool> DeleteAsync(string endpoint, int timeoutSec = 15)
    {
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(timeoutSec));
        try
        {
            using var response = await _http.DeleteAsync(endpoint, cts.Token);
            return response.IsSuccessStatusCode;
        }
        catch
        {
            return false;
        }
    }

    private static StringContent ToJsonContent(object obj)
    {
        var json = JsonSerializer.Serialize(obj, JsonOptions);
        return new StringContent(json, Encoding.UTF8, "application/json");
    }

    public void Dispose()
    {
        _http.Dispose();
    }
}
