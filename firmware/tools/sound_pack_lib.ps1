# Shared by the flashing scripts (dot-source it): turns a folder with WAV files
# into one .asp container that provision_pack.ps1 streams to the decoder. This
# route has no 20-slot limit; the device accepts up to 560 sounds / 15 MB.

function Resolve-SoundDir([string]$Repo, [string]$SoundDir) {
    # Prefer <repo>\SOUND; keep the sibling-of-repo location as a fallback.
    $candidates = if ($SoundDir) { @($SoundDir) }
                  else { @((Join-Path $Repo "SOUND"), (Join-Path (Split-Path $Repo -Parent) "SOUND")) }
    foreach ($c in $candidates) {
        if (Test-Path -LiteralPath $c -PathType Container) { return (Resolve-Path -LiteralPath $c).Path }
    }
    return $null
}

# Returns the path of a ready pack, or $null after printing the reason.
function New-SoundPack([string]$Repo, [string]$SoundDir) {
    $dir = Resolve-SoundDir $Repo $SoundDir
    if (-not $dir) {
        Write-Host "[ERROR] Sound folder not found: $(if ($SoundDir) { $SoundDir } else { Join-Path $Repo 'SOUND' })" -ForegroundColor Red
        return $null
    }
    $pack = Join-Path $env:TEMP "ADDITIPUS_sounds_flash.asp"
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Repo "web_flasher\make_sound_pack.ps1") -SoundDir $dir -Output $pack |
        ForEach-Object { Write-Host $_ }
    $code = $LASTEXITCODE
    if ($code -eq 0) { return $pack }
    # Exit code 4: no Python on this computer. The published pack is built from
    # the project's own SOUND folder, so it may stand in for that folder only.
    $published = Join-Path $Repo "release\ADDITIPUS_sounds.asp"
    if ($code -eq 4 -and -not $SoundDir -and (Test-Path -LiteralPath $published -PathType Leaf)) {
        Write-Host "[WARN] Using the published pack instead (changes in SOUND are not included): $published" -ForegroundColor Yellow
        return $published
    }
    Write-Host "[ERROR] Sound pack was not built (code $code)." -ForegroundColor Red
    return $null
}

# Streams the pack over COM and returns the exit code of provision_pack.ps1.
function Send-SoundPack([string]$Repo, [string]$Port, [string]$Pack) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Repo "firmware\provision_pack.ps1") -Port $Port -Pack $Pack |
        ForEach-Object { Write-Host $_ }
    return $LASTEXITCODE
}
