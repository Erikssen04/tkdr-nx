# tkdr-nx Builder (Windows PowerShell 5.1 WinForms GUI)
# Launched by "tkdr-nx Builder.bat" in the repository root.
# Keep this file pure ASCII (PowerShell 5.1 reads BOM-less scripts in ANSI).

Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
Add-Type -AssemblyName System.IO.Compression.FileSystem
[System.Windows.Forms.Application]::EnableVisualStyles()

$EXPECTED_ISO_SHA1 = "8193a65dee49685db49284408c89bdb35324bc32"
$EXPECTED_EBOOT_SHA1 = "b9a0e3292738a833f4f8077e3959c3a0652c42cd"
$DOCKER_URL = "https://desktop.docker.com/win/main/amd64/Docker%20Desktop%20Installer.exe"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$LocalApp = if ($env:LOCALAPPDATA) { $env:LOCALAPPDATA } else { [System.IO.Path]::GetTempPath() }
$WorkDir = Join-Path $LocalApp "tkdr-nx-builder"
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
$SettingsFile = Join-Path $WorkDir "gui-settings.json"
$OutRoot = Join-Path $RepoRoot "build\sd"
$SdAppDir = Join-Path $OutRoot "switch\tkdr-nx"
$LogFile = Join-Path $WorkDir "gui-last-run.log"

$DockerBin = Join-Path $env:ProgramFiles "Docker\Docker\resources\bin"
$DockerDesktop = Join-Path $env:ProgramFiles "Docker\Docker\Docker Desktop.exe"
if (Test-Path $DockerBin) { $env:PATH = "$DockerBin;$env:PATH" }

# Blue theme palette
$C_BG       = [System.Drawing.Color]::FromArgb(238, 244, 251)
$C_CARD     = [System.Drawing.Color]::FromArgb(255, 255, 255)
$C_HDR      = [System.Drawing.Color]::FromArgb(27, 54, 93)
$C_PRIMARY  = [System.Drawing.Color]::FromArgb(37, 99, 235)
$C_PRIMARY2 = [System.Drawing.Color]::FromArgb(29, 78, 216)
$C_SEC_BG   = [System.Drawing.Color]::FromArgb(219, 234, 254)
$C_SEC_FG   = [System.Drawing.Color]::FromArgb(30, 58, 138)
$C_LOG_BG   = [System.Drawing.Color]::FromArgb(15, 23, 42)
$C_LOG_FG   = [System.Drawing.Color]::FromArgb(226, 232, 240)
$C_TEXT     = [System.Drawing.Color]::FromArgb(30, 41, 59)

$script:ActiveProc = $null
$script:LogPos = 0

function Load-Settings {
    $d = @{ iso = ""; eboot = ""; icon = ""; t5dir = ""; texpack = "" }
    if (Test-Path -LiteralPath $SettingsFile) {
        try {
            $j = Get-Content -LiteralPath $SettingsFile -Raw | ConvertFrom-Json
            foreach ($k in @($d.Keys)) { if ($j.$k) { $d[$k] = [string]$j.$k } }
        } catch {}
    }
    if (-not $d.icon) {
        $li = Join-Path $RepoRoot "local\icon.jpg"
        if (Test-Path -LiteralPath $li -PathType Leaf) { $d.icon = $li }
    }
    return $d
}

function Save-Settings {
    $obj = [ordered]@{
        iso = $tbIso.Text.Trim()
        eboot = $tbEboot.Text.Trim()
        icon = $tbIcon.Text.Trim()
        t5dir = $tbT5Dir.Text.Trim()
        texpack = $tbTexPack.Text.Trim()
    }
    $obj | ConvertTo-Json | Set-Content -LiteralPath $SettingsFile -Encoding UTF8
}

function Read-BytesAt([string]$Path, [long]$Offset, [int]$Count) {
    $fs = [System.IO.File]::OpenRead($Path)
    try {
        $fs.Seek($Offset, [System.IO.SeekOrigin]::Begin) | Out-Null
        $buf = New-Object byte[] $Count
        $read = $fs.Read($buf, 0, $Count)
        return $buf[0..($read - 1)]
    } finally { $fs.Dispose() }
}

function Test-DockerReady {
    $prev = $ErrorActionPreference; $ErrorActionPreference = "Continue"
    $null = cmd /c "docker info >nul 2>&1"
    $ok = ($LASTEXITCODE -eq 0)
    $ErrorActionPreference = $prev
    return $ok
}

function Log-Line([string]$msg) { $tbLog.AppendText($msg + [Environment]::NewLine) }

function Style-SecondaryBtn($b) {
    $b.FlatStyle = "Flat"
    $b.FlatAppearance.BorderColor = [System.Drawing.Color]::FromArgb(147, 197, 253)
    $b.BackColor = $C_SEC_BG
    $b.ForeColor = $C_SEC_FG
}

function Style-PrimaryBtn($b, $bg) {
    $b.FlatStyle = "Flat"
    $b.FlatAppearance.BorderSize = 0
    $b.BackColor = $bg
    $b.ForeColor = [System.Drawing.Color]::White
}

function Pick-File([string]$filter, [System.Windows.Forms.TextBox]$target) {
    $dlg = New-Object System.Windows.Forms.OpenFileDialog
    $dlg.Filter = $filter
    if ($target.Text -and (Test-Path -LiteralPath (Split-Path $target.Text -Parent) -ErrorAction SilentlyContinue)) {
        $dlg.InitialDirectory = Split-Path $target.Text -Parent
    }
    if ($dlg.ShowDialog() -eq [System.Windows.Forms.DialogResult]::OK) {
        $target.Text = $dlg.FileName
        Save-Settings
    }
}

function Pick-Folder([string]$desc, [System.Windows.Forms.TextBox]$target) {
    $dlg = New-Object System.Windows.Forms.FolderBrowserDialog
    $dlg.Description = $desc
    if ($target.Text -and (Test-Path -LiteralPath $target.Text)) { $dlg.SelectedPath = $target.Text }
    if ($dlg.ShowDialog() -eq [System.Windows.Forms.DialogResult]::OK) {
        $target.Text = $dlg.SelectedPath
        Save-Settings
    }
}

function Refresh-Drives {
    $cbDrive.Items.Clear()
    $vols = Get-CimInstance -ClassName Win32_LogicalDisk -Filter "DriveType=2" -ErrorAction SilentlyContinue
    foreach ($v in $vols) {
        $label = if ($v.VolumeName) { "$($v.DeviceID) ($($v.VolumeName))" } else { "$($v.DeviceID) (Removable)" }
        [void]$cbDrive.Items.Add($label)
    }
    if ($cbDrive.Items.Count -gt 0) { $cbDrive.SelectedIndex = 0 }
}

function Update-Status {
    if (Test-DockerReady) {
        $lblDocker.Text = "Docker Desktop: Ready"
        $lblDocker.ForeColor = [System.Drawing.Color]::FromArgb(22, 163, 74)
        $btnDocker.Text = "Check Docker"
    } elseif (Get-Command docker -ErrorAction SilentlyContinue) {
        $lblDocker.Text = "Docker Desktop: Installed, not running"
        $lblDocker.ForeColor = [System.Drawing.Color]::FromArgb(217, 119, 6)
        $btnDocker.Text = "Start Docker"
    } else {
        $lblDocker.Text = "Docker Desktop: Not installed"
        $lblDocker.ForeColor = [System.Drawing.Color]::FromArgb(220, 38, 38)
        $btnDocker.Text = "Install Docker"
    }
    $nro = Join-Path $SdAppDir "tkdr-nx.nro"
    $btnCopySd.Enabled = ($null -eq $script:ActiveProc) -and (Test-Path -LiteralPath $nro) -and ($cbDrive.Items.Count -gt 0)
    $btnOpenOut.Enabled = (Test-Path -LiteralPath $SdAppDir)
}

function Set-Busy([bool]$busy) {
    $btnBuild.Enabled = -not $busy
    $btnCleanBuild.Enabled = -not $busy
    $btnDocker.Enabled = -not $busy
    $btnCopySd.Enabled = (-not $busy) -and (Test-Path -LiteralPath (Join-Path $SdAppDir "tkdr-nx.nro")) -and ($cbDrive.Items.Count -gt 0)
}

function Show-Err([string]$msg) {
    [System.Windows.Forms.MessageBox]::Show($msg, "Incompatible or Missing Input", "OK", "Error") | Out-Null
}

function Ensure-DockerReadyForBuild {
    if (Test-DockerReady) { return $true }
    if (Test-Path $DockerDesktop) {
        $lblStep.Text = "Starting Docker Desktop..."
        $pbProgress.Value = 3
        Log-Line "Docker Desktop is not running. Starting Docker Desktop automatically..."
        Start-Process $DockerDesktop
        for ($i = 0; $i -lt 45; $i++) {
            [System.Windows.Forms.Application]::DoEvents()
            Start-Sleep -Seconds 2
            if (Test-DockerReady) {
                Update-Status
                Log-Line "Docker Desktop is ready."
                return $true
            }
        }
        Update-Status
        Show-Err "Docker Desktop took too long to start. Wait until it says Running, then click Build again."
        return $false
    }
    Show-Err "Docker Desktop is not installed. Click 'Install Docker' first."
    return $false
}

function Validate-AllInputs {
    if (-not (Ensure-DockerReadyForBuild)) { return $false }
    $iso = $tbIso.Text.Trim()
    $eboot = $tbEboot.Text.Trim()
    if (-not $iso -or -not (Test-Path -LiteralPath $iso -PathType Leaf)) { Show-Err "Select a valid Tekken: Dark Resurrection (USA) .iso file."; return $false }
    if (-not $eboot -or -not (Test-Path -LiteralPath $eboot -PathType Leaf)) { Show-Err "Select a valid decrypted ULUS-10139 EBOOT file."; return $false }

    $isoMagic = Read-BytesAt $iso 0 4
    if ($isoMagic.Length -ge 4 -and [System.Text.Encoding]::ASCII.GetString($isoMagic) -eq "CISO") {
        Show-Err "The selected file is a compressed .cso image. Decompress it to a standard .iso first (e.g. tools/cso2iso.py)."
        return $false
    }
    $ebMagic = Read-BytesAt $eboot 0 4
    if ($ebMagic.Length -ge 4 -and [System.Text.Encoding]::ASCII.GetString($ebMagic) -eq "~PSP") {
        Show-Err "The selected EBOOT is still encrypted (~PSP). Dump the decrypted EBOOT in PPSSPP (Settings -> Tools -> Developer tools -> Dump decrypted EBOOT.BIN on game boot)."
        return $false
    }
    if ($ebMagic.Length -lt 4 -or $ebMagic[0] -ne 0x7F -or $ebMagic[1] -ne 0x45 -or $ebMagic[2] -ne 0x4C -or $ebMagic[3] -ne 0x46) {
        Show-Err "The selected EBOOT is not a valid ELF executable."
        return $false
    }

    $tbLog.Clear()
    $pbProgress.Value = 5
    $lblStep.Text = "Validating ISO and EBOOT SHA-1 hashes..."
    Log-Line "Validating ISO and EBOOT SHA-1 hashes..."
    [System.Windows.Forms.Application]::DoEvents()

    $isoSha = (Get-FileHash -LiteralPath $iso -Algorithm SHA1).Hash.ToLowerInvariant()
    if ($isoSha -ne $EXPECTED_ISO_SHA1) {
        $pbProgress.Value = 0; $lblStep.Text = "Validation failed"
        Show-Err "ISO SHA-1 mismatch ($isoSha). Only Tekken: Dark Resurrection ULUS-10139 (USA) v1.00 is supported."
        return $false
    }
    $ebSha = (Get-FileHash -LiteralPath $eboot -Algorithm SHA1).Hash.ToLowerInvariant()
    if ($ebSha -ne $EXPECTED_EBOOT_SHA1) {
        $pbProgress.Value = 0; $lblStep.Text = "Validation failed"
        Show-Err "EBOOT SHA-1 mismatch ($ebSha). Expected decrypted ULUS-10139 v1.00 EBOOT."
        return $false
    }

    $icon = $tbIcon.Text.Trim()
    if ($icon) {
        if (-not (Test-Path -LiteralPath $icon -PathType Leaf)) { Show-Err "Selected icon file was not found."; return $false }
        $im = Read-BytesAt $icon 0 4
        $isJpg = ($im.Length -ge 3 -and $im[0] -eq 0xFF -and $im[1] -eq 0xD8 -and $im[2] -eq 0xFF)
        $isPng = ($im.Length -ge 4 -and $im[0] -eq 0x89 -and $im[1] -eq 0x50 -and $im[2] -eq 0x4E -and $im[3] -eq 0x47)
        if (-not $isJpg -and -not $isPng) {
            Show-Err "The selected icon is not a valid JPEG or PNG image."
            return $false
        }
    }

    $t5dir = $tbT5Dir.Text.Trim()
    if ($t5dir) {
        if (-not (Test-Path -LiteralPath $t5dir -PathType Container)) { Show-Err "Tekken 5 USRDIR folder not found."; return $false }
        $t5eb = Join-Path $t5dir "EBOOT.elf"
        if (-not (Test-Path -LiteralPath $t5eb -PathType Leaf)) { $t5eb = Join-Path $t5dir "EBOOT.BIN.elf" }
        if (-not (Test-Path -LiteralPath $t5eb -PathType Leaf)) {
            Show-Err "Decrypted EBOOT.elf (or EBOOT.BIN.elf) not found in the Tekken 5 USRDIR folder. Decrypt EBOOT.BIN in RPCS3 first."
            return $false
        }
        $em = Read-BytesAt $t5eb 0 6
        if ($em.Length -lt 6 -or $em[0] -ne 0x7F -or $em[1] -ne 0x45 -or $em[2] -ne 0x4C -or $em[3] -ne 0x46 -or $em[4] -ne 2 -or $em[5] -ne 2) {
            Show-Err "Tekken 5 EBOOT.elf is not a decrypted PS3 big-endian ELF64."
            return $false
        }
        $t5data = Join-Path $t5dir "T55DATA1.BIN"
        if (-not (Test-Path -LiteralPath $t5data -PathType Leaf)) { Show-Err "T55DATA1.BIN not found in the Tekken 5 USRDIR folder."; return $false }
        if ((Get-Item -LiteralPath $t5data).Length -lt 200MB) { Show-Err "T55DATA1.BIN is too small or incomplete."; return $false }
        $dm = Read-BytesAt $t5data 0x0AAC5000 4
        if ($dm.Length -lt 4 -or [System.Text.Encoding]::ASCII.GetString($dm) -ne "RIFF") {
            Show-Err "T55DATA1.BIN does not match Tekken 5: Dark Resurrection (NPUB30009)."
            return $false
        }
    }

    $tex = $tbTexPack.Text.Trim()
    if ($tex) {
        if (Test-Path -LiteralPath $tex -PathType Leaf) {
            $ext = [System.IO.Path]::GetExtension($tex).ToLowerInvariant()
            if ($ext -eq ".zip") {
                try {
                    $zip = [System.IO.Compression.ZipFile]::OpenRead($tex)
                    try {
                        $hasIni = $false
                        foreach ($entry in $zip.Entries) { if ($entry.Name -ieq "textures.ini") { $hasIni = $true; break } }
                        if (-not $hasIni) { Show-Err "The selected texture pack ZIP does not contain textures.ini."; return $false }
                    } finally { $zip.Dispose() }
                } catch { Show-Err "Could not read texture pack ZIP: $($_.Exception.Message)"; return $false }
            } elseif ($ext -eq ".7z") {
                $zm = Read-BytesAt $tex 0 6
                if ($zm.Length -lt 6 -or $zm[0] -ne 0x37 -or $zm[1] -ne 0x7A -or $zm[2] -ne 0xBC -or $zm[3] -ne 0xAF -or $zm[4] -ne 0x27 -or $zm[5] -ne 0x1C) {
                    Show-Err "The selected file is not a valid .7z archive."
                    return $false
                }
            } else {
                Show-Err "Texture pack file must be a .zip, .7z, or a folder."
                return $false
            }
        } elseif (Test-Path -LiteralPath $tex -PathType Container) {
            $ok1 = Test-Path -LiteralPath (Join-Path $tex "textures.ini") -PathType Leaf
            $ok2 = Test-Path -LiteralPath (Join-Path $tex "ULUS10139\textures.ini") -PathType Leaf
            if (-not $ok1 -and -not $ok2) { Show-Err "The selected texture pack folder does not contain textures.ini."; return $false }
        } else { Show-Err "Selected texture pack was not found."; return $false }
    }
    return $true
}

function Process-LogChunk([string]$chunk) {
    $lines = $chunk -split "`r?`n"
    foreach ($ln in $lines) {
        if (-not $ln) { continue }
        # Filter noisy CMake probe lines for cleaner output
        if ($ln -match "^-- (The C|The CXX|Detected multilib|Detecting |Check for working|Found PkgConfig|Checking for module|  Found |Configuring done|Generating done|Build files have been)") {
            continue
        }
        $tbLog.AppendText($ln + [Environment]::NewLine)

        if ($ln -match "^\[1/4\]") { $pbProgress.Value = 12; $lblStep.Text = "Step 1/4: Verifying ISO and EBOOT..." }
        elseif ($ln -match "^\[2/4\]") { $pbProgress.Value = 25; $lblStep.Text = "Step 2/4: Recompiling MIPS -> C..." }
        elseif ($ln -match "^\[3/4\]") { $pbProgress.Value = 40; $lblStep.Text = "Step 3/4: Compiling Switch .nro..." }
        elseif ($ln -match "^\[(\d+)/(\d+)\]\s+(Building|Linking|Generating)") {
            $cur = [int]$matches[1]; $tot = [int]$matches[2]
            if ($tot -gt 0) {
                $pct = 40 + [int](($cur / $tot) * 45)
                if ($pct -gt 85) { $pct = 85 }
                if ($pct -gt $pbProgress.Value) { $pbProgress.Value = $pct }
                $lblStep.Text = "Step 3/4: Compiling ($cur/$tot)..."
            }
        }
        elseif ($ln -match "^\[4/4\]") { $pbProgress.Value = 88; $lblStep.Text = "Step 4/4: Packaging SD card folder..." }
        elseif ($ln -match "^\[T5 Stages\]") { $pbProgress.Value = 92; $lblStep.Text = "Optional: Extracting Tekken 5 stages..." }
        elseif ($ln -match "^\[T5 Music\]") { $pbProgress.Value = 95; $lblStep.Text = "Optional: Converting Tekken 5 music..." }
        elseif ($ln -match "^\[Textures\]") { $pbProgress.Value = 97; $lblStep.Text = "Optional: Converting HD textures to BC7..." }
    }
}

function Run-PsScriptAsync([string]$psCommand) {
    if ($script:ActiveProc) { return }
    Save-Settings
    Set-Busy $true
    $tbLog.Clear()
    $pbProgress.Value = 5
    $lblStep.Text = "Starting..."
    if (Test-Path -LiteralPath $LogFile) { Remove-Item -LiteralPath $LogFile -Force }
    $script:LogPos = 0

    $runner = Join-Path $WorkDir "run_task.ps1"
    $body = @"
`$ErrorActionPreference = 'Continue'
Set-Location -LiteralPath '$($RepoRoot.Replace("'", "''"))'
$psCommand
"@
    [IO.File]::WriteAllText($runner, $body, [System.Text.Encoding]::ASCII)

    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = "cmd.exe"
    $psi.Arguments = "/c powershell.exe -NoProfile -ExecutionPolicy Bypass -File `"$runner`" > `"$LogFile`" 2>&1"
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $script:ActiveProc = [System.Diagnostics.Process]::Start($psi)
    $timer.Start()
}

# --- Form ---
$form = New-Object System.Windows.Forms.Form
$form.Text = "tkdr-nx Builder"
$form.Size = New-Object System.Drawing.Size(760, 680)
$form.MinimumSize = New-Object System.Drawing.Size(710, 620)
$form.StartPosition = "CenterScreen"
$form.BackColor = $C_BG
$form.ForeColor = $C_TEXT
$form.Font = New-Object System.Drawing.Font("Segoe UI", 9)

# Header Banner
$pnlHdr = New-Object System.Windows.Forms.Panel
$pnlHdr.BackColor = $C_HDR
$pnlHdr.Location = New-Object System.Drawing.Point(0, 0)
$pnlHdr.Size = New-Object System.Drawing.Size(760, 54)
$pnlHdr.Anchor = "Top,Left,Right"

$lblTitle = New-Object System.Windows.Forms.Label
$lblTitle.Text = "tkdr-nx Builder"
$lblTitle.Font = New-Object System.Drawing.Font("Segoe UI", 13, [System.Drawing.FontStyle]::Bold)
$lblTitle.ForeColor = [System.Drawing.Color]::White
$lblTitle.Location = New-Object System.Drawing.Point(16, 8)
$lblTitle.Size = New-Object System.Drawing.Size(300, 24)
$pnlHdr.Controls.Add($lblTitle)

$lblSub = New-Object System.Windows.Forms.Label
$lblSub.Text = "Build your own tkdr-nx .nro !"
$lblSub.Font = New-Object System.Drawing.Font("Segoe UI", 8.5)
$lblSub.ForeColor = [System.Drawing.Color]::FromArgb(191, 219, 254)
$lblSub.Location = New-Object System.Drawing.Point(17, 32)
$lblSub.Size = New-Object System.Drawing.Size(450, 16)
$pnlHdr.Controls.Add($lblSub)
$form.Controls.Add($pnlHdr)

$y = 64

# 1. Environment
$grpTools = New-Object System.Windows.Forms.GroupBox
$grpTools.Text = "1. Environment (Docker Desktop + devkitPro)"
$grpTools.BackColor = $C_CARD
$grpTools.ForeColor = $C_HDR
$grpTools.Location = New-Object System.Drawing.Point(14, $y)
$grpTools.Size = New-Object System.Drawing.Size(716, 54)
$grpTools.Anchor = "Top,Left,Right"

$lblDocker = New-Object System.Windows.Forms.Label
$lblDocker.Location = New-Object System.Drawing.Point(12, 22)
$lblDocker.Size = New-Object System.Drawing.Size(420, 22)
$grpTools.Controls.Add($lblDocker)

$btnDocker = New-Object System.Windows.Forms.Button
$btnDocker.Location = New-Object System.Drawing.Point(546, 17)
$btnDocker.Size = New-Object System.Drawing.Size(156, 27)
$btnDocker.Anchor = "Top,Right"
Style-SecondaryBtn $btnDocker
$grpTools.Controls.Add($btnDocker)
$form.Controls.Add($grpTools)
$y += 62

# 2. Game Files
$grpGame = New-Object System.Windows.Forms.GroupBox
$grpGame.Text = "2. Your Game Files (USA ULUS-10139 v1.00)"
$grpGame.BackColor = $C_CARD
$grpGame.ForeColor = $C_HDR
$grpGame.Location = New-Object System.Drawing.Point(14, $y)
$grpGame.Size = New-Object System.Drawing.Size(716, 112)
$grpGame.Anchor = "Top,Left,Right"

function Add-Row($parent, [int]$rowY, [string]$labelText, [ref]$tbRef, [string]$btnText) {
    $lbl = New-Object System.Windows.Forms.Label
    $lbl.Text = $labelText
    $lbl.ForeColor = $C_TEXT
    $lbl.Location = New-Object System.Drawing.Point(12, ($rowY + 3))
    $lbl.Size = New-Object System.Drawing.Size(175, 20)
    $parent.Controls.Add($lbl)

    $tb = New-Object System.Windows.Forms.TextBox
    $tb.Location = New-Object System.Drawing.Point(190, $rowY)
    $tb.Size = New-Object System.Drawing.Size(426, 23)
    $tb.Anchor = "Top,Left,Right"
    $parent.Controls.Add($tb)
    $tbRef.Value = $tb

    $btn = New-Object System.Windows.Forms.Button
    $btn.Text = $btnText
    $btn.Location = New-Object System.Drawing.Point(624, ($rowY - 1))
    $btn.Size = New-Object System.Drawing.Size(78, 25)
    $btn.Anchor = "Top,Right"
    Style-SecondaryBtn $btn
    $parent.Controls.Add($btn)
    return $btn
}

$tbIso = $null; $tbEboot = $null; $tbIcon = $null
$btnIso = Add-Row $grpGame 22 "Game ISO (.iso):" ([ref]$tbIso) "Browse..."
$btnEboot = Add-Row $grpGame 50 "Decrypted EBOOT:" ([ref]$tbEboot) "Browse..."
$btnIcon = Add-Row $grpGame 78 "Icon (.jpg/.png, optional):" ([ref]$tbIcon) "Browse..."
$form.Controls.Add($grpGame)
$y += 120

# 3. Optional Content
$grpOpt = New-Object System.Windows.Forms.GroupBox
$grpOpt.Text = "3. Optional Content (leave blank to skip)"
$grpOpt.BackColor = $C_CARD
$grpOpt.ForeColor = $C_HDR
$grpOpt.Location = New-Object System.Drawing.Point(14, $y)
$grpOpt.Size = New-Object System.Drawing.Size(716, 86)
$grpOpt.Anchor = "Top,Left,Right"

$tbT5Dir = $null
$btnT5Dir = Add-Row $grpOpt 22 "T5 PS3 USRDIR folder:" ([ref]$tbT5Dir) "Folder..."

$lblTex = New-Object System.Windows.Forms.Label
$lblTex.Text = "HD Textures (.zip/.7z/folder):"
$lblTex.ForeColor = $C_TEXT
$lblTex.Location = New-Object System.Drawing.Point(12, 53)
$lblTex.Size = New-Object System.Drawing.Size(175, 20)
$grpOpt.Controls.Add($lblTex)

$tbTexPack = New-Object System.Windows.Forms.TextBox
$tbTexPack.Location = New-Object System.Drawing.Point(190, 50)
$tbTexPack.Size = New-Object System.Drawing.Size(348, 23)
$tbTexPack.Anchor = "Top,Left,Right"
$grpOpt.Controls.Add($tbTexPack)

$btnTexZip = New-Object System.Windows.Forms.Button
$btnTexZip.Text = "ZIP/7z..."
$btnTexZip.Location = New-Object System.Drawing.Point(544, 49)
$btnTexZip.Size = New-Object System.Drawing.Size(74, 25)
$btnTexZip.Anchor = "Top,Right"
Style-SecondaryBtn $btnTexZip
$grpOpt.Controls.Add($btnTexZip)

$btnTexFolder = New-Object System.Windows.Forms.Button
$btnTexFolder.Text = "Folder..."
$btnTexFolder.Location = New-Object System.Drawing.Point(624, 49)
$btnTexFolder.Size = New-Object System.Drawing.Size(78, 25)
$btnTexFolder.Anchor = "Top,Right"
Style-SecondaryBtn $btnTexFolder
$grpOpt.Controls.Add($btnTexFolder)
$form.Controls.Add($grpOpt)
$y += 94

# 4. Actions
$grpAct = New-Object System.Windows.Forms.GroupBox
$grpAct.Text = "4. Build && Copy to SD Card"
$grpAct.BackColor = $C_CARD
$grpAct.ForeColor = $C_HDR
$grpAct.Location = New-Object System.Drawing.Point(14, $y)
$grpAct.Size = New-Object System.Drawing.Size(716, 62)
$grpAct.Anchor = "Top,Left,Right"

$btnBuild = New-Object System.Windows.Forms.Button
$btnBuild.Text = "Build tkdr-nx"
$btnBuild.Font = New-Object System.Drawing.Font("Segoe UI", 9, [System.Drawing.FontStyle]::Bold)
$btnBuild.Location = New-Object System.Drawing.Point(12, 22)
$btnBuild.Size = New-Object System.Drawing.Size(124, 29)
Style-PrimaryBtn $btnBuild $C_PRIMARY
$grpAct.Controls.Add($btnBuild)

$btnCleanBuild = New-Object System.Windows.Forms.Button
$btnCleanBuild.Text = "Clean Rebuild"
$btnCleanBuild.Location = New-Object System.Drawing.Point(142, 22)
$btnCleanBuild.Size = New-Object System.Drawing.Size(106, 29)
Style-SecondaryBtn $btnCleanBuild
$grpAct.Controls.Add($btnCleanBuild)

$btnOpenOut = New-Object System.Windows.Forms.Button
$btnOpenOut.Text = "Open Output"
$btnOpenOut.Location = New-Object System.Drawing.Point(254, 22)
$btnOpenOut.Size = New-Object System.Drawing.Size(96, 29)
Style-SecondaryBtn $btnOpenOut
$grpAct.Controls.Add($btnOpenOut)

$cbDrive = New-Object System.Windows.Forms.ComboBox
$cbDrive.DropDownStyle = "DropDownList"
$cbDrive.Location = New-Object System.Drawing.Point(378, 24)
$cbDrive.Size = New-Object System.Drawing.Size(170, 24)
$cbDrive.Anchor = "Top,Right"
$grpAct.Controls.Add($cbDrive)

$btnRefreshDrives = New-Object System.Windows.Forms.Button
$btnRefreshDrives.Text = "R"
$btnRefreshDrives.Location = New-Object System.Drawing.Point(552, 22)
$btnRefreshDrives.Size = New-Object System.Drawing.Size(28, 29)
$btnRefreshDrives.Anchor = "Top,Right"
Style-SecondaryBtn $btnRefreshDrives
$grpAct.Controls.Add($btnRefreshDrives)

$btnCopySd = New-Object System.Windows.Forms.Button
$btnCopySd.Text = "Copy to SD"
$btnCopySd.Font = New-Object System.Drawing.Font("Segoe UI", 9, [System.Drawing.FontStyle]::Bold)
$btnCopySd.Location = New-Object System.Drawing.Point(586, 22)
$btnCopySd.Size = New-Object System.Drawing.Size(116, 29)
Style-PrimaryBtn $btnCopySd $C_PRIMARY2
$grpAct.Controls.Add($btnCopySd)
$form.Controls.Add($grpAct)
$y += 70

# Progress Bar & Step Label
$lblStep = New-Object System.Windows.Forms.Label
$lblStep.Text = "Ready."
$lblStep.ForeColor = $C_HDR
$lblStep.Font = New-Object System.Drawing.Font("Segoe UI", 9, [System.Drawing.FontStyle]::Bold)
$lblStep.Location = New-Object System.Drawing.Point(14, $y)
$lblStep.Size = New-Object System.Drawing.Size(420, 18)
$form.Controls.Add($lblStep)

$pbProgress = New-Object System.Windows.Forms.ProgressBar
$pbProgress.Location = New-Object System.Drawing.Point(440, $y)
$pbProgress.Size = New-Object System.Drawing.Size(290, 18)
$pbProgress.Minimum = 0
$pbProgress.Maximum = 100
$pbProgress.Value = 0
$pbProgress.Anchor = "Top,Right"
$form.Controls.Add($pbProgress)
$y += 24

# Log Box
$tbLog = New-Object System.Windows.Forms.TextBox
$tbLog.Multiline = $true
$tbLog.ScrollBars = "Vertical"
$tbLog.ReadOnly = $true
$tbLog.BackColor = $C_LOG_BG
$tbLog.ForeColor = $C_LOG_FG
$tbLog.BorderStyle = "FixedSingle"
$tbLog.Font = New-Object System.Drawing.Font("Consolas", 8.75)
$tbLog.Location = New-Object System.Drawing.Point(14, $y)
$tbLog.Size = New-Object System.Drawing.Size(716, (630 - $y))
$tbLog.Anchor = "Top,Bottom,Left,Right"
$form.Controls.Add($tbLog)

# --- Timer ---
$timer = New-Object System.Windows.Forms.Timer
$timer.Interval = 250
$timer.Add_Tick({
    if (Test-Path -LiteralPath $LogFile) {
        try {
            $fs = [System.IO.File]::Open($LogFile, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
            try {
                if ($fs.Length -gt $script:LogPos) {
                    $fs.Seek($script:LogPos, [System.IO.SeekOrigin]::Begin) | Out-Null
                    $sr = New-Object System.IO.StreamReader($fs)
                    $chunk = $sr.ReadToEnd()
                    $script:LogPos = $fs.Position
                    if ($chunk) { Process-LogChunk $chunk }
                }
            } finally { $fs.Dispose() }
        } catch {}
    }
    if ($script:ActiveProc -and $script:ActiveProc.HasExited) {
        $code = $script:ActiveProc.ExitCode
        $script:ActiveProc.Dispose()
        $script:ActiveProc = $null
        $timer.Stop()
        Set-Busy $false
        Update-Status
        if ($code -eq 0) {
            $pbProgress.Value = 100
            $lblStep.Text = "Done! Ready to copy to SD card."
            Log-Line "`r`n[GUI] Task finished successfully."
            [System.Windows.Forms.MessageBox]::Show("Finished successfully!", "tkdr-nx Builder", "OK", "Information") | Out-Null
        } else {
            $pbProgress.Value = 0
            $lblStep.Text = "Failed (exit code $code)."
            Log-Line "`r`n[GUI] Task failed with exit code $code."
            [System.Windows.Forms.MessageBox]::Show("Task failed (exit code $code). Check the log window for details.", "tkdr-nx Builder", "OK", "Error") | Out-Null
        }
    }
})

$btnIso.Add_Click({ Pick-File "ISO images (*.iso)|*.iso|All files (*.*)|*.*" $tbIso })
$btnEboot.Add_Click({ Pick-File "EBOOT (*.BIN;*.elf)|*.BIN;*.elf|All files (*.*)|*.*" $tbEboot })
$btnIcon.Add_Click({ Pick-File "Icon images (*.jpg;*.jpeg;*.png)|*.jpg;*.jpeg;*.png|All files (*.*)|*.*" $tbIcon })
$btnT5Dir.Add_Click({ Pick-Folder "Select NPUB30009/USRDIR folder (with decrypted EBOOT.elf and T55DATA1.BIN)" $tbT5Dir })
$btnTexZip.Add_Click({ Pick-File "Texture packs (*.zip;*.7z)|*.zip;*.7z" $tbTexPack })
$btnTexFolder.Add_Click({ Pick-Folder "Select PPSSPP ULUS10139 texture pack folder" $tbTexPack })
$btnRefreshDrives.Add_Click({ Refresh-Drives; Update-Status })
$btnOpenOut.Add_Click({ if (Test-Path -LiteralPath $SdAppDir) { Start-Process explorer.exe "`"$SdAppDir`"" } })

$btnDocker.Add_Click({
    if (Test-DockerReady) { Update-Status; Log-Line "Docker Desktop is running and ready."; return }
    if (Test-Path $DockerDesktop) {
        Log-Line "Starting Docker Desktop..."
        Start-Process $DockerDesktop
        for ($i = 0; $i -lt 30; $i++) {
            [System.Windows.Forms.Application]::DoEvents()
            Start-Sleep -Seconds 2
            if (Test-DockerReady) { break }
        }
        Update-Status
    } else {
        $res = [System.Windows.Forms.MessageBox]::Show("Docker Desktop is not installed. Download and launch the official installer now (~550 MB)?", "Install Docker Desktop", "YesNo", "Question")
        if ($res -eq "Yes") {
            $inst = Join-Path $WorkDir "DockerDesktopInstaller.exe"
            Log-Line "Downloading Docker Desktop installer..."
            [System.Windows.Forms.Application]::DoEvents()
            try {
                $ProgressPreference = "SilentlyContinue"
                [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
                Invoke-WebRequest -UseBasicParsing -Uri $DOCKER_URL -OutFile $inst
                Log-Line "Launching Docker Desktop installer..."
                Start-Process $inst
            } catch { Show-Err "Download failed: $($_.Exception.Message)" }
        }
    }
})

function Start-Build([bool]$clean) {
    if (-not (Validate-AllInputs)) { return }
    $iso = $tbIso.Text.Trim()
    $eboot = $tbEboot.Text.Trim()
    $icon = $tbIcon.Text.Trim()
    $cmd = "& '.\builder\build.ps1' -Iso '$($iso.Replace("'", "''"))' -Eboot '$($eboot.Replace("'", "''"))'"
    if ($icon) { $cmd += " -Icon '$($icon.Replace("'", "''"))'" }
    if ($clean) { $cmd += " -Clean" }

    $t5dir = $tbT5Dir.Text.Trim()
    $tex = $tbTexPack.Text.Trim()
    if ($t5dir -or $tex) {
        $opt = "& '.\builder\add_t5.ps1'"
        if ($t5dir) { $opt += " -T5Dir '$($t5dir.Replace("'", "''"))' -Iso '$($iso.Replace("'", "''"))' -Eboot '$($eboot.Replace("'", "''"))'" }
        if ($tex) { $opt += " -TexPack '$($tex.Replace("'", "''"))'" }
        $cmd += "`nif (`$LASTEXITCODE -eq 0) { $opt }"
    }
    Run-PsScriptAsync $cmd
}

$btnBuild.Add_Click({ Start-Build $false })
$btnCleanBuild.Add_Click({ Start-Build $true })

$btnCopySd.Add_Click({
    if (-not $cbDrive.SelectedItem) { return }
    $drv = $cbDrive.SelectedItem.ToString().Substring(0, 2) + "\"
    $dest = Join-Path $drv "switch\tkdr-nx"
    $cmd = "Write-Host '[4/4] Copying switch/tkdr-nx to $drv ...'; New-Item -ItemType Directory -Force -Path '$dest' | Out-Null; robocopy '$($SdAppDir.Replace("'", "''"))' '$dest' /E /NFL /NDL /NJH /NJS; if (`$LASTEXITCODE -le 7) { `$global:LASTEXITCODE = 0 }; Write-Host 'Copy complete!'"
    Run-PsScriptAsync $cmd
})

$init = Load-Settings
$tbIso.Text = $init.iso
$tbEboot.Text = $init.eboot
$tbIcon.Text = $init.icon
$tbT5Dir.Text = $init.t5dir
$tbTexPack.Text = $init.texpack
Refresh-Drives
Update-Status
Log-Line "Ready. Pick your ISO and decrypted EBOOT, then click 'Build tkdr-nx'."

[void]$form.ShowDialog()
