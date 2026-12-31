param(
    [switch]$Attached
)

$ErrorActionPreference = 'Stop'

$buildDir = $PSScriptRoot
$root = Split-Path -Parent $buildDir
$srcDir = Join-Path $buildDir 'src'
# Repo mode: engine-build/build.ps1 outputs to ../engine/dll.
# Bundle mode: a self-contained source bundle (ships README.md) outputs to ./engine/dll.
$isBundle = Test-Path -LiteralPath (Join-Path $buildDir 'README.md')
$dllDir = if ($isBundle) { Join-Path $buildDir 'engine\dll' } else { Join-Path $root 'engine\dll' }
$logPath = Join-Path $buildDir 'build.log'
$outPath = Join-Path $buildDir 'build.stdout.log'

$sources = @(
    @{
        Name   = 'ffmpeg-9.1.tar.xz'
        Url    = 'https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz'
        Sha256 = '1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433'
    }
)

function Test-DockerRunning {
    $output = & docker info --format '{{.ServerVersion}}' 2>$null
    if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($output)) {
        return $false
    }
    return $true
}

function Assert-SourceHash {
    param([string]$Path, [string]$Expected)
    $actual = (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($actual -ne $Expected.ToLowerInvariant()) {
        throw "Source hash mismatch for $Path`: expected $Expected, got $actual"
    }
}

if (-not (Test-DockerRunning)) {
    Write-Host 'Docker is not running. Start Docker Desktop, then run engine-build\build.ps1 again.' -ForegroundColor Yellow
    exit 1
}

New-Item -ItemType Directory -Force -Path $srcDir | Out-Null
foreach ($source in $sources) {
    $path = Join-Path $srcDir $source.Name
    if (-not (Test-Path -LiteralPath $path)) {
        Write-Host "Downloading $($source.Url)"
        & curl.exe --fail --location --silent --show-error --output $path $source.Url
        if ($LASTEXITCODE -ne 0) {
            throw "Download failed: $($source.Url)"
        }
    }
    Assert-SourceHash -Path $path -Expected $source.Sha256
    Write-Host "Verified $($source.Name)"
}

if (Test-Path -LiteralPath $dllDir) {
    Remove-Item -LiteralPath $dllDir -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $dllDir | Out-Null

$dest = $dllDir.Replace('\', '/')
$dockerArgs = @(
    'build',
    '--progress=plain',
    '--memory=2g',
    '--memory-swap=2g',
    "--output=type=local,dest=$dest",
    '-f', 'Dockerfile',
    '.'
)

Write-Host 'Building Windows x64 DLLs (cached layers: apt, FFmpeg, bundle)...'
Write-Host "Log: $logPath"

if ($Attached) {
    $env:DOCKER_BUILDKIT = '1'
    & docker @dockerArgs 2>&1 | Tee-Object -FilePath $logPath
    $code = $LASTEXITCODE
} else {
    # Detached build with log file; check progress at intervals.
    $env:DOCKER_BUILDKIT = '1'
    [System.IO.File]::WriteAllText($logPath, '')
    [System.IO.File]::WriteAllText($outPath, '')
    # --progress=plain writes build progress to stderr; that is our live log.
    $proc = Start-Process -FilePath 'docker' -ArgumentList $dockerArgs `
        -WorkingDirectory $buildDir -RedirectStandardOutput $outPath `
        -RedirectStandardError $logPath -WindowStyle Hidden -PassThru
    # PS 5.1 loses ExitCode unless Handle is read before the process exits.
    [void]$proc.Handle

    $offset = 0L
    while (-not $proc.HasExited) {
        Start-Sleep -Seconds 10
        $stream = [System.IO.File]::Open($logPath, 'Open', 'Read', 'ReadWrite')
        try {
            if ($stream.Length -gt $offset) {
                [void]$stream.Seek($offset, 'Begin')
                $reader = New-Object System.IO.StreamReader($stream)
                $chunk = $reader.ReadToEnd()
                $offset = $stream.Position
            } else {
                $chunk = ''
            }
        } finally {
            $stream.Dispose()
        }
        if (-not [string]::IsNullOrWhiteSpace($chunk)) {
            Write-Host $chunk.TrimEnd()
        }
    }
    $proc.WaitForExit()
    $proc.Refresh()
    $leftover = [System.IO.File]::ReadAllText($logPath)
    if ($leftover.Length -gt $offset) {
        Write-Host $leftover.Substring($offset).TrimEnd()
    }
    $code = [int]$proc.ExitCode
}

if ($code -ne 0) {
    Write-Error "Docker build failed with exit code $code (see $logPath)"
    exit $code
}

$infoPath = Join-Path $dllDir 'BUILDINFO.json'
if (-not (Test-Path -LiteralPath $infoPath)) {
    Write-Error "BUILDINFO.json missing in $dllDir"
    exit 1
}

$info = Get-Content -LiteralPath $infoPath -Raw | ConvertFrom-Json
foreach ($dll in $info.dlls) {
    Write-Host ("  {0}  {1:N0} bytes  {2}" -f $dll.name, $dll.size, $dll.sha256.Substring(0, 12))
}
Write-Host "Output: $dllDir"
exit 0
