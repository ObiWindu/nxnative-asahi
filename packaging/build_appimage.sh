#!/usr/bin/env bash
# Build an AArch64 AppImage for nxnative-asahi (native Qt6 UI launcher + SDL3
# fallback + runtime + game compilation scripts & profiles).
#
# Usage:
#   packaging/build_appimage.sh [GAME_TITLE_ID]
#
# Environment:
#   BUILD_DIR     CMake build directory (default: build-asahi)
#   APPIMAGE_OUT  Output directory (default: dist/appimage)
#   VERSION       Version string (default: 0.2.0)
#   APPIMAGETOOL  Path to appimagetool (auto-detected or downloaded in CI)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GAME="${1:-${GAME:-}}"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-asahi}"
OUT_DIR="${APPIMAGE_OUT:-$ROOT/dist/appimage}"
VERSION="${VERSION:-0.2.0}"
ARCH="$(uname -m)"

mkdir -p "$OUT_DIR"
APPDIR="$OUT_DIR/nxnative-asahi.AppDir"
rm -rf "$APPDIR"

echo "==> Configuring and building nxnative-asahi & nxnative-launcher in $BUILD_DIR"
CMAKE_ARGS=(-S "$ROOT" -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=Release)
if [[ -n "$GAME" ]]; then
    CMAKE_ARGS+=(-DNXNATIVE_BUILD_HOST=ON -DNXNATIVE_GAME="$GAME")
fi
cmake "${CMAKE_ARGS[@]}"
cmake --build "$BUILD_DIR" --target nxnative-launcher nxnative-asahi -j"$(nproc)"

echo "==> Assembling AppDir at $APPDIR"
mkdir -p "$APPDIR/usr/bin" \
         "$APPDIR/usr/share/nxnative-asahi/src/launcher" \
         "$APPDIR/usr/share/nxnative-asahi/scripts" \
         "$APPDIR/usr/share/nxnative-asahi/dm/games" \
         "$APPDIR/usr/share/nxnative-asahi/dm/tools" \
         "$APPDIR/usr/share/nxnative-asahi/dm/gfx/tools" \
         "$APPDIR/usr/share/nxnative-asahi/dm/gfx/nvn" \
         "$APPDIR/usr/share/icons/hicolor/scalable/apps" \
         "$APPDIR/usr/share/applications"

cp "$BUILD_DIR/nxnative-launcher" "$APPDIR/usr/bin/nxnative-launcher"
cp "$BUILD_DIR/nxnative-asahi" "$APPDIR/usr/bin/nxnative-asahi"
cp "$ROOT/src/launcher/nxnative_gui.py" "$APPDIR/usr/share/nxnative-asahi/src/launcher/nxnative_gui.py"
chmod +x "$APPDIR/usr/bin/nxnative-launcher" "$APPDIR/usr/bin/nxnative-asahi" \
         "$APPDIR/usr/share/nxnative-asahi/src/launcher/nxnative_gui.py"

cat > "$APPDIR/usr/bin/nxnative-gui" << 'EOF'
#!/usr/bin/env bash
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
export NXNATIVE_ROOT="${NXNATIVE_ROOT:-$HERE/share/nxnative-asahi}"
if python3 -c "import PySide6" >/dev/null 2>&1; then
    exec python3 "$NXNATIVE_ROOT/src/launcher/nxnative_gui.py" "$@"
fi
echo "[nxnative] PySide6 not found; falling back to SDL3 nxnative-launcher" >&2
exec "$HERE/bin/nxnative-launcher" "$@"
EOF
chmod +x "$APPDIR/usr/bin/nxnative-gui"

# Copy preparation scripts, profiles, and Linux shader tools (excluding tests/caches)
cp "$ROOT/scripts/build_asahi_from_nsp.py" "$ROOT/scripts/nsp_build.py" \
   "$ROOT/scripts/build_asahi.sh" "$ROOT/scripts/build_asahi_games.sh" \
   "$APPDIR/usr/share/nxnative-asahi/scripts/"
cp "$ROOT/dm/games/README.md" "$ROOT/dm/games/profile_guess.py" "$APPDIR/usr/share/nxnative-asahi/dm/games/" 2>/dev/null || true
for d in "$ROOT"/dm/games/*/; do
    [[ -f "$d/game.tsv" ]] || continue
    tid="$(basename "$d")"
    mkdir -p "$APPDIR/usr/share/nxnative-asahi/dm/games/$tid"
    cp "$d"/*.tsv "$d"/*.py "$APPDIR/usr/share/nxnative-asahi/dm/games/$tid/" 2>/dev/null || true
done
cp "$ROOT"/dm/tools/*.py "$APPDIR/usr/share/nxnative-asahi/dm/tools/" 2>/dev/null || true
cp "$ROOT"/dm/gfx/tools/*.py "$ROOT/dm/gfx/tools/dmsh_pull.metal" "$ROOT/dm/gfx/tools/dmsh_chain.lock" \
   "$APPDIR/usr/share/nxnative-asahi/dm/gfx/tools/" 2>/dev/null || true
cp "$ROOT/dm/gfx/nvn/dmsh_abi.h" "$ROOT/dm/gfx/nvn/dmsh_chain.h" \
   "$APPDIR/usr/share/nxnative-asahi/dm/gfx/nvn/" 2>/dev/null || true

# Desktop file & icons
cp "$ROOT/packaging/nxnative-asahi.desktop" "$APPDIR/nxnative-asahi.desktop"
cp "$ROOT/packaging/nxnative-asahi.desktop" "$APPDIR/usr/share/applications/nxnative-asahi.desktop"
cp "$ROOT/packaging/nxnative-asahi.svg" "$APPDIR/nxnative-asahi.svg"
cp "$ROOT/packaging/nxnative-asahi.svg" "$APPDIR/.DirIcon"
cp "$ROOT/packaging/nxnative-asahi.svg" "$APPDIR/usr/share/icons/hicolor/scalable/apps/nxnative-asahi.svg"

if command -v desktop-file-validate >/dev/null 2>&1; then
    desktop-file-validate "$APPDIR/nxnative-asahi.desktop"
fi

cat > "$APPDIR/AppRun" << 'EOF'
#!/usr/bin/env bash
set -euo pipefail
APPDIR="$(cd "$(dirname "$0")" && pwd)"
export PATH="$APPDIR/usr/bin:$PATH"
export NXNATIVE_ROOT="$APPDIR/usr/share/nxnative-asahi"
export NXNATIVE_RUNTIME_DIR="${NXNATIVE_RUNTIME_DIR:-$APPDIR/usr/bin}"

case "${1:-}" in
    --sdl)
        shift
        exec "$APPDIR/usr/bin/nxnative-launcher" "$@"
        ;;
    --cli)
        shift
        exec "$APPDIR/usr/bin/nxnative-asahi" "$@"
        ;;
    *)
        exec "$APPDIR/usr/bin/nxnative-gui" "$@"
        ;;
esac
EOF
chmod +x "$APPDIR/AppRun"

# .DirIcon must be a PNG (appimagetool warns on SVG and will refuse it).
# Render one when a converter is available; the scalable SVG still ships
# in usr/share/icons for desktop themes.
if command -v rsvg-convert >/dev/null 2>&1; then
    rsvg-convert -w 256 -h 256 "$ROOT/packaging/nxnative-asahi.svg" \
        -o "$APPDIR/nxnative-asahi.png"
    rm -f "$APPDIR/.DirIcon"
elif command -v magick >/dev/null 2>&1 || command -v convert >/dev/null 2>&1; then
    CONVERTER="$(command -v magick || command -v convert)"
    "$CONVERTER" -background none -density 256 \
        "$ROOT/packaging/nxnative-asahi.svg" -resize 256x256 \
        "$APPDIR/nxnative-asahi.png"
    rm -f "$APPDIR/.DirIcon"
fi

# Trees with restrictive default ACLs/umask stage 0660/0770 files, which
# appimagetool rejects (other users could not run the AppImage). Normalize
# permissions for everyone (after any file generation above); X keeps
# execute only on directories and already-executable files.
chmod -R a+rX "$APPDIR"

OUT_FILE="$OUT_DIR/nxnative-asahi-${VERSION}-${ARCH}.AppImage"
TOOL="${APPIMAGETOOL:-}"
if [[ -z "$TOOL" ]]; then
    TOOL="$(command -v appimagetool || true)"
fi

if [[ -n "$TOOL" ]]; then
    echo "==> Packaging AppImage with $TOOL -> $OUT_FILE"
    ARCH="$ARCH" "$TOOL" --appimage-extract-and-run "$APPDIR" "$OUT_FILE" 2>/dev/null || \
        ARCH="$ARCH" "$TOOL" "$APPDIR" "$OUT_FILE"
    chmod +x "$OUT_FILE"
    ls -lh "$OUT_FILE"
else
    echo "==> appimagetool not found; AppDir staged and verified at $APPDIR"
    echo "    Install appimagetool (or set APPIMAGETOOL=/path/to/appimagetool-aarch64.AppImage) to wrap into $OUT_FILE"
fi
