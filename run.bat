@echo off
setlocal
cls

echo made in the hellenic republic :)

set IsNoRebuild=0
set NoLogView=0

REM -----------------------------
REM Parse arguments (any order)
REM -----------------------------
:parse_args
if "%~1"=="" goto args_done
if /i "%~1"=="--run-only" (
    echo [Run-Only Mode] Skipping Docker check and Kernel build.
    set RunOnly=1
) else if /i "%~1"=="--no-rebuild" (
    echo [NoRebuild Mode] Skipping Make Clean.
    set IsNoRebuild=1
) else if /i "%~1"=="--no-logview" (
    echo [NoLogView Mode] Skipping Log Viewer.
    set NoLogView=1
) else (
    echo Unknown option: %~1
)
shift
goto parse_args

:args_done
if defined RunOnly goto start_qemu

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
REM -----------------------------
REM Boot from AHCI CD-ROM with AHCI, legacy ATA, and NVMe test disks
REM -----------------------------
echo. > com1.log
echo. > com2.log
echo. > com3.log
timeout /t 1 /nobreak >nul

REM Start QEMU
start "cmdQEMU" qemu-system-x86_64 ^
    -machine q35,sata=off ^
    -cpu max ^
    -smbios type=1,manufacturer="NTLLC",product="DevmanPC",version="1.0",serial="MDMDMDMDMDMD" ^
    -m 4096M ^
    -smp 2 ^
    -display sdl,gl=on ^
    -device virtio-vga-gl,id=virtiogpu0 ^
    -serial file:com1.log ^
    -serial file:com2.log ^
    -serial file:com3.log ^
    -audiodev dsound,id=snd0 ^
    -device intel-hda ^
    -device hda-duplex,audiodev=snd0 ^
    -device qemu-xhci,id=xhci,p2=4,p3=4 ^
    -device usb-kbd,id=usb-kbd0,bus=xhci.0,port=1 ^
    -device usb-mouse,id=usb-mouse0,bus=xhci.0,port=2 ^
    -netdev user,id=net0 ^
    -device e1000,netdev=net0,id=nic0 ^
    -device ahci,id=ahci0 ^
    -drive file=dist\AMD64\kernel.iso,format=raw,media=cdrom,if=none,id=bootcd,readonly=on ^
    -device ide-cd,drive=bootcd,bus=ahci0.0,bootindex=1 ^
    -drive file=.\disk.img,format=raw,media=disk,if=none,id=disk0 ^
    -drive file=.\ext2.img,format=raw,media=disk,if=none,id=disk1 ^
    -device nvme,drive=disk0,serial=MODUOSNVME0001 ^
    -device ide-hd,drive=disk1,bus=ahci0.2 ^
    -device piix3-ide,id=ide0 ^
    -drive file=.\disk2.img,format=raw,media=disk,if=none,id=disk2 ^
    -device ide-hd,drive=disk2,bus=ide0.0 ^
    -device pcie-root-port,id=rp0 ^
    -device virtio-rng-pci,bus=rp0 ^
    -device edu

timeout /t 1 /nobreak >nul

if "%NoLogView%"=="0" (
    start "" /min ".\vendor\NTSoftware\Log Viewer.exe" com1.log com2.log com3.log
)

endlocal