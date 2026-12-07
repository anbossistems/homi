# Сборка / прошивка / монитор прошивки Хоми.
#   .\build.ps1            — собрать
#   .\build.ps1 flash      — собрать и прошить по USB (COM4)
#   .\build.ps1 monitor    — смотреть лог по USB (плата перезагрузится)
param([string]$Action = 'build', [string]$Port = 'COM4')

$ErrorActionPreference = 'Stop'
# Папка с esp-idf и idf-tools: переменная HOMI_IDF_WORK или путь по умолчанию на ПК автора.
$work = if ($env:HOMI_IDF_WORK) { $env:HOMI_IDF_WORK } else { "$env:USERPROFILE\Documents\Codex\2026-11-28\rfe\work" }
$env:IDF_PATH = "$work\esp-idf"
$env:IDF_TOOLS_PATH = "$work\idf-tools"
$env:PYTHONIOENCODING = 'utf-8'
# export.ps1 ищет «python» в PATH — подставляем Python из окружения ESP-IDF.
$env:IDF_PYTHON_ENV_PATH = "$work\idf-tools\python_env\idf5.5_py3.12_env"
$env:PATH = "$env:IDF_PYTHON_ENV_PATH\Scripts;$env:PATH"
. "$env:IDF_PATH\export.ps1" | Out-Null

Set-Location $PSScriptRoot
switch ($Action) {
    'build'   { idf.py build }
    'flash'   { idf.py -p $Port -b 921600 build flash }
    'monitor' { idf.py -p $Port monitor }
    default   { idf.py $Action }
}
exit $LASTEXITCODE
