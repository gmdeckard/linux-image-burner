#!/bin/bash
# Tests for the privileged helper's refusal logic.
#
# These run as a NORMAL USER and never touch a real device: every case here is
# rejected during validation, before the helper opens anything. That is the
# point -- the refusals are the security boundary, so they are what gets
# tested. Run from the project root after ./build.sh.

set -uo pipefail

HELPER="${HELPER:-build/burner-helper}"
PASS=0
FAIL=0

if [ ! -x "$HELPER" ]; then
    echo "burner-helper not found at $HELPER - run ./build.sh first" >&2
    exit 1
fi

WORKDIR="$(mktemp -d)"
trap 'rm -rf "$WORKDIR"' EXIT

IMAGE="$WORKDIR/test.img"
head -c 1048576 /dev/zero > "$IMAGE"

# expect <expected-exit-code> <description> -- <helper args...>
expect() {
    local expected="$1"; shift
    local description="$1"; shift
    shift # --
    local output
    output="$("$HELPER" "$@" 2>&1)"
    local actual=$?
    if [ "$actual" -eq "$expected" ]; then
        echo "  ok    $description"
        PASS=$((PASS + 1))
    else
        echo "  FAIL  $description (expected exit $expected, got $actual)"
        echo "        output: ${output}"
        FAIL=$((FAIL + 1))
    fi
}

echo "Usage errors (exit 1):"
expect 1 "no arguments"                    -- 
expect 1 "unknown subcommand"              -- frobnicate
expect 1 "write with too few arguments"    -- write "$IMAGE"
expect 1 "format with unsupported fs"      -- format /dev/sdz btrfs mbr label
expect 1 "format with unknown scheme"      -- format /dev/sdz fat32 apm label

echo
echo "Refused targets (exit 2):"
expect 2 "path outside /dev"               -- write "$IMAGE" /etc/passwd
expect 2 "relative path"                   -- write "$IMAGE" sdb
expect 2 "path traversal"                  -- write "$IMAGE" /dev/../etc/passwd
expect 2 "subdirectory of /dev"            -- write "$IMAGE" /dev/disk/by-uuid/x
expect 2 "a partition, not a disk"         -- write "$IMAGE" /dev/sda1
expect 2 "device-mapper node"              -- write "$IMAGE" /dev/dm-0
expect 2 "loop device"                     -- write "$IMAGE" /dev/loop0
expect 2 "loop device, even with --verify"  -- write "$IMAGE" /dev/loop0 --verify
expect 2 "character device"                -- write "$IMAGE" /dev/null
expect 2 "nonexistent but plausible name"  -- write "$IMAGE" /dev/sdzz
expect 2 "missing image"                   -- write "$WORKDIR/absent.img" /dev/sdb
expect 2 "image is a directory"            -- write "$WORKDIR" /dev/sdb
expect 2 "image the caller cannot read"    -- write /etc/shadow /dev/sdb
expect 2 "label with shell metacharacters" -- format /dev/sdz fat32 mbr '$(id)'
expect 2 "label with a quote"              -- format /dev/sdz fat32 mbr "a'b"

echo
echo "Loop devices are opt-in, and never when mounted:"
# --allow-loop-device exists so the write path can be tested against a
# file-backed device. It must not become a way around the whole-disk rule,
# and it must not unmount the snap mounts that occupy loop devices on a
# typical desktop.
mounted_loop=""
for candidate in /dev/loop*; do
    [ -b "$candidate" ] || continue
    if findmnt -no TARGET "$candidate" >/dev/null 2>&1; then
        mounted_loop="$candidate"
        break
    fi
done

if [ -n "$mounted_loop" ]; then
    expect 2 "mounted loop refused with the flag"  -- --allow-loop-device check "$mounted_loop"
    expect 2 "mounted loop refused without it"     -- check "$mounted_loop"
else
    echo "  skip  no mounted loop device on this machine"
fi
expect 2 "loop partition still refused"            -- --allow-loop-device check /dev/loop0p1
expect 1 "the flag alone is not a command"         -- --allow-loop-device

echo
echo "The disk carrying this system must be refused:"
# "check" asks the same question as "write" -- would this device be accepted?
# -- without naming a write at all, so the default run of this suite contains
# no command that even looks destructive. The write-shaped version of the same
# case is available with RUN_SYSTEM_DISK_TEST=1.
# Walk from the root filesystem's device down through any device-mapper or MD
# layers to the physical disk, the same way the helper does. On an LVM or LUKS
# install /proc/mounts only names /dev/mapper/*, which is precisely the case
# the old digit-stripping check failed to resolve.
ROOT_SOURCE="$(findmnt -no SOURCE / 2>/dev/null || true)"
ROOT_DISK=""
if [ -n "$ROOT_SOURCE" ] && [ -b "$ROOT_SOURCE" ]; then
    name="$(lsblk -no KNAME "$ROOT_SOURCE" 2>/dev/null | head -1 | tr -d ' ')"
    while [ -n "$name" ] && \
          [ -n "$(ls -A "/sys/class/block/$name/slaves" 2>/dev/null)" ]; do
        name="$(ls -A "/sys/class/block/$name/slaves" | head -1)"
    done
    # A partition's parent disk is the sysfs directory that contains it.
    # ("lsblk -o PKNAME" prints a row per descendant too, so picking a line
    # out of it is not reliable.)
    if [ -n "$name" ] && [ -f "/sys/class/block/$name/partition" ]; then
        parent="$(basename "$(dirname "$(readlink -f "/sys/class/block/$name")")")"
        [ -n "$parent" ] && name="$parent"
    fi
    [ -n "$name" ] && [ -b "/dev/$name" ] && ROOT_DISK="/dev/$name"
fi

if [ -n "$ROOT_DISK" ]; then
    expect 2 "refuses the system disk ($ROOT_DISK)" -- check "$ROOT_DISK"
    if [ "${RUN_SYSTEM_DISK_TEST:-0}" = "1" ]; then
        expect 2 "refuses a write to the system disk" -- write "$IMAGE" "$ROOT_DISK"
    fi
else
    echo "  skip  could not determine the system disk on this machine"
fi

# A device that does not exist must fail validation, not pass it by default.
expect 2 "check rejects a nonexistent device" -- check /dev/sdzz

echo
echo "Shell metacharacters in an image path must be inert:"
TRICKY="$WORKDIR/evil\$(touch $WORKDIR/pwned)'.img"
cp "$IMAGE" "$TRICKY" 2>/dev/null || true
"$HELPER" write "$TRICKY" /dev/sdzz >/dev/null 2>&1
if [ -e "$WORKDIR/pwned" ]; then
    echo "  FAIL  command substitution in an image path was executed"
    FAIL=$((FAIL + 1))
else
    echo "  ok    command substitution in an image path was not executed"
    PASS=$((PASS + 1))
fi

echo
echo "The image is opened as the authorizing user, not as root:"
# When the helper runs as root through pkexec it drops to PKEXEC_UID to open
# the source image, so authorizing a burn is not a way to copy a root-only
# file onto removable media. Unprivileged here, so this checks the plumbing
# does not change behaviour when the credentials are already the caller's.
# Capture first: under "set -o pipefail" the pipeline would inherit the
# helper's non-zero exit status and the test would never see grep's result.
readable_output="$(PKEXEC_UID="$(id -u)" "$HELPER" write "$IMAGE" /dev/sdzz 2>&1 || true)"
if printf '%s' "$readable_output" | grep -q "device does not exist"; then
    echo "  ok    a readable image is accepted with PKEXEC_UID set"
    PASS=$((PASS + 1))
else
    echo "  FAIL  PKEXEC_UID handling changed the outcome for a readable image"
    FAIL=$((FAIL + 1))
fi

echo
echo "No temporary scripts may be created:"
before="$(ls /tmp/burn_script_* 2>/dev/null | wc -l)"
"$HELPER" write "$IMAGE" /dev/sdzz >/dev/null 2>&1
after="$(ls /tmp/burn_script_* 2>/dev/null | wc -l)"
if [ "$before" -eq "$after" ]; then
    echo "  ok    nothing was written to /tmp"
    PASS=$((PASS + 1))
else
    echo "  FAIL  a temporary script appeared in /tmp"
    FAIL=$((FAIL + 1))
fi

echo
echo "-----------------------------------------"
echo "passed: $PASS   failed: $FAIL"
[ "$FAIL" -eq 0 ]
