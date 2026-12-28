# One-time setup of the local test environment (uses the existing XAMPP in C:\xampp).
#  - creates the MySQL database/user expected by server.php defaults (iot / iot_password)
#  - publishes "IOT Server" in Apache as http(s)://localhost/iot/server.php (junction, edits are live)
#  - creates a sample firmware image for upgrade tests
param(
	[string]$Xampp = 'C:\xampp',
	[string]$MySqlRootPassword = ''
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$mysql = Join-Path $Xampp 'mysql\bin\mysql.exe'

if (-not (Get-NetTCPConnection -LocalPort 3306 -State Listen -ErrorAction SilentlyContinue)) {
	Write-Host 'Starting XAMPP MySQL...'
	Start-Process (Join-Path $Xampp 'mysql_start.bat') -WorkingDirectory $Xampp -WindowStyle Minimized
	Start-Sleep 6
}

Write-Host 'Creating database iot and user iot ...'
$sql = "CREATE DATABASE IF NOT EXISTS iot CHARACTER SET utf8mb4;" +
	   "CREATE USER IF NOT EXISTS 'iot'@'localhost' IDENTIFIED BY 'iot_password';" +
	   "CREATE USER IF NOT EXISTS 'iot'@'127.0.0.1' IDENTIFIED BY 'iot_password';" +
	   "GRANT ALL ON iot.* TO 'iot'@'localhost'; GRANT ALL ON iot.* TO 'iot'@'127.0.0.1'; FLUSH PRIVILEGES;"
$auth = @('-u', 'root', '-h', '127.0.0.1')
if ($MySqlRootPassword) { $auth += "-p$MySqlRootPassword" }
& $mysql @auth -e $sql
if ($LASTEXITCODE -ne 0) { throw 'MySQL setup failed (wrong root password?)' }

$link = Join-Path $Xampp 'htdocs\iot'
if (-not (Test-Path $link)) {
	New-Item -ItemType Junction -Path $link -Target (Join-Path $root 'IOT Server') | Out-Null
	Write-Host "Published $link -> $(Join-Path $root 'IOT Server')"
}

& (Join-Path $PSScriptRoot 'New-TestFirmware.ps1') -Version '2.0.0' -SizeKB 512
& (Join-Path $PSScriptRoot 'New-TestFirmware.ps1') -Version '3.0.0' -SizeKB 2048

Write-Host ''
Write-Host 'Ping http :' (Invoke-RestMethod 'http://localhost/iot/server.php?action=ping' | ConvertTo-Json -Compress)
Write-Host 'Setup complete. Next: build the solution (x64), then run .\Start-TestEnv.ps1'
