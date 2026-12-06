param(
    [string]$Tag = ""
)
$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
# D1: short commit hash (+ "-dirty" with uncommitted changes to tracked files) for "NUEVA SESION"
$Hash = (git -C $RepoRoot rev-parse --short HEAD).Trim()
if (git -C $RepoRoot status --porcelain --untracked-files=no) { $Hash = "$Hash-dirty" }
Write-Host "build id: $Hash"
$OutName = if ($Tag) { "tkdr-nx-$Tag.nro" } else { "tkdr-nx.nro" }
Write-Host "output nro: build/switch/$OutName"
docker run --rm -e "TKDR_GIT_HASH=$Hash" -e "TKDR_OUT_NRO=$OutName" -v "${RepoRoot}:/src" -w /src devkitpro/devkita64 sh -c "tr -d '\r' < /src/nx/docker/switch_build_inner.sh | sh"
if ($Tag -and (Test-Path (Join-Path $RepoRoot "build\switch\$OutName"))) {
    $Versioned = "tkdr-nx-$Hash-$Tag.nro"
    Copy-Item (Join-Path $RepoRoot "build\switch\$OutName") (Join-Path $RepoRoot "build\switch\$Versioned") -Force
    Write-Host "copied: build/switch/$Versioned"
}
