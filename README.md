# linux-image-burner

A USB image burning tool for Linux, in the spirit of Rufus on Windows: a Qt6
interface for writing ISO and raw disk images to removable drives.

The application itself never runs as root. All privileged work happens in a
small helper (`burner-helper`) that is invoked through `pkexec`, takes its
arguments as an argument vector rather than a command line, and independently
re-validates every one of them before touching a device.

![License](https://img.shields.io/badge/license-MIT-blue.svg)
![Platform](https://img.shields.io/badge/platform-Linux-green.svg)
![Qt](https://img.shields.io/badge/Qt-6-blue.svg)
![C++](https://img.shields.io/badge/C++-17-blue.svg)

## Quick Start

**TL;DR - Get it running in 3 commands:**

**Install dependencies listed below first!!**

Then: 

```bash
git clone https://github.com/gmdeckard/linux-image-burner.git
cd linux-image-burner
./build.sh && sudo ./install.sh
```

Then run: `linux-image-burner`

## Features

### **Core Functionality**
- **ISO and raw disk images**: ISO 9660 and `.img`/`.raw`, written byte for byte
- **Exact progress**: the helper reports bytes written as it flushes them, so the
  progress bar tracks the device rather than the page cache
- **Verification**: optional byte-for-byte read-back comparison against the image
- **Bootloader detection**: El Torito, ISOLINUX, GRUB and EFI, read straight out
  of the ISO 9660 directory without mounting anything

### **Security & Safety**
- **Never runs as root**: the GUI is unprivileged; a 900-line helper with no Qt
  and no shell does the privileged work
- **No shell, ever**: the helper is executed with an explicit argument vector,
  so a filename containing `'$(...)'` is just a filename
- **No temporary scripts**: nothing executable is written to `/tmp`
- **LVM-aware system disk protection**: refuses any disk that carries a mounted
  system filesystem or active swap, resolved through device-mapper and MD layers
  rather than by stripping digits off a device name
- **Partitions and read-only devices rejected**; whole removable disks only
- **Typed confirmation** required before writing to a non-removable disk

### **User Experience**
- **Modern Qt6 interface** with dark theme
- **Real-time device detection**: Automatic USB device monitoring
- **Comprehensive device info**: Size, vendor, model, file system details
- **Progress feedback**: Speed, percentage, time remaining
- **Error handling**: Clear error messages and recovery suggestions

### **Advanced Options**
- **File system formatting**: FAT32, NTFS, exFAT, ext4
- **Custom volume labels**: validated against the character set each filesystem allows
- **Cluster size control**: converted to the units each `mkfs` actually expects

## Installation

### Prerequisites

- **Linux distribution** (Ubuntu 20.04+, Fedora 35+, or equivalent)
- **Qt6** development libraries
- **CMake** 3.16 or newer
- **PolicyKit** for privilege management

### Install Dependencies

**Ubuntu/Debian:**
```bash
sudo apt update
sudo apt install build-essential cmake qt6-base-dev policykit-1 \
                 parted dosfstools exfatprogs ntfs-3g
```

**Fedora/RHEL:**
```bash
sudo dnf install gcc-c++ cmake qt6-qtbase-devel polkit parted dosfstools \
                 exfatprogs ntfsprogs
```

**Arch Linux:**
```bash
sudo pacman -S base-devel cmake qt6-base polkit parted dosfstools exfatprogs ntfs-3g
```

### Build from Source

1. **Clone the repository:**
```bash
git clone https://github.com/gmdeckard/linux-image-burner.git
cd linux-image-burner
```

2. **Build the application:**
```bash
./build.sh
```

3. **Install system-wide:**
```bash
sudo ./install.sh
```

### Alternative: Manual Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local
cmake --build build --parallel
sudo cmake --install build
```

The polkit action installs to `/usr/share/polkit-1/actions` regardless of the
prefix, because polkit 0.105 reads only that directory. Override with
`-DPOLKIT_ACTIONS_DIR=...` if your polkit is configured differently.

Installation is required for burning: `pkexec` will not run the helper from a
build directory, because it is not owned by root. Device detection and image
inspection work fine from a build tree.

### Tests

```bash
./tests/run-tests.sh
```

These exercise the helper's refusal logic as a normal user. Nothing is written
to any device: every case is rejected during validation.

If you are about to run this on a machine whose disks matter to you, read
[TESTING.md](TESTING.md) first. It walks through checking the safety logic
against your real disks read-only, and exercising the full write and verify
path against a file-backed loop device before letting it near hardware.

## Usage

### Starting the Application

**From Applications Menu:**
- Look for "linux-image-burner" in your applications

**From Terminal:**
```bash
linux-image-burner
```

Do not run it with `sudo`. It will warn you if you do.

### Basic Workflow

1. **Select Image**: Click "Select Image" and choose your ISO/IMG file
2. **Choose Device**: Select your USB drive from the dropdown
3. **Configure Options** (optional): Set file system, label, etc.
4. **Burn**: Click "Start Burn" - you'll be prompted for authentication
5. **Wait**: Monitor progress until completion
6. **Done**: Your bootable USB is ready!

### Safety Features

- The device list offers removable, writable whole disks only
- The disks holding `/`, `/boot`, `/usr`, `/var`, `/home` and friends, or any
  active swap, are refused, even when reached through LVM or dm-crypt
- Mounted filesystems on the target are unmounted by the helper first
- The image must fit; a short write is reported as a failure, never as success
- Writing to a non-removable disk requires typing the device name
- Authorization is requested per operation and is never cached

## Technical Details

### Architecture

```
linux-image-burner (Qt6 GUI, your user)
        |
        |  pkexec  --  argument vector, no shell, no temporary files
        v
burner-helper (root, no Qt, ~900 lines)
        |
        +-- validates the device path, topology and mounts
        +-- unmounts what is in the way
        +-- write / verify  (read + write loop, bounded dirty pages)
        +-- format          (parted, mkfs.* via execve with explicit argv)
```

- **Device detection**: `lsblk -J -b` plus `/sys/class/block`, unprivileged
- **Image inspection**: ISO 9660 volume descriptors and directory records are
  parsed directly; no loop mounts, so it works without root and never blocks
  the UI on a `mount` call
- **Progress**: the helper pushes dirty pages out with `sync_file_range` as it
  goes and reports the byte count it has actually flushed

### Security Model

1. The GUI runs as your user and holds no privileges.
2. Each privileged operation runs `pkexec <helper> <subcommand> <args...>`.
   There is no shell between the two, so argument contents cannot become code.
3. The helper treats its arguments as hostile and re-validates them: the GUI's
   checks are there to give good error messages, not to be a security boundary.
4. The helper refuses partitions, non-block devices, paths outside `/dev`, and
   any disk carrying a mounted system filesystem or active swap.
5. The polkit action authorizes exactly one program -- the helper -- and uses
   `auth_admin`, so authorization is never cached between writes.
6. If the parent process dies (you press Cancel), the helper receives
   `SIGTERM` via `PR_SET_PDEATHSIG` and stops instead of continuing to write
   as an orphaned root process.

### File Support

| Format | Status | Notes |
|--------|--------|-------|
| ISO    | Supported | ISO 9660, including hybrid/El Torito images |
| IMG    | Supported | Raw disk images (`.img`, `.raw`) |
| DMG    | Recognised, not burnable | Apple disk images are not raw; writing one produces nothing bootable |
| VHD/VHDX | Recognised, not burnable | Convert first: `qemu-img convert -O raw in.vhd out.img` |
| VMDK   | Recognised, not burnable | Convert first, as above |

Earlier versions listed all six as "Full" support and would happily `dd` a VHD
onto a stick. They are now detected and refused with an explanation.

## Troubleshooting

### Common Issues

**"The privileged helper is not installed":**
- Run `sudo ./install.sh`. `pkexec` refuses to run the helper out of a build
  directory because it is not owned by root.
- Check the installed policy authorizes the installed path:
  `grep exec.path /usr/share/polkit-1/actions/org.linuxburner.image-burner.policy`

**"Refusing to write to ...: it holds a mounted system filesystem":**
- That is deliberate. Ask the helper what it thinks of a device with
  `/usr/local/libexec/linux-image-burner/burner-helper check /dev/sdX`
  (read-only, needs no privileges).

**Authentication prompt on every burn:**
- Also deliberate. The polkit action uses `auth_admin` rather than its cached
  variant, so erasing a disk always needs a fresh confirmation.

**USB device not detected:**
- Verify device is properly connected
- Check if device is mounted (will be auto-unmounted)
- Ensure device is formatted as a standard partition

**Build errors:**
- Verify all dependencies are installed
- Try cleaning build directory: `rm -rf build && ./build.sh`
- Check Qt6 installation: `qmake6 --version`

## Comparison with Other Tools

| Feature | linux-image-burner | Rufus | Etcher | dd command |
|---------|-------------------|-------|---------|------------|
| GUI Interface | ✅ Modern Qt6 | ✅ Windows only | ✅ Electron | ❌ CLI only |
| Real-time progress | ✅ Live updates | ✅ | ✅ | ❌ |
| Multi-format support | ✅ 6+ formats | ✅ | ✅ Limited | ✅ Any |
| Safety features | ✅ Comprehensive | ✅ | ✅ Basic | ❌ Manual |
| Device auto-detection | ✅ Real-time | ✅ | ✅ | ❌ Manual |
| Bootloader detection | ✅ Automatic | ✅ | ❌ | ❌ |
| Runs unprivileged | ✅ Helper via polkit | n/a | ⚠️ Elevates whole app | ❌ Needs root |

## Security

See [SECURITY.md](SECURITY.md) for the threat model, the issues fixed in 1.1,
and how to report a vulnerability.

## License

This project is licensed under the MIT License - see the [LICENSE](LICENSE) file for details.

---

