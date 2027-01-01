#!/bin/bash
# One-command setup for the emulated Fairphone 4 on Linux, also in WSL: there
# "Fairphone 4 Setup.exe" (see build_setup.py) then adds the Windows program.
#
# Usage: bash gui/setup_fp4_linux.sh [--uninstall] [--qemu <dir>] [--work <dir>] [<firmware>]
#
# <firmware> is a folder (or .zip/.tar.* archive) with the Fairphone 4's
# factory images (including rawprogram*.xml, super.img, userdata.img and
# frp_for_factory.img). Firmware is never downloaded or included here.
# If <work>/ready already exists, <firmware> may be omitted to rebuild the
# emulator and update the desktop launcher.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
qemu_dir=${QEMU_DIR:-$HOME/msm8916-qemu/qemu}
work_dir=${WORK_DIR:-$HOME/msm8916-qemu/work-fp4}
share=${XDG_DATA_HOME:-$HOME/.local/share}
cmd_path="$HOME/.local/bin/fairphone4"
entry_path="$share/applications/fairphone4.desktop"
icon_path="$share/icons/hicolor/256x256/apps/fairphone4-emulator.png"
firmware=""
uninstall=0

while [ $# -gt 0 ]; do
    case "$1" in
    --qemu) qemu_dir=$2; shift 2 ;;
    --work) work_dir=$2; shift 2 ;;
    --uninstall) uninstall=1; shift ;;
    -h|--help)
        sed -n '2,11p' "$0" | sed 's/^# \{0,1\}//'
        exit 0 ;;
    *) firmware=$1; shift ;;
    esac
done

wsl=0
if grep -qi microsoft /proc/version 2>/dev/null; then wsl=1; fi

die() { printf '\n%s\n' "$*" >&2; exit 1; }

if [ "$uninstall" -eq 1 ]; then
    rm -f "$cmd_path" "$entry_path" "$icon_path"
    echo "Removed launcher ($cmd_path and $entry_path)."
    echo "Phone storage was kept at $work_dir."
    exit 0
fi

[ "$(uname -s)" = Linux ] || die "This script is for Linux. On macOS, use gui/setup_fp4_mac.sh."
[ "$(id -u)" != 0 ] || die "Run setup as your normal user, not as root. It asks when it needs sudo."

complete() {
    local c
    for c in git gcc make ninja pkg-config python3 adb fastboot; do
        command -v "$c" >/dev/null || return 1
    done
    command -v aarch64-linux-gnu-gcc >/dev/null || command -v aarch64-elf-gcc >/dev/null || return 1
    pkg-config --exists glib-2.0 gmodule-export-2.0 pixman-1 zlib slirp || return 1
    # For the phone's graphics on this computer's graphics card
    printf '#include <EGL/egl.h>\n#include <GL/glcorearb.h>\n' |
        gcc -E - >/dev/null 2>&1 || return 1
    # In WSL the window belongs to Windows
    python3 -c 'import sys
from PIL import Image
if not int(sys.argv[1]):
    import tkinter
    from PIL import ImageTk
sys.exit(sys.version_info < (3, 9))' "$wsl" 2>/dev/null
}

root_cmd() {
    if [ "$(id -u)" = 0 ]; then "$@"
    elif command -v sudo >/dev/null; then sudo "$@"
    elif command -v doas >/dev/null; then doas "$@"
    else su -c "$(printf '%q ' "$@")"
    fi
}

if ! complete; then
    if command -v pacman-conf >/dev/null; then
        install=(pacman -S --needed)
        list=(base-devel git ninja glib2-devel pixman zlib dtc libslirp aarch64-linux-gnu-gcc
              libglvnd mesa
              python tk python-pillow android-tools)
    elif command -v dnf >/dev/null; then
        install=(dnf install)
        list=(git gcc make ninja-build pkgconf-pkg-config glib2-devel pixman-devel
              zlib-devel libfdt-devel libslirp-devel gcc-aarch64-linux-gnu python3 python3-tkinter
              libglvnd-devel mesa-libEGL mesa-dri-drivers
              python3-pillow python3-pillow-tk android-tools)
    elif command -v zypper >/dev/null; then
        install=(zypper install)
        list=(git gcc make ninja pkgconf-pkg-config glib2-devel libpixman-1-0-devel
              zlib-devel libfdt-devel libslirp-devel cross-aarch64-gcc13 python3 python3-tk
              libglvnd-devel Mesa-libEGL1 Mesa-dri
              python3-Pillow python3-Pillow-tk android-tools)
    elif command -v apt-get >/dev/null; then
        install=(apt-get install)
        list=(git gcc make ninja-build pkg-config libglib2.0-dev libpixman-1-dev
              zlib1g-dev libfdt-dev libslirp-dev gcc-aarch64-linux-gnu python3 python3-venv
              libegl-dev libgl-dev libegl1 libgl1-mesa-dri
              python3-tk python3-pil python3-pil.imagetk adb fastboot)
    else
        die "Unknown package manager. Install: git, gcc, make, ninja, pkg-config,
glib2/pixman/zlib/libfdt/slirp/EGL/OpenGL dev headers, gcc-aarch64-linux-gnu, python3 with Tk
and Pillow (ImageTk), adb and fastboot — then run this script again."
    fi
    printf 'Fairphone 4 Setup needs these packages:\n\n  %s\n\n' "${list[*]}"
    read -rp "Install what is missing? [Y/n] " answer
    case "$answer" in [nN]*) exit 1 ;; esac
    root_cmd "${install[@]}" "${list[@]}"
    complete || die "Some dependencies are still missing."
fi

echo "Building QEMU in $qemu_dir..."
bash "$root/build.sh" "$qemu_dir"
qemu_bin="$qemu_dir/${BUILD:-build}/qemu-system-aarch64"
[ -x "$qemu_bin" ] || die "Expected emulator binary not found at $qemu_bin"

if [ ! -f "$work_dir/ready" ]; then
    [ -n "$firmware" ] || die "No prepared phone found at $work_dir.
Run again with your Fairphone 4 factory firmware folder or archive:
  bash gui/setup_fp4_linux.sh /path/to/fairphone4-firmware"

    tmp_fw=""
    cleanup() { [ -n "$tmp_fw" ] && rm -rf "$tmp_fw"; }
    trap cleanup EXIT

    fw_dir="$firmware"
    if [ -f "$firmware" ]; then
        tmp_fw=$(mktemp -d "${TMPDIR:-/tmp}/fp4-fw.XXXXXX")
        echo "Unpacking firmware archive..."
        case "$firmware" in
        *.zip) python3 -m zipfile -e "$firmware" "$tmp_fw" ;;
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
    python3 "$root/tests/fp4_android.py" "$fw_dir" "$work_dir" "$qemu_bin"
fi

mkdir -p "$(dirname "$cmd_path")" "$(dirname "$entry_path")" "$(dirname "$icon_path")"
cat > "$cmd_path" <<EOF
#!/bin/sh
export QEMU="$qemu_bin"
exec python3 "$here/fp4_app.pyw" "$work_dir" "\$@"
EOF
chmod +x "$cmd_path"

if [ -f "$here/fp4_frame.png" ]; then
    python3 - "$here/fp4_frame.png" "$icon_path" <<'P'
import sys
from PIL import Image, ImageDraw
frame = Image.open(sys.argv[1]).convert("RGBA")
icon = Image.new("RGBA", (256, 256), (0, 0, 0, 0))
scale = 230 / frame.height
nw, nh = round(frame.width * scale), 230
ox, oy = (256 - nw) // 2, (256 - nh) // 2
d = ImageDraw.Draw(icon)
d.rounded_rectangle((ox + round(nw * 0.04), oy + round(nh * 0.03),
                     ox + round(nw * 0.96), oy + round(nh * 0.97)),
                    round(nw * 0.1), "#121518")
icon.alpha_composite(frame.resize((nw, nh), Image.LANCZOS), (ox, oy))
icon.save(sys.argv[2])
P
fi

cat > "$entry_path" <<EOF
[Desktop Entry]
Type=Application
Name=Fairphone 4
Comment=Emulated Fairphone 4 (QEMU)
Exec=$cmd_path
Icon=fairphone4-emulator
Categories=Development;System;Emulator;
Terminal=false
EOF

echo
echo "Fairphone 4 is ready."
if [ "$wsl" -eq 1 ]; then
    echo "On Windows, install its program with \"Fairphone 4 Setup.exe\"."
fi
echo "Start it from your application menu or run: $cmd_path"
