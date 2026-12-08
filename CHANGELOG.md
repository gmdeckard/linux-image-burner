# Changelog

## 1.1.0

### Security

- Removed the generated shell script in `/tmp` that was executed as root. All
  privileged work now happens in `burner-helper`, launched through `pkexec`
  with an argument vector. This closes a shell injection through the image
  filename and a TOCTOU race on a predictable path in a world-writable
  directory. See [SECURITY.md](SECURITY.md).
- The polkit policy no longer authorizes `/bin/bash` or `/usr/sbin/parted`. It
  authorizes one program, the helper, and uses `auth_admin` so authorization is
  not cached between writes. The policy is generated at build time from the
  install prefix, so the authorized path cannot drift from the installed one.
- System-disk protection now resolves device-mapper and MD layers through
  sysfs, so a root filesystem on LVM or dm-crypt correctly protects the
  physical disk underneath it. Active swap is covered too.
- `validateBurnOptions()` now enforces the safety checks it previously only
  described, and the Start button consults it.
- The source image is opened with the authorizing user's credentials rather
  than as root, so the helper cannot be used to copy a root-only file onto
  removable media. Device paths are rebuilt from sysfs after validation and the
  opened descriptor is re-checked with `fstat`, closing the gap between
  validating a path and opening it. (Both prompted by CodeQL
  `cpp/path-injection` findings on the first revision of the helper.)
- Compiled with `-fstack-protector-strong`, `-D_FORTIFY_SOURCE=2`, full RELRO,
  non-executable stack, PIE and an expanded warning set. An opt-in
  `ENABLE_SANITIZERS` build is available.

### Fixed

- A failing `dd` could be reported as a successful burn, because the exit
  status came from `tee` at the end of a pipeline with no `pipefail`. The write
  loop now reports a short write or an `fsync` failure as a failure.
- Verification compared a hash of the image against a hash of the entire
  device, which can never match, and could not read the device unprivileged. It
  now compares the written region byte for byte in the helper and reports the
  offset of the first difference.
- Pause/Resume killed `dd` with `SIGKILL` and then restarted the write from
  offset zero while keeping the old progress count. Both were removed.
- Cancel no longer leaves an orphaned root process writing to the device: the
  helper exits via `PR_SET_PDEATHSIG`.
- `QProcess` instances were leaked on every burn.
- Image type detection read 2048 bytes and then tested offset 32769 of that
  buffer, so the ISO 9660 signature check could never match and detection was
  extension-only. Signatures are now read from the right offsets.
- Bootloader and architecture detection used `mount -o loop,ro` up to five
  times per image. It needed root, so it reported every image as non-bootable
  for normal users, and it blocked the UI. ISO 9660 volume descriptors and
  directory records are parsed directly instead.
- Cluster sizes were passed to `mkfs.fat -s`, which counts sectors per cluster,
  as a byte count, which it rejects. The UI's `"32 KB"` also parsed as 32. Both
  are converted properly now.
- `/proc/mounts` octal escapes (`\040` for a space) are unescaped, so a mount
  point containing a space no longer hides a mounted filesystem from the
  safety checks.
- Mount point matching no longer treats `/dev/sdbb` as a partition of
  `/dev/sdb`.
- Device sizes come from `lsblk -b` rather than being parsed back out of a
  rounded string such as `"14.9G"`.
- `DeviceInfo`'s members had no initializers, so `getDeviceInfo()`'s fallback
  path returned indeterminate values for `size`, `isRemovable`, `isMounted`,
  `isUSB` and `isMMC` when `lsblk` failed. The UI reads `isRemovable` to decide
  whether erasing a device needs typed confirmation. The struct now has
  defaults and the fallback reads sysfs instead of returning a half-filled
  value. (Found by cppcheck in CI.) `FileSystemInfo` had the same problem.
- Read-only devices are excluded from the device list.
- The device list refreshes when the set of devices changes, not only when its
  size changes.
- Verification failure is now reported distinctly from write failure, and tells
  the user not to trust the device.

### Added

- `burner-helper --allow-loop-device`, which accepts an unmounted `/dev/loopN`
  as a target so the write, verify and cancel paths can be exercised against a
  file-backed device rather than real hardware. Mounted loop devices are still
  refused — on a desktop they are usually snap mounts — and the GUI never
  passes the flag.
- `TESTING.md`: the order to do things in when installing this on a machine
  whose disks matter.

### Packaging

- The polkit action installs to `/usr/share/polkit-1/actions`, not
  `${prefix}/share/polkit-1/actions`. polkit 0.120 and newer also scan
  `/usr/local/share`, but 0.105 does not, so an action installed under
  `/usr/local` was silently ignored there. Overridable with
  `-DPOLKIT_ACTIONS_DIR`.
- `install.sh` reads the helper and policy directories out of `CMakeCache.txt`
  instead of assuming them, so it cannot disagree with what was built — it
  previously checked a path CMake never created and aborted the install
  part-way through. CI now stages an install and asserts that the path
  compiled into the GUI, the path polkit authorizes and the path the files
  land in all match.

### Changed

- DMG, VHD, VHDX and VMDK are detected but refused as burn sources, with a
  message explaining how to convert them. They were previously listed as fully
  supported and written raw, which cannot produce a working device.
- Writing to a non-removable disk requires typing the device name. The
  confirmation dialog names the model, size, removability and mount points.
- Removed the "Quick Format", "Create bootable USB" and "Check for bad blocks"
  checkboxes, none of which were read by any code.
- Removed the `UEFIMode` and `WindowsToGo` burn modes, which built a partition
  table and then `dd`'d the image over the top of it, erasing what they had
  just created. The UI only ever used `DDMode`.
- Progress is driven by bytes the helper has flushed to the device, using
  `sync_file_range` as it goes, instead of regex-matching four possible shapes
  of `dd` output and capping the result at 95%.
- External tools are resolved to absolute paths instead of relying on `PATH`.
- The status bar reports whether the helper is installed rather than whether
  the application is running as root; it warns if started as root.
- The 1 Hz revalidation timer, which re-read `/proc` and sysfs every second,
  was removed; validation runs on actual changes.
- `MD5` helpers, an unused shell-style command-line splitter, and unused IP and
  MAC validators were removed.
- Added `tests/run-tests.sh`, which exercises the helper's refusal paths as a
  normal user, and GitHub Actions workflows for build, sanitizers, cppcheck and
  CodeQL. The build also fails if a shell or `parted` reappears in the polkit
  policy, or if a `/tmp` script reappears in the sources.
- `install.sh` installs through CMake, enforces root ownership and `0755` on
  the helper, verifies the policy authorizes the installed path, and removes
  pre-1.1 artefacts. `uninstall.sh` no longer runs `rm -f /tmp/burn_script_*.sh`
  as root over files it does not own.
- Removed `demo.sh`, `test.sh` and `test_burn.sh`, which contained hardcoded
  paths under `/home/gdeckard` and launched the GUI as their "test".

## 1.0.0

Initial release.
