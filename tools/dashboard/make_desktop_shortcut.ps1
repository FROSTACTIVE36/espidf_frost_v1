# Creates the "FROST Console" icon on the desktop. Run once: powershell -ExecutionPolicy Bypass -File tools\dashboard\make_desktop_shortcut.ps1
$dash = $PSScriptRoot
$desktop = [Environment]::GetFolderPath("Desktop")
$ws = New-Object -ComObject WScript.Shell
$lnk = $ws.CreateShortcut((Join-Path $desktop "FROST Console.lnk"))
$lnk.TargetPath = "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe"
$lnk.Arguments = "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File `"$(Join-Path $dash 'start_console.ps1')`""
$lnk.WorkingDirectory = $dash
$lnk.IconLocation = (Join-Path $dash "frost_console.ico")
$lnk.WindowStyle = 7
$lnk.Description = "Start the FROST Console and connect to the board"
$lnk.Save()
Write-Output "Shortcut: $(Join-Path $desktop 'FROST Console.lnk')"
