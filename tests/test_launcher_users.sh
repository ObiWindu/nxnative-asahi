#!/usr/bin/env bash
# Local users from the launcher CLI: list/add/rename/select write the host
# registry (<save>.users) in the runtime's format, the choice persists as
# the launcher preference, and a launch carries it as DM_USER. A corrupt
# registry falls back to User 1 and refuses writes, as the host does.
set -euo pipefail
launcher=$1
tmp=$(mktemp -d /tmp/launcher-users.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
id=0100000000000000
mkdir -p "$tmp/games/$id" "$tmp/config"
printf 'title_id\t%s\nname\tUser test\n' "$id" > "$tmp/games/$id/game.tsv"
export NXNATIVE_GAMES_DIR="$tmp/games"
export XDG_CONFIG_HOME="$tmp/config"
export NXNATIVE_RUNTIME=/bin/true

out=$("$launcher" --users "$id")
echo "$out"
[ "$out" = "0	Player	(selected)" ]

out=$("$launcher" --add-user "$id" Ada)
echo "$out"
out=$("$launcher" --add-user "$id")
echo "$out"
out=$("$launcher" --users "$id")
echo "$out"
grep -q "^1	Ada" <<<"$out"
grep -q "^2	Player 3	(selected)" <<<"$out"

out=$("$launcher" --rename-user "$id" 2 Ben)
echo "$out"
grep -qx 'nxnative-users-2 07' "$tmp/games/$id/save.users"
grep -qx 'name 2 Ben' "$tmp/games/$id/save.users"

"$launcher" --set-user "$id" 2 >/dev/null
grep -qx 'user=2' "$tmp/config/nxnative/launcher/launcher.conf"
out=$("$launcher" --dry-run "$id")
echo "$out" | grep -q '^env: DM_USER=2$'
echo "$out" | grep -q "DM_SAVE=$tmp/games/$id/save$"

# A DM_USER already in the environment fixes the user: no override is added.
out=$(DM_USER=1 "$launcher" --dry-run "$id")
if grep -q '^env: DM_USER=' <<<"$out"; then echo "DM_USER override added despite fixed env"; exit 1; fi

# Corrupt registry: User 1 fallback, writes refused, file left intact.
printf 'garbage\n' > "$tmp/games/$id/save.users"
out=$("$launcher" --users "$id")
echo "$out"
grep -q 'corrupt' <<<"$out"
if "$launcher" --add-user "$id" X 2>/dev/null; then echo "add-user succeeded on a corrupt registry"; exit 1; fi
grep -qx 'garbage' "$tmp/games/$id/save.users"

echo "LAUNCHER USER TEST PASSED"
