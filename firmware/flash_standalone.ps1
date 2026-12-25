# =============================================================
#  ADDITIPUS AURA-X standalone flasher (no dependencies)
#  Pure PowerShell: enters download mode, flashes firmware (bootloader +
#  partitions + ota_data + app) and uploads all sounds as one .asp pack. The internal flash is
#  preserved unless -Erase is given. No esptool required; without Python
#  the published release\ADDITIPUS_sounds.asp is uploaded instead of SOUND.
#
#  Usage:
#    .\flash_standalone.ps1
#    .\flash_standalone.ps1 -FwDir "..\release\flash_download_tool" -SoundDir "..\SOUND"
#    .\flash_standalone.ps1 -NoSounds
#    .\flash_standalone.ps1 -Erase       (opt-in full internal-flash erase)
#    .\flash_standalone.ps1 -EraseOnly   (erase internal flash, write nothing)
# =============================================================
param(
    [string]$FwDir = (Join-Path $PSScriptRoot "..\release\flash_download_tool"),
    [string]$SoundDir = "",
    [switch]$NoSounds,
    [switch]$Erase,
    [switch]$EraseOnly,
    [switch]$NoErase,   # accepted for compatibility; erase is off unless -Erase
    [string]$Port = ""
)

$ErrorActionPreference = "Stop"
$Host.UI.RawUI.WindowTitle = "ADDITIPUS AURA-X flasher"

function Write-Info($m)  { Write-Host "[INFO] $m" -ForegroundColor Cyan }
function Write-Ok($m)    { Write-Host "[OK]   $m" -ForegroundColor Green }
function Write-Warn($m)  { Write-Host "[WARN] $m" -ForegroundColor Yellow }
function Write-Err($m)   { Write-Host "[ERROR] $m" -ForegroundColor Red }

# ---------------- port detection ----------------
function Find-EspPort {
    foreach ($p in [System.IO.Ports.SerialPort]::GetPortNames()) {
        $dev = Get-CimInstance Win32_PnPEntity -ErrorAction SilentlyContinue |
               Where-Object { $_.Name -match $p -and $_.DeviceID -match "VID_303A.*PID_1001" }
        if ($dev) { return $p }
    }
    return $null
}

function Open-Serial([string]$name, [int]$baud) {
    $sp = New-Object System.IO.Ports.SerialPort
    $sp.PortName = $name
    $sp.BaudRate = $baud
    $sp.Parity = [System.IO.Ports.Parity]::None
    $sp.DataBits = 8
    $sp.StopBits = [System.IO.Ports.StopBits]::One
    $sp.Handshake = [System.IO.Ports.Handshake]::None
    $sp.ReadTimeout = 400
    $sp.WriteTimeout = 15000
    $sp.WriteBufferSize = 65536
    $sp.ReadBufferSize = 65536
    $sp.DtrEnable = $false
    $sp.RtsEnable = $false
    $sp.Open()
    $sp.DiscardInBuffer()
    $sp.DiscardOutBuffer()
    return $sp
}

# ---------------- SLIP / protocol ----------------
$SLIP_END = 0xC0
$SLIP_ESC = 0xDB
$SLIP_ESC_END = 0xDC
$SLIP_ESC_ESC = 0xDD
$script:rxBuffer = New-Object System.Collections.Generic.List[byte]

function Write-SlipCmd($sp, [int]$cmd, [byte[]]$data, [int]$chk) {
    $out = New-Object System.Collections.Generic.List[byte]
    $out.Add($SLIP_END)
    $out.Add(0x00)
    $out.Add([byte]$cmd)
    $out.Add([byte]($data.Count -band 0xFF))
    $out.Add([byte](($data.Count -shr 8) -band 0xFF))
    $out.Add([byte]($chk -band 0xFF))
    $out.Add(0); $out.Add(0); $out.Add(0)
    foreach ($b in $data) {
        if ($b -eq $SLIP_END) { $out.Add($SLIP_ESC); $out.Add($SLIP_ESC_END) }
        elseif ($b -eq $SLIP_ESC) { $out.Add($SLIP_ESC); $out.Add($SLIP_ESC_ESC) }
        else { $out.Add($b) }
    }
    $out.Add($SLIP_END)
    $arr = $out.ToArray()
    # Write in small chunks: some USB-CDC drivers (usbser.sys) drop data on large writes.
    $off = 0
    while ($off -lt $arr.Count) {
        $n = [Math]::Min(512, $arr.Count - $off)
        $sp.Write($arr, $off, $n)
        $off += $n
    }
}

function Read-SlipPacket($sp, [int]$timeoutMs) {
    $deadline = [Environment]::TickCount + $timeoutMs
    $pkt = New-Object System.Collections.Generic.List[byte]
    $inPkt = $false
    $esc = $false
    while ([Environment]::TickCount -lt $deadline) {
        # drain port into the persistent script buffer
        $n = $sp.BytesToRead
        if ($n -gt 0) {
            $buf = New-Object byte[] $n
            [void]$sp.Read($buf, 0, $n)
            foreach ($b in $buf) { $script:rxBuffer.Add($b) }
        }
        # parse packets out of the buffer
        while ($script:rxBuffer.Count -gt 0) {
            $b = $script:rxBuffer[0]
            $script:rxBuffer.RemoveAt(0)
            if (-not $inPkt) {
                if ($b -eq $SLIP_END) { $inPkt = $true; $pkt.Clear() }
            }
            elseif ($esc) {
                if ($b -eq $SLIP_ESC_END) { $pkt.Add($SLIP_END) } else { $pkt.Add($SLIP_ESC) }
                $esc = $false
            }
            elseif ($b -eq $SLIP_ESC) { $esc = $true }
            elseif ($b -eq $SLIP_END) { return $pkt.ToArray() }
            else { $pkt.Add($b) }
        }
        Start-Sleep -Milliseconds 2
    }
    return $null
}

function Send-Cmd($sp, [int]$cmd, [byte[]]$data, [int]$chk, [int]$timeoutMs, [string]$what) {
    Write-SlipCmd $sp $cmd $data $chk
    $p = Read-SlipPacket $sp $timeoutMs
    if ($null -eq $p -or $p.Count -lt 8) { throw "no response to $what" }
    if ($p[0] -ne 0x01) { throw "bad response dir for $what" }
    # status = last 2 bytes of the response data (esptool STATUS_BYTES_LENGTH=2)
    if ($p.Count -ge 10) {
        $s0 = $p[$p.Count - 2]
        $s1 = $p[$p.Count - 1]
        if ($s0 -ne 0) { throw "$what failed: status $s0 $s1" }
    }
    return
}

function To-U32([uint32]$v) {
    return [byte[]](
        [byte]($v -band 0xFF),
        [byte](($v -shr 8) -band 0xFF),
        [byte](($v -shr 16) -band 0xFF),
        [byte](($v -shr 24) -band 0xFF)
    )
}

function Calc-Checksum([byte[]]$data, [int]$state) {
    foreach ($b in $data) { $state = $state -bxor $b }
    return $state
}

function Sync-Chip($sp) {
    $data = [byte[]](0x07,0x07,0x12,0x20) + [byte[]](1..32 | ForEach-Object { 0x55 })
    Write-SlipCmd $sp 0x08 $data 0
    # One SYNC command has exactly one response. The caller retries the whole
    # command when the chip is not ready yet; never consume stale packets here.
    $p = Read-SlipPacket $sp 2000
    if ($null -eq $p -or $p.Count -lt 8) { throw "sync failed: no response" }
    if ($p[0] -ne 0x01) { throw "sync failed: bad response direction" }
    if ($p[1] -ne 0x08) { throw ("sync failed: unexpected opcode 0x{0:X2}" -f $p[1]) }
    if ($p.Count -ge 10) {
        $s0 = $p[$p.Count - 2]
        $s1 = $p[$p.Count - 1]
        if ($s0 -ne 0) { throw ("sync failed: status {0} {1}" -f $s0, $s1) }
    }
}

function Attach-Spi($sp) {
    # ESP_SPI_ATTACH (0x0D): hspi_arg=0 + is_legacy=0,0,0,0 (ROM takes 8 bytes)
    $arg = [byte[]](0,0,0,0, 0,0,0,0)
    Send-Cmd $sp 0x0D $arg 0 5000 "SPI_ATTACH" | Out-Null
}

# Windows usbser.sys workaround: dummy DTR change forces the control-line-state request
function Set-Rts($sp, [bool]$v) {
    $sp.RtsEnable = $v
    $d = $sp.DtrEnable
    $sp.DtrEnable = (-not $d)
    $sp.DtrEnable = $d
}
function Set-Dtr($sp, [bool]$v) { $sp.DtrEnable = $v }

function Reset-To-Download($sp) {
    # UsbJtagSerialReset (same sequence as esptool / esptool-js)
    Set-Rts $sp $false
    Set-Dtr $sp $false
    Start-Sleep -Milliseconds 100
    Set-Dtr $sp $true
    Set-Rts $sp $false
    Start-Sleep -Milliseconds 100
    Set-Rts $sp $true
    Set-Dtr $sp $false
    Set-Rts $sp $true
    Start-Sleep -Milliseconds 100
    Set-Rts $sp $false
    Set-Dtr $sp $false
}

# Full chip erase through the ROM FLASH_BEGIN command: it erases 'erase_size'
# bytes starting at 'offset'. num_blocks = 0 means no data blocks follow.
function Erase-Chip($sp) {
    Write-Info "erasing entire internal flash (can take ~10-40 s)..."
    $begin = New-Object System.Collections.Generic.List[byte]
    foreach ($v in @([uint32]0x400000, [uint32]0, [uint32]0x400, [uint32]0, [uint32]0)) {
        $begin.AddRange([byte[]](To-U32 $v))
    }
    Send-Cmd $sp 0x02 $begin.ToArray() 0 180000 "FLASH_BEGIN erase" | Out-Null
    Write-Ok "internal flash erased"
}

# ---------------- flash ----------------
function Flash-Image($sp, [string]$path, [uint32]$offset, [string]$label) {
    $bytes = [System.IO.File]::ReadAllBytes($path)
    $len = $bytes.Length
    $blocks = [int][Math]::Ceiling($len / 0x400)
    $total = $blocks * 0x400
    $padded = New-Object byte[] $total
    [Array]::Copy($bytes, $padded, $len)
    for ($i = $len; $i -lt $total; $i++) { $padded[$i] = 0xFF }

    Write-Info ("Flashing {0} @ 0x{1:X} ({2} bytes, {3} blocks)" -f $label, $offset, $len, $blocks)

    # FLASH_BEGIN (ROM, ESP32-S3): <IIIII erase_size, blocks, 0x400, offset, begin_rom_encrypted=0
    $begin = New-Object System.Collections.Generic.List[byte]
    foreach ($v in @([uint32]$len, [uint32]$blocks, [uint32]0x400, [uint32]$offset, [uint32]0)) {
        $begin.AddRange([byte[]](To-U32 $v))
    }
    Send-Cmd $sp 0x02 $begin.ToArray() 0 15000 "FLASH_BEGIN $label" | Out-Null

    for ($seq = 0; $seq -lt $blocks; $seq++) {
        $block = New-Object byte[] 0x400
        [Array]::Copy($padded, $seq * 0x400, $block, 0, 0x400)
        $payload = New-Object System.Collections.Generic.List[byte]
        foreach ($v in @([uint32]0x400, [uint32]$seq, [uint32]0, [uint32]0)) {
            $payload.AddRange([byte[]](To-U32 $v))
        }
        $payload.AddRange([byte[]]$block)
        $chk = Calc-Checksum $block 0xEF
        # retry like esptool (WRITE_BLOCK_ATTEMPTS=3) on failure
        $written = $false
        for ($attempt = 0; $attempt -lt 3 -and -not $written; $attempt++) {
            try {
                Send-Cmd $sp 0x03 $payload.ToArray() $chk 10000 "FLASH_DATA $label/$seq" | Out-Null
                $written = $true
            } catch {
                if ($attempt -lt 2) {
                    Write-Warn ("block {0} retry {1}" -f $seq, ($attempt + 1))
                    Start-Sleep -Milliseconds 100
                } else {
                    throw
                }
            }
        }
        Start-Sleep -Milliseconds 10
        if (($seq + 1) % 32 -eq 0 -or ($seq + 1) -eq $blocks) {
            Write-Host ("    {0}%" -f [int](($seq + 1) * 100 / $blocks))
        }
    }
    Write-Ok ("{0} done" -f $label)
}

# ---------------- PROV sounds ----------------
# Refuse to flash images that the release manifest did not verify. When the
# script is pointed at a plain folder without a manifest, at least enforce the
# ota_0 slot limit so a too-large app cannot overwrite the partition table.
function Test-ReleaseImages([string]$dir) {
    $app = Join-Path $dir "firmware.bin"
    $slotSize = [int64]0x1E0000
    if (Test-Path -LiteralPath $app) {
        $appLen = (Get-Item -LiteralPath $app).Length
        if ($appLen -gt $slotSize) {
            throw ("firmware.bin is {0:N0} bytes; the ota_0 slot is only {1:N0} bytes" -f $appLen, $slotSize)
        }
    }
    $release = Split-Path $dir -Parent
    $manifestPath = Join-Path $release "manifest.json"
    if (-not (Test-Path -LiteralPath $manifestPath)) {
        Write-Warn "release manifest not found; only the application size was checked"
        return
    }
    $manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
    if ($manifest.schema -ne 1 -or $manifest.chip -ne "esp32s3" -or $manifest.flash_size -ne 0x400000) {
        throw "invalid release manifest"
    }
    $version = (Get-Content -LiteralPath (Join-Path $PSScriptRoot "version.txt") -Raw).Trim()
    if ($manifest.version -cne $version) { throw "release manifest version is stale; rebuild before flashing" }
    foreach ($name in @("bootloader.bin", "partitions.bin", "ota_data_initial.bin", "firmware.bin")) {
        $entry = @($manifest.files | Where-Object { $_.path -ceq ("flash_download_tool/" + $name) })
        if ($entry.Count -ne 1) { throw ("release manifest is missing " + $name) }
        $path = Join-Path $dir $name
        if (-not (Test-Path -LiteralPath $path)) { throw ("missing release file: " + $path) }
        if ((Get-Item -LiteralPath $path).Length -ne [int64]$entry[0].size) {
            throw ("release size mismatch: " + $name)
        }
        $hash = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
        if ($hash -ine $entry[0].sha256) { throw ("release hash mismatch: " + $name) }
    }
    Write-Ok "release images verified"
}

# =============================================================
# main
# =============================================================
if (-not $Port) { $Port = Find-EspPort }
if (-not $Port) { Write-Err "ESP32-S3 (VID_303A) not found. Specify -Port COMx or check USB."; exit 1 }
Write-Info ("Port: {0}" -f $Port)

if (-not $EraseOnly) {
    if (-not (Test-Path $FwDir)) { Write-Err "firmware folder not found: $FwDir"; exit 1 }
    $bootloader = Join-Path $FwDir "bootloader.bin"
    $partitions = Join-Path $FwDir "partitions.bin"
    $ota        = Join-Path $FwDir "ota_data_initial.bin"
    $firmware   = Join-Path $FwDir "firmware.bin"
    foreach ($f in @($bootloader, $partitions, $ota, $firmware)) {
        if (-not (Test-Path $f)) { Write-Err "missing file: $f"; exit 1 }
    }
    try { Test-ReleaseImages $FwDir } catch {
        Write-Err $_.Exception.Message
        exit 1
    }
}

if (-not $NoSounds -and -not $EraseOnly) {
    # Build the pack before touching the board.
    . (Join-Path $PSScriptRoot "tools\sound_pack_lib.ps1")
    $pack = New-SoundPack (Split-Path $PSScriptRoot -Parent) $SoundDir
    if (-not $pack) { Write-Err "nothing was flashed"; exit 1 }
}

$sp = Open-Serial $Port 115200

try {
    Write-Info "entering download mode..."
    Reset-To-Download $sp
    Start-Sleep -Milliseconds 400

    # After reset the chip re-enumerates: reopen fresh port
    $newPort = $null
    for ($i = 0; $i -lt 30 -and -not $newPort; $i++) {
        Start-Sleep -Milliseconds 300
        $newPort = Find-EspPort
    }
    if (-not $newPort) { throw "device did not reappear after reset" }
    if ($newPort -ne $Port) {
        Write-Info ("port changed {0} -> {1}" -f $Port, $newPort)
        $sp.Close()
        $sp = Open-Serial $newPort 115200
        $Port = $newPort
    }
    $script:rxBuffer.Clear()

    Write-Info "syncing..."
    $synced = $false
    for ($attempt = 0; $attempt -lt 5 -and -not $synced; $attempt++) {
        try {
            $script:rxBuffer.Clear()
            Sync-Chip $sp
            $synced = $true
        } catch {
            Write-Warn ("sync attempt {0}: {1}" -f ($attempt + 1), $_.Exception.Message)
            Start-Sleep -Milliseconds 300
        }
    }
    if (-not $synced) { throw "could not sync with chip" }
    Write-Ok "chip in download mode"

    Attach-Spi $sp
    Write-Ok "SPI flash attached"

    if ($Erase -or $EraseOnly) {
        # Explicitly requested: a failed erase must stop the flash, not be hidden.
        Erase-Chip $sp
    }
    if ($EraseOnly) {
        # Leave the chip blank: reset out of the ROM download mode, write nothing.
        Send-Cmd $sp 0x04 ([byte[]](0,0,0,0)) 0 5000 "FLASH_END" | Out-Null
        Write-Ok "internal flash erased; the chip is blank"
        try { $sp.Close() } catch { }
        exit 0
    }

    # bootloader/partitions offsets are fixed by ESP-IDF; the ota_data and app
    # offsets depend on the partition table, so read them from partitions.csv
    # (fall back to known-good values if the file is missing).
    $bootOffset = [uint32]0x0
    $partOffset = [uint32]0x8000
    $fwOffset   = [uint32]0x20000
    $otaOffset  = [uint32]0x1a000
    $csv = Join-Path $PSScriptRoot "partitions.csv"
    if (Test-Path -LiteralPath $csv) {
        foreach ($line in (Get-Content -LiteralPath $csv)) {
            $t = $line.Trim()
            if ($t -eq "" -or $t.StartsWith("#")) { continue }
            $c = @($t.Split(",") | ForEach-Object { $_.Trim() })
            if ($c.Count -lt 5) { continue }
            if ($c[2] -eq "ota_0") { $fwOffset  = [uint32][Convert]::ToInt64($c[3], 16) }
            elseif ($c[2] -eq "ota") { $otaOffset = [uint32][Convert]::ToInt64($c[3], 16) }
        }
    } else {
        Write-Warn "partitions.csv not found; using default flash offsets"
    }

    Flash-Image $sp $bootloader $bootOffset "bootloader"
    Flash-Image $sp $partitions $partOffset "partitions"
    Flash-Image $sp $ota        $otaOffset  "ota_data"
    Flash-Image $sp $firmware   $fwOffset   "firmware"

    # FLASH_END reboot: <I 0>
    Write-Info "rebooting chip..."
    Send-Cmd $sp 0x04 ([byte[]](0,0,0,0)) 0 5000 "FLASH_END" | Out-Null
    Write-Ok "firmware flashed"

    if (-not $NoSounds) {
        Write-Info "waiting for app boot..."
        Start-Sleep -Milliseconds 2500
        # chip rebooted -> port re-enumerated, reopen fresh
        try { $sp.Close() } catch { }
        $np = $null
        for ($i = 0; $i -lt 30 -and -not $np; $i++) {
            Start-Sleep -Milliseconds 300
            $np = Find-EspPort
        }
        if (-not $np) { throw "device did not reappear after reboot" }
        Write-Info "uploading the sound pack..."
        $code = Send-SoundPack (Split-Path $PSScriptRoot -Parent) $np $pack
        if ($code -ne 0) { throw "sound upload failed (code $code); the firmware is already flashed" }
    }

    Write-Ok "DONE"
}
catch {
    Write-Err $_.Exception.Message
    exit 1
}
finally {
    if ($sp.IsOpen) { $sp.Close() }
    $sp.Dispose()
}
