using System.Diagnostics;
using System.Net;
using System.Net.Sockets;
using System.Text.Json;

namespace Alfred.UI.Services;

/// <summary>
/// Gestiona el ciclo de vida del proceso alfred.exe (backend C++).
/// Inicia, monitoriza y detiene el backend automaticamente.
/// </summary>
public sealed class BackendProcessManager : IDisposable
{
    private Process? _process;
    private readonly string _host;
    private readonly int _port;
    private readonly string? _authToken;
    private readonly JobObject _jobObject = new();
    private readonly object _state = new();
    private readonly SemaphoreSlim _operations = new(1, 1);
    private CancellationTokenSource _runCancellation = new();
    private bool _disposed;
    private bool _stopRequested;
    private int _stopOperations;
    private bool _apiReady;
    private bool _restartScheduled;
    private bool _retryAllowed = true;
    private long _restartGeneration;
    private int _restartAttempts;
    private const int MaxRestartAttempts = 3;
    private static readonly TimeSpan StabilityPeriod = TimeSpan.FromSeconds(60);

    public event EventHandler<string>? StatusChanged;
    public event EventHandler<string>? OutputReceived;

    public bool IsRunning
    {
        get { lock (_state) { try { return _process is { HasExited: false }; } catch { return false; } } }
    }
    public bool IsApiReady { get { lock (_state) return _apiReady; } }

    public BackendProcessManager(string host = "127.0.0.1", int port = 8000,
        string? authToken = null)
    {
        _host = host;
        _port = port;
        _authToken = authToken;
    }

    private bool IsPortInUse()
    {
        try
        {
            // El inventario de listeners puede estar restringido. Un bind
            // exclusivo comprueba el puerto sin consultar ni tocar otros procesos.
            var address = IPAddress.TryParse(_host, out var parsed)
                ? parsed : Dns.GetHostAddresses(_host).FirstOrDefault();
            if (address == null) return true;
            using var socket = new Socket(address.AddressFamily, SocketType.Stream, ProtocolType.Tcp)
            {
                ExclusiveAddressUse = true
            };
            socket.Bind(new IPEndPoint(address, _port));
            return false;
        }
        catch (SocketException) { return true; }
        catch (ArgumentException) { return true; }
        catch (UnauthorizedAccessException) { return true; }
        catch (System.Security.SecurityException) { return true; }
    }

    public async Task<bool> StartAsync()
    {
        CancellationToken token;
        lock (_state)
        {
            if (_disposed || _stopOperations != 0) return false;
            if (_stopRequested)
            {
                // El ciclo anterior puede observar aun su token cancelado.
                _runCancellation = new CancellationTokenSource();
                _stopRequested = false;
                _restartAttempts = 0;
                _restartScheduled = false;
                _restartGeneration++;
            }
            _retryAllowed = true;
            token = _runCancellation.Token;
        }
        bool ready = await StartSerializedAsync(token).ConfigureAwait(false);
        if (!ready && !token.IsCancellationRequested) QueueRestart();
        return ready;
    }

    private async Task<bool> StartSerializedAsync(CancellationToken token)
    {
        try { await _operations.WaitAsync(token).ConfigureAwait(false); }
        catch (OperationCanceledException) { return false; }
        try
        {
            lock (_state)
            {
                if (_disposed || _stopRequested || token.IsCancellationRequested) return false;
                if (_apiReady && _process is { HasExited: false }) return true;
            }
            Process? previous;
            lock (_state) previous = _process;
            if (previous != null) await CleanupOwnedProcessAsync(previous).ConfigureAwait(false);
            string exePath = FindAlfredExe();
            if (string.IsNullOrEmpty(exePath))
            {
                lock (_state) _retryAllowed = false;
                StatusChanged?.Invoke(this, "error: alfred.exe no encontrado. Reinstala la aplicacion.");
                return false;
            }
            if (IsPortInUse())
            {
                lock (_state) _retryAllowed = false;
                StatusChanged?.Invoke(this, $"error: el puerto {_port} ya esta en uso. Cierra el proceso que ocupa el puerto y reintenta.");
                return false;
            }
            Process? process = null;
            try
            {
                string tokenArg = string.IsNullOrEmpty(_authToken) ? "" : $" --auth-token {_authToken}";
                var startInfo = new ProcessStartInfo
                {
                    FileName = exePath, Arguments = $"--host {_host} --port {_port}{tokenArg}",
                    UseShellExecute = false, CreateNoWindow = true,
                    RedirectStandardOutput = true, RedirectStandardError = true,
                    WorkingDirectory = Path.GetDirectoryName(exePath) ?? ""
                };
                process = new Process { StartInfo = startInfo, EnableRaisingEvents = true };
                process.OutputDataReceived += OnOutputData;
                process.ErrorDataReceived += OnErrorData;
                process.Exited += OnExited;
                lock (_state)
                {
                    if (_disposed || _stopRequested || token.IsCancellationRequested) { process.Dispose(); return false; }
                    _process = process;
                    _apiReady = false;
                    process.Start();
                    _jobObject.Assign(process);
                }
                process.BeginOutputReadLine();
                process.BeginErrorReadLine();
                StatusChanged?.Invoke(this, "starting");
                bool ready = await WaitForHealthAsync(process, TimeSpan.FromSeconds(120), token).ConfigureAwait(false);
                lock (_state)
                {
                    if (ready && ReferenceEquals(_process, process) && !_stopRequested && !_disposed && !process.HasExited)
                        _apiReady = true;
                    else ready = false;
                }
                if (ready)
                {
                    StatusChanged?.Invoke(this, "running");
                    _ = ResetAfterStabilityAsync(process, token);
                    return true;
                }
                if (!token.IsCancellationRequested) StatusChanged?.Invoke(this, "error: timeout o salida esperando backend");
            }
            catch (OperationCanceledException) { }
            catch (Exception ex) { StatusChanged?.Invoke(this, $"error: {ex.Message}"); }
            if (process != null) await CleanupOwnedProcessAsync(process).ConfigureAwait(false);
            return false;
        }
        finally { _operations.Release(); }
    }

    private async Task<bool> WaitForHealthAsync(Process process, TimeSpan timeout, CancellationToken token)
    {
        using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(token);
        timeoutCts.CancelAfter(timeout);
        using var http = new HttpClient { Timeout = TimeSpan.FromSeconds(3) };
        while (!timeoutCts.IsCancellationRequested)
        {
            try
            {
                if (process.HasExited) return false;
                using var response = await http.GetAsync($"http://{_host}:{_port}/health", timeoutCts.Token).ConfigureAwait(false);
                if (response.IsSuccessStatusCode && !process.HasExited)
                {
                    using var doc = JsonDocument.Parse(await response.Content.ReadAsStringAsync(timeoutCts.Token).ConfigureAwait(false));
                    if (doc.RootElement.TryGetProperty("status", out var status) && status.GetString() == "healthy")
                    {
                        using var request = new HttpRequestMessage(HttpMethod.Get, $"http://{_host}:{_port}/encryption/status");
                        if (!string.IsNullOrEmpty(_authToken)) request.Headers.Add("X-Alfred-Token", _authToken);
                        using var authenticated = await http.SendAsync(request, timeoutCts.Token).ConfigureAwait(false);
                        if (authenticated.IsSuccessStatusCode && !process.HasExited) return true;
                    }
                }
            }
            catch (OperationCanceledException) when (timeoutCts.IsCancellationRequested) { return false; }
            catch { }
            try { await Task.Delay(1000, timeoutCts.Token).ConfigureAwait(false); }
            catch (OperationCanceledException) { return false; }
        }
        return false;
    }

    private async Task CleanupOwnedProcessAsync(Process process)
    {
        lock (_state)
        {
            if (ReferenceEquals(_process, process)) { _process = null; _apiReady = false; }
            process.Exited -= OnExited;
            process.OutputDataReceived -= OnOutputData;
            process.ErrorDataReceived -= OnErrorData;
        }
        try
        {
            if (!process.HasExited) process.Kill(entireProcessTree: true);
            using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(3));
            try { await process.WaitForExitAsync(timeout.Token).ConfigureAwait(false); }
            catch (OperationCanceledException) { }
        }
        catch (InvalidOperationException) { }
        catch (System.ComponentModel.Win32Exception) { }
        finally { process.Dispose(); }
    }

    public async Task StopAsync()
    {
        lock (_state)
        {
            if (_disposed) return;
            _stopOperations++;
            _stopRequested = true;
            _apiReady = false;
            _runCancellation.Cancel();
        }
        await _operations.WaitAsync().ConfigureAwait(false);
        try
        {
            Process? process;
            lock (_state) process = _process;
            if (process != null) await CleanupOwnedProcessAsync(process).ConfigureAwait(false);
            StatusChanged?.Invoke(this, "stopped");
        }
        finally
        {
            lock (_state) _stopOperations--;
            _operations.Release();
        }
    }

    private async Task ResetAfterStabilityAsync(Process process, CancellationToken token)
    {
        try { await Task.Delay(StabilityPeriod, token).ConfigureAwait(false); }
        catch (OperationCanceledException) { return; }
        lock (_state)
        {
            if (!_disposed && !_stopRequested && ReferenceEquals(_process, process) && _apiReady && !process.HasExited)
                _restartAttempts = 0;
        }
    }

    private void QueueRestart()
    {
        CancellationToken token;
        long generation;
        lock (_state)
        {
            if (_disposed || _stopRequested || _restartScheduled || !_retryAllowed) return;
            _restartScheduled = true;
            generation = ++_restartGeneration;
            token = _runCancellation.Token;
        }
        _ = RestartLoopAsync(token, generation);
    }

    private async Task RestartLoopAsync(CancellationToken runToken, long generation)
    {
        try
        {
            while (true)
            {
                int attempt;
                CancellationToken token;
                lock (_state)
                {
                    if (_disposed || _stopRequested || !_retryAllowed || runToken.IsCancellationRequested || generation != _restartGeneration) return;
                    if (_restartAttempts >= MaxRestartAttempts)
                    {
                        StatusChanged?.Invoke(this, "error: el backend se detuvo repetidamente. Revisa los logs.");
                        return;
                    }
                    attempt = ++_restartAttempts;
                    token = _runCancellation.Token;
                }
                StatusChanged?.Invoke(this, $"reiniciando backend (intento {attempt}/{MaxRestartAttempts})...");
                try { await Task.Delay(TimeSpan.FromSeconds(attempt * 2), token).ConfigureAwait(false); }
                catch (OperationCanceledException) { return; }
                if (await StartSerializedAsync(token).ConfigureAwait(false))
                {
                    lock (_state)
                    {
                        // Permite que una salida posterior programe otro intento.
                        if (generation != _restartGeneration) return;
                        _restartScheduled = false;
                        if (!_disposed && !_stopRequested && _apiReady && _process is { HasExited: false }) return;
                        _restartScheduled = true;
                    }
                }
            }
        }
        finally { lock (_state) { if (generation == _restartGeneration) _restartScheduled = false; } }
    }

    /// <summary>
    /// Busca alfred.exe en ubicaciones conocidas.
    /// </summary>
    private static string FindAlfredExe()
    {
        // Rutas relativas al directorio de la app
        string appDir = AppContext.BaseDirectory;
        string cwd = Environment.CurrentDirectory;
        string[] searchPaths =
        [
            // Produccion: junto al ejecutable de la UI
            Path.Combine(appDir, "alfred.exe"),
            // Estructura de instalador: backend/ junto a la UI
            Path.Combine(appDir, "backend", "alfred.exe"),
            // Desarrollo: cwd del proceso (tarea de VS Code)
            Path.Combine(cwd, "build_mingw", "alfred.exe"),
            Path.Combine(cwd, "build_mingw", "Debug", "alfred.exe"),
            Path.Combine(cwd, "build_mingw", "Release", "alfred.exe"),
            Path.Combine(cwd, "build", "alfred.exe"),
            Path.Combine(cwd, "build", "Debug", "alfred.exe"),
            Path.Combine(cwd, "build", "Release", "alfred.exe"),
            // Desarrollo: build_mingw en raiz del repo
            Path.Combine(appDir, "..", "..", "..", "..", "build_mingw", "alfred.exe"),
            Path.Combine(appDir, "..", "..", "..", "..", "build_mingw", "Debug", "alfred.exe"),
            Path.Combine(appDir, "..", "..", "..", "..", "build_mingw", "Release", "alfred.exe"),
            // Desarrollo: build en raiz del repo (Ninja/Make)
            Path.Combine(appDir, "..", "..", "..", "..", "build", "alfred.exe"),
            // Desarrollo: build Visual Studio Debug
            Path.Combine(appDir, "..", "..", "..", "..", "build", "Debug", "alfred.exe"),
            // Desarrollo: build Visual Studio Release
            Path.Combine(appDir, "..", "..", "..", "..", "build", "Release", "alfred.exe"),
            // Desarrollo: rutas cuando BaseDirectory agrega subcarpetas x64/Debug/net*
            Path.Combine(appDir, "..", "..", "..", "..", "..", "..", "build_mingw", "alfred.exe"),
            Path.Combine(appDir, "..", "..", "..", "..", "..", "..", "build_mingw", "Debug", "alfred.exe"),
            Path.Combine(appDir, "..", "..", "..", "..", "..", "..", "build_mingw", "Release", "alfred.exe"),
            Path.Combine(appDir, "..", "..", "..", "..", "..", "..", "build", "alfred.exe"),
            Path.Combine(appDir, "..", "..", "..", "..", "..", "..", "build", "Debug", "alfred.exe"),
            Path.Combine(appDir, "..", "..", "..", "..", "..", "..", "build", "Release", "alfred.exe"),
        ];

        foreach (string path in searchPaths)
        {
            string fullPath = Path.GetFullPath(path);
            if (File.Exists(fullPath))
                return fullPath;
        }

        return "";
    }

    private void OnOutputData(object sender, DataReceivedEventArgs e)
    {
        if (!string.IsNullOrEmpty(e.Data))
            OutputReceived?.Invoke(this, e.Data);
    }

    private void OnErrorData(object sender, DataReceivedEventArgs e)
    {
        if (!string.IsNullOrEmpty(e.Data))
            OutputReceived?.Invoke(this, e.Data);
    }

    private void OnExited(object? sender, EventArgs e)
    {
        lock (_state)
        {
            if (_disposed || _stopRequested || !ReferenceEquals(sender, _process)) return;
            _apiReady = false;
        }
        StatusChanged?.Invoke(this, "stopped");
        QueueRestart();
    }

    public void Dispose()
    {
        lock (_state)
        {
            if (_disposed) return;
            _disposed = true;
            _stopRequested = true;
            _apiReady = false;
            _runCancellation.Cancel();
        }
        // Start/Stop nunca capturan el contexto de UI, asi que el cierre puede
        // esperar a la operacion que posee el proceso antes de cerrar el Job.
        _operations.Wait();
        try
        {
            Process? process;
            lock (_state) process = _process;
            if (process != null) CleanupOwnedProcessAsync(process).GetAwaiter().GetResult();
            _jobObject.Dispose();
        }
        finally { _operations.Release(); }
    }
}
