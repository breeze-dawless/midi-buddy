#!/usr/bin/env bash
# Builds the desktop apps for Windows and Mac (on Linux).
# Requires: Node.js, llvm-lipo, rcodesign (apple-codesign), mingw-w64.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
D="$ROOT/desktop"
mkdir -p "$D/app" && cp "$ROOT/web/MIDI-Buddy.html" "$D/app/index.html"
cd "$D" && npm ci
rm -rf out
for t in win32:x64 darwin:x64 darwin:arm64; do
  npx electron-packager . --platform=${t%%:*} --arch=${t##*:} --out=out --asar \
    --app-bundle-id=de.midibuddy.app --overwrite --ignore='^/out' --ignore='^/launcher'
done
# Merge a universal Mac app (Apple silicon and Intel)
cd out
X=MIDI-Buddy-darwin-x64/MIDI-Buddy.app; R=MIDI-Buddy-darwin-arm64/MIDI-Buddy.app; U=MIDI-Buddy-darwin-universal/MIDI-Buddy.app
mkdir -p MIDI-Buddy-darwin-universal && cp -a "$X" "$U"
FW="Contents/Frameworks/Electron Framework.framework/Versions/A/Resources"
cp -a "$R/$FW/v8_context_snapshot.arm64.bin" "$U/$FW/"
diff -rq --no-dereference "$X" "$R" | grep "^Files" | sed -E "s#^Files $X(.*) and $R.* differ#\1#" | while IFS= read -r f; do
  case "$f" in */CodeResources) continue;; esac
  llvm-lipo -create "$X$f" "$R$f" -output "$U$f.fat" && mv "$U$f.fat" "$U$f"
done
rcodesign sign "$U"
# Small Windows launcher
cd "$D/launcher"
x86_64-w64-mingw32-windres res.rc -O coff -o res.o
x86_64-w64-mingw32-gcc -municode -mwindows -O2 -s launch.c res.o -o "$D/out/MIDI-Buddy-launcher.exe"
echo "Done: $D/out"
