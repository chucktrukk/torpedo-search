#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd -P)"
APP_NAME="Torpedo Search"
VERSION="${TORPEDO_VERSION:-0.1.0}"
BASE="Torpedo-Search-${VERSION}"
DIST_DIR="$ROOT_DIR/dist"

export PATH="$HOME/.blood/bin:$PATH"

mkdir -p "$DIST_DIR"

STAGE_DIR="$(mktemp -d /private/tmp/torpedo-search-release.XXXXXX)"
IMAGE_MOUNTED=false
cleanup() {
  if [ "$IMAGE_MOUNTED" = true ]; then
    hdiutil detach "$STAGE_DIR/mounted-image" >/dev/null || return
  fi
  /usr/bin/trash "$STAGE_DIR" >/dev/null 2>&1 || true
}
trap cleanup EXIT

cd "$ROOT_DIR"

echo "Building arm64 release binary..."
blood build torpedo_search.main --release --target aarch64-apple-darwin -o "$STAGE_DIR/torpedo-arm64"

echo "Building x86_64 release binary..."
blood build torpedo_search.main --release --target x86_64-apple-darwin -o "$STAGE_DIR/torpedo-x86_64"

echo "Creating Universal Binary..."
lipo -create "$STAGE_DIR/torpedo-arm64" "$STAGE_DIR/torpedo-x86_64" -output "$STAGE_DIR/torpedo-universal"
file "$STAGE_DIR/torpedo-universal"

IMAGE_DIR="$STAGE_DIR/disk-image"
APP_DIR="$IMAGE_DIR/${APP_NAME}.app"
mkdir -p "$APP_DIR/Contents/MacOS" "$APP_DIR/Contents/Resources/skills/torpedo-search"

cp "$STAGE_DIR/torpedo-universal" "$APP_DIR/Contents/MacOS/$APP_NAME"
chmod +x "$APP_DIR/Contents/MacOS/$APP_NAME"
cp "$ROOT_DIR/assets/AppIcon.icns" "$APP_DIR/Contents/Resources/AppIcon.icns"
cp "$ROOT_DIR/README.md" "$ROOT_DIR/LICENSE" "$APP_DIR/Contents/Resources/"
cp "$ROOT_DIR/skills/torpedo-search/SKILL.md" "$APP_DIR/Contents/Resources/skills/torpedo-search/SKILL.md"

cat > "$APP_DIR/Contents/Info.plist" <<PLIST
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
  <string>com.torpedosearch.app</string>
  <key>CFBundleInfoDictionaryVersion</key>
  <string>6.0</string>
  <key>CFBundleName</key>
  <string>Torpedo Search</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>CFBundleShortVersionString</key>
  <string>${VERSION}</string>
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

plutil -lint "$APP_DIR/Contents/Info.plist"
codesign --force --deep --sign - "$APP_DIR"
codesign --verify --deep --strict "$APP_DIR"

cp "$ROOT_DIR/README.md" "$ROOT_DIR/LICENSE" "$IMAGE_DIR/"
mkdir -p "$IMAGE_DIR/skills/torpedo-search"
cp "$ROOT_DIR/skills/torpedo-search/SKILL.md" "$IMAGE_DIR/skills/torpedo-search/SKILL.md"
ln -s /Applications "$IMAGE_DIR/Applications"

# Build clean HFS image and strip extended attributes before final UDZO compression.
hdiutil makehybrid -quiet -hfs -hfs-volume-name "$APP_NAME" -o "$STAGE_DIR/clean.dmg" "$IMAGE_DIR"
hdiutil convert -quiet -format UDRW "$STAGE_DIR/clean.dmg" -o "$STAGE_DIR/editable.dmg"
mkdir "$STAGE_DIR/mounted-image"
hdiutil attach -quiet -nobrowse -mountpoint "$STAGE_DIR/mounted-image" "$STAGE_DIR/editable.dmg"
IMAGE_MOUNTED=true

find "$STAGE_DIR/mounted-image" ! -type l -exec xattr -c {} +
codesign --verify --deep --strict "$STAGE_DIR/mounted-image/${APP_NAME}.app"
hdiutil detach -quiet "$STAGE_DIR/mounted-image"
IMAGE_MOUNTED=false

DMG_OUT="$DIST_DIR/${BASE}-universal.dmg"
if [ -f "$DMG_OUT" ]; then
  /usr/bin/trash "$DMG_OUT"
fi
hdiutil convert -ov -format UDZO "$STAGE_DIR/editable.dmg" -o "$DMG_OUT"

(
  cd "$DIST_DIR"
  shasum -a 256 "${BASE}-universal.dmg" > "${BASE}-SHA256SUMS.txt"
)

echo "Built Universal DMG: $DMG_OUT"
ls -lh "$DMG_OUT" "$DIST_DIR/${BASE}-SHA256SUMS.txt"
