# ESP-IDF environment bootstrap - dot-source AFTER setting process execution policy
$env:IDF_PATH = "C:\Espressif\frameworks\esp-idf-v5.4.1"
$env:IDF_TOOLS_PATH = "C:\Espressif"
$env:IDF_PYTHON_ENV_PATH = "C:\Espressif\python_env\idf5.4_py3.12_env"
$exports = & "$env:IDF_PYTHON_ENV_PATH\Scripts\python.exe" "$env:IDF_PATH\tools\activate.py" --export --shell powershell 2>$null
. ([scriptblock]::Create(($exports -join "`n")))
