# Stop existing QEMU
Stop-Process -Name qemu-system-x86_64 -Force -ErrorAction SilentlyContinue
Start-Sleep -Seconds 1

Remove-Item -Path qemu-serial.log,qemu-debug.log -Force -ErrorAction SilentlyContinue

$qemu = "C:\Program Files\qemu\qemu-system-x86_64.exe"
$ovmf = "C:\Users\Administrator\AppData\Local\Temp\qbuild\ovmf.fd"
$iso = "C:\Users\Administrator\Documents\bootloaderrevisited\QuibbleKeeper-29706-udf3.iso"
$args = "-m 4096 -smp 2 -no-reboot -d cpu_reset -D qemu-debug.log -drive if=pflash,format=raw,readonly=on,file=$ovmf -drive file=$iso,format=raw,media=cdrom -debugcon file:ovmf-udf3.log -global isa-debugcon.iobase=0x402 -serial file:qemu-serial.log -monitor tcp:127.0.0.1:4507,server,nowait -display none"

$p = Start-Process -FilePath $qemu -ArgumentList $args -PassThru
Write-Host "QEMU started PID: $($p.Id)"

Write-Host "Waiting 6 seconds for Quibble auto-boot (TimeOut=3)..."
Start-Sleep -Seconds 6

for ($sec = 10; $sec -le 100; $sec += 15) {
    Start-Sleep -Seconds 15
    $ppm = "udf3-boot-t${sec}.ppm"
    $png = "udf3-boot-t${sec}.png"
    Write-Host "Taking screendump at +${sec}s..."
    node qemu-screendump.js 4507 $ppm
    if (Test-Path $ppm) {
        node ppm-to-png.js $ppm $png
    }
    if ($p.HasExited) {
        Write-Host "QEMU exited with code $($p.ExitCode) at +${sec}s."
        break
    }
}

if (-not $p.HasExited) {
    Write-Host "Stopping QEMU..."
    Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
}
Write-Host "Boot test complete."
