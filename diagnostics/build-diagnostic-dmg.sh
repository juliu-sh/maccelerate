#!/bin/bash
# Builds a diagnostic test DMG (notarized unless --no-notarize) from the current checkout: the source
# channel (Maccelerate Source.app, its own bundle ID, no update feed) with the
# diagnostic log, the direction test and their menu items enabled.
# For individual testers only. Never publish it or use it as a release.
#
# Usage: diagnostics/build-diagnostic-dmg.sh LABEL [--no-notarize]
#        diagnostics/build-diagnostic-dmg.sh --notarize-dmg build/Maccelerate-Diagnose-LABEL.dmg
# LABEL looks like 2026-11-25.1. --no-notarize builds and signs only, for when
# Apple's notary service is unavailable; --notarize-dmg finishes such a DMG later.
set -euo pipefail
cd "$(dirname "$0")/.."

CONFIG=dist/release-config.local.json
[[ -f "$CONFIG" ]] || { echo "Missing $CONFIG (signing identity and notary profile)" >&2; exit 1; }
IDENTITY=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["signing_identity"])' "$CONFIG")
PROFILE=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["notary_profile"])' "$CONFIG")
[[ "$IDENTITY" == "Developer ID Application:"* ]] || { echo "Developer ID identity required" >&2; exit 1; }

notarize() {
  local archive="$1" result="$2"
  xcrun notarytool submit "$archive" --keychain-profile "$PROFILE" --wait --output-format json > "$result"
  python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); print("Notarization:", d.get("status"), d.get("id")); sys.exit(0 if d.get("status") == "Accepted" else 1)' "$result"
}

finish_dmg() {
  # Notarizing the DMG covers the app inside it; Gatekeeper finds that ticket online.
  local dmg="$1"
  notarize "$dmg" "${dmg%.dmg}-notarization.json"
  xcrun stapler staple "$dmg"
  xcrun stapler validate "$dmg"
  spctl -a -vv -t open --context context:primary-signature "$dmg"
  shasum -a 256 "$dmg" | tee "${dmg%.dmg}.sha256"
  echo "Notarized diagnostic DMG: $PWD/$dmg"
}

if [[ "${1:-}" == "--notarize-dmg" ]]; then
  DMG="${2:?DMG path required}"
  [[ -f "$DMG" && "$(basename "$DMG")" == Maccelerate-Diagnose-*.dmg ]] || { echo "Not a diagnostic DMG: $DMG" >&2; exit 1; }
  finish_dmg "$DMG"
  exit 0
fi

LABEL="${1:?Usage: $0 LABEL [--no-notarize], for example 2026-11-25.1}"
[[ "$LABEL" =~ ^[0-9]{4}-[0-9]{2}-[0-9]{2}\.[0-9]+$ ]] || {
  echo "Use a label like 2026-11-25.1" >&2
  exit 1
}
NOTARIZE=true
[[ "${2:-}" == "--no-notarize" ]] && NOTARIZE=false

APP="build/Maccelerate Source.app"
VERSION=$(/usr/libexec/PlistBuddy -c "Print :CFBundleShortVersionString" Info.plist)
OUT="build/Maccelerate-Diagnose-${LABEL}.dmg"

MACCELERATE_CODESIGN_IDENTITY="$IDENTITY" ./dist/build.sh --clean

PLIST="$APP/Contents/Info.plist"
/usr/libexec/PlistBuddy -c "Add :MaccelerateDiagnostics bool true" "$PLIST"
/usr/libexec/PlistBuddy -c "Add :MaccelerateDiagnosticBuild string ${LABEL}" "$PLIST"
[[ "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$PLIST")" == "com.interversehq.Maccelerate.source" ]]
if /usr/libexec/PlistBuddy -c 'Print :SUFeedURL' "$PLIST" >/dev/null 2>&1; then
  echo "A diagnostic build must not carry the update feed" >&2
  exit 1
fi
./dist/sign-app.sh "$APP" "$IDENTITY" --distribution
python3 dist/public_boundary.py --app "$APP"

./dist/deploy-to-dmg.sh --source
mv -f "build/Maccelerate Source-${VERSION}.dmg" "$OUT"
codesign --force --timestamp --sign "$IDENTITY" "$OUT"
hdiutil verify "$OUT"
codesign --verify --strict --verbose=2 "$OUT"
if [[ "$NOTARIZE" == true ]]; then
  finish_dmg "$OUT"
else
  shasum -a 256 "$OUT" | tee "${OUT%.dmg}.sha256"
  echo "Signed, NOT notarized diagnostic DMG: $PWD/$OUT"
  echo "Notarize later with: $0 --notarize-dmg $OUT"
fi
