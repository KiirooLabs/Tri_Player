[CmdletBinding()]
param(
    [string]$ReleaseDirectory = 'release',
    [string]$MakensisPath,
    [switch]$AllowTestPackage
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$repoRoot = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$releaseRoot = if ([System.IO.Path]::IsPathRooted($ReleaseDirectory)) {
    [System.IO.Path]::GetFullPath($ReleaseDirectory)
}
else {
    [System.IO.Path]::GetFullPath((Join-Path $repoRoot $ReleaseDirectory))
}
$manifestPath = Join-Path $releaseRoot 'release-manifest.json'
$installerDirectory = Join-Path $repoRoot 'installer'
$scriptPath = Join-Path $installerDirectory 'Tri_Player_Setup.nsi'
$helperPath = Join-Path $installerDirectory 'setup-payload.ps1'
$configPath = Join-Path $repoRoot 'tools\release-config.json'
$outputPath = Join-Path $releaseRoot 'Tri_Player_Setup_x64.exe'
$generatedInclude = Join-Path $installerDirectory '_generated-build.nsh'

foreach ($requiredPath in @($manifestPath, $scriptPath, $helperPath, $configPath)) {
    if (-not (Test-Path -LiteralPath $requiredPath -PathType Leaf)) {
        throw "Required installer input is missing: $requiredPath"
    }
}

$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
$config = Get-Content -LiteralPath $configPath -Raw | ConvertFrom-Json

if ($manifest.schema_version -ne 1 -or $manifest.architecture -ne 'x64') {
    throw 'The release manifest schema or architecture is not supported by this installer.'
}
if (-not $manifest.release_ready -and -not $AllowTestPackage) {
    throw 'This manifest is not marked release_ready. Use -AllowTestPackage only for local installer testing.'
}
if ($manifest.app_version -notmatch '^[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?(\+[0-9A-Za-z.-]+)?$') {
    throw 'The release manifest contains an invalid application version.'
}
if ($manifest.app_tag -notmatch '^v[0-9]+\.[0-9]+\.[0-9]+([-.+][0-9A-Za-z.-]+)?$') {
    throw 'The release manifest contains an invalid GitHub release tag.'
}
if ([string]$manifest.app_tag -ne ('v' + [string]$manifest.app_version)) {
    throw 'The release tag must exactly match the configured application version with a v prefix.'
}
if ($manifest.channel -notin @('beta', 'stable')) {
    throw 'The release manifest must identify a beta or stable channel.'
}
if (-not $manifest.vc_runtime_min_version -or $manifest.vc_runtime_min_version -notmatch '^14\.[0-9]+\.[0-9]+(\.[0-9]+)?$') {
    throw 'The release manifest does not contain a valid minimum Visual C++ runtime version. Re-run package-release.ps1 with the updated packaging script.'
}
if ($manifest.core_asset_name -ne 'Tri_Player_Core_Windows_x64.zip') {
    throw 'The release manifest references an unexpected core package name.'
}
if ($manifest.core_asset_size -lt 1 -or $manifest.core_asset_size -gt 500MB) {
    throw 'The core package size in the release manifest is invalid.'
}
if ($manifest.core_asset_sha256 -notmatch '^[A-Fa-f0-9]{64}$') {
    throw 'The core package SHA-256 in the release manifest is invalid.'
}
if ($manifest.mpv_source_repository -ne $config.mpv.source_repository -or
    $manifest.mpv_source_tag -ne $config.mpv.source_tag -or
    $manifest.mpv_source_asset_name -ne $config.mpv.runtime_asset_name -or
    $manifest.mpv_source_asset_sha256 -ne $config.mpv.runtime_sha256) {
    throw 'The release manifest libmpv pin does not match tools/release-config.json.'
}
if ($manifest.mpv_source_repository -ne 'ben-ic/libmpv-win64' -or
    $manifest.mpv_source_asset_name -ne 'mpv-2.dll' -or
    $manifest.mpv_source_asset_sha256 -notmatch '^[A-Fa-f0-9]{64}$') {
    throw 'The release manifest references an unsupported libmpv asset.'
}

$corePath = Join-Path $releaseRoot $manifest.core_asset_name
if (-not (Test-Path -LiteralPath $corePath -PathType Leaf)) {
    throw "The core release asset is missing: $corePath"
}
$coreItem = Get-Item -LiteralPath $corePath
if ($coreItem.Length -ne [long]$manifest.core_asset_size) {
    throw 'The core ZIP size no longer matches release-manifest.json. Re-run package-release.ps1.'
}
$coreHash = (Get-FileHash -LiteralPath $corePath -Algorithm SHA256).Hash.ToLowerInvariant()
if ($coreHash -ne $manifest.core_asset_sha256.ToLowerInvariant()) {
    throw 'The core ZIP SHA-256 no longer matches release-manifest.json. Re-run package-release.ps1.'
}

if (-not $MakensisPath) {
    $command = Get-Command 'makensis.exe' -ErrorAction SilentlyContinue
    if ($command) {
        $MakensisPath = $command.Source
    }
    else {
        $candidates = @()
        if (${env:ProgramFiles(x86)}) { $candidates += (Join-Path ${env:ProgramFiles(x86)} 'NSIS\makensis.exe') }
        if ($env:ProgramFiles) { $candidates += (Join-Path $env:ProgramFiles 'NSIS\makensis.exe') }
        $MakensisPath = $candidates | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    }
}
if (-not $MakensisPath -or -not (Test-Path -LiteralPath $MakensisPath -PathType Leaf)) {
    throw 'makensis.exe was not found. Install NSIS 3.13 and either add makensis.exe to PATH or pass -MakensisPath.'
}
$MakensisPath = (Resolve-Path -LiteralPath $MakensisPath).Path

$versionCore = ($manifest.app_version -split '[+-]', 2)[0]
$appFileVersion = "$versionCore.0"

function ConvertTo-NsisString {
    param([string]$Value)
    if ($Value.Contains("`r") -or $Value.Contains("`n")) {
        throw 'A value supplied to the NSIS build configuration contains a newline.'
    }
    return $Value.Replace('$', '$$').Replace('"', '$\"')
}

$buildValues = [ordered]@{
    PROJECT_ROOT = $repoRoot
    SETUP_OUTPUT = $outputPath
    APP_VERSION = [string]$manifest.app_version
    APP_FILE_VERSION = $appFileVersion
    APP_TAG = [string]$manifest.app_tag
    APP_CHANNEL = [string]$manifest.channel
    VC_MIN_VERSION = [string]$manifest.vc_runtime_min_version
    CORE_ASSET_NAME = [string]$manifest.core_asset_name
    CORE_ASSET_SIZE = [string]$manifest.core_asset_size
    CORE_ASSET_SHA256 = [string]$manifest.core_asset_sha256.ToLowerInvariant()
    MPV_TAG = [string]$manifest.mpv_source_tag
    MPV_ASSET_NAME = [string]$manifest.mpv_source_asset_name
    MPV_SHA256 = [string]$manifest.mpv_source_asset_sha256.ToLowerInvariant()
}

$includeLines = foreach ($entry in $buildValues.GetEnumerator()) {
    '!define {0} "{1}"' -f $entry.Key, (ConvertTo-NsisString ([string]$entry.Value))
}

if (Test-Path -LiteralPath $generatedInclude) {
    throw "A stale generated NSIS include already exists: $generatedInclude. Remove it before building the installer."
}

[System.IO.File]::WriteAllText(
    $generatedInclude,
    (($includeLines -join [Environment]::NewLine) + [Environment]::NewLine),
    [System.Text.UTF8Encoding]::new($false)
)

try {
    Push-Location $installerDirectory
    try {
        & $MakensisPath '/V3' 'Tri_Player_Setup.nsi'
        if ($LASTEXITCODE -ne 0) {
            throw "NSIS compilation failed with exit code $LASTEXITCODE."
        }
    }
    finally {
        Pop-Location
    }
}
finally {
    if (Test-Path -LiteralPath $generatedInclude) {
        Remove-Item -LiteralPath $generatedInclude -Force
    }
}

if (-not (Test-Path -LiteralPath $outputPath -PathType Leaf)) {
    throw "NSIS completed without producing the expected setup executable: $outputPath"
}

$setupItem = Get-Item -LiteralPath $outputPath
$setupHash = (Get-FileHash -LiteralPath $outputPath -Algorithm SHA256).Hash.ToLowerInvariant()
$manifest | Add-Member -NotePropertyName setup_asset_name -NotePropertyValue 'Tri_Player_Setup_x64.exe' -Force
$manifest | Add-Member -NotePropertyName setup_asset_size -NotePropertyValue ([long]$setupItem.Length) -Force
$manifest | Add-Member -NotePropertyName setup_asset_sha256 -NotePropertyValue $setupHash -Force
$manifest | Add-Member -NotePropertyName setup_release_ready -NotePropertyValue ([bool]$manifest.release_ready) -Force

$manifestJson = ($manifest | ConvertTo-Json -Depth 8) + [Environment]::NewLine
[System.IO.File]::WriteAllText(
    $manifestPath,
    $manifestJson,
    [System.Text.UTF8Encoding]::new($false)
)

Write-Host "Created installer: $outputPath"
Write-Host "Installer size: $($setupItem.Length) bytes"
Write-Host "Installer SHA-256: $setupHash"
Write-Host "Updated release manifest: $manifestPath"
if (-not $manifest.release_ready) {
    Write-Warning 'This is a local test installer. Its embedded release tag must exist on GitHub before online installation can succeed.'
}
