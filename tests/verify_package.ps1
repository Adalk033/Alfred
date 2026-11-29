param(
    [Parameter(Mandatory)] [string] $Archive,
    [Parameter(Mandatory)] [string] $Installer,
    [Parameter(Mandatory)] [ValidateSet('CPU', 'CUDA')] [string] $Variant
)

$ErrorActionPreference = 'Stop'
$archivePath = (Resolve-Path -LiteralPath $Archive).Path
$installerPath = (Resolve-Path -LiteralPath $Installer).Path
$verificationRoot = Join-Path ([IO.Path]::GetTempPath()) ('alfred-package-' + [guid]::NewGuid().ToString('N'))
$expanded = Join-Path $verificationRoot 'portable'
$installed = Join-Path $verificationRoot 'installed'

function Confirm-PackageFiles([string] $Directory) {
    foreach ($name in @('alfred.exe', 'Alfred.UI.exe', 'pdfium.dll', 'Microsoft.UI.Xaml.dll', 'WinRT.Runtime.dll')) {
        $path = Join-Path $Directory $name
        if (-not (Test-Path -LiteralPath $path -PathType Leaf) -or (Get-Item -LiteralPath $path).Length -eq 0) {
            throw "Missing package file: $name"
        }
    }
    foreach ($pattern in @('cudart64_*.dll', 'cublas64_*.dll', 'cublasLt64_*.dll')) {
        $exists = @(Get-ChildItem -LiteralPath $Directory -Filter $pattern -File).Count -gt 0
        if ($exists -ne ($Variant -eq 'CUDA')) { throw "Unexpected $Variant runtime state for $pattern" }
    }
}

Expand-Archive -LiteralPath $archivePath -DestinationPath $expanded
$executables = @(Get-ChildItem -LiteralPath $expanded -Filter 'alfred.exe' -File -Recurse)
if ($executables.Count -ne 1) { throw 'Portable package must contain exactly one backend executable' }
Confirm-PackageFiles $executables[0].DirectoryName

# Run on the disposable Windows release runner, in a fresh installation directory.
$options = @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/CURRENTUSER', '/NOICONS', "/DIR=`"$installed`"")
$setup = Start-Process -FilePath $installerPath -ArgumentList $options -WindowStyle Hidden -PassThru
try {
    $deadline = [DateTime]::UtcNow.AddMinutes(4)
    while (-not $setup.WaitForExit(10000)) {
        if ([DateTime]::UtcNow -ge $deadline) { throw 'Installer timed out' }
    }
    if ($setup.ExitCode -ne 0) { throw "Installer failed with code $($setup.ExitCode)" }
} finally {
    if (-not $setup.HasExited) { $setup.Kill() }
    $setup.Dispose()
}
Confirm-PackageFiles $installed

if ($Variant -eq 'CPU') {
    & (Join-Path $PSScriptRoot 'smoke_backend.ps1') -BackendExe (Join-Path $installed 'alfred.exe')
}
