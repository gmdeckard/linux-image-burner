#!/bin/bash
# Install script for Linux Image Burner

set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

print_status()  { echo -e "${GREEN}[INFO]${NC} $1"; }
print_warning() { echo -e "${YELLOW}[WARNING]${NC} $1"; }
print_error()   { echo -e "${RED}[ERROR]${NC} $1" >&2; }

cd "$(dirname "$(readlink -f "$0")")"

if [[ ${EUID} -ne 0 ]]; then
    print_error "This script must be run as root (use sudo)"
    exit 1
fi

if [ ! -d build ] || [ ! -f build/linux-image-burner ] || [ ! -f build/burner-helper ]; then
    print_error "Build not found. Run ./build.sh first."
    exit 1
fi

# Read the paths out of the CMake cache rather than guessing them. The helper
# path is compiled into the GUI and substituted into the polkit action at
# configure time, so anything inferred here could disagree with what was
# actually built -- which is a silent failure at burn time, not at install
# time.
cache_value() {
    sed -n "s/^$1:[A-Z]*=//p" build/CMakeCache.txt | head -1
}

PREFIX="${PREFIX:-$(cache_value CMAKE_INSTALL_PREFIX)}"
PREFIX="${PREFIX:-/usr/local}"
HELPER_DIR="$(cache_value HELPER_INSTALL_DIR)"
HELPER_DIR="${HELPER_DIR:-${PREFIX}/libexec/linux-image-burner}"
HELPER="${HELPER_DIR}/burner-helper"
POLICY_DIR="$(cache_value POLKIT_ACTIONS_DIR)"
POLICY_DIR="${POLICY_DIR:-/usr/share/polkit-1/actions}"
POLICY="${POLICY_DIR}/org.linuxburner.image-burner.policy"

if [ ! -d "$POLICY_DIR" ]; then
    print_error "polkit does not appear to be installed ($POLICY_DIR is missing)."
    print_error "Install it first: apt install policykit-1  /  dnf install polkit"
    exit 1
fi

print_status "Installing to ${PREFIX}..."
cmake --install build

# pkexec refuses to run a program that is not owned by root or that is
# writable by anyone else, and polkit will not match the action if the path
# differs by even one character. Enforce both here rather than discovering it
# at burn time.
print_status "Securing the privileged helper..."
chown root:root "$HELPER"
chmod 0755 "$HELPER"
chown root:root "$HELPER_DIR"
chmod 0755 "$HELPER_DIR"

print_status "Verifying the polkit policy..."
if [ ! -f "$POLICY" ]; then
    print_error "The polkit action was not installed to ${POLICY}."
    print_error "Reconfigure with -DPOLKIT_ACTIONS_DIR=<dir polkit reads>."
    exit 1
fi
if ! grep -q "exec.path\">${HELPER}<" "$POLICY"; then
    print_error "The installed policy does not authorize ${HELPER}."
    print_error "The build and this script disagree about where the helper goes."
    print_error "Reconfigure with ./build.sh --clean and install again."
    exit 1
fi
chown root:root "$POLICY"
chmod 0644 "$POLICY"

if command -v update-desktop-database >/dev/null 2>&1; then
    print_status "Updating desktop database..."
    update-desktop-database "${PREFIX}/share/applications" 2>/dev/null || true
fi

# Remove artefacts of the pre-1.1 design, which wrote a root-executed shell
# script into /tmp and authorized /bin/bash through polkit.
if [ -L /usr/local/bin/image-burner ]; then
    print_status "Removing obsolete symlink /usr/local/bin/image-burner..."
    rm -f /usr/local/bin/image-burner
fi

print_status "Checking for optional tools used by 'Format Device'..."
for tool in parted mkfs.fat mkfs.ntfs mkfs.exfat mkfs.ext4 partprobe; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        print_warning "$tool not found - formatting with it will not be available"
    fi
done

echo
print_status "Installation completed."
echo
echo "  Run it as your normal user:  ${PREFIX}/bin/linux-image-burner"
echo "  Helper (root, via pkexec):   ${HELPER}"
echo "  polkit action:               ${POLICY}"
echo
print_status "The GUI never runs as root. It asks for authorization each time it"
print_status "needs to write to a device."
