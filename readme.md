# ModuOS

<p align="center">
  <img src="https://img.shields.io/badge/Release-0.7.0-blue" alt="Latest Release">
  <img src="https://img.shields.io/badge/Build-342-green" alt="Build">
  <img src="https://img.shields.io/badge/OS-Hobby%20Project-blue" alt="OS Type">
  <img src="https://img.shields.io/badge/Arch-AMD64-green" alt="Architecture">
  <img src="https://img.shields.io/badge/License-GPLv2-orange" alt="License">
  <img src="https://img.shields.io/badge/Language-C%20%2B%20Assembly-yellow" alt="Language">
  <img src="https://img.shields.io/badge/Updated-2027-lightgrey" alt="Last Updated">
</p>

**ModuOS** is a hobby 64-bit operating system written in C and x86-64 assembly. It runs on real
hardware and under QEMU, uses the Multiboot2 protocol, and combines a monolithic kernel with
**SQRM** loadable modules for drivers, filesystems, graphics, networking, and audio.

The current release is **ModuOS 0.7.0** (*Is this even considered a HobbyOS anymore? (yes)*, build
342). It introduces a hardware-neutral GPU3D pipeline and scheduler, expands GPU and storage driver
support, moves ATA/SATA into SQRM with NVMe and USB mass storage, adds xHCI and PCIe MSI/MSI-X, and
delivers capabilities, ProcFS, the registry service, FNT v2, and a reworked Setup installer.

## ✨ Features

- **Custom 64-bit Kernel**: Higher-half x86-64 kernel, Multiboot2 boot, SMP bring-up (up to 8 CPUs),
  APIC/IOAPIC/LAPIC with PIC/PIT fallback
- **SQRM Module System**: Loadable kernel modules for system services, storage, filesystems, GPU
  drivers, networking, audio, and input; bootstrap modules can be loaded from `initmod.tpk`
- **Memory Management**: Bitmap physical allocator, 4-level paging with per-process address spaces,
  dynamically sized kernel heap, shared memory (`shm_open`/`mmap`), lazy FPU switching
- **Process Management**: Preemptive HTDS scheduler with per-CPU runqueues and work-stealing, POSIX-style `fork`/`execve`/`waitpid`, signals,
  process groups and sessions, threads with futexes, per-process file descriptors
- **Terminals**: In-kernel TTY line discipline, PTYs, four virtual consoles, `getty`/`login`/`chvt`
- **Drivers**:
  - Storage: ATA, AHCI/SATA, and NVMe SQRM block drivers, USB mass storage, virtual drive (`vDrive`)
  - Graphics: VGA text, framebuffer console, MVC3/GPU3D, QXL/VMSVGA/VirtIOGPU/AMD RX6600/MB2GPU SQRM GPUs
  - Input: PS/2 keyboard and mouse, USB HID via the xHCI/UHCI/OHCI/EHCI `usbmaster` stack
  - Networking: e1000 and RTL8168 SQRM NIC drivers
  - Audio: AC'97 and Intel HDA SQRM drivers
  - System: PCI/PCIe enumeration with MSI/MSI-X, ACPI, APIC, RTC, SMBIOS
- **File Systems & Formats**: Native **MDFS**, FAT16/FAT32, ISO9660, ext2, DevFS, ProcFS, UserFS, HVFS,
  and `.tpk`/`.pak` archives
- **Graphics Subsystem**: MDW window manager and shell, NodGL API, MVC3/GPU3D, UMCS/MDSL shader tooling,
  MDEngine, MD64API device interface
- **Networking**: `netd` with DHCP, ARP, ICMP, UDP, and TCP; DNS, TLS, and crypto libraries;
  `mcurl`, `sshc`, `sshd`, and the loopback URS development shell
- **Userland**: Zenith 5.1 shell, coreutils, account management, package manager, disk tools,
  GUI applications, media viewers, and font compilers (BDF, TTF, PF2 to `.fnt`)

---

## 📋 Requirements

### Build Environment
- **[Docker Desktop](https://www.docker.com/products/docker-desktop)** - For cross-compilation
- **[QEMU](https://www.qemu.org/)** - For testing and running the OS
- **Windows** - Primary tested platform (Linux/macOS may work with modifications)

### Optional
- **Visual Studio Code** or any code editor for development
- **Git** for version control

### Virtual Disks
`run.bat` currently attaches three images:

| Image | Size | Purpose |
| :--- | :--- | :--- |
| `disk.img` | 1 GB | Primary FAT32 boot/data disk |
| `ext2.img` | 128 MB | ext2 test volume |
| `mdfs_disk.img` | 1 GB | MDFS test volume |

`disk.img` is required. The ext2 and MDFS images are optional if you remove their `-drive`
arguments from `run.bat`. The build does **not** create these images automatically.

---

## 🚀 Quick Start

### 1. Clone the Repository

```bash
git clone https://github.com/NtinosTheGamer2324/ModuOS.git
cd ModuOS
```

### 2. Build the Docker Build Environment

```bash
docker build buildenv -t modu-os
```

The `modu-os` image contains:
- `x86_64-elf-gcc` cross-compiler
- NASM assembler
- GRUB bootloader tools
- xorriso and mtools for ISO creation

### 3. Create the Disk Images

Create at least `disk.img` in the project root and format it as FAT32. For the default
`run.bat` configuration, also create `ext2.img` and `mdfs_disk.img` (they can be blank;
the OS can format them with `mkfs.ext2` / `mkfs`).

**PowerShell**
```powershell
fsutil file createnew disk.img 1073741824
fsutil file createnew ext2.img 134217728
fsutil file createnew mdfs_disk.img 1073741824
```

Format `disk.img` as FAT32 with Disk Management, `diskpart`, or a tool such as Rufus.

> ⚠️ The build scripts do **not** create the images for you.

### 4. Build and Run

```bash
run.bat
```

This will:
1. ✅ Start Docker Desktop if it is not already running
2. 🔨 Build the kernel and SQRM modules in the `modu-os` container
3. 📦 Create a bootable BIOS ISO with GRUB2
4. 🚀 Launch QEMU with AHCI storage, USB, networking, and AC'97 audio
5. 📄 Open the log viewer for `com1.log`, `com2.log`, and `com3.log`

Useful switches:
- `run.bat --no-rebuild` - rebuild without `make clean`
- `run.bat --run-only` - skip Docker and boot the existing ISO

### 5. Log Viewer Setup (Optional)

To view COM port logs during runtime:

1. Download [Log Viewer v1](https://sourceforge.net/projects/log-viewer-v1/)
2. Place it at `vendor/NTSoftware/Log Viewer.exe`
3. `run.bat` opens it automatically; `setup.bat` can download it for you

---

## 📁 Project Structure

```
ModuOS/
├── buildenv/           # Docker build environment configuration
├── include/            # Header files
│   └── moduos/         # Kernel, driver, filesystem, and subsystem headers
│       ├── arch/       # Architecture-specific (AMD64)
│       ├── drivers/    # Hardware driver headers
│       ├── fs/         # File system headers
│       └── kernel/     # Kernel subsystem headers
├── src/                # Kernel source
│   ├── arch/AMD64/     # Boot, interrupts, APIC, SMP, syscalls
│   ├── drivers/        # ATA, AHCI, VGA, PCI, ACPI, input, RTC
│   ├── fs/             # VFS, DevFS, UserFS, HVFS, path handling
│   └── kernel/         # Memory, process, TTY, IPC, SQRM, syscalls
├── modules/            # SQRM loadable modules (GPU, FS, NET, audio, USB)
├── sdk/                # SQRM module SDK and templates
├── userland/           # User-space programs and libc
├── targets/AMD64/      # ISO layout and linker script
├── wiki-repo/          # Documentation wiki source
├── tools/              # Build and image tooling
├── LICENSES/           # Third-party licenses and CLA
├── Makefile            # Build system
├── run.bat             # Build and test script
└── LICENSE.md          # License overview (GPLv2 core)
```

---

## 🛠️ Manual Build Steps

If you prefer to build without `run.bat`:

```bash
docker run --rm -it --privileged -v /dev:/dev -v "%cd%":/root/env modu-os ^
    /bin/bash -c "cd /root/env && make -j12 clean && make -j12 build-AMD64"
```

The build produces:
- `dist/AMD64/mdsys.sqr` - kernel ELF
- `dist/AMD64/kernel.iso` - bootable BIOS ISO
- `dist/AMD64/md/*.sqrm` - SQRM modules
- `targets/AMD64/iso/` - staged ISO tree

Run it with the same QEMU configuration used by `run.bat`:

```bash
qemu-system-x86_64 ^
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
    -device ac97,audiodev=snd0 ^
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
```

---

## 🎮 Available Applications & Games

After boot, `automan` starts `userctl`, `netd`, four `getty` consoles, and (when enabled in
`autostart`) the MDW desktop. Log in on a virtual console or use the graphical session.

### System & Shell
- `zenith5.1` - Default shell
- `ls`, `cat`, `cp`, `mv`, `rm`, `mkdir`, `rmdir`, `touch`, `pwd`, `tree` - Coreutils
- `ps` / `proc`, `kill`, `uname`, `whoami`, `id`, `printenv`, `time`
- `mount`, `umount`, `mounts`, `lsblk`, `mkfs`, `mkfs.fat32`, `mkfs.ext2`, `mdparted`
- `pakman` - Package manager for `.pak` files
- `getty`, `login`, `chvt`, `passwd`, `adduser`, `rmuser`, `userctl`, `userctl_client`
- `power` - Shutdown/reboot helper

### Networking & Remote Access
- `netd` - DHCP/ARP/ICMP/UDP/TCP daemon
- `ping_client`, `http_client`, `dns_client`, `arp_test`, `icmp_test`, `net_test`, `tcptest`
- `mcurl` - HTTP/HTTPS client
- `sshc`, `sshd` - SSH client and daemon
- `ursd` - Loopback-only URS development shell daemon

### Graphical Environment
- `mdw` - MDW window manager
- `mdwlogon`, `mdtaskbar`, `mddesktop`, `mdbindkeys`, `shellmgr` - Desktop components
- `mdedit` - Text editor
- `mdfm` - File manager
- `mdterm` - Terminal emulator
- `gfxclock` - Graphical clock
- `mdparted_gui` - Graphical partition editor
- `imgview`, `ilib_viewer`, `tvd_player` - Image, asset library, and video viewers
- `paintgfx` - Drawing application
- `screensaver` - Screensaver

### Games & Demos
- `raygfx` - Raycaster FPS
- `snakegfx` - Snake
- `minesgfx` - Minesweeper
- `neontank` - Tank game
- `maze2d` - 2D maze
- `mddino` - Dino runner
- `breakout`, `pong`, `shooter`, `spacewar`, `platformer`, `froggergfx`, `teseraris`
- `NodGL_demo`, `NodGL_triangle`, `NodGL_benchmark`, `shader_demo`, `win_demo` - Graphics demos

---

## 🧪 Development

### Building Userland Programs

```bash
cd userland
./build.sh  # Linux/WSL
```

User programs are compiled separately and placed in `targets/AMD64/iso/Apps/`.

### Building SQRM Modules

The normal `build-AMD64` target builds the modules under `modules/` and stages them in
`targets/AMD64/iso/ModuOS/System64/md/`. See `modules/tutorial_sqrm.c` and `sdk/` for the module
API and templates.

### Debugging

- **Serial Output**: Kernel debug information goes to COM1, COM2, and COM3
- **QEMU Monitor**: Press `Ctrl+Alt+2` in QEMU to access the monitor
- **GDB**: Add `-s -S` to the QEMU arguments and connect with `gdb`

```bash
qemu-system-x86_64 -cdrom dist/AMD64/kernel.iso -s -S
gdb dist/AMD64/mdsys.sqr
(gdb) target remote localhost:1234
(gdb) continue
```

---

## 🤝 Contributing

Contributions are welcome! Here's how you can help:

1. 🍴 **Fork** the repository
2. 🌿 **Create** a feature branch (`git checkout -b feature/amazing-feature`)
3. 💾 **Commit** your changes (`git commit -m 'Add amazing feature'`)
4. 📤 **Push** to the branch (`git push origin feature/amazing-feature`)
5. 🔃 **Open** a Pull Request

### Contribution Guidelines
- Follow the coding standards in `AGENTS.md` and the wiki
- Test your changes in QEMU before submitting
- Update documentation if you add new features
- Read `LICENSES/CLA.md` before contributing

---

## 📄 License

The ModuOS core, MDFS implementation, and userland are licensed under the
**GNU General Public License v2.0 only**. Some components use different terms; see
[LICENSE.md](LICENSE.md) for the full multi-license overview.

### Third-Party Components

ModuOS uses several third-party components:
- **GRUB2** - Bootloader (GPLv3+)
- **Multiboot2** - Boot protocol specification
- **GCC Cross-Compiler** - Build toolchain (GPLv3+)
- **miniz** - Compression library (MIT)
- **QXL headers** - QXL device definitions (MIT)

See the [LICENSES](LICENSES/) folder for full license texts of third-party components.

---

## 🙏 Acknowledgments

- **OSDev Community** - Invaluable resources at [wiki.osdev.org](https://wiki.osdev.org)
- **Multiboot2 Specification** - Boot protocol by GNU GRUB
- **randomdude/gcc-cross-x86_64-elf** - Docker base image for cross-compilation

---

## 📞 Contact & Links

- **Project Repository**: [github.com/NtinosTheGamer2324/ModuOS](https://github.com/NtinosTheGamer2324/ModuOS)
- **Issues & Bug Reports**: [GitHub Issues](https://github.com/NtinosTheGamer2324/ModuOS/issues)
- **Wiki**: [github.com/NtinosTheGamer2324/ModuOS/wiki](https://github.com/NtinosTheGamer2324/ModuOS/wiki)
- **Developer**: New Technologies Software

---

<p align="center">Made with ❤️ for learning and fun</p>
