$llvmBin = "C:\Users\Administrator\AppData\Local\Microsoft\WinGet\Packages\MartinStorsjo.LLVM-MinGW.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe\llvm-mingw-20261020-ucrt-x86_64\bin"
$cmakeBin = "C:\Users\Administrator\AppData\Local\Temp\qbuild\cmake328\cmake-3.28.6-windows-x86_64\bin"
$env:Path = "$llvmBin;$cmakeBin;$env:Path"
$ninja = "C:\Users\Administrator\AppData\Local\Microsoft\WinGet\Packages\BrechtSanders.WinLibs.POSIX.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe\mingw64\bin\ninja.exe"
Write-Host "Real ninja path exists: $(Test-Path $ninja)"
& $ninja -C quibble-udf-src\build7 quibble.efi
