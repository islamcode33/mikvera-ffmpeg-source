param(
    [string]$RepoRoot = (Split-Path -Parent $PSScriptRoot),
    [string]$OutDir = ''
)

$ErrorActionPreference = 'Stop'

function Get-Sha256([string]$path) {
    return (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
}

$RepoRoot = (Resolve-Path -LiteralPath $RepoRoot).Path
$binEngine = Join-Path $RepoRoot 'bin\engine'
$srcBundle = Join-Path $RepoRoot 'engine\dll\source-bundle'
$buildInfoPath = Join-Path $binEngine 'BUILDINFO.json'
if (-not (Test-Path -LiteralPath $buildInfoPath)) { $buildInfoPath = Join-Path $srcBundle 'BUILDINFO.json' }
if (-not (Test-Path -LiteralPath $buildInfoPath)) { throw "Missing BUILDINFO.json" }
$buildInfo = Get-Content -LiteralPath $buildInfoPath -Raw -Encoding UTF8 | ConvertFrom-Json

$version = $null
try { $version = [string]$buildInfo.sources.ffmpeg.version } catch { }
if ([string]::IsNullOrWhiteSpace($version)) { $version = 'unknown' }

if ([string]::IsNullOrWhiteSpace($OutDir)) { $OutDir = Join-Path $RepoRoot 'out\source' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$OutDir = (Resolve-Path -LiteralPath $OutDir).Path

$name = "Mikvera-ffmpeg-source-$version"
$stage = Join-Path $OutDir $name
if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
New-Item -ItemType Directory -Force -Path $stage | Out-Null

# Copy source bundle contents (exact build inputs)
Copy-Item -Path (Join-Path $srcBundle '*') -Destination $stage -Recurse -Force

# Ensure canonical engine-build files are present (including tools/).
$bridgeDst = Join-Path $stage 'bridge'
New-Item -ItemType Directory -Force -Path $bridgeDst | Out-Null
$bridgeSrc = Join-Path $RepoRoot 'engine-build\bridge'
if (Test-Path -LiteralPath $bridgeSrc) {
    Copy-Item -Path (Join-Path $bridgeSrc '*') -Destination $bridgeDst -Force
}

$toolsDst = Join-Path $stage 'tools'
New-Item -ItemType Directory -Force -Path $toolsDst | Out-Null
$toolsSrc = Join-Path $RepoRoot 'engine-build\tools'
if (Test-Path -LiteralPath $toolsSrc) {
    Copy-Item -Path (Join-Path $toolsSrc '*') -Destination $toolsDst -Force
}
# Include the source-bundle maker script itself.
$maker = Join-Path $RepoRoot 'tools\make-source-bundle.ps1'
if (Test-Path -LiteralPath $maker) { Copy-Item -LiteralPath $maker -Destination (Join-Path $toolsDst 'make-source-bundle.ps1') -Force }

# Ensure scripts/ from engine-build (canonical)
$scriptsDst = Join-Path $stage 'scripts'
New-Item -ItemType Directory -Force -Path $scriptsDst | Out-Null
$scriptsSrc = Join-Path $RepoRoot 'engine-build\scripts'
if (Test-Path -LiteralPath $scriptsSrc) {
    Copy-Item -Path (Join-Path $scriptsSrc '*') -Destination $scriptsDst -Force
}

foreach ($f in @('Dockerfile','build.ps1','configure-line.txt')) {
    $src = Join-Path $RepoRoot ('engine-build\' + $f)
    if (Test-Path -LiteralPath $src) { Copy-Item -LiteralPath $src -Destination (Join-Path $stage $f) -Force }
}

# Patches folder with a note if there are none
$patches = Join-Path $stage 'patches'
New-Item -ItemType Directory -Force -Path $patches | Out-Null
$hasPatch = Get-ChildItem -LiteralPath $patches -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -ne 'README.txt' }
if (-not $hasPatch) {
    [System.IO.File]::WriteAllText((Join-Path $patches 'README.txt'), "No source patches were applied to FFmpeg for this build.`r`n", (New-Object System.Text.UTF8Encoding($false)))
}

# FFmpeg archive hash and signature
$srcDir = Join-Path $stage 'src'
New-Item -ItemType Directory -Force -Path $srcDir | Out-Null
# Ensure .asc signature is included if available.
$ascSrc = Join-Path $RepoRoot 'engine-build\src\ffmpeg-9.1.tar.xz.asc'
if (Test-Path -LiteralPath $ascSrc) {
    Copy-Item -LiteralPath $ascSrc -Destination (Join-Path $srcDir 'ffmpeg-9.1.tar.xz.asc') -Force
}
# Remove untrue signature note if a real signature is present.
$sigNote = Join-Path $srcDir 'SIGNATURE-NOTE.txt'
$archive = Get-ChildItem -LiteralPath $srcDir -File -Filter 'ffmpeg-*.tar.*' | Where-Object { $_.Name -notmatch '\.asc$' } | Select-Object -First 1
if ($archive) {
    $hash = Get-Sha256 $archive.FullName
    $hashLine = "$hash *$($archive.Name)"
    [System.IO.File]::WriteAllText((Join-Path $srcDir ($archive.Name + '.sha256')), $hashLine + "`r`n", (New-Object System.Text.UTF8Encoding($false)))
    $ascPath = Join-Path $srcDir ($archive.Name + '.asc')
    if (Test-Path -LiteralPath $ascPath) {
        if (Test-Path -LiteralPath $sigNote) { Remove-Item -LiteralPath $sigNote -Force }
    } else {
        [System.IO.File]::WriteAllText($sigNote, "The FFmpeg release signature (.asc) was not stored in this repository. Verify the archive against the official FFmpeg release signature and hash before rebuilding.`r`nArchive: $($archive.Name)`r`nSHA-256: $hash`r`n", (New-Object System.Text.UTF8Encoding($false)))
    }
}

# Licences evidence (runtime symbols/tool versions) - if present from a build export.
foreach ($srcDirName in @((Join-Path $RepoRoot 'engine\dll\licences-evidence'), (Join-Path $srcBundle 'licences-evidence'))) {
    if (Test-Path -LiteralPath $srcDirName) {
        $dst = Join-Path $stage 'licences-evidence'
        New-Item -ItemType Directory -Force -Path $dst | Out-Null
        Copy-Item -Path (Join-Path $srcDirName '*') -Destination $dst -Recurse -Force
    }
}

# Shipped DLL hashes
$dllHashLines = @()
if (Test-Path -LiteralPath $binEngine) {
    foreach ($dll in Get-ChildItem -LiteralPath $binEngine -File -Filter *.dll | Sort-Object Name) {
        $dllHashLines += "$(Get-Sha256 $dll.FullName) *$($dll.Name)"
    }
}
$buildInfoDlls = @()
foreach ($d in @($buildInfo.dlls)) { $buildInfoDlls += "$([string]$d.sha256) *$([string]$d.name)" }
$hashDoc = @()
$hashDoc += "# Shipped DLL hashes (SHA-256)"
$hashDoc += ""
$hashDoc += "From bin\engine at bundle creation:"
$hashDoc += ($dllHashLines -join "`r`n")
$hashDoc += ""
$hashDoc += "From BUILDINFO.json:"
$hashDoc += ($buildInfoDlls -join "`r`n")
$hashDoc += ""
[System.IO.File]::WriteAllText((Join-Path $stage 'SHIPPED-DLL-SHA256.txt'), ($hashDoc -join "`r`n") + "`r`n", (New-Object System.Text.UTF8Encoding($false)))

# App version from identity.txt (without last .0)
$appVersion = $version
$identityPath = Join-Path $RepoRoot 'msix\identity.txt'
if (Test-Path -LiteralPath $identityPath) {
    foreach ($line in Get-Content -LiteralPath $identityPath -Encoding UTF8) {
        if ($line -match '^\s*VERSION\s*=\s*(.+?)\s*$') { $appVersion = $Matches[1].Trim(); break }
    }
}
if ($appVersion -match '^(\d+\.\d+\.\d+)\.\d+$') { $appVersion = $Matches[1] }

# README (English)
$configure = [string]$buildInfo.configureLine
$readme = @()
$readme += "# Mikvera FFmpeg source bundle"
$readme += ""
$readme += "This bundle contains the exact FFmpeg source archive, build definition, bridge source, configure line, licence texts, and shipped-DLL hashes for Mikvera."
$readme += ""
$readme += "It belongs to Mikvera $appVersion for Windows (x64)."
$readme += ""
$readme += "## FFmpeg version"
$readme += ""
$readme += "- FFmpeg: $version"
$readme += "- Archive: see src/"
$readme += "- Archive SHA-256: see src/*.sha256"
$readme += "- Signature: see src/*.asc if present."
$readme += ""
$readme += "## How to rebuild"
$readme += ""
$readme += "Prerequisites: Windows with Docker Desktop (Linux containers) and PowerShell."
$readme += ""
$readme += "1. Verify the FFmpeg archive hash in src/*.sha256 (and the official FFmpeg signature .asc when present)."
$readme += "2. From this folder run:"
$readme += ""
$readme += "    .\build.ps1"
$readme += ""
$readme += "3. The script verifies the source tarball SHA-256 hash, builds the Docker image, and exports DLLs to engine\dll\."
$readme += "4. Compare the produced DLL SHA-256 hashes with SHIPPED-DLL-SHA256.txt and BUILDINFO.json."
$readme += "5. Expected difference after a rebuild = only timestamps and checksum."
$readme += ""
$readme += "Configure line (also in configure-line.txt / BUILDINFO.json):"
$readme += ""
$readme += "    $configure"
$readme += ""
$readme += "## How to use your own DLLs in the app"
$readme += ""
$readme += "Mikvera loads FFmpeg/bridge DLLs from its engine folder. To use your own compatible build:"
$readme += ""
$readme += "1. Build or obtain compatible replacement DLLs (same names/ABI expected by the app)."
$readme += "2. Open Mikvera > Menu > Settings > FFmpeg libraries (advanced), or the button in About."
$readme += "3. Select the folder containing your DLLs and BUILDINFO.json/licences as needed."
$readme += "4. The app uses the selected engine folder; use the built-in setting to clear it and return to the bundled engine."
$readme += ""
$readme += "You may modify the LGPL-covered libraries and reverse engineer for debugging such modifications (see the app About/licence notices)."
$readme += ""
$readme += "## Licences"
$readme += ""
$readme += "- FFmpeg (src/) is licensed under the GNU Lesser General Public License, version 2.1 or later. The libraries are built without --enable-gpl, --enable-version3 and --enable-nonfree. See licences/COPYING.LGPLv2.1.txt."
$readme += "- FFmpeg is a trademark of Fabrice Bellard. Mikvera is not made or endorsed by the FFmpeg project."
$readme += "- bridge/ and tools/ are not part of FFmpeg. Copyright (c) 2026 Islamcode. They are included so that the build can be checked and repeated."
$readme += ""
$readme += "## Contents"
$readme += ""
$readme += "- src/ - exact FFmpeg source archive + hash (+ .asc signature when present)"
$readme += "- Dockerfile, build.ps1, scripts/ - reproducible build"
$readme += "- bridge/ - RecMedia bridge source"
$readme += "- tools/ - build tools used by Dockerfile (e.g. mftest.c) and make-source-bundle.ps1"
$readme += "- configure-line.txt - FFmpeg configure invocation"
$readme += "- BUILDINFO.json - build provenance"
$readme += "- licences/ - licence texts"
$readme += "- patches/ - source patches (none, see README.txt)"
$readme += "- SHIPPED-DLL-SHA256.txt - shipped DLL hashes"
$readme += ""
$readme += "No dav1d is included."
[System.IO.File]::WriteAllText((Join-Path $stage 'README.md'), ($readme -join "`r`n") + "`r`n", (New-Object System.Text.UTF8Encoding($false)))

# No dav1d
$dav1d = Get-ChildItem -LiteralPath $stage -Recurse -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -match 'dav1d' }
if ($dav1d) { throw "dav1d file found in source bundle stage: $($dav1d[0].FullName)" }

# No personal paths
$profile = $env:USERPROFILE
foreach ($f in Get-ChildItem -LiteralPath $stage -Recurse -File) {
    $ext = $f.Extension.ToLowerInvariant()
    $textExt = @('.txt','.md','.json','.xml','.ps1','.sh','.py','.c','.h','.sha256','.asc','.log')
    if ($textExt -contains $ext -or [string]::IsNullOrEmpty($ext) -or $f.Name -eq 'Dockerfile' -or $f.Name -eq 'configure-line.txt') {
        $t = [System.IO.File]::ReadAllText($f.FullName, [System.Text.Encoding]::UTF8)
        if ($profile -and $profile.Length -gt 6 -and $t.Contains($profile)) { throw "Personal path in bundle file: $($f.FullName)" }
        if ($t -match '(?i)C:\\Users\\[^\\]+\\') { throw "Personal Windows path in bundle file: $($f.FullName)" }
    }
}

# Every COPY source in bundle Dockerfile must exist in bundle.
$dockerfile = Join-Path $stage 'Dockerfile'
if (Test-Path -LiteralPath $dockerfile) {
    foreach ($line in Get-Content -LiteralPath $dockerfile -Encoding UTF8) {
        if ($line -notmatch '^\s*COPY\s+') { continue }
        $rest = $line -replace '^\s*COPY\s+',''
        # skip --from=... forms
        if ($rest -match '^--from=') { continue }
        # split args; last is destination
        $parts = $rest -split '\s+'
        if ($parts.Count -lt 2) { continue }
        $srcs = $parts[0..($parts.Count-2)]
        foreach ($src in $srcs) {
            if ($src -eq 'Dockerfile' -or $src -eq 'build.ps1') { continue } # copied from /bundle-input context in that stage; still should exist
            $srcPath = Join-Path $stage ($src.Replace('/','\'))
            if (-not (Test-Path -LiteralPath $srcPath)) { throw "Dockerfile COPY source missing in bundle: $src" }
        }
    }
    Write-Host "Dockerfile COPY sources: OK"
}

# Zip (forward slashes in entry names; Windows CreateFromDirectory would write backslashes).
$zip = Join-Path $OutDir ($name + '.zip')
if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip -Force }
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$zipStream = [System.IO.File]::Open($zip, [System.IO.FileMode]::CreateNew)
try {
    $archive = New-Object System.IO.Compression.ZipArchive($zipStream, [System.IO.Compression.ZipArchiveMode]::Create, $false)
    try {
        foreach ($file in (Get-ChildItem -LiteralPath $stage -Recurse -File | Sort-Object FullName)) {
            $rel = $file.FullName.Substring($stage.Length).TrimStart('\', '/')
            $entryName = $rel.Replace('\', '/')
            $entry = $archive.CreateEntry($entryName, [System.IO.Compression.CompressionLevel]::Optimal)
            $entryStream = $entry.Open()
            try {
                $fileStream = [System.IO.File]::OpenRead($file.FullName)
                try { $fileStream.CopyTo($entryStream) } finally { $fileStream.Dispose() }
            } finally { $entryStream.Dispose() }
        }
    } finally { $archive.Dispose() }
} finally { $zipStream.Dispose() }

# Self-check: unpack, compare every file with stage, and compare engine-build files.
$checkDir = Join-Path $OutDir ($name + '.check')
if (Test-Path -LiteralPath $checkDir) { Remove-Item -LiteralPath $checkDir -Recurse -Force }
[System.IO.Compression.ZipFile]::ExtractToDirectory($zip, $checkDir)
try {
    $stageFiles = Get-ChildItem -LiteralPath $stage -Recurse -File | ForEach-Object { $_.FullName.Substring($stage.Length).TrimStart('\','/') }
    foreach ($rel in $stageFiles) {
        $a = Join-Path $stage $rel
        $b = Join-Path $checkDir $rel
        if (-not (Test-Path -LiteralPath $b)) { throw "Source bundle check: missing file in zip: $rel" }
        if ((Get-Sha256 $a) -ne (Get-Sha256 $b)) { throw "Source bundle check: mismatch in zip: $rel" }
    }

    # Compare every file of engine-build (Dockerfile, build.ps1, scripts, bridge, tools) with the bundle.
    $mustMatch = @()
    foreach ($f in @('Dockerfile','build.ps1','configure-line.txt')) {
        $rp = Join-Path $RepoRoot ('engine-build\' + $f)
        if (Test-Path -LiteralPath $rp) { $mustMatch += @{ Repo=$rp; Bundle=(Join-Path $checkDir $f); Label=$f } }
    }
    foreach ($dir in @('scripts','bridge','tools')) {
        $rd = Join-Path $RepoRoot ('engine-build\' + $dir)
        if (Test-Path -LiteralPath $rd) {
            foreach ($f in Get-ChildItem -LiteralPath $rd -Recurse -File) {
                $rel = $dir + '/' + $f.FullName.Substring($rd.Length).TrimStart('\','/').Replace('\','/')
                $mustMatch += @{ Repo=$f.FullName; Bundle=(Join-Path $checkDir $rel.Replace('/','\')); Label=$rel }
            }
        }
    }
    foreach ($pair in $mustMatch) {
        if (-not (Test-Path -LiteralPath $pair.Bundle)) { throw "Source bundle check: missing engine-build file in bundle: $($pair.Label)" }
        if ((Get-Sha256 $pair.Repo) -ne (Get-Sha256 $pair.Bundle)) { throw "Source bundle check: repo mismatch for $($pair.Label)" }
    }

    # Compare DLL hashes with bin/engine
    if (Test-Path -LiteralPath $binEngine) {
        $bundleBuildInfo = Join-Path $checkDir 'BUILDINFO.json'
        if (Test-Path -LiteralPath $bundleBuildInfo) {
            $bi = Get-Content -LiteralPath $bundleBuildInfo -Raw -Encoding UTF8 | ConvertFrom-Json
            foreach ($dll in Get-ChildItem -LiteralPath $binEngine -File -Filter *.dll) {
                $match = @($bi.dlls | Where-Object { $_.name -eq $dll.Name } | Select-Object -First 1)
                if ($match.Count -eq 1) {
                    $actual = Get-Sha256 $dll.FullName
                    if ($actual -ne [string]$match[0].sha256) { throw "Source bundle check: DLL hash mismatch vs bin/engine for $($dll.Name)" }
                }
            }
        }
    }
    Write-Host "Source bundle self-check: OK"
} finally {
    if (Test-Path -LiteralPath $checkDir) { Remove-Item -LiteralPath $checkDir -Recurse -Force -ErrorAction SilentlyContinue }
    if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue }
}

Write-Host "Source bundle: $zip"
exit 0
