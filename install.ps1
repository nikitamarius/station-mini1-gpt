$ErrorActionPreference = "Stop"
$Dir = Split-Path -Parent $MyInvocation.MyCommand.Path
$Py = Get-Command python -ErrorAction SilentlyContinue
if (-not $Py) { $Py = Get-Command py -ErrorAction SilentlyContinue }
if (-not $Py) {
    Write-Host "ERROR: Python 3 не найден. Установите Python 3 с https://www.python.org/downloads/ (отметьте 'Add python.exe to PATH')." -ForegroundColor Red
    exit 1
}
& $Py.Source "$Dir\install.py" @args
