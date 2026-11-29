[CmdletBinding()]
param([Parameter(Mandatory = $true)][string]$BackendExe)

$ErrorActionPreference = 'Stop'
$exe = (Resolve-Path -LiteralPath $BackendExe).Path
$root = Join-Path ([IO.Path]::GetTempPath()) ('alfred-backup-qa-' + [guid]::NewGuid().ToString('N'))
$source = Join-Path $root 'source'
$destination = Join-Path $root 'destination'
$backup = Join-Path $root 'snapshot.sqlite'
$oldData = [Environment]::GetEnvironmentVariable('ALFRED_DATA_DIR', 'Process')
$child = $null
$client = $null
$listener = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback, 0)
$listener.Start(); $port = ([Net.IPEndPoint]$listener.LocalEndpoint).Port; $listener.Stop()
$token = [guid]::NewGuid().ToString('N') + [guid]::NewGuid().ToString('N')

function Check([bool]$Condition, [string]$Message) { if (-not $Condition) { throw $Message } }
function Start-TestBackend([string]$DataDir) {
    [Environment]::SetEnvironmentVariable('ALFRED_DATA_DIR', $DataDir, 'Process')
    $script:child = Start-Process -FilePath $exe -ArgumentList @('--host', '127.0.0.1', '--port', "$port", '--auth-token', $token) `
        -WindowStyle Hidden -PassThru -RedirectStandardOutput (Join-Path $root 'out.log') -RedirectStandardError (Join-Path $root 'err.log')
    $deadline = [DateTime]::UtcNow.AddSeconds(120)
    while ([DateTime]::UtcNow -lt $deadline) {
        if ($script:child.HasExited) { throw 'El backend sintetico termino durante el inicio.' }
        $probe = [Threading.CancellationTokenSource]::new([TimeSpan]::FromSeconds(2))
        try {
            $r = $client.GetAsync('/health', $probe.Token).GetAwaiter().GetResult()
            try { if ($r.IsSuccessStatusCode) { return } } finally { $r.Dispose() }
        } catch { } finally { $probe.Dispose() }
        Start-Sleep -Milliseconds 250
    }
    throw 'Timeout esperando backend sintetico.'
}
function Stop-TestBackend {
    if ($null -ne $script:child) {
        if (-not $script:child.HasExited) { $script:child.Kill(); if (-not $script:child.WaitForExit(10000)) { throw 'El hijo no termino.' } }
        $script:child.Dispose(); $script:child = $null
    }
}
function Request([string]$Method, [string]$Path, $Body = $null) {
    $r = [Net.Http.HttpRequestMessage]::new([Net.Http.HttpMethod]::new($Method), $Path)
    try {
        $r.Headers.Add('X-Alfred-Token', $token)
        if ($null -ne $Body) { $r.Content = [Net.Http.StringContent]::new(($Body | ConvertTo-Json -Depth 20 -Compress), [Text.Encoding]::UTF8, 'application/json') }
        $response = $client.SendAsync($r).GetAwaiter().GetResult()
        try { return @{ Status = [int]$response.StatusCode; Body = $response.Content.ReadAsStringAsync().GetAwaiter().GetResult() } }
        finally { $response.Dispose() }
    } finally { $r.Dispose() }
}
function Run-Cli([string[]]$CliArgs) {
    & $exe @CliArgs | Out-Null
    return $LASTEXITCODE
}

try {
    [IO.Directory]::CreateDirectory($root) | Out-Null
    $client = [Net.Http.HttpClient]::new(); $client.BaseAddress = [Uri]"http://127.0.0.1:$port"
    $client.Timeout = [TimeSpan]::FromSeconds(15)
    Start-TestBackend $source
    $security = (Request GET '/encryption/status').Body | ConvertFrom-Json
    $encrypted = [bool]$security.supported -and [bool]$security.has_key
    if ($encrypted) { Check ((Request POST '/encryption/setup' @{ enabled = $true }).Status -eq 200) 'No se pudo activar cifrado en fixture.' }
    $created = Request POST '/conversations' @{ title = 'Respaldo sintetico' }
    Check ($created.Status -eq 201) 'No se pudo crear conversacion sintetica.'
    $id = ($created.Body | ConvertFrom-Json).id
    Check ((Request POST "/conversations/$id/messages" @{ role = 'user'; content = 'MARCADOR_RESPALDO_SINTETICO' }).Status -eq 201) 'No se pudo guardar marcador.'
    Check ((Run-Cli @('--backup-db', $backup)) -eq 0 -and (Test-Path -LiteralPath $backup -PathType Leaf)) 'Fallo el snapshot con backend activo.'
    $backupHash = (Get-FileHash -LiteralPath $backup -Algorithm SHA256).Hash
    Check ((Run-Cli @('--backup-db', $backup)) -ne 0 -and (Get-FileHash -LiteralPath $backup -Algorithm SHA256).Hash -eq $backupHash) 'Se sobrescribio el snapshot.'
    Check ((Run-Cli @('--restore-db', $backup, '--confirm-restore')) -ne 0) 'Restauracion permitida mientras backend activo.'
    Check ((Request GET "/conversations/$id").Status -eq 200) 'Backend activo cambio tras restauracion rechazada.'
    Stop-TestBackend

    [Environment]::SetEnvironmentVariable('ALFRED_DATA_DIR', $destination, 'Process')
    [IO.Directory]::CreateDirectory((Join-Path $destination 'data')) | Out-Null
    $sourceKey = Join-Path $source 'data/secret.key'
    $destinationKey = Join-Path $destination 'data/secret.key'
    if ($encrypted) {
        Check ((Run-Cli @('--restore-db', $backup, '--confirm-restore')) -ne 0) 'Restauracion cifrada aceptada sin clave.'
        Check (-not (Test-Path -LiteralPath $destinationKey)) 'Se creo una clave distinta.'
        [IO.File]::WriteAllText($destinationKey, 'clave-invalida-sintetica')
        $keyHash = (Get-FileHash -LiteralPath $destinationKey -Algorithm SHA256).Hash
        Check ((Run-Cli @('--restore-db', $backup, '--confirm-restore')) -ne 0) 'Restauracion aceptada con clave invalida.'
        Check ((Get-FileHash -LiteralPath $destinationKey -Algorithm SHA256).Hash -eq $keyHash) 'Se altero la clave invalida.'
        Copy-Item -LiteralPath $sourceKey -Destination $destinationKey -Force
    }
    Check ((Run-Cli @('--restore-db', $backup)) -ne 0) 'Restauracion aceptada sin confirmacion.'
    Check ((Run-Cli @('--restore-db', $backup, '--confirm-restore')) -eq 0) 'Fallo la restauracion valida.'
    Start-TestBackend $destination
    $restored = Request GET "/conversations/$id"
    $detail = $restored.Body | ConvertFrom-Json
    Check ($restored.Status -eq 200 -and $detail.messages.Count -eq 1 -and $detail.messages[0].content -eq 'MARCADOR_RESPALDO_SINTETICO') 'Los datos restaurados no coinciden.'
    Stop-TestBackend

    $bad = Join-Path $root 'corrupt.sqlite'
    [IO.File]::WriteAllText($bad, 'sqlite-corrupta-sintetica')
    $dbPath = Join-Path $destination 'db/alfred.db'
    $before = (Get-FileHash -LiteralPath $dbPath -Algorithm SHA256).Hash
    Check ((Run-Cli @('--restore-db', $bad, '--confirm-restore')) -ne 0) 'Se acepto respaldo corrupto.'
    Check ((Get-FileHash -LiteralPath $dbPath -Algorithm SHA256).Hash -eq $before) 'La restauracion invalida altero la base destino.'
    # user_version ocupa cuatro bytes big endian en el encabezado SQLite.
    # Se modifica una copia sintetica del snapshot, nunca la base activa.
    $future = Join-Path $root 'future.sqlite'
    $futureBytes = [IO.File]::ReadAllBytes($backup)
    Check ($futureBytes.Length -ge 100 -and [Text.Encoding]::ASCII.GetString($futureBytes, 0, 15) -eq 'SQLite format 3') 'Snapshot no es SQLite.'
    $futureBytes[60] = 0; $futureBytes[61] = 0; $futureBytes[62] = 0; $futureBytes[63] = 4
    [IO.File]::WriteAllBytes($future, $futureBytes)
    Check ((Run-Cli @('--restore-db', $future, '--confirm-restore')) -ne 0) 'Se acepto version futura.'
    Check ((Get-FileHash -LiteralPath $dbPath -Algorithm SHA256).Hash -eq $before) 'Version futura altero la base destino.'
    Start-TestBackend $destination
    Check ((Request GET "/conversations/$id").Status -eq 200) 'La base no sobrevivio al rechazo.'
    $second = Request POST '/conversations' @{ title = 'Antes de restaurar' }
    Check ($second.Status -eq 201) 'No se pudo preparar destino existente.'
    $secondId = ($second.Body | ConvertFrom-Json).id
    Stop-TestBackend
    Check ((Run-Cli @('--restore-db', $backup, '--confirm-restore')) -eq 0) 'Fallo restauracion sobre destino existente.'
    $recovery = "$dbPath.before-restore.1.sqlite"
    Check (Test-Path -LiteralPath $recovery -PathType Leaf) 'Falta copia de recuperacion numerada.'
    Start-TestBackend $destination
    Check ((Request GET "/conversations/$id").Status -eq 200 -and
           (Request GET "/conversations/$secondId").Status -eq 404) 'El destino no corresponde al snapshot restaurado.'
    Stop-TestBackend
    $recoveryProfile = Join-Path $root 'recovery'
    [Environment]::SetEnvironmentVariable('ALFRED_DATA_DIR', $recoveryProfile, 'Process')
    if ($encrypted) {
        [IO.Directory]::CreateDirectory((Join-Path $recoveryProfile 'data')) | Out-Null
        Copy-Item -LiteralPath $sourceKey -Destination (Join-Path $recoveryProfile 'data/secret.key')
    }
    Check ((Run-Cli @('--restore-db', $recovery, '--confirm-restore')) -eq 0) 'No se pudo restaurar la copia de recuperacion.'
    Start-TestBackend $recoveryProfile
    Check ((Request GET "/conversations/$secondId").Status -eq 200) 'La copia de recuperacion no contiene el estado anterior.'
    Write-Host 'Prueba aislada de respaldo completada.'
} finally {
    Stop-TestBackend
    if ($null -ne $client) { $client.Dispose() }
    [Environment]::SetEnvironmentVariable('ALFRED_DATA_DIR', $oldData, 'Process')
    if (Test-Path -LiteralPath $root) {
        $resolved = (Resolve-Path -LiteralPath $root).Path
        $tempRoot = [IO.Path]::GetFullPath([IO.Path]::GetTempPath()).TrimEnd([IO.Path]::DirectorySeparatorChar) + [IO.Path]::DirectorySeparatorChar
        if ($resolved.StartsWith($tempRoot, [StringComparison]::OrdinalIgnoreCase) -and (Split-Path -Leaf $resolved) -match '^alfred-backup-qa-[0-9a-f]{32}$') {
            Remove-Item -LiteralPath $resolved -Recurse -Force
        }
    }
}
