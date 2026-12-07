# Обновление прошивки по Wi-Fi.
#   .\ota.ps1 -Ip 192.168.1.50 -Key 123456
# IP и ключ панели показаны на её экране (и на странице http://<IP>/).
param([Parameter(Mandatory)][string]$Ip, [Parameter(Mandatory)][string]$Key,
      [string]$Bin = "$PSScriptRoot\build\homi_fw.bin")

if (-not (Test-Path $Bin)) { Write-Error "Нет $Bin — сначала .\build.ps1"; exit 1 }
Write-Host ("Отправка {0:N0} КБ на {1}..." -f ((Get-Item $Bin).Length / 1KB), $Ip)
curl.exe --fail --silent --show-error --max-time 120 -H "X-Homi-Key: $Key" --data-binary "@$Bin" "http://$Ip/ota"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Write-Host "Ждём перезагрузку..."
Start-Sleep 15
curl.exe --silent --max-time 5 "http://$Ip/status"
