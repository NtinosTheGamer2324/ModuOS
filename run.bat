@echo off
setlocal
cls

echo made in the hellenic republic :)

set IsNoRebuild=0

REM -----------------------------
REM Check for arguments
REM -----------------------------
if "%~1"=="--run-only" (
    echo [Run-Only Mode] Skipping Docker check and Kernel build.
    goto start_qemu
)

if "%~1"=="--no-rebuild" (
    echo [NoRebuild Mode] Skipping Make Clean.
    set IsNoRebuild=1
)

REM -----------------------------
REM Check if Docker is running
REM -----------------------------
docker info >nul 2>&1
if errorlevel 1 (
    echo Docker is not running. Starting Docker Desktop...
    start "" "C:\Program Files\Docker\Docker\Docker Desktop.exe"
    
    REM Wait for Docker to start (poll docker info until it works)
    echo Waiting for Docker to start...
    :waitloop
    timeout /t 3 >nul
    docker info >nul 2>&1
    if errorlevel 1 goto waitloop
    echo Docker started.
) else (
    echo Docker is already running.
)

REM -----------------------------
REM Build the kernel in Docker
REM -----------------------------

if "%IsNoRebuild%"=="0" (
    docker run --rm -it --privileged -v /dev:/dev -v "%cd%":/root/env modu-os /bin/bash -c "cd /root/env && make -j12 clean && make -j12 build-AMD64"
) else if "%IsNoRebuild%"=="1" (
    docker run --rm -it --privileged -v /dev:/dev -v "%cd%":/root/env modu-os /bin/bash -c "cd /root/env && make -j12 build-AMD64"
)



:start_qemu
REM Use the RTL8168 module for the test image instead of e1000.
set "NET_MODULE_DIR=targets\AMD64\iso\ModuOS\System64\md"
if not exist "%NET_MODULE_DIR%\rtl8168.sqrm" (
    echo RTL8168 module is missing from the ISO. Build the image first.
    exit /b 1
)
if not exist "modules\NET\rtl8168h-2.fw" (
    echo RTL8168H firmware file is missing from modules\NET.
    exit /b 1
)
copy /y "modules\NET\rtl8168h-2.fw" "%NET_MODULE_DIR%\rtl8168h-2.fw" >nul
if errorlevel 1 (
    echo Failed to stage RTL8168H firmware in the ISO module directory.
    exit /b 1
)

REM -----------------------------
REM Boot the kernel ISO in QEMU (AHCI with forced PS/2 keyboard)
REM -----------------------------
echo. > com1.log
echo. > com2.log
echo. > com3.log
timeout /t 1 /nobreak >nul

REM Start QEMU
start "cmdQEMU" qemu-system-x86_64 ^
    -machine pc ^
    -cpu max ^
    -smbios type=1,manufacturer="NTLLC",product="DevmanPC",version="1.0",serial="MDMDMDMDMDMD" ^
    -m 4096M ^
    -smp 2 ^
    -display gtk ^
    -serial file:com1.log ^
    -serial file:com2.log ^
    -serial file:com3.log ^
    -audiodev dsound,id=snd0 ^
    -device intel-hda ^
    -device hda-duplex,audiodev=snd0 ^
    -device pci-ohci,id=ohci0 ^
    -device usb-kbd,id=usb-kbd0,bus=ohci0.0,port=1 ^
    -device usb-mouse,id=usb-mouse0,bus=ohci0.0,port=2 ^
    -device usb-ehci,id=ehci0 ^
    -drive file=fat:rw:.\usb_folder,format=raw,media=disk,if=none,id=usbstick0 ^
    -device usb-storage,drive=usbstick0,id=usb-disk0,bus=ehci0.0,port=1 ^
    -netdev user,id=net0 ^
    -device e1000,netdev=net0,id=nic0 ^
    -drive file=dist\AMD64\kernel.iso,format=raw,media=cdrom,if=none,id=cdrom0 ^
    -drive file=.\disk.img,format=raw,media=disk,if=none,id=disk0 ^
    -drive file=.\ext2.img,format=raw,media=disk,if=none,id=disk1 ^
    -drive file=.\mdfs_disk.img,format=raw,media=disk,if=none,id=disk2 ^
    -device ahci,id=ahci0 ^
    -device ahci,id=ahci1 ^
    -device ide-cd,drive=cdrom0,bus=ahci1.0 ^
    -device ide-hd,drive=disk0,bus=ahci0.1 ^
    -device ide-hd,drive=disk1,bus=ahci0.2 ^
    -device ide-hd,drive=disk2,bus=ahci0.3 ^
    -boot d

timeout /t 1 /nobreak >nul

start "" /min ".\vendor\NTSoftware\Log Viewer.exe" com1.log com2.log com3.log

endlocal
