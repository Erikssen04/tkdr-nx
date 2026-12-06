<#
.SYNOPSIS
    Local builder for tkdr-nx (Nintendo Switch .nro + SD card package).
.DESCRIPTION
    Verifies your own Tekken: Dark Resurrection (ULUS-10139 USA v1.00) ISO and
    decrypted EBOOT by SHA-1, recompiles the game inside a pinned devkitA64 Docker
    container, and outputs a ready-to-copy switch/tkdr-nx/ folder.
#>
param(
    [Parameter(Mandatory = $true)][string]$Iso,
    [Parameter(Mandatory = $true)][string]$Eboot,
    [string]$OutDir = "",
    [string]$WorkDir = "",
    [string]$Icon = "",
    [string]$T5Dir = "",
    [string]$TexPack = "",
    [switch]$LinkIso,
    [switch]$Clean
)

$ErrorActionPreference = "Stop"

$DOCKER_IMAGE = "devkitpro/devkita64@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282"
$EXPECTED_ISO_SHA1 = "8193a65dee49685db49284408c89bdb35324bc32"
$EXPECTED_EBOOT_SHA1 = "b9a0e3292738a833f4f8077e3959c3a0652c42cd"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
if (-not $OutDir) { $OutDir = Join-Path $RepoRoot "build\sd" }
if (-not $WorkDir) {
    $LocalApp = if ($env:LOCALAPPDATA) { $env:LOCALAPPDATA } else { [System.IO.Path]::GetTempPath() }
    $WorkDir = Join-Path $LocalApp "tkdr-nx-builder"
}

Write-Host "tkdr-nx local builder (Switch .nro) - Unofficial fan project, requires your own USA copy."
Write-Host ""

function Read-MagicBytes([string]$Path, [int]$Count) {
    $fs = [System.IO.File]::OpenRead($Path)
    try {
        $buf = New-Object byte[] $Count
        $read = $fs.Read($buf, 0, $Count)
        return $buf[0..($read - 1)]
    } finally {
        $fs.Dispose()
    }
}

# 1. Check inputs exist
if (-not (Test-Path -LiteralPath $Iso -PathType Leaf)) {
    Write-Error "ISO file not found: $(Split-Path -Leaf $Iso)"
    exit 1
}
if (-not (Test-Path -LiteralPath $Eboot -PathType Leaf)) {
    Write-Error "EBOOT file not found: $(Split-Path -Leaf $Eboot)"
    exit 1
}

$IsoPath = (Resolve-Path -LiteralPath $Iso).Path
$EbootPath = (Resolve-Path -LiteralPath $Eboot).Path
$IsoName = Split-Path -Leaf $IsoPath
$EbootName = Split-Path -Leaf $EbootPath

# 2. Check CSO / encrypted EBOOT magic before hashing
$isoMagic = Read-MagicBytes $IsoPath 4
if ($isoMagic.Length -ge 4 -and [System.Text.Encoding]::ASCII.GetString($isoMagic) -eq "CISO") {
    Write-Error "'$IsoName' is a compressed CSO image. Decompress it to a standard .iso first (e.g. with tools/cso2iso.py or UMDGen)."
    exit 1
}

$ebootMagic = Read-MagicBytes $EbootPath 4
if ($ebootMagic.Length -ge 4 -and [System.Text.Encoding]::ASCII.GetString($ebootMagic) -eq "~PSP") {
    Write-Error "'$EbootName' is still encrypted (~PSP). Dump the decrypted EBOOT with PPSSPP: Settings -> Tools -> Developer tools -> Dump decrypted EBOOT.BIN on game boot, then use PSP/SYSTEM/DUMP/ULUS10139_EBOOT.BIN (or ULUS10139_tkpsp.BIN)."
    exit 1
}
if ($ebootMagic.Length -lt 4 -or $ebootMagic[0] -ne 0x7F -or $ebootMagic[1] -ne 0x45 -or $ebootMagic[2] -ne 0x4C -or $ebootMagic[3] -ne 0x46) {
    Write-Error "'$EbootName' is not a valid ELF executable. Provide the decrypted ULUS-10139 EBOOT."
    exit 1
}

# 3. Verify SHA-1 hashes
Write-Host "[1/4] Verifying ISO & EBOOT ($IsoName, $EbootName)..."
$isoSha1 = (Get-FileHash -LiteralPath $IsoPath -Algorithm SHA1).Hash.ToLowerInvariant()
if ($isoSha1 -ne $EXPECTED_ISO_SHA1) {
    Write-Error "ISO SHA-1 mismatch ($isoSha1). Expected Tekken: Dark Resurrection ULUS-10139 (USA) v1.00 ($EXPECTED_ISO_SHA1). Other regions (EUR/JPN) or revisions are not supported."
    exit 1
}

$ebootSha1 = (Get-FileHash -LiteralPath $EbootPath -Algorithm SHA1).Hash.ToLowerInvariant()
if ($ebootSha1 -ne $EXPECTED_EBOOT_SHA1) {
    Write-Error "EBOOT SHA-1 mismatch ($ebootSha1). Expected decrypted ULUS-10139 v1.00 EBOOT ($EXPECTED_EBOOT_SHA1)."
    exit 1
}
Write-Host "  SHA-1 OK"

# 4. Check Docker
$dockerCmd = Get-Command docker -ErrorAction SilentlyContinue
if (-not $dockerCmd) {
    Write-Error "Docker not found. Install and start Docker Desktop, then re-run this script."
    exit 1
}
$prevEap = $ErrorActionPreference
$ErrorActionPreference = "Continue"
$null = cmd /c "docker info >nul 2>&1"
$dockerOk = ($LASTEXITCODE -eq 0)
$ErrorActionPreference = $prevEap
if (-not $dockerOk) {
    Write-Error "Docker daemon is not running. Start Docker Desktop and wait until it is ready."
    exit 1
}

# 5. Check free disk space (~2.5 GB needed for cache + ISO copy)
if (-not (Test-Path -LiteralPath $OutDir)) {
    New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
}
$OutRoot = [System.IO.Path]::GetPathRoot((Resolve-Path -LiteralPath $OutDir).Path)
$driveLetter = $OutRoot.TrimEnd('\', ':')
$drive = Get-PSDrive -Name $driveLetter -ErrorAction SilentlyContinue
if ($drive -and $drive.Free -lt 2684354560) {
    $freeGb = [math]::Round($drive.Free / 1GB, 2)
    Write-Error "Not enough free disk space on ${driveLetter}: (${freeGb} GB free, at least 2.5 GB recommended)."
    exit 1
}

if ($Clean -and (Test-Path -LiteralPath $WorkDir)) {
    Write-Host "[builder] Cleaning build cache..."
    Remove-Item -LiteralPath $WorkDir -Recurse -Force
}
if (-not (Test-Path -LiteralPath $WorkDir)) {
    New-Item -ItemType Directory -Path $WorkDir -Force | Out-Null
}

# Git hash for build id (optional if built from a source tarball/ZIP without .git)
$GitHash = "release"
if ((Test-Path -LiteralPath (Join-Path $RepoRoot ".git")) -and (Get-Command git -ErrorAction SilentlyContinue)) {
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    $gh = git -C $RepoRoot rev-parse --short HEAD 2>$null
    if ($LASTEXITCODE -eq 0 -and $gh) {
        $GitHash = $gh.Trim()
        $dirty = git -C $RepoRoot status --porcelain --untracked-files=no 2>$null
        if ($dirty) { $GitHash = "$GitHash-dirty" }
    }
    $ErrorActionPreference = $prevEap
}

# Stage EBOOT in a temporary directory outside the repo
$TempEbootDir = Join-Path ([System.IO.Path]::GetTempPath()) ("tkdr-eboot-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $TempEbootDir -Force | Out-Null

$sw = [System.Diagnostics.Stopwatch]::StartNew()
try {
    Copy-Item -LiteralPath $EbootPath -Destination (Join-Path $TempEbootDir "tkpsp.elf") -Force
    $IconPath = $Icon
    if (-not $IconPath) {
        $LocalIcon = Join-Path $RepoRoot "local\icon.jpg"
        if (Test-Path -LiteralPath $LocalIcon -PathType Leaf) { $IconPath = $LocalIcon }
    }
    if ($IconPath) {
        if (-not (Test-Path -LiteralPath $IconPath -PathType Leaf)) {
            Write-Error "Icon file not found: $(Split-Path -Leaf $IconPath)"
            exit 1
        }
        $iconMagic = Read-MagicBytes $IconPath 4
        $isJpg = ($iconMagic.Length -ge 3 -and $iconMagic[0] -eq 0xFF -and $iconMagic[1] -eq 0xD8 -and $iconMagic[2] -eq 0xFF)
        $isPng = ($iconMagic.Length -ge 4 -and $iconMagic[0] -eq 0x89 -and $iconMagic[1] -eq 0x50 -and $iconMagic[2] -eq 0x4E -and $iconMagic[3] -eq 0x47)
        if (-not $isJpg -and -not $isPng) {
            Write-Error "'$(Split-Path -Leaf $IconPath)' is not a valid JPEG or PNG image."
            exit 1
        }
        Copy-Item -LiteralPath $IconPath -Destination (Join-Path $TempEbootDir "icon.in") -Force
    }

    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    $null = cmd /c "docker image inspect $DOCKER_IMAGE >nul 2>&1"
    $hasImg = ($LASTEXITCODE -eq 0)
    $ErrorActionPreference = $prevEap
    if (-not $hasImg) {
        Write-Host "[builder] Downloading devkitA64 Docker image (first run, ~1.5 GB)..."
        $prevEap = $ErrorActionPreference; $ErrorActionPreference = "Continue"
        docker pull $DOCKER_IMAGE
        $pullExit = $LASTEXITCODE
        $ErrorActionPreference = $prevEap
        if ($pullExit -ne 0) { Write-Error "Failed to pull Docker image $DOCKER_IMAGE."; exit $pullExit }
    }

    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    docker run --rm `
        -e "TKDR_GIT_HASH=$GitHash" `
        -v "${RepoRoot}:/src:ro" `
        -v "${WorkDir}:/work" `
        -v "${TempEbootDir}:/eboot:ro" `
        -w /work `
        $DOCKER_IMAGE `
        sh -c "tr -d '\r' < /src/builder/builder_inner.sh | sh"
    $dockerExit = $LASTEXITCODE
    $ErrorActionPreference = $prevEap

    if ($dockerExit -ne 0) {
        $failedBuild = Join-Path $WorkDir "build"
        if (Test-Path $failedBuild) { Remove-Item -Recurse -Force $failedBuild -ErrorAction SilentlyContinue }
        Write-Error "Docker build failed with exit code $dockerExit."
        exit $dockerExit
    }

    Write-Host "[4/4] Packaging SD card folder..."
    $SdAppDir = Join-Path $OutDir "switch\tkdr-nx"
    $LogsDir = Join-Path $SdAppDir "logs"
    New-Item -ItemType Directory -Path $SdAppDir -Force | Out-Null
    New-Item -ItemType Directory -Path $LogsDir -Force | Out-Null

    Copy-Item -LiteralPath (Join-Path $WorkDir "build\tkdr-nx.nro") -Destination (Join-Path $SdAppDir "tkdr-nx.nro") -Force
    Copy-Item -LiteralPath (Join-Path $WorkDir "gen\image.bin") -Destination (Join-Path $SdAppDir "image.bin") -Force
    Copy-Item -LiteralPath (Join-Path $RepoRoot "nx\release\config.txt") -Destination (Join-Path $SdAppDir "config.txt") -Force

    $TargetIso = Join-Path $SdAppDir "game.iso"
    if (Test-Path -LiteralPath $TargetIso) {
        Remove-Item -LiteralPath $TargetIso -Force
    }
    $linked = $false
    if ($LinkIso) {
        try {
            New-Item -ItemType HardLink -Path $TargetIso -Target $IsoPath -ErrorAction Stop | Out-Null
            $linked = $true
            Write-Host "  game.iso: hardlinked (~1.63 GB)"
        } catch {
            Write-Host "  game.iso: hardlink unavailable across volumes, copying (~1.63 GB)..."
        }
    }
    if (-not $linked) {
        Write-Host "  game.iso: copying ~1.63 GB (this may take a moment)..."
        Copy-Item -LiteralPath $IsoPath -Destination $TargetIso -Force
    }

    if ($T5Dir -or $TexPack) {
        $addScript = Join-Path $PSScriptRoot "add_t5.ps1"
        $addParams = @{ OutDir = $OutDir }
        if ($T5Dir) { $addParams.T5Dir = $T5Dir; $addParams.Iso = $IsoPath; $addParams.Eboot = $EbootPath }
        if ($TexPack) { $addParams.TexPack = $TexPack }
        & $addScript @addParams
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }

    $sw.Stop()
    $elapsed = [math]::Round($sw.Elapsed.TotalSeconds, 1)
    Write-Host ""
    Write-Host "Done in ${elapsed}s!"
    Write-Host "SD card folder ready at: $SdAppDir"
    Write-Host "Copy the 'switch' folder to the root of your Switch SD card (sdmc:/switch/tkdr-nx/)."
} finally {
    if (Test-Path -LiteralPath $TempEbootDir) {
        Remove-Item -LiteralPath $TempEbootDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}
