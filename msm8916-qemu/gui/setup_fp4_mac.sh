#!/bin/bash
# One-command setup for the emulated Fairphone 4 on macOS.
#
# Usage: bash gui/setup_fp4_mac.sh [--qemu <dir>] [--work <dir>] [<firmware>]
#
# <firmware> is a folder (or .zip/.tar.* archive) with the Fairphone 4's
# factory images (including rawprogram*.xml, super.img, userdata.img and
# frp_for_factory.img). Firmware is never downloaded or included here.
# If <work>/ready already exists, <firmware> may be omitted to rebuild the
# emulator and update ~/Applications/Fairphone 4.app.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
qemu_dir=${QEMU_DIR:-$HOME/msm8916-qemu/qemu}
work_dir=${WORK_DIR:-$HOME/msm8916-qemu/work-fp4}
venv_dir=${VENV_DIR:-$HOME/msm8916-qemu/app-python}
apps_dir=${APPS_DIR:-$HOME/Applications}
firmware=""

while [ $# -gt 0 ]; do
    case "$1" in
    --qemu) qemu_dir=$2; shift 2 ;;
    --work) work_dir=$2; shift 2 ;;
    -h|--help)
        sed -n '2,10p' "$0" | sed 's/^# \{0,1\}//'
        exit 0 ;;
    *) firmware=$1; shift ;;
    esac
done

export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"

die() { printf '\n%s\n' "$*" >&2; exit 1; }

[ "$(uname -s)" = Darwin ] || die "This script is for macOS. On Linux, use gui/setup_fp4_linux.sh."
command -v brew >/dev/null || die "Homebrew is required: https://brew.sh"

# 1. Check required Homebrew packages
formulas=()
for f in git ninja pkg-config glib pixman dtc libslirp aarch64-elf-gcc python@3.13 python-tk@3.13; do
    brew list --formula "$f" >/dev/null 2>&1 || formulas+=("$f")
done
need_tools=0
if ! command -v adb >/dev/null || ! command -v fastboot >/dev/null; then
    need_tools=1
fi

if [ ${#formulas[@]} -gt 0 ] || [ "$need_tools" -eq 1 ]; then
    echo "Fairphone 4 Setup needs these Homebrew packages:"
    [ ${#formulas[@]} -gt 0 ] && echo "  formulas: ${formulas[*]}"
    [ "$need_tools" -eq 1 ] && echo "  cask:     android-platform-tools (adb, fastboot)"
    echo
    read -rp "Install what is missing with Homebrew? [Y/n] " answer
    case "$answer" in [nN]*) exit 1 ;; esac
    [ ${#formulas[@]} -gt 0 ] && brew install "${formulas[@]}"
    [ "$need_tools" -eq 1 ] && brew install --cask android-platform-tools
fi

# 2. Set up Python environment with Tk 9, Pillow and PyObjC
brew_prefix=$(brew --prefix)
base_py="$brew_prefix/opt/python@3.13/bin/python3.13"
[ -x "$base_py" ] || base_py=$(command -v python3)

if [ ! -x "$venv_dir/bin/python3" ]; then
    echo "Creating Python environment in $venv_dir..."
    mkdir -p "$(dirname "$venv_dir")"
    "$base_py" -m venv "$venv_dir"
fi
if ! "$venv_dir/bin/python3" -c 'import tkinter, PIL, AppKit, Quartz' 2>/dev/null; then
    echo "Installing Pillow and PyObjC into $venv_dir..."
    "$venv_dir/bin/pip" install --quiet --upgrade pip pillow pyobjc-framework-Cocoa pyobjc-framework-Quartz
fi
"$venv_dir/bin/python3" -c 'import tkinter, PIL, AppKit, Quartz' ||
    die "Python in $venv_dir is missing tkinter, Pillow or PyObjC."

# 3. Build QEMU with the Fairphone 4 model
echo "Building QEMU in $qemu_dir..."
bash "$root/build.sh" "$qemu_dir"
qemu_bin="$qemu_dir/${BUILD:-build}/qemu-system-aarch64"
[ -x "$qemu_bin" ] || die "Expected emulator binary not found at $qemu_bin"

# 4. Prepare Fairphone 4 storage if not already ready
if [ ! -f "$work_dir/ready" ]; then
    [ -n "$firmware" ] || die "No prepared phone found at $work_dir.
Run again with your Fairphone 4 factory firmware folder or archive:
  bash gui/setup_fp4_mac.sh /path/to/fairphone4-firmware"

    tmp_fw=""
    cleanup() { [ -n "$tmp_fw" ] && rm -rf "$tmp_fw"; }
    trap cleanup EXIT

    fw_dir="$firmware"
    if [ -f "$firmware" ]; then
        tmp_fw=$(mktemp -d "${TMPDIR:-/tmp}/fp4-fw.XXXXXX")
        echo "Unpacking firmware archive..."
        case "$firmware" in
        *.zip) ditto -xk "$firmware" "$tmp_fw" ;;
        *.tar|*.tar.gz|*.tgz|*.tar.xz|*.tar.bz2) tar -xf "$firmware" -C "$tmp_fw" ;;
        *) die "Unsupported archive format: $firmware" ;;
        esac
        found=$(find "$tmp_fw" -name rawprogram0.xml -print -quit)
        [ -n "$found" ] || die "rawprogram0.xml was not found inside $firmware"
        fw_dir=$(dirname "$found")
    elif [ -d "$firmware" ]; then
        found=$(find "$firmware" -maxdepth 3 -name rawprogram0.xml -print -quit)
        [ -n "$found" ] || die "rawprogram0.xml was not found in $firmware"
        fw_dir=$(dirname "$found")
    else
        die "Firmware path not found: $firmware"
    fi

    echo "Preparing Fairphone 4 storage in $work_dir (this takes about 15 minutes and ~10 GB)..."
    "$venv_dir/bin/python3" "$root/tests/fp4_android.py" "$fw_dir" "$work_dir" "$qemu_bin"
fi

# 5. Build Fairphone 4.app
echo "Creating Fairphone 4.app..."
mkdir -p "$apps_dir"
QEMU="$qemu_bin" sh "$here/build_app_mac.sh" "$venv_dir/bin/python3" "$apps_dir" fp4

echo
echo "Fairphone 4 is ready: $apps_dir/Fairphone 4.app"
echo "Open it from ~/Applications or run: open \"$apps_dir/Fairphone 4.app\""
