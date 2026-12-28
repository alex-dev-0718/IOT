# Stops the simulated devices, the manager and broadcast server 2 (php -S :8081).
# XAMPP Apache/MySQL are left running. -ResetData empties the iot tables and deletes the device executables.
param(
	[switch]$ResetData,
	[string]$Xampp = 'C:\xampp'
)
$root = Split-Path $PSScriptRoot -Parent

$targets = Get-CimInstance Win32_Process | Where-Object {
	($_.Name -eq 'iot_client.exe' -and $_.ExecutablePath -like "$root\*") -or
	($_.Name -eq 'IOT Manager.exe' -and $_.ExecutablePath -like "$root\*") -or
	($_.Name -eq 'php.exe' -and $_.CommandLine -like '*127.0.0.1:8081*')
}
foreach ($p in $targets) {
	Write-Host "Stopping $($p.Name) (PID $($p.ProcessId))"
	Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue
}

if ($ResetData) {
	Start-Sleep 1   # let the stopped executables release their files
	& (Join-Path $Xampp 'mysql\bin\mysql.exe') -u iot -piot_password -h 127.0.0.1 iot -e "DELETE FROM commands; DELETE FROM firmwares; DELETE FROM devices;" 2>$null
	Remove-Item -Recurse -Force (Join-Path $PSScriptRoot 'devices') -ErrorAction SilentlyContinue
	Write-Host 'Server data reset and device executables deleted.'
}
