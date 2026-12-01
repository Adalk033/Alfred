#Requires -Version 5.1
[CmdletBinding()]
param(
    [string]$VisualStudioRoot = 'H:\ProgramData\Microsoft\Microsoft_Visual_Studio\18\Community',
    [switch]$Installer,
    [string]$InnoCompiler
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$backendBuild = Join-Path $repo 'cmake-build-vs2026-cuda135'
$frontendProject = Join-Path $repo 'ui\Alfred.UI\Alfred.UI.csproj'
$projectXml = [xml](Get-Content -LiteralPath $frontendProject -Raw)
$targetFramework = $projectXml.SelectSingleNode('/Project/PropertyGroup/TargetFramework').InnerText.Trim()
$frontendRelease = Join-Path $repo "ui\Alfred.UI\bin\x64\Release\$targetFramework\win-x64"
$devShell = Join-Path $VisualStudioRoot 'Common7\Tools\Launch-VsDevShell.ps1'
$cudaRoot = [Environment]::GetEnvironmentVariable('CUDA_PATH_V13_5', 'Machine')
if (-not $cudaRoot) { $cudaRoot = Join-Path $env:ProgramFiles 'NVIDIA GPU Computing Toolkit\CUDA\v13.5' }
$cudaBin = Join-Path $cudaRoot 'bin'
$cudaRuntime = Join-Path $cudaBin 'x64'
$nvcc = Join-Path $cudaBin 'nvcc.exe'
$cuobjdump = Join-Path $cudaBin 'cuobjdump.exe'

function Invoke-Native([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "Falló $Program con código $LASTEXITCODE." }
}

foreach ($tool in $devShell, $nvcc, $cuobjdump) {
    if (Test-Path -LiteralPath $tool -PathType Leaf) { continue }
    throw "No se encontró la herramienta local $tool."
}

if ($Installer) {
    if (-not $InnoCompiler) {
        $inno = Get-Command ISCC.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        $InnoCompiler = @(
            $inno.Source
            "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe"
            "$env:ProgramFiles\Inno Setup 6\ISCC.exe"
            "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe"
        ) | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Leaf) } | Select-Object -First 1
    }
    if (-not $InnoCompiler -or -not (Test-Path -LiteralPath $InnoCompiler -PathType Leaf)) {
        throw 'Para generar el instalador se necesita Inno Setup 6. Ejecuta el script sin -Installer para generar la carpeta portable.'
    }
    $InnoCompiler = (Resolve-Path -LiteralPath $InnoCompiler).Path
}

if (-not (Test-Path -LiteralPath (Join-Path $backendBuild 'CMakeCache.txt'))) {
    throw "Falta la carpeta CMake ya configurada en $backendBuild."
}
if (-not (Test-Path -LiteralPath (Join-Path $repo 'ui\Alfred.UI\obj\project.assets.json'))) {
    throw 'Faltan las dependencias NuGet restauradas de WinUI.'
}

& $devShell -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
$env:CUDA_PATH = $cudaRoot
$env:Path = "$cudaRuntime;$cudaBin;$env:Path"
$cmake = (Get-Command cmake.exe -CommandType Application | Select-Object -First 1).Source
$msbuild = (Get-Command MSBuild.exe -CommandType Application | Select-Object -First 1).Source

Write-Host 'Configurando el backend CUDA 13.5 para sm_120a con la caché local...'
Invoke-Native $cmake @(
    '-S', $repo, '-B', $backendBuild,
    '-G', 'Visual Studio 18 2026', '-A', 'x64', '-T', 'v145,cuda=13.5',
    "-DCMAKE_GENERATOR_INSTANCE=$VisualStudioRoot",
    '-DALFRED_CUDA=ON', '-DALFRED_CUDA_ARCH=120a', '-DFETCHCONTENT_FULLY_DISCONNECTED=ON'
)
$cache = Get-Content -Raw -LiteralPath (Join-Path $backendBuild 'CMakeCache.txt')
if ($cache -notmatch '(?m)^GGML_CUDA:BOOL=ON\r?$' -or $cache -notmatch '(?m)^ALFRED_CUDA_ARCH:STRING=120a\r?$') {
    throw 'La configuración resultante no habilitó CUDA para sm_120a.'
}

Write-Host 'Compilando el backend y WinUI en Release...'
Invoke-Native $cmake @('--build', $backendBuild, '--config', 'Release', '--target', 'alfred', '--parallel', '1', '--', '/nodeReuse:false')
Invoke-Native $msbuild @(
    $frontendProject, '/m:1', '/nr:false', '/verbosity:minimal', '/p:Configuration=Release',
    '/p:Platform=x64', '/p:RuntimeIdentifier=win-x64', '/p:SelfContained=true', '/p:WindowsAppSDKSelfContained=true'
)

$backendRelease = Join-Path $backendBuild 'Release'
$backendExe = Join-Path $backendRelease 'alfred.exe'
$deviceCode = (Invoke-Native $cuobjdump @('--list-elf', $backendExe)) -join "`n"
$architectures = @([regex]::Matches($deviceCode, '\bsm_\d+[af]?(?=\.cubin\b)') | ForEach-Object Value | Sort-Object -Unique)
if ($architectures.Count -ne 1 -or $architectures[0] -ne 'sm_120a') {
    throw "Se esperaba un ejecutable para sm_120a. Arquitecturas encontradas: $($architectures -join ', ')."
}

$version = [regex]::Match($cache, '(?m)^CMAKE_PROJECT_VERSION:STATIC=(\d+\.\d+\.\d+)\r?$').Groups[1].Value
if (-not $version) { throw 'No se encontró la versión de Alfred en CMakeCache.txt.' }
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$name = "Alfred-v$version-win-x64-cuda-sm120a"
$output = Join-Path $repo "out\cuda-local\$stamp"
$portable = Join-Path $output $name
$frontendExe = Join-Path $frontendRelease 'Alfred.UI.exe'
if (-not (Test-Path -LiteralPath $frontendExe -PathType Leaf)) { throw "No se encontró $frontendExe." }
New-Item -ItemType Directory -Path $portable | Out-Null

# La salida de WinUI puede conservar un backend copiado en compilaciones previas.
Get-ChildItem -LiteralPath $frontendRelease | Where-Object {
    $_.Name -notmatch '^(backend|alfred\.exe|pdfium\.dll|(cudart|cublas|cublasLt)64_.*\.dll)$' -and $_.Extension -ne '.pdb'
} | ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $portable -Recurse }

Copy-Item -LiteralPath $backendExe, (Join-Path $backendRelease 'pdfium.dll') -Destination $portable
foreach ($dll in 'cudart64_13.dll', 'cublas64_13.dll', 'cublasLt64_13.dll') {
    Copy-Item -LiteralPath (Join-Path $cudaRuntime $dll) -Destination $portable
}
$vcRuntime = Get-ChildItem -Path "$VisualStudioRoot\VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT" -Directory |
    Sort-Object FullName -Descending | Select-Object -First 1
if (-not $vcRuntime) { throw 'No se encontró el runtime de Visual C++ x64.' }
Copy-Item -Path (Join-Path $vcRuntime.FullName '*.dll') -Destination $portable -Force

Invoke-Native (Join-Path $portable 'alfred.exe') @('--help') | Out-Null
Write-Host "Portable listo: $(Join-Path $portable 'Alfred.UI.exe')"

if ($Installer) {
    Invoke-Native $InnoCompiler @(
        "/DMyAppVersion=$version", "/DSourceDir=$portable", "/O$output", "/F$name-setup",
        (Join-Path $repo 'installer\alfred.iss')
    )
    Write-Host "Instalador listo: $(Join-Path $output "$name-setup.exe")"
}
