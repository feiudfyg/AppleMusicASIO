param(
    [string]$OutputDir = 'bin\x64\Release',
    [switch]$Analyze
)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (!(Test-Path $vswhere)) { throw "vswhere not found" }
$vsPath = & $vswhere -latest -products * -property installationPath
if (!$vsPath) { throw "Visual Studio not found" }
$vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat'
if (!(Test-Path $vcvars)) { throw "vcvars64.bat not found" }

$out = Join-Path $root $OutputDir
$objRoot = Join-Path $root (Join-Path 'obj' $OutputDir)
New-Item -ItemType Directory -Force $out | Out-Null
New-Item -ItemType Directory -Force $objRoot | Out-Null

$common = @(
    '/nologo', '/std:c11', '/MT', '/W4', '/utf-8', '/guard:cf', '/Gy', '/Gw',
    '/I', 'src', '/I', 'third_party\minhook\include', '/D_CRT_SECURE_NO_WARNINGS',
    '/DWIN32_LEAN_AND_MEAN', '/DUNICODE', '/D_UNICODE'
)
if ($Analyze) { $common += @('/analyze', '/wd6553') }

function Assert-Ascii([string[]]$paths) {
    foreach ($path in $paths) {
        $bytes = [System.IO.File]::ReadAllBytes($path)
        foreach ($value in $bytes) {
            if ($value -gt 127) { throw "non-ASCII content: $path" }
        }
    }
}

$asciiFiles = @(
    Get-ChildItem (Join-Path $root 'src') -File -Recurse |
        Where-Object { $_.Extension -eq '.c' -or $_.Extension -eq '.h' } |
        ForEach-Object { $_.FullName }
)
$asciiFiles += (Join-Path $root 'AMAudioBridge.ini')
$asciiFiles += (Join-Path $root 'README.md')
$asciiFiles += (Join-Path $root 'LICENSE')
Assert-Ascii $asciiFiles

function Build-Target([string]$name, [string[]]$sources, [string]$linkArgs,
                     [string[]]$compileArgs = @()) {
    $obj = Join-Path $objRoot $name
    New-Item -ItemType Directory -Force $obj | Out-Null
    $optimize = if ($compileArgs -contains '/O1') { '/O1' } else { '/O2' }
    $extra = @($compileArgs | Where-Object { $_ -ne '/O1' })
    $objArg = '/Fo' + $obj + '\'
    $clArgs = $common + @('/WX', $optimize) + $extra + @($objArg) + $sources +
              @('/link') + ($linkArgs -split ' ') +
              @('/OPT:REF', '/OPT:ICF', '/INCREMENTAL:NO')
    $cmd = "`"$vcvars`" >nul && cl " + ($clArgs -join ' ')
    cmd.exe /c $cmd
    if ($LASTEXITCODE -ne 0) { throw "build failed: $name" }
}

function Build-StaticLib([string]$name, [string[]]$sources) {
    $obj = Join-Path $objRoot $name
    New-Item -ItemType Directory -Force $obj | Out-Null
    $objArg = '/Fo' + $obj + '\'
    $staticCommon = @($common | Where-Object { $_ -ne '/analyze' -and $_ -ne '/wd6553' })
    $clArgs = $staticCommon + @('/O2', '/c', $objArg) + $sources
    $cmd = "`"$vcvars`" >nul && cl " + ($clArgs -join ' ')
    cmd.exe /c $cmd | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "build failed: $name" }

    $library = Join-Path $out ($name + '.lib')
    $objects = Get-ChildItem $obj -Filter '*.obj' | ForEach-Object { '"' + $_.FullName + '"' }
    $cmd = "`"$vcvars`" >nul && lib /nologo /OUT:`"$library`" " + ($objects -join ' ')
    cmd.exe /c $cmd | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "library failed: $name" }
    return $library
}

$minhookLib = Build-StaticLib 'minhook' @(
    'third_party\minhook\src\hook.c', 'third_party\minhook\src\trampoline.c',
    'third_party\minhook\src\buffer.c', 'third_party\minhook\src\hde\hde64.c'
)

$dllSources = @(
    'src\bridge.c', 'src\log.c', 'src\config.c', 'src\format.c', 'src\ring.c',
    'src\asio_host.c', 'src\sink_asio.c', 'src\sink_wasapi.c', 'src\stream.c',
    'src\hooks.c', 'src\app_hooks.c', 'src\guids.c', 'src\setup_common.c',
    'src\verifier_stub.c'
)
Build-Target 'bridge' $dllSources ('/DLL /OUT:' + (Join-Path $out 'AMAudioBridge.dll') +
    ' ' + $minhookLib +
    ' ole32.lib uuid.lib advapi32.lib propsys.lib shell32.lib user32.lib')

$bridgePath = Join-Path $out 'AMAudioBridge.dll'
$bridgeHash = (Get-FileHash $bridgePath -Algorithm SHA256).Hash.ToLowerInvariant()
$hashHeader = Join-Path $out 'bridge_hash.h'
$hashText = "#pragma once`r`n#define AMB_BRIDGE_SHA256 L`"$bridgeHash`"`r`n"
Set-Content -Path $hashHeader -Encoding ascii -NoNewline -Value $hashText

$probeSources = @('src\probe.c', 'src\format.c', 'src\guids.c')
Build-Target 'probe' $probeSources ('/OUT:' + (Join-Path $out 'AMAudioProbe.exe') +
    ' ole32.lib uuid.lib')

Build-Target 'asiotool' @('src\asiotool.c') ('/OUT:' + (Join-Path $out 'AMAsioTool.exe') +
    ' ole32.lib uuid.lib')

Build-Target 'coreaudio' @('src\coreaudio_probe.c') ('/DLL /OUT:' + (Join-Path $out 'AMCoreAudioProbe.dll') +
    ' ole32.lib uuid.lib')

Build-Target 'verifiershim' @('src\verifier_shim.c') ('/DLL /OUT:' + (Join-Path $out 'AMVerifierShim.dll') +
    ' advapi32.lib bcrypt.lib /LTCG') @('/O1', '/GL', '/I', $out)

Build-Target 'setup' @('src\setup.c', 'src\setup_common.c', 'src\verifier_install.c', 'src\format.c', 'src\guids.c') ('/SUBSYSTEM:WINDOWS /OUT:' + (Join-Path $out 'AMAudioBridgeSetup.exe') +
    ' user32.lib gdi32.lib shell32.lib advapi32.lib bcrypt.lib ole32.lib uuid.lib propsys.lib /LTCG') @('/O1', '/GL')

Build-Target 'unit' @('tests\unit.c', 'src\format.c', 'src\ring.c', 'src\config.c', 'src\log.c') ('/OUT:' + (Join-Path $out 'AMUnitTests.exe') +
    ' ole32.lib uuid.lib advapi32.lib') @('/O1')

Copy-Item (Join-Path $root 'AMAudioBridge.ini') (Join-Path $out 'AMAudioBridge.ini') -Force

$binaries = Get-ChildItem $out -File | Where-Object {
    $_.Extension -eq '.exe' -or $_.Extension -eq '.dll'
}
foreach ($binary in $binaries) {
    $output = $null
    for ($attempt = 0; $attempt -lt 5; $attempt++) {
        if (!(Test-Path $binary.FullName)) {
            Start-Sleep -Milliseconds 200
            continue
        }
        $cmd = "`"$vcvars`" >nul && dumpbin /nologo /dependents `"$($binary.FullName)`""
        $output = cmd.exe /c $cmd 2>&1
        if ($LASTEXITCODE -eq 0) { break }
        Start-Sleep -Milliseconds 200
    }
    if (!$output -or $LASTEXITCODE -ne 0) {
        throw "dependency check failed: $($binary.Name)"
    }
    $text = $output -join "`n"
    if ($text -match 'VCRUNTIME|MSVCP|ucrtbase|api-ms-win-crt') {
        throw "dynamic C runtime dependency: $($binary.Name)"
    }
}
Write-Host "ASCII clean; static runtime; built $out"
