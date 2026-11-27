Stop-Process -Name vmware,vmware-vmx,vmrun -Force -ErrorAction SilentlyContinue
Start-Sleep -Seconds 1
Remove-Item -Path "C:\Users\Administrator\Documents\bootloaderrevisited\vmware-serial.log" -Force -ErrorAction SilentlyContinue
Remove-Item -Path "C:\Users\Administrator\Documents\Virtual Machines\quibblekeeper-test\*.lck" -Recurse -Force -ErrorAction SilentlyContinue

$vmrun = "C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe"
if (-not (Test-Path $vmrun)) {
    $vmrun = "C:\Program Files\VMware\VMware Workstation\vmrun.exe"
}
$vmx = "C:\Users\Administrator\Documents\Virtual Machines\quibblekeeper-test\quibblekeeper-test.vmx"
Write-Host "Starting VMware VM with vmrun: $vmrun"
& $vmrun -T ws start $vmx gui

Write-Host "Monitoring execution for 25 seconds..."
for ($i = 0; $i -lt 12; $i++) {
    Start-Sleep -Seconds 2
    $vmProc = Get-Process -Name "vmware-vmx" -ErrorAction SilentlyContinue
    if (-not $vmProc) {
        Write-Host "VM process exited early at cycle $i"
        break
    }
}

Write-Host "=== VMWARE LOG TAIL ==="
Get-Content "C:\Users\Administrator\Documents\Virtual Machines\quibblekeeper-test\vmware.log" -Tail 60

if (Test-Path "C:\Users\Administrator\Documents\bootloaderrevisited\vmware-serial.log") {
    Write-Host "=== SERIAL LOG ==="
    Get-Content "C:\Users\Administrator\Documents\bootloaderrevisited\vmware-serial.log" -Tail 100
} else {
    Write-Host "No serial log generated."
}

Write-Host "Stopping VM..."
& $vmrun -T ws stop $vmx hard 2>&1
Stop-Process -Name vmware,vmware-vmx -Force -ErrorAction SilentlyContinue
Remove-Item -Path "C:\Users\Administrator\Documents\Virtual Machines\quibblekeeper-test\*.lck" -Recurse -Force -ErrorAction SilentlyContinue
Write-Host "Test complete."
