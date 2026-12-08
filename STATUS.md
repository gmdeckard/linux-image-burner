## linux-image-burner — Status

### Current release: 1.1.0

The 1.0 release worked, but it reached root by writing a shell script to `/tmp`
and running it with `pkexec`. 1.1 replaces that mechanism with a small
privileged helper and tightens the safety checks around device selection. See
[SECURITY.md](SECURITY.md) for the details and [CHANGELOG.md](CHANGELOG.md) for
the full list.

### What works

- Writing ISO 9660 and raw disk images to removable devices, with accurate
  progress, speed and ETA
- Optional byte-for-byte verification against the image after writing
- Formatting a device as FAT32, NTFS, exFAT or ext4, with volume label and
  cluster size
- Unprivileged device detection and monitoring, with mount, size, model and
  transport information
- Image inspection without root: type, volume label, El Torito boot record,
  ISOLINUX/GRUB/EFI presence, EFI architecture
- Refusal of system disks, partitions, read-only devices and non-raw image
  formats, enforced independently in the privileged helper

### Known limitations

- DMG, VHD, VHDX and VMDK are detected but cannot be written directly; convert
  them to a raw image first (`qemu-img convert -O raw`)
- No persistent-partition support (Ubuntu `casper-rw`, Ventoy-style multi-boot)
- No Windows-ISO handling for `install.wim` larger than 4 GB on FAT32 (would
  need `wimlib` to split it)
- Formatting depends on `parted` and the relevant `mkfs.*` being installed;
  missing tools are reported at install time
- Image verification re-reads the whole written region, so it roughly doubles
  the time a burn takes; it is off by default
