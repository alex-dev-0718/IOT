# Creates a random firmware image (TestEnv\firmware\firmware_<version>.bin) for upgrade tests.
param(
	[string]$Version = '2.0.0',
	[int]$SizeKB = 512
)
$dir = Join-Path $PSScriptRoot 'firmware'
New-Item -ItemType Directory -Force $dir | Out-Null
$path = Join-Path $dir "firmware_$Version.bin"
$bytes = New-Object byte[] ($SizeKB * 1024)
[System.Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($bytes)
[System.IO.File]::WriteAllBytes($path, $bytes)
Write-Host "Created $path ($SizeKB KB)"
