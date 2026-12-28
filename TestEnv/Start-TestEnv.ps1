# Starts a complete local test setup:
#   server 1 : XAMPP Apache  -> http://localhost/iot/server.php  and https://localhost/iot/server.php
#   server 2 : php -S        -> http://127.0.0.1:8081/server.php  (same MySQL DB)
#   N simulated devices (each in its own console window; one executable per device - the device
#   keeps all its data inside its own copy of iot_client.exe, created once with --clone)
#   the MFC manager
param(
	[int]$Devices = 3,
	[ValidateSet('Debug', 'Release')][string]$Configuration = 'Debug',
	[string]$Xampp = 'C:\xampp',
	[switch]$NoManager
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$php = Join-Path $Xampp 'php\php.exe'
$client = Join-Path $root "x64\$Configuration\iot_client.exe"
$manager = Join-Path $root "x64\$Configuration\IOT Manager.exe"

function Test-Port([int]$port) { [bool](Get-NetTCPConnection -LocalPort $port -State Listen -ErrorAction SilentlyContinue) }

foreach ($exe in $client, $manager) {
	if (-not (Test-Path $exe)) { throw "Missing $exe - build the solution ($Configuration|x64) first." }
}

# MySQL + Apache from XAMPP
if (-not (Test-Port 3306)) {
	Write-Host 'Starting XAMPP MySQL...'
	Start-Process (Join-Path $Xampp 'mysql_start.bat') -WorkingDirectory $Xampp -WindowStyle Minimized
	Start-Sleep 6
}
if (-not (Test-Port 80)) {
	Write-Host 'Starting XAMPP Apache...'
	Start-Process (Join-Path $Xampp 'apache_start.bat') -WorkingDirectory $Xampp -WindowStyle Minimized
	Start-Sleep 4
}

# Second broadcast server (built-in PHP web server) on the same database
if (-not (Test-Port 8081)) {
	Write-Host 'Starting broadcast server 2 on http://127.0.0.1:8081 ...'
	$env:IOT_SERVER_NAME = 'server-2 (php -S :8081)'
	Start-Process $php -ArgumentList '-S', '127.0.0.1:8081', '-t', "`"$(Join-Path $root 'IOT Server')`"" -WindowStyle Minimized
	Remove-Item Env:IOT_SERVER_NAME
	Start-Sleep 2
}

foreach ($url in 'http://localhost/iot/server.php', 'http://127.0.0.1:8081/server.php') {
	try {
		$r = Invoke-RestMethod "$url`?action=ping" -TimeoutSec 5
		Write-Host ("  OK  {0}  -> server '{1}'" -f $url, $r.server) -ForegroundColor Green
	} catch {
		Write-Host "  FAIL $url : $($_.Exception.Message)" -ForegroundColor Red
	}
}

# Simulated devices:
#   1st, 4th, ... : no server given -> fully automatic discovery (known servers / network scan)
#   2nd, 5th, ... : prefer server 2, automatic fallback
#   3rd, 6th, ... : prefer HTTPS on Apache (XAMPP self-signed certificate -> --insecure)
$lists = @(
	@{ servers = ''; extra = '' },
	@{ servers = 'http://127.0.0.1:8081/server.php'; extra = '' },
	@{ servers = 'https://localhost/iot/server.php'; extra = '--insecure' }
)
$devRoot = Join-Path $PSScriptRoot 'devices'
for ($i = 1; $i -le $Devices; $i++) {
	$dir = Join-Path $devRoot "device$i"
	New-Item -ItemType Directory -Force $dir | Out-Null
	$exe = Join-Path $dir 'iot_client.exe'
	if (-not (Test-Path $exe)) { & $client --clone $exe | Out-Null }   # new device = fresh copy of the program
	$cfg = $lists[($i - 1) % $lists.Count]
	$argLine = "--tag `"Test device $i`" --key CHANGE_ME_DEVICE_KEY $($cfg.extra)"
	if ($cfg.servers) { $argLine = "--server `"$($cfg.servers)`" " + $argLine }
	Start-Process $exe -ArgumentList $argLine -WorkingDirectory $dir
	Write-Host ("Started device $i ({0})" -f $(if ($cfg.servers) { "prefers $($cfg.servers)" } else { 'automatic discovery' }))
}

if (-not $NoManager) {
	Start-Process $manager
	Write-Host 'Started IOT Manager.'
}
Write-Host ''
Write-Host 'Test firmware images:' (Join-Path $PSScriptRoot 'firmware')
Write-Host 'Stop everything with .\Stop-TestEnv.ps1   (add -ResetData to wipe devices/firmwares)'
