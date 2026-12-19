# Builds build\VoicePause.exe. Needs MinGW-w64:
#   winget install BrechtSanders.WinLibs.POSIX.UCRT
$ErrorActionPreference = 'Stop'

if (-not (Get-Command g++ -ErrorAction SilentlyContinue)) {
    # A terminal opened before the install does not have the new PATH yet.
    $env:Path += ';' + [Environment]::GetEnvironmentVariable('Path', 'User')
}

Push-Location $PSScriptRoot
try {
    New-Item -ItemType Directory -Force build | Out-Null
    # Run inside src with relative paths: windres mishandles paths with spaces.
    Push-Location src
    try {
        windres app.rc -O coff -o ../build/app.res
        if ($LASTEXITCODE) { throw 'windres failed' }
        # GCC links its own default-manifest.o, which clashes with app.manifest.
        # An empty one, found first through -B, stops that.
        Set-Content ../build/empty.c '' -Encoding ascii
        gcc -c ../build/empty.c -o ../build/default-manifest.o
        if ($LASTEXITCODE) { throw 'gcc failed' }
        g++ -std=c++17 -O2 -s -Wall -Wextra -municode -mwindows -static '-B../build/' main.cpp ../build/app.res `
            -o ../build/VoicePause.exe -lgdiplus -lole32 -luuid -lcomctl32 -ldwmapi -lshell32 -ladvapi32 -lavrt
        if ($LASTEXITCODE) { throw 'g++ failed (if VoicePause is running, exit it from the tray first)' }
    } finally { Pop-Location }
    Remove-Item build\app.res, build\empty.c, build\default-manifest.o
    Get-Item build\VoicePause.exe
} finally { Pop-Location }
