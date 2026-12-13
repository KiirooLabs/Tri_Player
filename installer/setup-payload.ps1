[CmdletBinding()]
param(
    [string]$InstallDirectory,
    [switch]$CheckRunning,
    [switch]$CheckVCRuntime,
    [switch]$InstallVCRedist,
    [string]$ReleaseTag,
    [string]$CoreAssetName,
    [long]$CoreAssetSize,
    [string]$CoreSha256,
    [string]$MpvTag,
    [string]$MpvAssetName,
    [string]$MpvSha256,
    [string]$MinimumVCRuntimeVersion
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

function Test-TriPlayerRunning {
    $processes = @(Get-Process -Name 'Tri_Player' -ErrorAction SilentlyContinue)
    return ($processes.Count -gt 0)
}

function Get-Registry64Value {
    param(
        [string]$SubKey,
        [string]$ValueName,
        $DefaultValue = $null
    )

    $baseKey = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
        [Microsoft.Win32.RegistryHive]::LocalMachine,
        [Microsoft.Win32.RegistryView]::Registry64
    )
    try {
        $key = $baseKey.OpenSubKey($SubKey)
        if ($null -eq $key) {
            return $DefaultValue
        }
        try {
            return $key.GetValue($ValueName, $DefaultValue)
        }
        finally {
            $key.Dispose()
        }
    }
    finally {
        $baseKey.Dispose()
    }
}

function Test-VcRuntimeInstalled {
    param([string]$MinimumVersion)

    $subKey = 'SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64'
    $installed = Get-Registry64Value -SubKey $subKey -ValueName 'Installed' -DefaultValue 0
    $versionText = [string](Get-Registry64Value -SubKey $subKey -ValueName 'Version' -DefaultValue '')
    if ([int]$installed -ne 1 -or -not $versionText -or -not $MinimumVersion) {
        return $false
    }

    try {
        $installedVersion = [Version]($versionText.TrimStart('v'))
        $requiredVersion = [Version]$MinimumVersion
    }
    catch {
        return $false
    }

    return ($installedVersion -ge $requiredVersion)
}

function Get-Download {
    param(
        [string]$Url,
        [string]$Destination,
        [string]$ExpectedSha256,
        [long]$ExpectedSize = 0,
        [long]$MaximumSize = 0,
        [string]$Description,
        [string]$NotFoundHint
    )

    if ([string]::IsNullOrWhiteSpace($Description)) {
        $Description = [System.IO.Path]::GetFileName($Destination)
    }
    Write-Output "Downloading $Description..."
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

    $request = [System.Net.HttpWebRequest]::Create($Url)
    $request.Method = 'GET'
    $request.UserAgent = 'Tri_Player-Setup'
    $request.AllowAutoRedirect = $true
    $request.MaximumAutomaticRedirections = 10
    $request.Timeout = 900000
    $request.ReadWriteTimeout = 900000

    $response = $null
    $inputStream = $null
    $outputStream = $null
    try {
        $response = $request.GetResponse()
        $finalHost = $response.ResponseUri.DnsSafeHost.ToLowerInvariant()
        $trustedHost = ($finalHost -eq 'github.com') -or
            $finalHost.EndsWith('.githubusercontent.com', [StringComparison]::OrdinalIgnoreCase) -or
            ($finalHost -eq 'aka.ms') -or
            $finalHost.EndsWith('.microsoft.com', [StringComparison]::OrdinalIgnoreCase)
        if (-not $trustedHost) {
            throw "The download redirected to an unexpected host: $finalHost"
        }

        if ($ExpectedSize -gt 0 -and $response.ContentLength -ge 0 -and $response.ContentLength -ne $ExpectedSize) {
            throw "The download size does not match the release manifest. Expected $ExpectedSize bytes; server reported $($response.ContentLength)."
        }
        if ($MaximumSize -gt 0 -and $response.ContentLength -gt $MaximumSize) {
            throw "The download exceeds the permitted size of $MaximumSize bytes."
        }

        $inputStream = $response.GetResponseStream()
        $outputStream = [System.IO.File]::Open(
            $Destination,
            [System.IO.FileMode]::CreateNew,
            [System.IO.FileAccess]::Write,
            [System.IO.FileShare]::None
        )
        $buffer = New-Object byte[] (1024 * 128)
        [long]$written = 0
        while (($read = $inputStream.Read($buffer, 0, $buffer.Length)) -gt 0) {
            $written += $read
            if ($MaximumSize -gt 0 -and $written -gt $MaximumSize) {
                throw "The download exceeded the permitted size of $MaximumSize bytes."
            }
            $outputStream.Write($buffer, 0, $read)
        }
        $outputStream.Flush()

        if ($ExpectedSize -gt 0 -and $written -ne $ExpectedSize) {
            throw "The downloaded file has an unexpected size. Expected $ExpectedSize bytes; received $written."
        }
    }
    catch [System.Net.WebException] {
        $webException = $_.Exception
        $errorResponse = $webException.Response
        if ($errorResponse -is [System.Net.HttpWebResponse]) {
            $statusCode = [int]$errorResponse.StatusCode
            $statusDescription = $errorResponse.StatusDescription
            $errorResponse.Dispose()

            if ($statusCode -eq 404) {
                if ([string]::IsNullOrWhiteSpace($NotFoundHint)) {
                    $NotFoundHint = 'The requested release or asset was not found.'
                }
                throw "HTTP 404 Not Found while downloading $Description. $NotFoundHint URL: $Url"
            }
            if ($statusCode -in @(403, 429)) {
                throw "HTTP $statusCode $statusDescription while downloading $Description. The server may be rate-limiting the request or denying access. Try again later or verify that the release asset is publicly accessible. URL: $Url"
            }
            throw "HTTP $statusCode $statusDescription while downloading $Description. URL: $Url"
        }

        throw "Network request failed while downloading $Description ($($webException.Status)): $($webException.Message). URL: $Url"
    }
    finally {
        if ($null -ne $outputStream) { $outputStream.Dispose() }
        if ($null -ne $inputStream) { $inputStream.Dispose() }
        if ($null -ne $response) { $response.Dispose() }
    }

    if (-not [string]::IsNullOrWhiteSpace($ExpectedSha256)) {
        $actualHash = (Get-FileHash -LiteralPath $Destination -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($actualHash -ne $ExpectedSha256.ToLowerInvariant()) {
            throw "SHA-256 verification failed for $Destination. Expected $ExpectedSha256; received $actualHash."
        }
        Write-Output "Verified SHA-256: $actualHash"
    }
}

function Assert-PeX64 {
    param([string]$Path)

    $stream = [System.IO.File]::OpenRead($Path)
    $reader = [System.IO.BinaryReader]::new($stream)
    try {
        if ($reader.ReadUInt16() -ne 0x5A4D) {
            throw "The file is not a valid Windows executable: $Path"
        }
        $stream.Position = 0x3C
        $peOffset = $reader.ReadInt32()
        if ($peOffset -lt 64 -or $peOffset -gt ($stream.Length - 6)) {
            throw "The file has an invalid PE header: $Path"
        }
        $stream.Position = $peOffset
        if ($reader.ReadUInt32() -ne 0x00004550) {
            throw "The file has an invalid PE signature: $Path"
        }
        if ($reader.ReadUInt16() -ne 0x8664) {
            throw "The file is not a Windows x64 executable: $Path"
        }
    }
    finally {
        $reader.Dispose()
        $stream.Dispose()
    }
}

function Install-VcRuntime {
    param([string]$MinimumVersion)

    if (Test-VcRuntimeInstalled -MinimumVersion $MinimumVersion) {
        Write-Output 'The Microsoft Visual C++ x64 runtime is already installed.'
        return
    }

    $temporaryDirectory = Join-Path $env:TEMP ('Tri_Player-VCRedist-' + [Guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $temporaryDirectory -Force | Out-Null
    $installerPath = Join-Path $temporaryDirectory 'vc_redist.x64.exe'
    try {
        Get-Download `
            -Url 'https://aka.ms/vc14/vc_redist.x64.exe' `
            -Destination $installerPath `
            -ExpectedSha256 '' `
            -MaximumSize (100MB) `
            -Description 'Microsoft Visual C++ x64 Redistributable'
        $signature = Get-AuthenticodeSignature -LiteralPath $installerPath
        if ($signature.Status -ne [System.Management.Automation.SignatureStatus]::Valid) {
            throw "The Microsoft Visual C++ installer does not have a valid Authenticode signature. Status: $($signature.Status)."
        }
        if ($null -eq $signature.SignerCertificate -or $signature.SignerCertificate.Subject -notmatch 'CN=Microsoft Corporation') {
            throw 'The Visual C++ prerequisite was not signed by Microsoft Corporation.'
        }

        Write-Output 'Installing the Microsoft Visual C++ x64 runtime...'
        $process = Start-Process `
            -FilePath $installerPath `
            -ArgumentList @('/install', '/passive', '/norestart') `
            -Wait `
            -PassThru
        if ($process.ExitCode -notin @(0, 1638, 3010)) {
            throw "The Microsoft Visual C++ installer failed with exit code $($process.ExitCode)."
        }
        if (-not (Test-VcRuntimeInstalled -MinimumVersion $MinimumVersion)) {
            throw 'The Visual C++ runtime is not registered as installed. Restart Windows if the prerequisite installer requested it, then run setup again.'
        }
        if ($process.ExitCode -eq 3010) {
            Write-Output 'Windows reported that a restart is required to complete the Visual C++ runtime installation.'
        }
        Write-Output 'The Microsoft Visual C++ x64 runtime is installed.'
    }
    finally {
        if (Test-Path -LiteralPath $temporaryDirectory) {
            Remove-Item -LiteralPath $temporaryDirectory -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

function Expand-VerifiedCorePackage {
    param(
        [string]$ArchivePath,
        [string]$DestinationDirectory
    )

    Add-Type -AssemblyName System.IO.Compression
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = [System.IO.Compression.ZipFile]::OpenRead($ArchivePath)
    try {
        if ($archive.Entries.Count -gt 5000) {
            throw 'The core archive contains an unexpected number of entries.'
        }
        [long]$expandedBytes = 0
        $root = [System.IO.Path]::GetFullPath($DestinationDirectory)
        $rootPrefix = $root.TrimEnd([System.IO.Path]::DirectorySeparatorChar) + [System.IO.Path]::DirectorySeparatorChar
        foreach ($entry in $archive.Entries) {
            $entryName = $entry.FullName.Replace('\', '/')
            if ($entryName.StartsWith('/') -or $entryName -match ':' -or $entryName -match '(^|/)\.\.(?:/|$)') {
                throw "The core archive contains an unsafe path: $($entry.FullName)"
            }
            $targetPath = [System.IO.Path]::GetFullPath((Join-Path $root ($entryName.Replace('/', [System.IO.Path]::DirectorySeparatorChar))))
            if (-not $targetPath.StartsWith($rootPrefix, [StringComparison]::OrdinalIgnoreCase)) {
                throw "The core archive contains a path outside its extraction directory: $($entry.FullName)"
            }
            $expandedBytes += $entry.Length
            if ($expandedBytes -gt (500MB)) {
                throw 'The core archive expands beyond the permitted 500 MB limit.'
            }
        }
    }
    finally {
        $archive.Dispose()
    }

    [System.IO.Compression.ZipFile]::ExtractToDirectory($ArchivePath, $DestinationDirectory)
}

function Install-TriPlayerPayload {
    if (-not $InstallDirectory) {
        throw 'An installation directory was not supplied.'
    }
    if (Test-TriPlayerRunning) {
        throw 'Tri_Player is still running. Close it and run the installer again.'
    }
    if ($ReleaseTag -notmatch '^v[0-9]+\.[0-9]+\.[0-9]+([-.+][0-9A-Za-z.-]+)?$') {
        throw 'The embedded Tri_Player release tag is invalid.'
    }
    if ($MpvTag -ne 'v0.41.0-da4789c-static' -or $MpvAssetName -ne 'mpv-2.dll') {
        throw 'The embedded libmpv source does not match the pinned project dependency.'
    }
    if ($CoreAssetName -ne 'Tri_Player_Core_Windows_x64.zip') {
        throw 'The embedded Tri_Player core asset name is not recognized.'
    }
    foreach ($hash in @($CoreSha256, $MpvSha256)) {
        if ($hash -notmatch '^[A-Fa-f0-9]{64}$') {
            throw 'The installer contains an invalid SHA-256 value.'
        }
    }
    if ($CoreAssetSize -lt 1 -or $CoreAssetSize -gt (500MB)) {
        throw 'The expected core package size is outside the permitted range.'
    }
    if ($MinimumVCRuntimeVersion -notmatch '^14\.[0-9]+\.[0-9]+(\.[0-9]+)?$') {
        throw 'The installer contains an invalid minimum Visual C++ runtime version.'
    }

    $target = [System.IO.Path]::GetFullPath($InstallDirectory)
    $rootPath = [System.IO.Path]::GetPathRoot($target)
    if ($target.TrimEnd('\') -eq $rootPath.TrimEnd('\')) {
        throw 'Tri_Player cannot be installed to the root of a drive.'
    }
    if ([string]::IsNullOrWhiteSpace($env:LOCALAPPDATA)) {
        throw 'Windows did not provide a LocalAppData directory for the current user.'
    }
    $userDataDirectory = [System.IO.Path]::GetFullPath((Join-Path $env:LOCALAPPDATA 'Tri_Player'))
    $userDataPrefix = $userDataDirectory.TrimEnd([System.IO.Path]::DirectorySeparatorChar) + [System.IO.Path]::DirectorySeparatorChar
    if ($target.Equals($userDataDirectory, [StringComparison]::OrdinalIgnoreCase) -or
        $target.StartsWith($userDataPrefix, [StringComparison]::OrdinalIgnoreCase)) {
        throw 'The application install directory cannot be the Tri_Player user-data directory or a subdirectory of it.'
    }
    if (Test-Path -LiteralPath $target -PathType Leaf) {
        throw 'The selected installation path is a file, not a directory.'
    }
    if (Test-Path -LiteralPath $target -PathType Container) {
        $targetItem = Get-Item -LiteralPath $target -Force
        if (($targetItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
            throw 'The selected installation directory cannot be a reparse point or directory link.'
        }
        $hasExistingApplication = Test-Path -LiteralPath (Join-Path $target 'Tri_Player.exe') -PathType Leaf
        $existingEntries = @(Get-ChildItem -LiteralPath $target -Force -ErrorAction Stop)
        if ($existingEntries.Count -gt 0 -and -not $hasExistingApplication) {
            throw 'The selected directory is not empty and does not contain an existing Tri_Player installation. Choose an empty folder or the previous Tri_Player folder.'
        }
    }

    $temporaryDirectory = Join-Path $env:TEMP ('Tri_Player-Setup-' + [Guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $temporaryDirectory -Force | Out-Null
    $coreArchive = Join-Path $temporaryDirectory $CoreAssetName
    $mpvRuntime = Join-Path $temporaryDirectory $MpvAssetName
    $payloadDirectory = Join-Path $temporaryDirectory 'payload'
    $newInstallDirectory = $null
    $backupDirectory = $null
    $oldInstallMoved = $false

    try {
        $coreUrl = 'https://github.com/KiirooLabs/Tri_Player/releases/download/{0}/{1}' -f `
            [Uri]::EscapeDataString($ReleaseTag), [Uri]::EscapeDataString($CoreAssetName)
        $mpvUrl = 'https://github.com/ben-ic/libmpv-win64/releases/download/{0}/{1}' -f `
            [Uri]::EscapeDataString($MpvTag), [Uri]::EscapeDataString($MpvAssetName)

        Get-Download `
            -Url $coreUrl `
            -Destination $coreArchive `
            -ExpectedSha256 $CoreSha256 `
            -ExpectedSize $CoreAssetSize `
            -MaximumSize (500MB) `
            -Description "Tri_Player release '$ReleaseTag' core package" `
            -NotFoundHint "GitHub release '$ReleaseTag' must be published and contain asset '$CoreAssetName'. A local test installer cannot download an unpublished test release."
        Get-Download `
            -Url $mpvUrl `
            -Destination $mpvRuntime `
            -ExpectedSha256 $MpvSha256 `
            -MaximumSize (250MB) `
            -Description "pinned libmpv runtime '$MpvTag/$MpvAssetName'" `
            -NotFoundHint "The pinned upstream libmpv release '$MpvTag' must contain asset '$MpvAssetName'."

        New-Item -ItemType Directory -Path $payloadDirectory -Force | Out-Null
        Write-Output 'Extracting the verified Tri_Player package...'
        Expand-VerifiedCorePackage -ArchivePath $coreArchive -DestinationDirectory $payloadDirectory
        Copy-Item -LiteralPath $mpvRuntime -Destination (Join-Path $payloadDirectory 'mpv-2.dll') -Force

        $applicationExecutable = Join-Path $payloadDirectory 'Tri_Player.exe'
        $applicationRuntime = Join-Path $payloadDirectory 'mpv-2.dll'
        foreach ($requiredFile in @($applicationExecutable, $applicationRuntime, (Join-Path $payloadDirectory 'LICENSE'), (Join-Path $payloadDirectory 'THIRD_PARTY_NOTICES.md'))) {
            if (-not (Test-Path -LiteralPath $requiredFile -PathType Leaf)) {
                throw "The verified application package is missing a required file: $requiredFile"
            }
        }
        foreach ($requiredDirectory in @((Join-Path $payloadDirectory 'src\ui\res'), (Join-Path $payloadDirectory 'resources\ai'), (Join-Path $payloadDirectory 'THIRD_PARTY_LICENSES'))) {
            if (-not (Test-Path -LiteralPath $requiredDirectory -PathType Container)) {
                throw "The verified application package is missing a required directory: $requiredDirectory"
            }
        }
        Assert-PeX64 $applicationExecutable
        Assert-PeX64 $applicationRuntime

        if (Test-TriPlayerRunning) {
            throw 'Tri_Player started while setup was preparing the files. Close it and run the installer again.'
        }

        $parentDirectory = Split-Path -Parent $target
        if (-not $parentDirectory) {
            throw 'The selected installation directory has no valid parent directory.'
        }
        New-Item -ItemType Directory -Path $parentDirectory -Force | Out-Null
        $guid = [Guid]::NewGuid().ToString('N')
        $newInstallDirectory = Join-Path $parentDirectory ('.Tri_Player.new-' + $guid)
        $backupDirectory = Join-Path $parentDirectory ('.Tri_Player.previous-' + $guid)
        New-Item -ItemType Directory -Path $newInstallDirectory -Force | Out-Null

        foreach ($item in Get-ChildItem -LiteralPath $payloadDirectory -Force) {
            Copy-Item -LiteralPath $item.FullName -Destination $newInstallDirectory -Recurse -Force
        }

        if (Test-Path -LiteralPath $target -PathType Container) {
            $managedNames = @(
                'Tri_Player.exe',
                'mpv-2.dll',
                'README.md',
                'src',
                'resources',
                'docs',
                'LICENSE',
                'THIRD_PARTY_NOTICES.md',
                'THIRD_PARTY_LICENSES',
                'uninstall.exe'
            )
            foreach ($item in Get-ChildItem -LiteralPath $target -Force) {
                if ($managedNames -notcontains $item.Name) {
                    Copy-Item -LiteralPath $item.FullName -Destination $newInstallDirectory -Recurse -Force
                }
            }
        }

        if (Test-TriPlayerRunning) {
            throw 'Tri_Player is running. Close it and run the installer again.'
        }

        if (Test-Path -LiteralPath $target -PathType Container) {
            [System.IO.Directory]::Move($target, $backupDirectory)
            $oldInstallMoved = $true
        }

        try {
            [System.IO.Directory]::Move($newInstallDirectory, $target)
            $newInstallDirectory = $null
        }
        catch {
            if ($oldInstallMoved -and -not (Test-Path -LiteralPath $target)) {
                [System.IO.Directory]::Move($backupDirectory, $target)
                $oldInstallMoved = $false
            }
            throw
        }

        if ($oldInstallMoved -and (Test-Path -LiteralPath $backupDirectory)) {
            try {
                Remove-Item -LiteralPath $backupDirectory -Recurse -Force -ErrorAction Stop
                $oldInstallMoved = $false
            }
            catch {
                Write-Output "The previous installation backup could not be removed and was left at: $backupDirectory"
            }
        }

        Write-Output "Tri_Player $ReleaseTag was installed to: $target"
        Write-Output 'Existing LocalAppData user data was not modified.'
    }
    finally {
        if ($newInstallDirectory -and (Test-Path -LiteralPath $newInstallDirectory)) {
            Remove-Item -LiteralPath $newInstallDirectory -Recurse -Force -ErrorAction SilentlyContinue
        }
        if ($oldInstallMoved -and $backupDirectory -and (Test-Path -LiteralPath $backupDirectory) -and -not (Test-Path -LiteralPath $target)) {
            try {
                [System.IO.Directory]::Move($backupDirectory, $target)
            }
            catch {
                Write-Output "The previous installation remains available at: $backupDirectory"
            }
        }
        if (Test-Path -LiteralPath $temporaryDirectory) {
            Remove-Item -LiteralPath $temporaryDirectory -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

try {
    if ($CheckRunning) {
        if (Test-TriPlayerRunning) {
            Write-Output 'Tri_Player is running.'
            exit 20
        }
        exit 0
    }

    if ($InstallVCRedist) {
        Install-VcRuntime -MinimumVersion $MinimumVCRuntimeVersion
        exit 0
    }

    if ($CheckVCRuntime) {
        if (Test-VcRuntimeInstalled -MinimumVersion $MinimumVCRuntimeVersion) {
            exit 0
        }
        exit 21
    }

    Install-TriPlayerPayload
    exit 0
}
catch {
    [Console]::Error.WriteLine($_.Exception.Message)
    exit 1
}
