#!/usr/bin/env bash
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PACK_ROOT="$(cd "$HERE/.." && pwd)"
MODE="${1:-project}"
TARGET="${2:-$PWD}"
case "$MODE" in
  project) DEST="$TARGET/.agents/skills" ;;
  claude) DEST="$TARGET/.claude/skills" ;;
  codex) DEST="${CODEX_HOME:-$HOME/.codex}/skills" ;;
  *) echo "Usage: $0 [project|claude|codex] [project-directory]" >&2; exit 2 ;;
esac
mkdir -p "$DEST"
for skill in "$PACK_ROOT"/skills/*; do
  [ -d "$skill" ] || continue
  name="$(basename "$skill")"
  rm -rf "$DEST/$name"
  cp -a "$skill" "$DEST/$name"
  echo "Installed $name -> $DEST/$name"
done
echo "Installed $(find "$PACK_ROOT/skills" -mindepth 1 -maxdepth 1 -type d | wc -l) skills in $DEST"
echo "The installer only copies skill folders; it does not install dependencies or change system configuration."
