#!/bin/bash
# The start of redmi2-setup.run: looks for the packages the emulator and its
# app need, installs them after asking, and opens setup_linux.py.
# build_setup_linux.py puts the files behind the last line.
set -u
title="Xiaomi Redmi 2 Setup"
self=$(readlink -f "$0")

die() {
    printf '\n%s\n' "$*" >&2
    [ -n "${REDMI2_TERMINAL:-}" ] && read -rp "Press Enter to close. " _
    exit 1
}

complete() {
    local c
    for c in git gcc make ninja pkg-config python3; do
        command -v "$c" >/dev/null || return 1
    done
    pkg-config --exists glib-2.0 gmodule-export-2.0 pixman-1 zlib || return 1
    python3 -c 'import sys, tkinter, venv, ensurepip
from PIL import ImageTk
sys.exit(sys.version_info < (3, 9))' 2>/dev/null
}

root() {
    if [ "$(id -u)" = 0 ]; then "$@"
    elif command -v sudo >/dev/null; then sudo "$@"
    elif command -v doas >/dev/null; then doas "$@"
    else su -c "$(printf '%q ' "$@")"
    fi
}

gentoo_flags() {    # Tk is off by default in both
    printf '%s\n' '# For the emulated Redmi 2' 'dev-lang/python tk ensurepip' \
        'dev-python/pillow tk' |
        root tee /etc/portage/package.use/redmi2 >/dev/null
}

packages() {
    # Not "pacman": Debian has a game of that name
    if command -v pacman-conf >/dev/null; then  # EndeavourOS, Arch, Manjaro
        install=(pacman -S --needed)
        list=(base-devel git ninja glib2-devel pixman zlib dtc python tk
              python-pillow android-tools)
        hint="If a package was not found, update first: sudo pacman -Syu"
    elif command -v emerge >/dev/null; then     # Gentoo
        install=(emerge --ask --noreplace --changed-use)
        list=(dev-vcs/git dev-build/ninja virtual/pkgconfig dev-libs/glib
              x11-libs/pixman virtual/zlib sys-apps/dtc dev-lang/python
              dev-python/pillow dev-util/android-tools)
        hint="See what emerge says above."
    elif command -v dnf >/dev/null; then        # Fedora
        install=(dnf install)
        list=(git gcc make ninja-build pkgconf-pkg-config glib2-devel
              pixman-devel zlib-devel libfdt-devel python3 python3-pip
              python3-tkinter python3-pillow python3-pillow-tk android-tools)
        hint="See what dnf says above."
    elif command -v zypper >/dev/null; then     # openSUSE
        install=(zypper install)
        list=(git gcc make ninja pkgconf-pkg-config glib2-devel
              libpixman-1-0-devel zlib-devel libfdt-devel python3 python3-pip
              python3-tk python3-Pillow python3-Pillow-tk android-tools)
        hint="See what zypper says above."
    elif command -v apt-get >/dev/null; then    # Debian, Ubuntu, Mint, Pop!_OS
        install=(apt-get install)
        list=(git gcc make ninja-build pkg-config libglib2.0-dev
              libpixman-1-dev zlib1g-dev libfdt-dev python3 python3-venv
              python3-tk python3-pil python3-pil.imagetk adb fastboot)
        hint="If a package was not found, first run: sudo apt-get update"
    else
        die "Setup does not know this distribution's package manager. Install
these yourself, then start setup again: git, gcc, make, ninja, pkg-config, the
development files of glib 2, pixman, zlib and libfdt, and Python 3.9 or newer
with venv, ensurepip, Tk and Pillow (with its Tk part)."
    fi
}

in_terminal() {     # A file manager starts this without one
    export REDMI2_TERMINAL=1
    local t
    for t in xdg-terminal-exec "konsole -e" "gnome-terminal --wait --" \
             "ptyxis -s --" "kgx -e" "xfce4-terminal -x" "mate-terminal -x" \
             kitty "alacritty -e" "foot" "xterm -e"; do
        # shellcheck disable=SC2086
        command -v ${t%% *} >/dev/null && exec $t bash "$self" "$@"
    done
    command -v notify-send >/dev/null &&
        notify-send "$title" "Open a terminal and run: bash $self"
    exit 1
}

[ "$(uname -m)" = x86_64 ] || echo "Only tested on x86-64 computers." >&2
[ "$(id -u)" != 0 ] || [ -n "${REDMI2_ROOT:-}" ] ||
    die "Start setup as your normal user, not as root. It asks when it needs more."

if ! complete; then
    [ -t 0 ] || in_terminal "$@"
    packages
    printf '%s\n\nThe phone needs these packages of your distribution:\n\n  %s\n\n' \
        "$title" "${list[*]}"
    if command -v emerge >/dev/null; then
        echo "It also writes /etc/portage/package.use/redmi2, which switches Tk"
        echo "on for Python and Pillow; Python is then built again."
        [ -f /etc/portage/package.use ] &&
            die "/etc/portage/package.use is a file here, not a folder. Add these
lines to it, then start setup again:
dev-lang/python tk ensurepip
dev-python/pillow tk"
        echo
    fi
    read -rp "Install what is missing? [Y/n] " answer
    case $answer in [nN]*) exit 1 ;; esac
    if command -v emerge >/dev/null; then
        root mkdir -p /etc/portage/package.use && gentoo_flags ||
            die "The USE flags could not be written."
    fi
    root "${install[@]}" "${list[@]}" || die "$hint"
    complete || die "Something is still missing. $hint"
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/redmi2-setup.XXXXXX") || exit 1
trap 'rm -rf "$tmp"' EXIT
line=$(awk '/^__FILES__$/ { print NR + 1; exit }' "$self")
tail -n "+$line" "$self" | tar -xzf - -C "$tmp" || die "This file is damaged."
python3 "$tmp/gui/setup_linux.py" "$@" || die "Setup ended early."
exit 0
__FILES__
