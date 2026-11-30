@echo off
setlocal EnableExtensions DisableDelayedExpansion
set "MINIMAL_ALARM_PACKAGE_SOURCE=%~dp0."
powershell.exe -NoLogo -NoProfile -NonInteractive -Command ^
    "$ErrorActionPreference = 'Stop';" ^
    "$source = (Resolve-Path -LiteralPath $env:MINIMAL_ALARM_PACKAGE_SOURCE).Path;" ^
    "$vswhere = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe';" ^
    "if (!(Test-Path -LiteralPath $vswhere)) { throw 'Visual Studio Installer was not found. Install Visual Studio with Desktop development with C++.' };" ^
    "$vsArgs = @('-latest', '-products', '*', '-requires', 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64');" ^
    "$instance = & $vswhere @vsArgs -property installationPath;" ^
    "$version = & $vswhere @vsArgs -property installationVersion;" ^
    "if (!$instance -or !$version) { throw 'Visual Studio with the x64 C++ build tools was not found.' };" ^
    "$cmake = Join-Path $instance 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe';" ^
    "if (!(Test-Path -LiteralPath $cmake)) { $cmake = (Get-Command cmake.exe -CommandType Application -ErrorAction Stop | Select-Object -First 1).Source };" ^
    "$major = ($version -split '\.')[0];" ^
    "$capabilities = (& $cmake -E capabilities | Out-String) | ConvertFrom-Json;" ^
    "$generator = ($capabilities.generators | Where-Object { $_.name -like ('Visual Studio ' + $major + ' *') } | Select-Object -First 1).name;" ^
    "if (!$generator) { throw 'This version of CMake does not support the installed Visual Studio.' };" ^
    "$sha = [Security.Cryptography.SHA256]::Create();" ^
    "try { $key = ([BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($source + '\n' + $instance)))).Replace('-', '').Substring(0, 12) } finally { $sha.Dispose() };" ^
    "$build = Join-Path ([Environment]::GetFolderPath('LocalApplicationData')) ('MinimalAlarm\Build-x64-' + $key);" ^
    "& $cmake -S $source -B $build -G $generator -A x64 ('-DCMAKE_GENERATOR_INSTANCE=' + $instance);" ^
    "if ($LASTEXITCODE -ne 0) { throw 'CMake configuration failed.' };" ^
    "& $cmake --build $build --config Release --parallel;" ^
    "if ($LASTEXITCODE -ne 0) { throw 'The Release build failed.' };" ^
    "$exe = Join-Path $build 'Release\MinimalAlarm.exe';" ^
    "$desktop = [Environment]::GetFolderPath('DesktopDirectory');" ^
    "if (!$desktop -or !(Test-Path -LiteralPath $desktop -PathType Container)) { throw 'The Windows desktop folder was not found.' };" ^
    "$zip = Join-Path $desktop 'MinimalAlarm-Windows-x64.zip';" ^
    "$staged = Join-Path $desktop ('MinimalAlarm-Windows-x64-' + [guid]::NewGuid().ToString('N') + '.zip');" ^
    "try {" ^
    "    Compress-Archive -LiteralPath $exe -DestinationPath $staged -CompressionLevel Optimal;" ^
    "    if ([IO.File]::Exists($zip)) { [IO.File]::Replace($staged, $zip, [NullString]::Value) } else { [IO.File]::Move($staged, $zip) };" ^
    "} finally { if ([IO.File]::Exists($staged)) { Remove-Item -LiteralPath $staged } };" ^
    "Write-Host ('Created: ' + $zip);"
exit /b %errorlevel%
