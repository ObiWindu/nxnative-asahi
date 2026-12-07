#!/usr/bin/env bash
# Launcher settings: a per-game config is turned into the runtime environment.
set -euo pipefail
launcher=$1
tmp=$(mktemp -d /tmp/launcher-settings.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
id=0100000000000000
mkdir -p "$tmp/games/$id" "$tmp/config/nxnative/launcher"
printf 'title_id\t%s\nname\tSettings test\n' "$id" > "$tmp/games/$id/game.tsv"
printf 'fps=30\nscale=2\nmute=1\n' > "$tmp/config/nxnative/launcher/$id.conf"
export NXNATIVE_GAMES_DIR="$tmp/games" XDG_CONFIG_HOME="$tmp/config" XDG_DATA_HOME="$tmp/data" NXNATIVE_RUNTIME=/bin/true
out=$("$launcher" --dry-run "$id")
echo "$out"
grep -Fxq "command: /bin/true run $tmp/games/$id" <<<"$out"
grep -q 'DM_FPS_TARGET=30' <<<"$out"
grep -q 'DM_RENDER_SCALE=0.75' <<<"$out"
grep -q 'DM_AUDIO_MUTE=1' <<<"$out"
chain_header="$(dirname "$0")/../dm/gfx/nvn/dmsh_chain.h"
chain=$(awk -F '"' '/^#define DMSH_CHAIN / {print $2}' "$chain_header")
test -n "$chain"
shaders="$tmp/games/$id/shaders"
mkdir -p "$shaders/b-stale" "$shaders/b-$chain"
touch "$shaders/b-stale.img"
out=$("$launcher" --dry-run "$id")
grep -Fxq "env: NX_NVN_SHADER_CACHE=$shaders/b-$chain" <<<"$out"
touch "$shaders/b-$chain.img"
out=$("$launcher" --dry-run "$id")
grep -Fxq "env: NX_NVN_SHADER_CACHE=$shaders/b-$chain.img" <<<"$out"

echo "LAUNCHER SETTINGS TEST PASSED"
