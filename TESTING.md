# Testing this on a machine you care about

The refusal logic has a test suite and the build is checked by CI, but **no
release has yet written to a real device under test**. Until you have done that
yourself, treat the first write as the experiment it is.

This page is the order to do things in so that nothing irreversible happens
before you have seen the tool behave.

## 1. Install

```bash
./build.sh --clean
sudo ./install.sh
```

Installing touches no disks. It adds four things, all removed by
`sudo ./uninstall.sh`:

| Path | What |
|---|---|
| `/usr/local/bin/linux-image-burner` | the GUI |
| `/usr/local/libexec/linux-image-burner/burner-helper` | the privileged helper |
| `/usr/share/polkit-1/actions/org.linuxburner.image-burner.policy` | authorizes that one helper |
| `/usr/local/share/applications/linux-image-burner.desktop` | menu entry |

If `install.sh` reports that the policy does not authorize the helper, stop:
the build and the install disagree about paths, and burning would fail at the
point where it asks for authorization.

## 2. Ask the helper about your disks, before anything can be written

`check` is read-only, needs no privileges, and runs exactly the validation that
a real write would run first.

```bash
HELPER=/usr/local/libexec/linux-image-burner/burner-helper

$HELPER check /dev/sdb        # your USB stick: expect "OK sdb <size>"
$HELPER check /dev/nvme0n1    # your system disk: expect a refusal
$HELPER check /dev/sda        # whatever else you have: read the answer
```

Run it against **every** disk in the machine. The one that matters is your
system disk: it must come back with

```
ERROR refusing to write to /dev/...: it holds a mounted system filesystem or active swap
```

If any disk holding data you care about is *accepted*, that is expected for a
data disk — only the running system's disks are refused — so make sure you know
which node is which before step 4. `lsblk -o NAME,SIZE,MODEL,TRAN,MOUNTPOINTS`
is the cross-check.

## 3. Exercise the write and verify paths without hardware

A loop device is backed by a file, so writing one cannot damage a disk. The
helper accepts `/dev/loopN` only with an explicit flag, only when the loop
device is not mounted, and the GUI never passes that flag.

```bash
truncate -s 4G /tmp/fake-usb.img
loop=$(sudo losetup -fP --show /tmp/fake-usb.img)   # e.g. /dev/loop12
echo "using $loop"

# The whole write path, plus a byte-for-byte read-back, against a file:
sudo $HELPER --allow-loop-device write ~/Downloads/ubuntu.iso "$loop" --verify
```

You should see `TOTAL`, a stream of `PROGRESS` lines, `STATUS Flushing device
buffers`, then the verify phase and `DONE`. Worth trying while you are here:

- **Cancel:** run it again and press Ctrl-C part way through. It should stop,
  print `CANCELLED`, and leave no process behind (`pgrep burner-helper`).
- **A corrupt result is caught:** after a successful write, change one byte and
  confirm verification fails at that offset.
  ```bash
  printf 'X' | sudo dd of="$loop" bs=1 seek=1000000 conv=notrunc status=none
  sudo $HELPER --allow-loop-device verify ~/Downloads/ubuntu.iso "$loop"
  # expect: MISMATCH 1000000
  ```

Clean up when you are done:

```bash
sudo losetup -d "$loop"
rm /tmp/fake-usb.img
```

## 4. A real burn

Only now, and on a stick whose contents you do not need.

- **Unplug every other external drive first.** The device list offers removable
  disks, and on a laptop with a backup drive attached, the only thing standing
  between you and the wrong one is reading the dialog.
- Tick **Verify after burning** in Advanced Options. It roughly doubles the
  time and proves the write end to end. One authentication covers both.
- Read the confirmation dialog: it names the model, size, removability and
  mount points of what it is about to erase. Check them against `lsblk`.
- Then boot the stick. A burn that verifies and does not boot means the image
  is not a hybrid ISO, not that the write failed.

## Things you may hit that are not bugs

**Your drive is not in the list.** Only removable, writable whole disks are
offered. Some USB SSDs and enclosures report `removable=0`:
`cat /sys/class/block/sdX/removable` will say `0`. The helper would accept such
a disk; the GUI will not offer it. This is deliberate — reporting as fixed is
exactly what an internal disk does — and the workaround for now is the CLI.

**`cannot open /dev/sdX: Device or resource busy (device is in use)`.** The
helper opens the device with `O_EXCL` after unmounting, and something still
holds it. Usually the desktop's automounter got there first; try again. If it
persists, `lsof /dev/sdX` and `sudo dmsetup ls` will say who.

**It asks for your password on every burn.** The polkit action uses
`auth_admin` rather than the cached variant, deliberately. Erasing a disk
should not go through on a credential you granted for something else minutes
ago.

**Verification is slow.** It reads the whole written region back. That is the
cost of knowing.

## If something goes wrong

`sudo ./uninstall.sh` removes everything, including the polkit action. Nothing
persists in your home directory. A burn interrupted part way leaves the target
device in an incomplete state — the tool says so — and the fix is to write it
again or reformat it; no other disk is affected.

Please report what happened, with `lsblk -f` output, as a GitHub issue.
