<#
.SYNOPSIS
    Optional local helper to add Tekken 5 stages, Tekken 5 music, and/or an HD texture pack
    to your tkdr-nx SD card folder.
.DESCRIPTION
    -T5Dir <NPUB30009/USRDIR>: folder with decrypted EBOOT.elf (or EBOOT.BIN.elf) + T55DATA1.BIN
      (extracts both 15 Tekken 5 stages and 20 Tekken 5 music tracks automatically).
    -TexPack <path>: PPSSPP ULUS10139 texture pack (.zip, .7z, or folder containing textures.ini).
#>
param(
    [string]$OutDir = "",
    [string]$T5Dir = "",
    [string]$T5Eboot = "",
    [string]$T5Data = "",
    [string]$T5MusicDir = "",
    [string]$Iso = "",
    [string]$Eboot = "",
    [string]$TexPack = "",
    [string]$TexPackDir = "",
    [int]$Threads = 8
)

$ErrorActionPreference = "Stop"
$DOCKER_IMAGE = "devkitpro/devkita64@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282"
$TOOLS_IMAGE = "tkdr-nx-tools:4"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
if (-not $OutDir) { $OutDir = Join-Path $RepoRoot "build\sd" }
$SdAppDir = Join-Path $OutDir "switch\tkdr-nx"

if (-not $TexPack -and $TexPackDir) { $TexPack = $TexPackDir }

if (-not $T5Dir -and -not $T5Eboot -and -not $T5Data -and -not $T5MusicDir -and -not $TexPack) {
    Write-Host "Nothing to do. Specify at least one of:"
    Write-Host "  -T5Dir <NPUB30009/USRDIR> [-Iso <game.iso>]   (T5 stages + music)"
    Write-Host "  -T5Eboot <EBOOT.elf> -T5Data <T55DATA1.BIN>    (T5 stages)"
    Write-Host "  -T5MusicDir <dir> -Iso <game.iso>              (T5 music from .at3)"
    Write-Host "  -TexPack <pack.zip|.7z|ULUS10139_dir>       (HD textures -> BC7 .dds)"
    exit 0
}

$prevEap = $ErrorActionPreference
$ErrorActionPreference = "Continue"
$null = cmd /c "docker info >nul 2>&1"
$dockerOk = ($LASTEXITCODE -eq 0)
$ErrorActionPreference = $prevEap
if (-not $dockerOk) {
    Write-Error "Docker daemon is not running. Start Docker Desktop first."
    exit 1
}

function Read-BytesAt([string]$Path, [long]$Offset, [int]$Count) {
    $fs = [System.IO.File]::OpenRead($Path)
    try {
        $fs.Seek($Offset, [System.IO.SeekOrigin]::Begin) | Out-Null
        $buf = New-Object byte[] $Count
        $read = $fs.Read($buf, 0, $Count)
        return $buf[0..($read - 1)]
    } finally {
        $fs.Dispose()
    }
}

function Ensure-ToolsImage {
    $prev = $ErrorActionPreference; $ErrorActionPreference = "Continue"
    $null = cmd /c "docker image inspect $TOOLS_IMAGE >nul 2>&1"
    $has = ($LASTEXITCODE -eq 0)
    $ErrorActionPreference = $prev
    if (-not $has) {
        Write-Host "[builder] Building local tools image ($TOOLS_IMAGE with ffmpeg for ATRAC3plus)..."
        $prev = $ErrorActionPreference; $ErrorActionPreference = "Continue"
        docker build -t $TOOLS_IMAGE -f (Join-Path $RepoRoot "builder\Dockerfile.tools") (Join-Path $RepoRoot "builder")
        $rc = $LASTEXITCODE
        $ErrorActionPreference = $prev
        if ($rc -ne 0) { Write-Error "Failed to build $TOOLS_IMAGE."; exit $rc }
    }
}

# Resolve -T5Dir if given
$WantT5MusicFromData = $false
if ($T5Dir) {
    if (-not (Test-Path -LiteralPath $T5Dir -PathType Container)) {
        Write-Error "T5 folder not found: $(Split-Path -Leaf $T5Dir)"
        exit 1
    }
    $c1 = Join-Path $T5Dir "EBOOT.elf"
    $c2 = Join-Path $T5Dir "EBOOT.BIN.elf"
    if (Test-Path -LiteralPath $c1 -PathType Leaf) { $T5Eboot = $c1 }
    elseif (Test-Path -LiteralPath $c2 -PathType Leaf) { $T5Eboot = $c2 }
    else {
        Write-Error "Decrypted EBOOT.elf (or EBOOT.BIN.elf) not found in T5 folder. Decrypt EBOOT.BIN in RPCS3 first (Utilities -> Decrypt PS3 Binaries)."
        exit 1
    }
    $d1 = Join-Path $T5Dir "T55DATA1.BIN"
    if (Test-Path -LiteralPath $d1 -PathType Leaf) { $T5Data = $d1 }
    else {
        Write-Error "T55DATA1.BIN not found in T5 folder."
        exit 1
    }
    $WantT5MusicFromData = $true
}

# Pre-flight validation for T5 files
if ($T5Eboot -or $T5Data) {
    if (-not $T5Eboot -or -not $T5Data) {
        Write-Error "Both EBOOT.elf and T55DATA1.BIN are required."
        exit 1
    }
    if (-not (Test-Path -LiteralPath $T5Eboot -PathType Leaf)) { Write-Error "File not found: $(Split-Path -Leaf $T5Eboot)"; exit 1 }
    if (-not (Test-Path -LiteralPath $T5Data -PathType Leaf)) { Write-Error "File not found: $(Split-Path -Leaf $T5Data)"; exit 1 }

    $em = Read-BytesAt $T5Eboot 0 6
    if ($em.Length -lt 6 -or $em[0] -ne 0x7F -or $em[1] -ne 0x45 -or $em[2] -ne 0x4C -or $em[3] -ne 0x46 -or $em[4] -ne 2 -or $em[5] -ne 2) {
        Write-Error "'$(Split-Path -Leaf $T5Eboot)' is not a decrypted big-endian PS3 ELF64. Decrypt EBOOT.BIN in RPCS3 first."
        exit 1
    }
    $dataItem = Get-Item -LiteralPath $T5Data
    if ($dataItem.Length -lt 200MB) {
        Write-Error "'$(Split-Path -Leaf $T5Data)' is too small to be Tekken 5 DR T55DATA1.BIN."
        exit 1
    }
    $dm = Read-BytesAt $T5Data 0x0AAC5000 4
    if ($dm.Length -lt 4 -or [System.Text.Encoding]::ASCII.GetString($dm) -ne "RIFF") {
        Write-Error "'$(Split-Path -Leaf $T5Data)' does not match Tekken 5: Dark Resurrection (NPUB30009) T55DATA1.BIN."
        exit 1
    }
}

New-Item -ItemType Directory -Path $SdAppDir -Force | Out-Null

# 1. Tekken 5 Stages
if ($T5Eboot -and $T5Data) {
    $EbootHost = (Resolve-Path -LiteralPath $T5Eboot).Path
    $DataHost = (Resolve-Path -LiteralPath $T5Data).Path
    $StagesOut = Join-Path $SdAppDir "stages\t5"
    New-Item -ItemType Directory -Path $StagesOut -Force | Out-Null

    Write-Host "[T5 Stages] Extracting 15 classic Tekken 5 stages..."
    Ensure-ToolsImage
    $TempIn = Join-Path ([System.IO.Path]::GetTempPath()) ("tkdr-t5in-" + [guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Path $TempIn -Force | Out-Null
    try {
        try { New-Item -ItemType HardLink -Path (Join-Path $TempIn "EBOOT.elf") -Target $EbootHost -ErrorAction Stop | Out-Null }
        catch { Copy-Item -LiteralPath $EbootHost -Destination (Join-Path $TempIn "EBOOT.elf") -Force }
        try { New-Item -ItemType HardLink -Path (Join-Path $TempIn "T55DATA1.BIN") -Target $DataHost -ErrorAction Stop | Out-Null }
        catch { Copy-Item -LiteralPath $DataHost -Destination (Join-Path $TempIn "T55DATA1.BIN") -Force }

        $prevEap = $ErrorActionPreference; $ErrorActionPreference = "Continue"
        docker run --rm `
            -v "${RepoRoot}:/src:ro" `
            -v "${TempIn}:/t5in:ro" `
            -v "${StagesOut}:/t5out" `
            $TOOLS_IMAGE `
            python3 /src/nx/tools/t5stages/extract.py --eboot /t5in/EBOOT.elf --data /t5in/T55DATA1.BIN --all --out /t5out
        $rc = $LASTEXITCODE
        $ErrorActionPreference = $prevEap
        if ($rc -ne 0) { Write-Error "Stage extraction failed (exit $rc)."; exit $rc }

        $MhoIso = if ($Iso) { $Iso } elseif (Test-Path -LiteralPath (Join-Path $SdAppDir "game.iso")) { Join-Path $SdAppDir "game.iso" } else { "" }
        if ($MhoIso -and $Eboot -and (Test-Path -LiteralPath $MhoIso) -and (Test-Path -LiteralPath $Eboot)) {
            Write-Host "[T5 Stages] Generating TDR stage patch packs (tdr_*.pak: cracks, walls, weather fixes)..."
            $MhoIsoHost = (Resolve-Path -LiteralPath $MhoIso).Path
            $MhoEbHost = (Resolve-Path -LiteralPath $Eboot).Path
            try { New-Item -ItemType HardLink -Path (Join-Path $TempIn "game.iso") -Target $MhoIsoHost -ErrorAction Stop | Out-Null }
            catch { Copy-Item -LiteralPath $MhoIsoHost -Destination (Join-Path $TempIn "game.iso") -Force }
            Copy-Item -LiteralPath $MhoEbHost -Destination (Join-Path $TempIn "psp_eboot.bin") -Force
            $prevEap = $ErrorActionPreference; $ErrorActionPreference = "Continue"
            docker run --rm `
                -e "TKDR_ISO=/t5in/game.iso" `
                -e "TKDR_PSP_ELF=/t5in/psp_eboot.bin" `
                -e "TKDR_PS3_DIR=/t5in" `
                -v "${RepoRoot}:/src:ro" `
                -v "${TempIn}:/t5in:ro" `
                -v "${StagesOut}:/t5out" `
                $TOOLS_IMAGE `
                python3 /src/nx/tools/t5stages/mho_pack.py --out /t5out
            $rc = $LASTEXITCODE
            $ErrorActionPreference = $prevEap
            if ($rc -ne 0) { Write-Error "TDR stage patch pack generation failed (exit $rc)."; exit $rc }
        } else {
            Write-Host "[T5 Stages] Note: pass -Iso and -Eboot to also generate tdr_*.pak (ground cracks / weather fixes)."
        }
        Write-Host "[T5 Stages] Done -> $StagesOut"
    } finally {
        Remove-Item $TempIn -Recurse -Force -ErrorAction SilentlyContinue
    }
}

# 2. Tekken 5 Music (from T55DATA1.BIN or from explicit .at3 folder)
if ($WantT5MusicFromData -or $T5MusicDir) {
    if (-not $Iso) {
        $DefaultIso = Join-Path $SdAppDir "game.iso"
        if (Test-Path -LiteralPath $DefaultIso -PathType Leaf) { $Iso = $DefaultIso }
        else { Write-Error "-Iso <game.iso> is required for T5 music conversion (or build the base NRO first)."; exit 1 }
    }
    if (-not (Test-Path -LiteralPath $Iso -PathType Leaf)) { Write-Error "ISO not found: $(Split-Path -Leaf $Iso)"; exit 1 }
    $IsoHost = (Resolve-Path -LiteralPath $Iso).Path
    $MusicOut = Join-Path $SdAppDir "music\t5"
    New-Item -ItemType Directory -Path $MusicOut -Force | Out-Null

    Ensure-ToolsImage

    $TempWork = Join-Path ([System.IO.Path]::GetTempPath()) ("tkdr-t5mus-" + [guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Path $TempWork -Force | Out-Null
    try {
        try { New-Item -ItemType HardLink -Path (Join-Path $TempWork "game.iso") -Target $IsoHost -ErrorAction Stop | Out-Null }
        catch { Copy-Item -LiteralPath $IsoHost -Destination (Join-Path $TempWork "game.iso") -Force }

        $At3Src = Join-Path $TempWork "at3"
        New-Item -ItemType Directory -Path $At3Src -Force | Out-Null

        if ($WantT5MusicFromData) {
            $DataHost = (Resolve-Path -LiteralPath $T5Data).Path
            try { New-Item -ItemType HardLink -Path (Join-Path $TempWork "T55DATA1.BIN") -Target $DataHost -ErrorAction Stop | Out-Null }
            catch { Copy-Item -LiteralPath $DataHost -Destination (Join-Path $TempWork "T55DATA1.BIN") -Force }

            Write-Host "[T5 Music] Extracting .at3 tracks from T55DATA1.BIN..."
            $prevEap = $ErrorActionPreference; $ErrorActionPreference = "Continue"
            docker run --rm -v "${RepoRoot}:/src:ro" -v "${TempWork}:/w" $TOOLS_IMAGE `
                python3 /src/nx/tools/t5music/extract_at3.py --data /w/T55DATA1.BIN --out /w/at3
            $rc = $LASTEXITCODE
            $ErrorActionPreference = $prevEap
            if ($rc -ne 0) { Write-Error "Failed extracting .at3 tracks from T55DATA1.BIN."; exit $rc }
        } else {
            if (-not (Test-Path -LiteralPath $T5MusicDir -PathType Container)) { Write-Error "Directory not found: $(Split-Path -Leaf $T5MusicDir)"; exit 1 }
            Copy-Item -LiteralPath (Join-Path $T5MusicDir "*.at3") -Destination $At3Src -Force
        }

        Write-Host "[T5 Music] Converting 20 tracks to .npsf inside Docker..."
        $prevEap = $ErrorActionPreference; $ErrorActionPreference = "Continue"
        docker run --rm `
            -v "${RepoRoot}:/src:ro" `
            -v "${TempWork}:/w" `
            -v "${MusicOut}:/out" `
            $TOOLS_IMAGE `
            sh -c "tr -d '\r' < /src/builder/t5music_inner.sh | sh"
        $rc = $LASTEXITCODE
        $ErrorActionPreference = $prevEap
        if ($rc -ne 0) { Write-Error "NPSF encoding failed (exit $rc)."; exit $rc }
        Write-Host "[T5 Music] Done -> $MusicOut"
    } finally {
        Remove-Item $TempWork -Recurse -Force -ErrorAction SilentlyContinue
    }
}

# 3. HD Texture Pack (PPSSPP .zip, .7z, or folder -> BC7 .dds)
if ($TexPack) {
    $TempTexUnzip = $null
    try {
        $PackDir = $null
        if (Test-Path -LiteralPath $TexPack -PathType Leaf) {
            $ext = [System.IO.Path]::GetExtension($TexPack).ToLowerInvariant()
            if ($ext -ne ".zip" -and $ext -ne ".7z") {
                Write-Error "Texture pack file must be a .zip, .7z, or a folder containing textures.ini."
                exit 1
            }
            $TempTexUnzip = Join-Path ([System.IO.Path]::GetTempPath()) ("tkdr-texzip-" + [guid]::NewGuid().ToString("N"))
            New-Item -ItemType Directory -Path $TempTexUnzip -Force | Out-Null
            Write-Host "[Textures] Extracting texture pack ($ext)..."
            if ($ext -eq ".zip") {
                Expand-Archive -LiteralPath $TexPack -DestinationPath $TempTexUnzip -Force
            } else {
                Ensure-ToolsImage
                $ArcHost = (Resolve-Path -LiteralPath $TexPack).Path
                $prevEap = $ErrorActionPreference; $ErrorActionPreference = "Continue"
                docker run --rm -v "${ArcHost}:/in.7z:ro" -v "${TempTexUnzip}:/u" $TOOLS_IMAGE 7z x -y -o/u /in.7z | Out-Null
                $rc = $LASTEXITCODE
                $ErrorActionPreference = $prevEap
                if ($rc -ne 0) { Write-Error "Failed to extract .7z archive (exit $rc)."; exit $rc }
            }
            $ini = Get-ChildItem -LiteralPath $TempTexUnzip -Filter "textures.ini" -Recurse -File | Select-Object -First 1
            if (-not $ini) {
                Write-Error "Invalid texture pack archive: textures.ini not found."
                exit 1
            }
            $PackDir = $ini.DirectoryName
        } elseif (Test-Path -LiteralPath $TexPack -PathType Container) {
            $PackDir = (Resolve-Path -LiteralPath $TexPack).Path
            if (-not (Test-Path -LiteralPath (Join-Path $PackDir "textures.ini") -PathType Leaf)) {
                $sub = Join-Path $PackDir "ULUS10139"
                if (Test-Path -LiteralPath (Join-Path $sub "textures.ini") -PathType Leaf) {
                    $PackDir = $sub
                } else {
                    Write-Error "Invalid texture pack folder: textures.ini not found."
                    exit 1
                }
            }
        } else {
            Write-Error "Texture pack not found: $(Split-Path -Leaf $TexPack)"
            exit 1
        }

        $TexOut = Join-Path $SdAppDir "textures\ULUS10139"
        New-Item -ItemType Directory -Path $TexOut -Force | Out-Null

        Write-Host "[Textures] Converting PPSSPP PNG pack to BC7 .dds ($Threads threads)..."
        $prevEap = $ErrorActionPreference; $ErrorActionPreference = "Continue"
        docker run --rm `
            -v "${RepoRoot}:/src:ro" `
            -v "${PackDir}:/in:ro" `
            -v "${TexOut}:/out" `
            $DOCKER_IMAGE `
            sh -c "set -e; gcc -O2 -pthread -o /tmp/png2dds /src/nx/tools/texpack/png2dds.c /src/third_party/bc7enc/bc7enc.c -lm; /tmp/png2dds /in /out $Threads 0"
        $rc = $LASTEXITCODE
        $ErrorActionPreference = $prevEap
        if ($rc -ne 0) { Write-Error "Texture conversion failed (exit $rc)."; exit $rc }
        Write-Host "[Textures] Done -> $TexOut"
    } finally {
        if ($TempTexUnzip -and (Test-Path -LiteralPath $TempTexUnzip)) {
            Remove-Item $TempTexUnzip -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}
