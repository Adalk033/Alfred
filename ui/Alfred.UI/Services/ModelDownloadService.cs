using System.Net;
using System.Net.Http.Headers;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;

namespace Alfred.UI.Services;

public sealed class DownloadProgress
{
    public long BytesDownloaded { get; set; }
    public long TotalBytes { get; set; }
    public double Percentage => TotalBytes > 0 ? (double)BytesDownloaded / TotalBytes * 100.0 : 0;
    public bool IsCompleted { get; set; }
    public bool IsCancelled { get; set; }
    public string? Error { get; set; }
}

public sealed class ModelDownloadService : IDisposable
{
    private readonly HttpClient _http;
    private readonly bool _ownsHttp;
    private readonly string _modelsDir;
    private readonly object _sync = new();
    private CancellationTokenSource? _cts;
    private bool _disposed;
    public bool IsDownloading { get; private set; }
    public string ModelsDirectory => _modelsDir;

    public ModelDownloadService(HttpClient? httpClient = null, string? modelsDirectory = null)
    {
        _ownsHttp = httpClient == null;
        _http = httpClient ?? new HttpClient();
        string? root = Environment.GetEnvironmentVariable("ALFRED_DATA_DIR");
        if (modelsDirectory != null)
            _modelsDir = Path.GetFullPath(modelsDirectory);
        else if (root != null)
        {
            if (string.IsNullOrWhiteSpace(root) || !Path.IsPathFullyQualified(root))
                throw new ArgumentException("ALFRED_DATA_DIR debe ser absoluto.");
            _modelsDir = Path.Combine(Path.GetFullPath(root), "models");
        }
        else
            _modelsDir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "Alfred", "models");
    }

    public bool IsModelDownloaded(string fileName) => TryGetLocalModelPath(fileName, out var path) && File.Exists(path);

    public async Task<bool> DownloadModelAsync(HfGgufFile file, Action<DownloadProgress> onProgress)
    {
        if (!Begin(out var token)) return false;
        var progress = new DownloadProgress();
        try
        {
            ArgumentNullException.ThrowIfNull(file);
            Directory.CreateDirectory(_modelsDir);
            if (!TryGetLocalModelPath(file.FileName, out string target)) throw new InvalidDataException("Nombre de archivo GGUF invalido.");
            RejectSplit(file.FileName);
            if (file.Revision.Length != 40 || !file.Revision.All(Uri.IsHexDigit) || file.SizeBytes <= 0 ||
                string.IsNullOrWhiteSpace(file.RepoId) || file.RepoId.Split('/').Length != 2 ||
                file.RepoId.Split('/').Any(s => s is "" or "." or "..") ||
                file.FileName.Split('/').Any(s => s is "" or "." or ".."))
                throw new InvalidDataException("Faltan revision o tamano verificables del modelo.");
            if (file.Sha256 != null && (file.Sha256.Length != 64 || !file.Sha256.All(Uri.IsHexDigit)))
                throw new InvalidDataException("Hash del modelo invalido.");
            if (File.Exists(target)) throw new IOException("Ya existe un archivo con ese nombre; no se sobrescribio.");

            string identity = JsonSerializer.Serialize(new { file.RepoId, file.FileName, file.Revision, file.SizeBytes, file.Sha256 });
            string id = Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(identity))).ToLowerInvariant();
            string temp = target + "." + id + ".downloading";
            string metadata = temp + ".json";
            if (File.Exists(temp) && (!File.Exists(metadata) || await File.ReadAllTextAsync(metadata, token) != identity))
                throw new IOException("La identidad de la descarga parcial no coincide.");
            if (!File.Exists(temp)) await File.WriteAllTextAsync(metadata, identity, token);
            long existing = File.Exists(temp) ? new FileInfo(temp).Length : 0;
            if (existing > file.SizeBytes) throw new InvalidDataException("La descarga parcial supera el tamano esperado.");
            progress.TotalBytes = file.SizeBytes;
            progress.BytesDownloaded = existing;
            onProgress(progress);

            if (existing < file.SizeBytes)
            {
                EnsureSpace(file.SizeBytes - existing);
                using var request = new HttpRequestMessage(HttpMethod.Get, file.DownloadUrl);
                if (existing > 0) request.Headers.Range = new RangeHeaderValue(existing, null);
                using var response = await _http.SendAsync(request, HttpCompletionOption.ResponseHeadersRead, token);
                if (existing > 0 && response.StatusCode == HttpStatusCode.OK)
                {
                    // El truncado recupera los bytes ya ocupados por el parcial;
                    // el espacio pendiente ya fue comprobado antes de la solicitud.
                    existing = 0;
                }
                else if (response.StatusCode == HttpStatusCode.PartialContent)
                {
                    var range = response.Content.Headers.ContentRange;
                    if (range?.Unit != "bytes" || range.From != existing || range.To != file.SizeBytes - 1 || range.Length != file.SizeBytes)
                        throw new InvalidDataException("El rango de descarga no coincide con el archivo solicitado.");
                }
                else if (response.StatusCode != HttpStatusCode.OK)
                    throw new HttpRequestException($"Error HTTP {(int)response.StatusCode} al descargar el modelo.");
                long remaining = file.SizeBytes - existing;
                if (response.Content.Headers.ContentLength is long length && length != remaining)
                    throw new InvalidDataException("El tamano de la respuesta no coincide con el esperado.");
                progress.BytesDownloaded = existing;
                await using var input = await response.Content.ReadAsStreamAsync(token);
                await using var output = new FileStream(temp, existing > 0 ? FileMode.Append : FileMode.Create, FileAccess.Write, FileShare.None, 81920, true);
                await CopyAsync(input, output, remaining, progress, onProgress, token);
            }
            try
            {
                await ValidateAndPublishAsync(temp, target, file.SizeBytes, file.Sha256, token);
            }
            catch (InvalidDataException)
            {
                // Un parcial completo con contenido invalido no se puede reanudar.
                // Solo se eliminan los archivos ligados a esta identidad.
                try { File.Delete(temp); } catch (IOException) { } catch (UnauthorizedAccessException) { }
                try { File.Delete(metadata); } catch (IOException) { } catch (UnauthorizedAccessException) { }
                throw;
            }
            try { File.Delete(metadata); } catch (IOException) { } catch (UnauthorizedAccessException) { }
            progress.IsCompleted = true;
            onProgress(progress);
            return true;
        }
        catch (OperationCanceledException) { progress.IsCancelled = true; onProgress(progress); return false; }
        catch (Exception ex) { progress.Error = ex.Message; onProgress(progress); return false; }
        finally { End(); }
    }

    public async Task<bool> ImportModelAsync(Stream source, string fileName, long length, Action<DownloadProgress> onProgress)
    {
        if (!Begin(out var token)) return false;
        var progress = new DownloadProgress { TotalBytes = length };
        string? temp = null;
        try
        {
            Directory.CreateDirectory(_modelsDir);
            if (!TryGetLocalModelPath(fileName, out string target)) throw new InvalidDataException("Nombre de archivo GGUF invalido.");
            RejectSplit(fileName);
            if (length <= 0) throw new InvalidDataException("Tamano de archivo invalido.");
            if (File.Exists(target)) throw new IOException("Ya existe un archivo con ese nombre; no se sobrescribio.");
            EnsureSpace(length);
            temp = target + "." + Guid.NewGuid().ToString("N") + ".importing";
            await using (var output = new FileStream(temp, FileMode.CreateNew, FileAccess.Write, FileShare.None, 81920, true))
                await CopyAsync(source, output, length, progress, onProgress, token);
            await ValidateAndPublishAsync(temp, target, length, null, token);
            progress.IsCompleted = true;
            onProgress(progress);
            return true;
        }
        catch (OperationCanceledException) { progress.IsCancelled = true; onProgress(progress); return false; }
        catch (Exception ex) { progress.Error = ex.Message; onProgress(progress); return false; }
        finally
        {
            try { if (temp != null && File.Exists(temp)) File.Delete(temp); }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
            End();
        }
    }

    private static async Task CopyAsync(Stream source, Stream destination, long remaining, DownloadProgress progress, Action<DownloadProgress> report, CancellationToken token)
    {
        byte[] buffer = new byte[81920];
        long copied = 0;
        var lastReport = DateTime.UtcNow;
        int read;
        while ((read = await source.ReadAsync(buffer.AsMemory(), token)) != 0)
        {
            if (read > remaining - copied) throw new InvalidDataException("El archivo excede el tamano esperado.");
            await destination.WriteAsync(buffer.AsMemory(0, read), token);
            copied += read;
            progress.BytesDownloaded += read;
            if ((DateTime.UtcNow - lastReport).TotalMilliseconds >= 200) { report(progress); lastReport = DateTime.UtcNow; }
        }
        if (copied != remaining) throw new EndOfStreamException("El archivo quedo incompleto; se puede reanudar la descarga.");
    }

    private static async Task ValidateAndPublishAsync(string temp, string target, long length, string? expectedHash, CancellationToken token)
    {
        await using (var stream = new FileStream(temp, FileMode.Open, FileAccess.Read, FileShare.Read, 81920, true))
        {
            if (stream.Length != length || length < 24) throw new InvalidDataException("Archivo GGUF incompleto.");
            byte[] header = new byte[8];
            await stream.ReadExactlyAsync(header, token);
            if (header[0] != 'G' || header[1] != 'G' || header[2] != 'U' || header[3] != 'F' ||
                BitConverter.ToUInt32(header, 4) is < 2 or > 3)
                throw new InvalidDataException("Cabecera o version GGUF invalida.");
            if (expectedHash != null)
            {
                stream.Position = 0;
                string actual = Convert.ToHexString(await SHA256.HashDataAsync(stream, token));
                if (!actual.Equals(expectedHash, StringComparison.OrdinalIgnoreCase))
                    throw new InvalidDataException("El hash del archivo no coincide.");
            }
        }
        token.ThrowIfCancellationRequested();
        File.Move(temp, target, false);
    }

    private static void RejectSplit(string name)
    {
        if (Regex.IsMatch(name, @"-\d{5}-of-\d{5}\.gguf$", RegexOptions.IgnoreCase | RegexOptions.CultureInvariant))
            throw new InvalidDataException("Los modelos GGUF fragmentados aun no son compatibles.");
    }

    private void EnsureSpace(long required)
    {
        string? root = Path.GetPathRoot(Path.GetFullPath(_modelsDir));
        if (root == null) return;
        long available;
        try { available = new DriveInfo(root).AvailableFreeSpace; }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException) { return; }
        if (required > available || required / 20 > available - required)
            throw new IOException("Espacio en disco insuficiente para completar el modelo.");
    }

    private bool TryGetLocalModelPath(string fileName, out string target)
    {
        target = "";
        string normalized = fileName.Replace('\\', '/');
        string name = Path.GetFileName(normalized);
        if (string.IsNullOrWhiteSpace(name) || !name.EndsWith(".gguf", StringComparison.OrdinalIgnoreCase) ||
            name.IndexOfAny(Path.GetInvalidFileNameChars()) >= 0) return false;
        string root = Path.GetFullPath(_modelsDir).TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar) + Path.DirectorySeparatorChar;
        string candidate = Path.GetFullPath(Path.Combine(root, name));
        if (!candidate.StartsWith(root, StringComparison.OrdinalIgnoreCase)) return false;
        target = candidate;
        return true;
    }

    private bool Begin(out CancellationToken token)
    {
        lock (_sync)
        {
            if (_disposed || IsDownloading) { token = default; return false; }
            IsDownloading = true;
            _cts = new CancellationTokenSource();
            token = _cts.Token;
            return true;
        }
    }
    private void End() { lock (_sync) { IsDownloading = false; _cts?.Dispose(); _cts = null; } }
    public void CancelDownload() { lock (_sync) _cts?.Cancel(); }
    public void Dispose()
    {
        lock (_sync) { if (_disposed) return; _disposed = true; _cts?.Cancel(); }
        if (_ownsHttp) _http.Dispose();
    }
}
