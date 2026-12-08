# FROST Console launcher (desktop shortcut "FROST Console").
# Starts the Console server if it is not running (it attaches to the board on USB by itself), then opens it.
$ErrorActionPreference = "SilentlyContinue"
$dash = $PSScriptRoot
$repo = Resolve-Path (Join-Path $dash "..\..")
$python = "C:\Espressif\tools\python\v6.0.2\venv\Scripts\python.exe"
$url = "http://127.0.0.1:8765"

function Test-Console {
    $c = New-Object System.Net.Sockets.TcpClient
    try { $c.Connect("127.0.0.1", 8765); $true } catch { $false } finally { $c.Close() }
}

if (-not (Test-Console)) {
    $out = Join-Path $dash "out"
    New-Item -ItemType Directory -Force $out | Out-Null
    Start-Process -FilePath $python -ArgumentList @("tools\dashboard\server.py", "--monitor") -WorkingDirectory $repo `
        -WindowStyle Hidden -RedirectStandardOutput (Join-Path $out "server.log") -RedirectStandardError (Join-Path $out "server.err.log")
    for ($i = 0; $i -lt 40 -and -not (Test-Console); $i++) { Start-Sleep -Milliseconds 500 }
}
Start-Process $url
