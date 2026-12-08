#!/bin/bash
# Uninstall script for Linux Image Burner

set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

print_status()  { echo -e "${GREEN}[INFO]${NC} $1"; }
print_warning() { echo -e "${YELLOW}[WARNING]${NC} $1"; }
print_error()   { echo -e "${RED}[ERROR]${NC} $1" >&2; }

if [[ ${EUID} -ne 0 ]]; then
    print_error "This script must be run as root (use sudo)"
    exit 1
fi

PREFIX="${PREFIX:-/usr/local}"

remove_path() {
    local path="$1"
    local description="$2"
    if [ -e "$path" ] || [ -L "$path" ]; then
        print_status "Removing $description..."
        rm -rf -- "$path"
    fi
}

print_status "Uninstalling Linux Image Burner..."

remove_path "${PREFIX}/bin/linux-image-burner" "executable"
remove_path "${PREFIX}/libexec/linux-image-burner" "privileged helper"
remove_path "${PREFIX}/share/applications/linux-image-burner.desktop" "desktop file"
remove_path "/usr/share/polkit-1/actions/org.linuxburner.image-burner.policy" "polkit policy"
# A build configured with a different POLKIT_ACTIONS_DIR, or an older layout.
remove_path "/usr/local/share/polkit-1/actions/org.linuxburner.image-burner.policy" "polkit policy (/usr/local)"
remove_path "/etc/polkit-1/actions/org.linuxburner.image-burner.policy" "polkit policy (/etc)"

# Artefacts of installs before 1.1.
remove_path "/usr/local/bin/image-burner" "obsolete symlink"
remove_path "/usr/share/applications/linux-image-burner.desktop" "legacy desktop file"

if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "${PREFIX}/share/applications" 2>/dev/null || true
fi

# Versions before 1.1 left root-executable scripts in /tmp. Clean up only
# files this machine's root actually owns, and never follow symlinks.
print_status "Checking for leftovers from older versions..."
found_legacy=0
for f in /tmp/burn_script_*.sh; do
    [ -f "$f" ] || continue
    if [ -O "$f" ] && [ ! -L "$f" ]; then
        rm -f -- "$f"
        found_legacy=1
    else
        print_warning "Not removing $f: it is not owned by root (leave it to its owner)"
    fi
done
[ "$found_legacy" -eq 1 ] && print_status "Removed legacy temporary scripts."

echo
print_status "Uninstallation completed."
print_warning "User configuration, if any, was not removed."
