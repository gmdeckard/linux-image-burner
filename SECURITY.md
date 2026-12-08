# Security

## Threat model

The application is a GUI that writes raw images to block devices. Two things
make it security-relevant:

1. It needs root to write to a device, so it has to cross a privilege boundary.
2. It handles filenames and image contents that the user did not author, and
   that may have been chosen by whoever published the image.

The design keeps those two facts apart. The GUI never has privileges. The
privileged component is one small program with a fixed set of operations and no
shell, no Qt and no configuration.

### What the privileged helper guarantees

`burner-helper` is invoked as `pkexec <helper> <subcommand> <args...>`, as an
argument vector. It assumes its caller is hostile and enforces, independently
of the GUI:

- The target must be a path directly under `/dev`, matching a whole-disk name
  (`sdX`, `vdX`, `hdX`, `nvmeXnY`, `mmcblkN`). No traversal, no subdirectories,
  no device-mapper or loop devices.
- The target must be a block device, and must not be a partition.
- The target must not be a disk that carries a mounted system filesystem
  (`/`, `/boot`, `/boot/efi`, `/usr`, `/var`, `/etc`, `/home`, `/opt`, `/srv`,
  `/nix` and their variants) or an active swap area. This is resolved by walking
  `/sys/class/block/*/slaves`, so LVM, dm-crypt and MD stacks resolve to the
  physical disks underneath them.
- The source must be a regular, non-empty file, and it is opened with the
  credentials of the user who authorized the invocation (`PKEXEC_UID`), not as
  root. Authorizing a burn is therefore not a way to copy a root-only file such
  as `/etc/shadow` onto removable media.
- Volume labels must match a conservative character set, and cluster sizes must
  be powers of two in a sane range.
- A short write is an error. Success is reported only after `fsync` returns and
  the full image length has been written.

Once the target has been validated, the helper rebuilds the device path from
the name sysfs reported and uses that for every subsequent operation, then
confirms with `fstat` that the opened descriptor is still the same block
device. A node swapped in between validation and open cannot redirect the
write.

It never invokes a shell. External programs (`parted`, `mkfs.*`, `partprobe`)
are run with `execve` and an explicit argv, with a fixed `PATH` in the child
environment, and are resolved only from `/usr/sbin`, `/sbin`, `/usr/bin`,
`/bin`.

You can ask it for its opinion of a device without doing anything:

```bash
/usr/local/libexec/linux-image-burner/burner-helper check /dev/sdX
```

That subcommand is read-only and needs no privileges.

## Issues fixed in 1.1

Versions up to 1.0 built a shell script, wrote it to `/tmp`, made it
executable, and ran it with `pkexec`. Four problems followed from that, all
resolved by removing the script entirely.

| | Issue | Impact |
|---|---|---|
| 1 | **Shell injection via image path.** The generated script interpolated the image and device paths into a `dd` command line inside single quotes. A filename containing `'` escaped the quoting; the resulting substitution ran as root. A file named `ubuntu'$(...)'.iso` was enough. | Local privilege escalation to root by getting a user to select a file |
| 2 | **Predictable root-executed file in a world-writable directory.** `/tmp/burn_script_<ms>.sh` could be pre-created by another local user, who then owned the file the GUI wrote into and could rewrite it between `chmod +x` and `pkexec`. | Local privilege escalation to root (CWE-377, TOCTOU) |
| 3 | **polkit policy authorized `/bin/bash`.** The installed action named `/bin/bash` as its program, with the cached `auth_admin` variant for active sessions. A second action authorized `/usr/sbin/parted`. Neither was used by any code path. | Any user who can authenticate once obtained a root shell, and a multi-minute window of further ones without a prompt |
| 4 | **`dd` failures were masked.** The script ran `dd ... \| tee /dev/stderr` under `set -e` with no `pipefail`, so the pipeline's status came from `tee`. A failing `dd` still reached the script's final success message. | Silently truncated or corrupt writes reported as successful |

Three safety defects were fixed alongside them:

- **System-disk detection did not work on LVM or dm-crypt.** It read
  `/proc/mounts` and stripped trailing digits off the device name, so a root
  filesystem on `/dev/mapper/vg-root` yielded nothing that matched
  `/dev/nvme0n1` — the disk underneath it was considered safe to erase. It now
  resolves through the sysfs topology.
- **`validateBurnOptions()`, the gate the Start button consulted, did not
  include the system-disk check.** The check existed only in the function that
  produced error messages after a failure.
- **Every SATA disk was labelled a USB device** in the UI, because the
  transport check fell back to "the name starts with `sd`".

## Accepted findings

CodeQL reports two `cpp/path-injection` alerts against the image `open()` in
`openImage()`, on the grounds that the path comes from `argv`. They are
accurate about the data flow and are accepted rather than fixed, because the
flow is the feature: the user names an image file and the helper copies it to a
device. There is no confining directory to validate the path against, the way
there would be for, say, a web server serving files from a document root.

What bounds it instead:

- The image is opened with the credentials of the user who authorized the
  invocation, not as root, so the helper grants no read access that user does
  not already have.
- The descriptor is checked with `fstat`: it must be a regular, non-empty file.
- Nothing is executed. The bytes are written to the target device and nowhere
  else.

The corresponding device-path alerts were real and were fixed: after
validation the helper rebuilds the path from the name sysfs reported and
re-checks the opened descriptor, so the caller's string no longer reaches any
file operation.

## Reporting a vulnerability

Open a GitHub security advisory on the repository, or an issue if the problem
is already public. Please include the device topology (`lsblk -f`) when the
report concerns device selection or the safety checks.
