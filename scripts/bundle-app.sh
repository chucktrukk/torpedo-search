#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
APP_NAME="Torpedo Search"
BUNDLE_DIR="$ROOT_DIR/dist/${APP_NAME}.app"
INSTALL_DIR="/Applications/${APP_NAME}.app"

export PATH="$HOME/.blood/bin:$PATH"

cd "$ROOT_DIR"
blood build torpedo_search.main -o "$ROOT_DIR/torpedo-search"

if [ -d "$BUNDLE_DIR" ]; then
  /usr/bin/trash "$BUNDLE_DIR"
fi

mkdir -p "$BUNDLE_DIR/Contents/MacOS" "$BUNDLE_DIR/Contents/Resources"

cp "$ROOT_DIR/torpedo-search" "$BUNDLE_DIR/Contents/MacOS/$APP_NAME"
chmod +x "$BUNDLE_DIR/Contents/MacOS/$APP_NAME"
cp "$ROOT_DIR/assets/AppIcon.icns" "$BUNDLE_DIR/Contents/Resources/AppIcon.icns"

cat > "$BUNDLE_DIR/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key>
  <string>en</string>
  <key>CFBundleDisplayName</key>
  <string>Torpedo Search</string>
  <key>CFBundleExecutable</key>
  <string>Torpedo Search</string>
  <key>CFBundleIconFile</key>
  <string>AppIcon</string>
  <key>CFBundleIdentifier</key>
  <string>com.charliemadison.torpedo-search</string>
  <key>CFBundleInfoDictionaryVersion</key>
  <string>6.0</string>
  <key>CFBundleName</key>
  <string>Torpedo Search</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>CFBundleShortVersionString</key>
  <string>0.1.0</string>
  <key>CFBundleVersion</key>
  <string>1</string>
  <key>LSMinimumSystemVersion</key>
  <string>14.0</string>
  <key>NSHighResolutionCapable</key>
  <true/>
  <key>NSPrincipalClass</key>
  <string>NSApplication</string>
</dict>
</plist>
PLIST

plutil -lint "$BUNDLE_DIR/Contents/Info.plist"

if [ -d "$INSTALL_DIR" ]; then
  /usr/bin/trash "$INSTALL_DIR"
fi

cp -R "$BUNDLE_DIR" "$INSTALL_DIR"
touch "$INSTALL_DIR"
/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "$INSTALL_DIR" >/dev/null 2>&1 || true

mkdir -p "$HOME/.local/bin"
ln -sf "$INSTALL_DIR/Contents/MacOS/$APP_NAME" "$HOME/.local/bin/torpedo-search"

echo "Installed: $INSTALL_DIR (CLI: $HOME/.local/bin/torpedo-search)"
