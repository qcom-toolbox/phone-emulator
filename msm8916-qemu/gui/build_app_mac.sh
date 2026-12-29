#!/bin/sh
# Usage: build_app_mac.sh <python with Tk 9, Pillow and pyobjc> [folder [phone]]
# Makes "Xiaomi Redmi 2.app", which opens phone_app.pyw of this folder, or
# "Fairphone 4.app" for fp4_app.pyw if <phone> is fp4.
# TOOLS can name a folder with bash 5 and the compilers for the PATH, and QEMU
# the qemu-system-aarch64 that the app is to use.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
python=$1
case "${3:-redmi2}" in
redmi2) name="Xiaomi Redmi 2" id=redmi2 script=phone_app.pyw ;;
fp4)    name="Fairphone 4" id=fairphone4 script=fp4_app.pyw ;;
*)      echo "Unknown phone: $3" >&2; exit 1 ;;
esac
app="${2:-$HOME/Applications}/$name.app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
cat > "$app/Contents/Info.plist" <<P
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleName</key><string>$name</string>
<key>CFBundleIdentifier</key><string>msm8916.$id</string>
<key>CFBundleExecutable</key><string>$id</string>
<key>CFBundleIconFile</key><string>phone</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleVersion</key><string>1</string>
<key>NSHighResolutionCapable</key><true/>
</dict></plist>
P
cat > "$app/Contents/MacOS/$id" <<P
#!/bin/sh
export PATH="${TOOLS:+$TOOLS:}/opt/homebrew/bin:/usr/local/bin:\$PATH"
export PYTHONDONTWRITEBYTECODE=1
${QEMU:+export QEMU="$QEMU"}
exec "$python" "$here/$script" "\$@"
P
chmod +x "$app/Contents/MacOS/$id"
PYTHONDONTWRITEBYTECODE=1 "$python" - "$here" "$app/Contents/Resources/phone.icns" <<'P'
import importlib.machinery, importlib.util, sys
sys.path.insert(0, sys.argv[1])
loader = importlib.machinery.SourceFileLoader("app", sys.argv[1] +
                                              "/phone_app.pyw")
app = importlib.util.module_from_spec(
    importlib.util.spec_from_loader("app", loader))
loader.exec_module(app)
app.draw_icon(1024).save(sys.argv[2])
P
touch "$app"
echo "$app"
