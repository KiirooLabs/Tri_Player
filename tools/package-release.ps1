[CmdletBinding()]
param(
    [string]$BuildDirectory = "build",
    [string]$OutputDirectory = "release",
    [string]$Configuration = "Release",
    [switch]$AllowDirtyWorkingTree,
    [switch]$KeepStaging
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$repoRoot = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))

function Resolve-ProjectPath {
    param([string]$Path)

    if ([System.IO.Path]::IsPathRooted($Path)) {
        return [System.IO.Path]::GetFullPath($Path)
    }

    return [System.IO.Path]::GetFullPath((Join-Path $repoRoot $Path))
}

function Get-CMakeCacheValue {
    param(
        [string[]]$Lines,
        [string]$Name
    )

    $pattern = "^" + [regex]::Escape($Name) + ":[^=]*=(.*)$"
    foreach ($line in $Lines) {
        if ($line -match $pattern) {
            return $Matches[1].Trim()
        }
    }

    return $null
}

function Get-Sha256 {
    param([string]$Path)

    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Assert-Hash {
    param(
        [string]$Path,
        [string]$Expected,
        [string]$Description
    )

    $actual = Get-Sha256 $Path
    if ($actual -ne $Expected.ToLowerInvariant()) {
        throw "$Description has an unexpected SHA-256. Expected $Expected; found $actual."
    }
}

function Assert-PeX64 {
    param(
        [string]$Path,
        [string]$Description
    )

    $stream = [System.IO.File]::OpenRead($Path)
    $reader = [System.IO.BinaryReader]::new($stream)
    try {
        if ($reader.ReadUInt16() -ne 0x5A4D) {
            throw "$Description is not a valid Windows PE file: $Path"
        }

        $stream.Position = 0x3C
        $peOffset = $reader.ReadInt32()
        if ($peOffset -lt 64 -or $peOffset -gt ($stream.Length - 6)) {
            throw "$Description has an invalid PE header: $Path"
        }

        $stream.Position = $peOffset
        if ($reader.ReadUInt32() -ne 0x00004550) {
            throw "$Description has an invalid PE signature: $Path"
        }

        $machine = $reader.ReadUInt16()
        if ($machine -ne 0x8664) {
            throw "$Description is not Windows x64 (PE machine 0x$('{0:X4}' -f $machine)): $Path"
        }
    }
    finally {
        $reader.Dispose()
        $stream.Dispose()
    }
}

function Copy-DirectoryContents {
    param(
        [string]$SourceDirectory,
        [string]$DestinationDirectory
    )

    if (-not (Test-Path -LiteralPath $SourceDirectory -PathType Container)) {
        throw "Required directory is missing: $SourceDirectory"
    }

    New-Item -ItemType Directory -Path $DestinationDirectory -Force | Out-Null
    foreach ($item in Get-ChildItem -LiteralPath $SourceDirectory -Force) {
        Copy-Item -LiteralPath $item.FullName -Destination $DestinationDirectory -Recurse -Force
    }
}

function New-DeterministicZip {
    param(
        [string]$SourceDirectory,
        [string]$DestinationPath
    )

    Add-Type -AssemblyName System.IO.Compression

    $zipStream = [System.IO.File]::Open(
        $DestinationPath,
        [System.IO.FileMode]::CreateNew,
        [System.IO.FileAccess]::ReadWrite,
        [System.IO.FileShare]::None
    )
    $archive = [System.IO.Compression.ZipArchive]::new(
        $zipStream,
        [System.IO.Compression.ZipArchiveMode]::Create,
        $false
    )

    try {
        $files = @(Get-ChildItem -LiteralPath $SourceDirectory -File -Recurse | Sort-Object FullName)
        foreach ($file in $files) {
            $relativePath = $file.FullName.Substring($SourceDirectory.Length).TrimStart([char[]]@([char]'\', [char]'/'))
            $entryName = $relativePath.Replace('\', '/')
            $entry = $archive.CreateEntry(
                $entryName,
                [System.IO.Compression.CompressionLevel]::Optimal
            )
            $entry.LastWriteTime = [System.DateTimeOffset]::new(
                1980, 1, 1, 0, 0, 0, [System.TimeSpan]::Zero
            )

            $inputStream = [System.IO.File]::OpenRead($file.FullName)
            $entryStream = $entry.Open()
            try {
                $inputStream.CopyTo($entryStream)
            }
            finally {
                $entryStream.Dispose()
                $inputStream.Dispose()
            }
        }
    }
    finally {
        $archive.Dispose()
        $zipStream.Dispose()
    }
}

$buildRoot = Resolve-ProjectPath $BuildDirectory
$outputRoot = Resolve-ProjectPath $OutputDirectory
$cachePath = Join-Path $buildRoot "CMakeCache.txt"
$configPath = Join-Path $repoRoot "tools\release-config.json"

if (-not (Test-Path -LiteralPath $cachePath -PathType Leaf)) {
    throw "CMake cache not found: $cachePath. Configure the project before packaging."
}
if (-not (Test-Path -LiteralPath $configPath -PathType Leaf)) {
    throw "Release configuration is missing: $configPath"
}

$cacheLines = Get-Content -LiteralPath $cachePath
$cacheSource = Get-CMakeCacheValue $cacheLines "CMAKE_HOME_DIRECTORY"
if (-not $cacheSource -or ([System.IO.Path]::GetFullPath($cacheSource) -ne $repoRoot)) {
    throw "The selected build directory was not configured from this Tri_Player source tree."
}

$version = Get-CMakeCacheValue $cacheLines "TRI_PLAYER_VERSION"
$channel = Get-CMakeCacheValue $cacheLines "TRI_PLAYER_CHANNEL"
$releaseTag = Get-CMakeCacheValue $cacheLines "TRI_PLAYER_RELEASE_TAG"
$libmpvEnabled = Get-CMakeCacheValue $cacheLines "TRI_PLAYER_ENABLE_LIBMPV"
$vcToolsetVersion = Get-CMakeCacheValue $cacheLines "CMAKE_VS_PLATFORM_TOOLSET_VERSION"
if (-not $vcToolsetVersion -or $vcToolsetVersion -notmatch '^14\.[0-9]+\.[0-9]+(\.[0-9]+)?$') {
    $compilerVersion = Get-CMakeCacheValue $cacheLines "CMAKE_CXX_COMPILER_VERSION"
    if ($compilerVersion -match '^19\.([0-9]+)\.([0-9]+)(\.[0-9]+)?$') {
        $vcToolsetVersion = "14.$($Matches[1]).$($Matches[2])$($Matches[3])"
    }
}
if (-not $vcToolsetVersion -or $vcToolsetVersion -notmatch '^14\.[0-9]+\.[0-9]+(\.[0-9]+)?$') {
    $compilerInfoDirectory = Join-Path $buildRoot "CMakeFiles"
    $compilerInfoFiles = @()
    if (Test-Path -LiteralPath $compilerInfoDirectory -PathType Container) {
        $compilerInfoFiles = @(Get-ChildItem -LiteralPath $compilerInfoDirectory -Filter "CMakeCXXCompiler.cmake" -File -Recurse -ErrorAction SilentlyContinue)
    }

    foreach ($compilerInfoFile in $compilerInfoFiles) {
        $compilerInfoText = Get-Content -LiteralPath $compilerInfoFile.FullName -Raw
        $compilerIdMatch = [regex]::Match($compilerInfoText, '(?m)^\s*set\(CMAKE_CXX_COMPILER_ID\s+"([^"]+)"\s*\)')
        $compilerVersionMatch = [regex]::Match($compilerInfoText, '(?m)^\s*set\(CMAKE_CXX_COMPILER_VERSION\s+"([^"]+)"\s*\)')
        if ($compilerIdMatch.Success -and $compilerIdMatch.Groups[1].Value -eq "MSVC" -and $compilerVersionMatch.Success) {
            $compilerVersion = $compilerVersionMatch.Groups[1].Value
            if ($compilerVersion -match '^19\.([0-9]+)\.([0-9]+)(\.[0-9]+)?$') {
                $vcToolsetVersion = "14.$($Matches[1]).$($Matches[2])$($Matches[3])"
                break
            }
        }
    }
}
if (-not $vcToolsetVersion -or $vcToolsetVersion -notmatch '^14\.[0-9]+\.[0-9]+(\.[0-9]+)?$') {
    throw "Could not determine the minimum Visual C++ v14 runtime version from the CMake cache or generated MSVC compiler metadata. CMAKE_VS_PLATFORM_TOOLSET_VERSION='$vcToolsetVersion'."
}
$mpvRuntimePath = Get-CMakeCacheValue $cacheLines "MPV_RUNTIME_DLL"
$mpvLibraryPath = Get-CMakeCacheValue $cacheLines "MPV_LIBRARY"

if (-not $version -or $version -notmatch '^[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?(\+[0-9A-Za-z.-]+)?$') {
    throw "The configured application version is missing or invalid: '$version'."
}
if ($channel -notin @("beta", "stable")) {
    throw "Release packaging requires TRI_PLAYER_CHANNEL=beta or stable; found '$channel'."
}
if (-not $releaseTag -or $releaseTag -notmatch '^v[0-9]+\.[0-9]+\.[0-9]+([-.+][0-9A-Za-z.-]+)?$') {
    throw "Set TRI_PLAYER_RELEASE_TAG to the exact versioned GitHub tag before packaging."
}
if ($libmpvEnabled -ne "ON") {
    throw "Release packaging requires TRI_PLAYER_ENABLE_LIBMPV=ON because the release application uses libmpv."
}
if (-not $mpvRuntimePath -or -not $mpvLibraryPath) {
    throw "CMake did not record MPV_RUNTIME_DLL and MPV_LIBRARY. Reconfigure with the pinned libmpv package."
}

$config = Get-Content -LiteralPath $configPath -Raw | ConvertFrom-Json
if ($config.schema_version -ne 1 -or $config.architecture -ne "x64") {
    throw "Unsupported release configuration schema or architecture in $configPath."
}
foreach ($hash in @($config.mpv.runtime_sha256, $config.mpv.import_library_sha256)) {
    if ($hash -notmatch '^[A-Fa-f0-9]{64}$') {
        throw "A pinned libmpv SHA-256 in $configPath is invalid."
    }
}

$gitCommitOutput = & git -C $repoRoot rev-parse --verify HEAD 2>$null
if ($LASTEXITCODE -ne 0) {
    throw "Git could not identify the source commit. Release packaging requires a Git checkout."
}
$sourceCommit = ($gitCommitOutput -join "").Trim()
$gitStatus = & git -C $repoRoot status --porcelain --untracked-files=all 2>$null
if ($LASTEXITCODE -ne 0) {
    throw "Git could not inspect the working tree."
}
$dirtyEntries = @($gitStatus | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
$workingTreeClean = ($dirtyEntries.Count -eq 0)
if (-not $workingTreeClean -and -not $AllowDirtyWorkingTree) {
    throw "The Git working tree is not clean. Commit or remove pending changes before creating a release package. Use -AllowDirtyWorkingTree only for local packaging tests."
}
$releaseTagVerified = $false
if ($workingTreeClean -and -not $AllowDirtyWorkingTree) {
    $tagCommitOutput = & git -C $repoRoot rev-list -n 1 $releaseTag 2>$null
    if ($LASTEXITCODE -ne 0 -or -not $tagCommitOutput) {
        throw "The configured release tag '$releaseTag' does not exist in this Git checkout."
    }
    $tagCommit = ($tagCommitOutput -join "").Trim()
    if ($tagCommit -ne $sourceCommit) {
        throw "The release tag '$releaseTag' does not point to the current source commit. Check out the tagged release commit before packaging."
    }
    $releaseTagVerified = $true
}

$configurationDirectory = Join-Path $buildRoot $Configuration
$exePath = Join-Path $configurationDirectory "Tri_Player.exe"
if (-not (Test-Path -LiteralPath $exePath -PathType Leaf)) {
    $configurationDirectory = $buildRoot
    $exePath = Join-Path $configurationDirectory "Tri_Player.exe"
}
if (-not (Test-Path -LiteralPath $exePath -PathType Leaf)) {
    throw "Tri_Player.exe was not found in the requested build configuration '$Configuration'."
}
Assert-PeX64 $exePath "Tri_Player.exe"

if (-not (Test-Path -LiteralPath $mpvRuntimePath -PathType Leaf)) {
    throw "The pinned libmpv runtime is missing: $mpvRuntimePath"
}
if (-not (Test-Path -LiteralPath $mpvLibraryPath -PathType Leaf)) {
    throw "The pinned libmpv import library is missing: $mpvLibraryPath"
}
Assert-Hash $mpvRuntimePath $config.mpv.runtime_sha256 "The selected upstream mpv-2.dll"
Assert-Hash $mpvLibraryPath $config.mpv.import_library_sha256 "The selected upstream mpv.lib"

$builtMpvRuntime = Join-Path $configurationDirectory "mpv-2.dll"
if (-not (Test-Path -LiteralPath $builtMpvRuntime -PathType Leaf)) {
    throw "The build output is missing mpv-2.dll. Rebuild the Release target with libmpv enabled."
}
Assert-PeX64 $builtMpvRuntime "The build-output mpv-2.dll"
Assert-Hash $builtMpvRuntime $config.mpv.runtime_sha256 "The build-output mpv-2.dll"

$requiredFiles = @(
    "README.md",
    "LICENSE",
    "THIRD_PARTY_NOTICES.md"
)
foreach ($relativePath in $requiredFiles) {
    $sourcePath = Join-Path $repoRoot $relativePath
    if (-not (Test-Path -LiteralPath $sourcePath -PathType Leaf)) {
        throw "Required release file is missing: $sourcePath"
    }
}

$requiredDirectories = @(
    "THIRD_PARTY_LICENSES",
    "docs",
    "src\ui\res",
    "resources\ai"
)
foreach ($relativePath in $requiredDirectories) {
    $sourcePath = Join-Path $repoRoot $relativePath
    if (-not (Test-Path -LiteralPath $sourcePath -PathType Container)) {
        throw "Required release directory is missing: $sourcePath"
    }
}
foreach ($resourceName in @("depth_anything_v2_install.ps1", "depth_anything_v2_worker.py")) {
    if (-not (Test-Path -LiteralPath (Join-Path $repoRoot "resources\ai\$resourceName") -PathType Leaf)) {
        throw "Required Depth Anything V2 runtime resource is missing: $resourceName"
    }
}

New-Item -ItemType Directory -Path $outputRoot -Force | Out-Null
$stagingRoot = Join-Path $outputRoot (".staging-" + [guid]::NewGuid().ToString("N"))
$stageDirectory = Join-Path $stagingRoot "Tri_Player_Core_Windows_x64"
$coreAssetName = [string]$config.core_asset_name
$manifestAssetName = [string]$config.manifest_asset_name
$temporaryZip = Join-Path $outputRoot ("." + $coreAssetName + "." + [guid]::NewGuid().ToString("N") + ".tmp")
$temporaryManifest = Join-Path $outputRoot ("." + $manifestAssetName + "." + [guid]::NewGuid().ToString("N") + ".tmp")

try {
    New-Item -ItemType Directory -Path $stageDirectory -Force | Out-Null
    Copy-Item -LiteralPath $exePath -Destination (Join-Path $stageDirectory "Tri_Player.exe") -Force

    foreach ($relativePath in $requiredFiles) {
        Copy-Item -LiteralPath (Join-Path $repoRoot $relativePath) -Destination (Join-Path $stageDirectory $relativePath) -Force
    }

    Copy-DirectoryContents (Join-Path $repoRoot "THIRD_PARTY_LICENSES") (Join-Path $stageDirectory "THIRD_PARTY_LICENSES")
    Copy-DirectoryContents (Join-Path $repoRoot "docs") (Join-Path $stageDirectory "docs")
    Copy-DirectoryContents (Join-Path $repoRoot "src\ui\res") (Join-Path $stageDirectory "src\ui\res")
    Copy-DirectoryContents (Join-Path $repoRoot "resources\ai") (Join-Path $stageDirectory "resources\ai")

    $licenseFiles = @(Get-ChildItem -LiteralPath (Join-Path $stageDirectory "THIRD_PARTY_LICENSES") -File -Recurse)
    if ($licenseFiles.Count -eq 0) {
        throw "THIRD_PARTY_LICENSES is empty; refusing to create a release package without third-party license texts."
    }

    $unexpectedBinaries = @(Get-ChildItem -LiteralPath $stageDirectory -File -Recurse | Where-Object { $_.Extension -in @(".dll", ".lib", ".pdb") })
    if ($unexpectedBinaries.Count -gt 0) {
        throw "The core package staging directory contains an unexpected runtime or build binary: $($unexpectedBinaries[0].FullName)"
    }

    New-DeterministicZip $stageDirectory $temporaryZip
    $coreHash = Get-Sha256 $temporaryZip
    $coreSize = (Get-Item -LiteralPath $temporaryZip).Length

    $manifest = [ordered]@{
        schema_version = 1
        app_version = $version
        app_tag = $releaseTag
        channel = $channel
        architecture = [string]$config.architecture
        vc_runtime_min_version = $vcToolsetVersion
        source_commit = $sourceCommit
        working_tree_clean = $workingTreeClean
        release_tag_verified = $releaseTagVerified
        release_ready = ($workingTreeClean -and $releaseTagVerified)
        release_notes_url = "https://github.com/KiirooLabs/Tri_Player/releases/tag/$releaseTag"
        core_asset_name = $coreAssetName
        core_asset_size = $coreSize
        core_asset_sha256 = $coreHash
        mpv_source_repository = [string]$config.mpv.source_repository
        mpv_source_tag = [string]$config.mpv.source_tag
        mpv_source_release_url = [string]$config.mpv.source_release_url
        mpv_source_asset_name = [string]$config.mpv.runtime_asset_name
        mpv_runtime_filename = [string]$config.mpv.runtime_asset_name
        mpv_source_asset_sha256 = [string]$config.mpv.runtime_sha256
        mpv_import_library_asset_name = [string]$config.mpv.import_library_asset_name
        mpv_import_library_sha256 = [string]$config.mpv.import_library_sha256
    }

    $jsonText = ($manifest | ConvertTo-Json -Depth 6) + [Environment]::NewLine
    [System.IO.File]::WriteAllText(
        $temporaryManifest,
        $jsonText,
        [System.Text.UTF8Encoding]::new($false)
    )

    $finalZip = Join-Path $outputRoot $coreAssetName
    $finalManifest = Join-Path $outputRoot $manifestAssetName
    Move-Item -LiteralPath $temporaryZip -Destination $finalZip -Force
    Move-Item -LiteralPath $temporaryManifest -Destination $finalManifest -Force

    Write-Host "Created core package: $finalZip"
    Write-Host "Created release manifest: $finalManifest"
    Write-Host "Core SHA-256: $coreHash"
    Write-Host "Core size: $coreSize bytes"
    Write-Host "The core ZIP intentionally excludes mpv-2.dll and mpv.lib."

    if ($KeepStaging) {
        $keptStage = Join-Path $outputRoot "staging\Tri_Player_Core_Windows_x64"
        if (Test-Path -LiteralPath $keptStage) {
            Remove-Item -LiteralPath $keptStage -Recurse -Force
        }
        New-Item -ItemType Directory -Path (Split-Path $keptStage -Parent) -Force | Out-Null
        Move-Item -LiteralPath $stageDirectory -Destination $keptStage -Force
        Write-Host "Kept staging directory: $keptStage"
    }
}
finally {
    if (Test-Path -LiteralPath $stagingRoot) {
        Remove-Item -LiteralPath $stagingRoot -Recurse -Force
    }
    if (Test-Path -LiteralPath $temporaryZip) {
        Remove-Item -LiteralPath $temporaryZip -Force
    }
    if (Test-Path -LiteralPath $temporaryManifest) {
        Remove-Item -LiteralPath $temporaryManifest -Force
    }
}
