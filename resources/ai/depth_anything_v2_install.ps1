param(
    [Parameter(Mandatory = $true)][string]$InstallRoot,
    [Parameter(Mandatory = $true)][string]$StatusFile,
    [Parameter(Mandatory = $true)][string]$WorkerScript
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$Utf8NoBom = [System.Text.UTF8Encoding]::new($false)
$InstallRoot = [System.IO.Path]::GetFullPath($InstallRoot)
$StatusFile = [System.IO.Path]::GetFullPath($StatusFile)
$WorkerScript = [System.IO.Path]::GetFullPath($WorkerScript)
$LogFile = Join-Path (Split-Path -Parent $InstallRoot) 'DepthAnythingV2.install.log'
$UvVersion = '0.13.14'
$UvUrl = 'https://github.com/astral-sh/uv/releases/download/0.13.14/uv-x86_64-pc-windows-msvc.zip'
$UvSha256 = '6590eab7ee7abf178b34ac8213e3b9ecff61c79c04a4f84cc381481cd0269113'
$PythonVersion = '3.12.16'
$TorchVersion = '2.15.0'
$TransformersVersion = '5.27.0'
$SafeTensorsVersion = '0.8.0'
$PillowVersion = '13.0.0'
$HubVersion = '2.7.0'
$NumpyVersion = '2.5.5'

function Write-Status([int]$Percent, [string]$Message) {
    $text = "$Percent`n$Message"
    [System.IO.File]::WriteAllText($StatusFile, $text, $Utf8NoBom)
}

function Write-Log([string]$Message) {
    $line = "[$([DateTime]::UtcNow.ToString('o'))] $Message"
    [Console]::Out.WriteLine($line)
}

function Invoke-NativeCommand([string]$Executable, [string[]]$Arguments) {
    $previousErrorActionPreference = $ErrorActionPreference
    $output = @()
    $result = 1
    try {
        $ErrorActionPreference = 'Continue'
        $output = @(& $Executable @Arguments 2>&1)
        $result = $LASTEXITCODE
    }
    finally {
        $ErrorActionPreference = $previousErrorActionPreference
    }

    return [pscustomobject]@{
        ExitCode = [int]$result
        Output = [string[]]@($output | ForEach-Object { [string]$_ })
    }
}

function Invoke-Uv([string[]]$Arguments) {
    Write-Log ("uv " + ($Arguments -join ' '))
    $result = Invoke-NativeCommand -Executable $script:UvPath -Arguments $Arguments
    foreach ($line in $result.Output) {
        Write-Log ([string]$line)
    }
    if ($result.ExitCode -ne 0) {
        throw "uv exited with code $($result.ExitCode) while running: uv $($Arguments -join ' ')"
    }
}

try {
    if (-not [Environment]::Is64BitOperatingSystem) {
        throw 'Depth Anything V2 installation currently requires 64-bit Windows.'
    }

    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $InstallRoot) | Out-Null
    New-Item -ItemType Directory -Force -Path $InstallRoot | Out-Null
    Write-Status 2 'Preparing the isolated Depth Anything V2 installation directory.'
    Write-Log 'Starting Depth Anything V2 Small installation.'

    foreach ($name in @('tools', '.venv', 'model')) {
        $target = Join-Path $InstallRoot $name
        if (Test-Path $target) {
            Remove-Item -LiteralPath $target -Recurse -Force
        }
    }
    $manifestPath = Join-Path $InstallRoot 'install_manifest.json'
    if (Test-Path $manifestPath) {
        Remove-Item -LiteralPath $manifestPath -Force
    }

    $toolsPath = Join-Path $InstallRoot 'tools'
    New-Item -ItemType Directory -Force -Path $toolsPath | Out-Null
    $zipPath = Join-Path $toolsPath 'uv.zip'
    $extractPath = Join-Path $toolsPath 'uv-extracted'

    Write-Status 5 'Downloading uv 0.13.14 (15.4 MB) and verifying its SHA-256 checksum.'
    Invoke-WebRequest -UseBasicParsing -Uri $UvUrl -OutFile $zipPath
    $actualUvHash = (Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($actualUvHash -ne $UvSha256) {
        throw "uv archive SHA-256 mismatch. Expected $UvSha256, received $actualUvHash."
    }

    Expand-Archive -LiteralPath $zipPath -DestinationPath $extractPath -Force
    $uvCandidate = Get-ChildItem -LiteralPath $extractPath -Filter 'uv.exe' -File -Recurse | Select-Object -First 1
    if (-not $uvCandidate) {
        throw 'The verified uv archive did not contain uv.exe.'
    }
    $script:UvPath = Join-Path $toolsPath 'uv.exe'
    Copy-Item -LiteralPath $uvCandidate.FullName -Destination $script:UvPath -Force
    Remove-Item -LiteralPath $zipPath -Force
    Remove-Item -LiteralPath $extractPath -Recurse -Force

    $pythonInstall = Join-Path $InstallRoot 'python'
    $venvPath = Join-Path $InstallRoot '.venv'
    $venvPython = Join-Path $venvPath 'Scripts\python.exe'
    $modelPath = Join-Path $InstallRoot 'model'
    $env:UV_PYTHON_INSTALL_DIR = $pythonInstall
    $env:UV_MANAGED_PYTHON = '1'
    $env:UV_CACHE_DIR = Join-Path $InstallRoot 'uv-cache'
    $env:UV_NO_PROGRESS = '1'
    $env:HF_HOME = Join-Path $InstallRoot 'hf-home'
    $env:HF_HUB_DISABLE_TELEMETRY = '1'
    $env:HF_HUB_DISABLE_PROGRESS_BARS = '1'
    $env:HF_HUB_DISABLE_XET = '1'

    Write-Status 14 "Installing private CPython $PythonVersion (no system Python required)."
    Invoke-Uv @('python', 'install', $PythonVersion, '--install-dir', $pythonInstall, '--no-bin')

    Write-Status 26 'Creating the private Depth Anything V2 virtual environment.'
    Invoke-Uv @('venv', '--python', $PythonVersion, $venvPath)

    Write-Status 36 'Installing pinned PyTorch and selecting a supported accelerator automatically.'
    Invoke-Uv @('pip', 'install', '--python', $venvPython, "torch==$TorchVersion", '--torch-backend=auto')

    Write-Status 65 'Installing pinned Transformers, SafeTensors, Pillow, Hugging Face Hub, and NumPy packages.'
    Invoke-Uv @('pip', 'install', '--python', $venvPython,
        "transformers==$TransformersVersion",
        "safetensors==$SafeTensorsVersion",
        "Pillow==$PillowVersion",
        "huggingface-hub==$HubVersion",
        "numpy==$NumpyVersion")

    $uvVersionResult = Invoke-NativeCommand -Executable $script:UvPath -Arguments @('--version')
    if ($uvVersionResult.ExitCode -ne 0) {
        throw 'Could not read the installed uv version.'
    }
    $env:TRI_PLAYER_UV_VERSION = ($uvVersionResult.Output -join ' ').Trim()
    if ($env:TRI_PLAYER_UV_VERSION -notmatch ('^uv\s+' + [regex]::Escape($UvVersion) + '(?:\s|$)')) {
        throw "Unexpected uv version: $env:TRI_PLAYER_UV_VERSION"
    }

    Write-Status 70 'Checking the isolated Python package environment.'
    Invoke-Uv @('pip', 'check', '--python', $venvPython)

    Write-Status 72 'Recording the resolved package versions for this isolated environment.'
    $freezeResult = Invoke-NativeCommand -Executable $script:UvPath -Arguments @('pip', 'freeze', '--python', $venvPython)
    if ($freezeResult.ExitCode -ne 0) {
        throw 'Could not record the installed Python dependency versions.'
    }
    [System.IO.File]::WriteAllLines((Join-Path $InstallRoot 'requirements.lock'), [string[]]$freezeResult.Output, $Utf8NoBom)

    Copy-Item -LiteralPath $WorkerScript -Destination (Join-Path $InstallRoot 'depth_anything_v2_worker.py') -Force
    New-Item -ItemType Directory -Force -Path $modelPath | Out-Null

    Write-Status 78 'Downloading the official 99.2 MB Depth Anything V2 Small checkpoint and verifying its hash.'
    $workerPath = Join-Path $InstallRoot 'depth_anything_v2_worker.py'
    $workerArguments = @(
        $workerPath,
        '--install-and-test',
        '--model-dir', $modelPath,
        '--manifest-path', $manifestPath,
        '--requirements-lock', (Join-Path $InstallRoot 'requirements.lock')
    )
    $workerRun = Invoke-NativeCommand -Executable $venvPython -Arguments $workerArguments
    foreach ($line in $workerRun.Output) {
        Write-Log ([string]$line)
    }
    if ($workerRun.ExitCode -ne 0) {
        throw "Depth Anything V2 model download or inference smoke test failed with exit code $($workerRun.ExitCode)."
    }

    if (-not (Test-Path $manifestPath)) {
        throw 'The inference test did not create the expected installation manifest.'
    }

    Write-Status 100 'Depth Anything V2 Small is installed, verified, and passed its inference test.'
    Write-Log 'Installation completed successfully.'
    exit 0
}
catch {
    $message = $_.Exception.Message
    Write-Log ("ERROR: " + $message)
    try {
        Write-Status -1 ("Installation failed: " + $message)
    }
    catch {
    }
    exit 1
}
