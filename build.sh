#!/bin/bash
# Build script for Linux Image Burner
#
# Builds two binaries:
#   linux-image-burner  - the unprivileged Qt GUI
#   burner-helper       - the small privileged worker invoked through pkexec

set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

print_status()  { echo -e "${GREEN}[INFO]${NC} $1"; }
print_warning() { echo -e "${YELLOW}[WARNING]${NC} $1"; }
print_error()   { echo -e "${RED}[ERROR]${NC} $1" >&2; }

cd "$(dirname "$(readlink -f "$0")")"

if [[ ${EUID} -eq 0 ]]; then
    print_warning "Running as root. Build as a normal user; only installation needs root."
fi

print_status "Checking for required tools..."
missing=()
for tool in cmake make g++; do
    command -v "$tool" >/dev/null 2>&1 || missing+=("$tool")
done

if ! cmake --find-package -DNAME=Qt6 -DCOMPILER_ID=GNU -DLANGUAGE=CXX -DMODE=EXIST \
        >/dev/null 2>&1; then
    # cmake --find-package is deprecated and unreliable; fall back to probing
    # for the Qt 6 CMake package directory.
    if ! ls -d /usr/lib/*/cmake/Qt6 /usr/lib/cmake/Qt6 /usr/local/lib/cmake/Qt6 \
            >/dev/null 2>&1; then
        missing+=("qt6-base-dev")
    fi
fi

if [ ${#missing[@]} -gt 0 ]; then
    print_error "Missing required packages: ${missing[*]}"
    echo
    echo "Ubuntu/Debian: sudo apt install build-essential cmake qt6-base-dev"
    echo "Fedora/RHEL:   sudo dnf install gcc-c++ cmake qt6-qtbase-devel"
    echo "Arch Linux:    sudo pacman -S base-devel cmake qt6-base"
    exit 1
fi

BUILD_DIR="build"
BUILD_TYPE="${BUILD_TYPE:-Release}"

if [ "${1:-}" = "--clean" ] && [ -d "$BUILD_DIR" ]; then
    print_status "Removing existing build directory..."
    rm -rf "$BUILD_DIR"
fi

print_status "Configuring (${BUILD_TYPE})..."
cmake -S . -B "$BUILD_DIR" \
      -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
      -DCMAKE_INSTALL_PREFIX=/usr/local

print_status "Building..."
cmake --build "$BUILD_DIR" --parallel "$(nproc)"

print_status "Build completed successfully."
echo
print_status "Binaries:"
echo "  $(pwd)/$BUILD_DIR/linux-image-burner"
echo "  $(pwd)/$BUILD_DIR/burner-helper"
echo
print_status "Install with: sudo ./install.sh"
print_warning "Burning requires the installed helper: pkexec will not run a helper"
print_warning "from this build directory, because it is not owned by root."
