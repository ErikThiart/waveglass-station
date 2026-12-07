#!/bin/sh
# Bring Waveglass Station up to the newest release, and go back if it doesn't come up.
# install.sh puts this in ~/.local/bin/waveglass-station-update and runs it every night
# from a systemd timer. By hand:
#
#   waveglass-station-update            update if there is a newer release
#   waveglass-station-update --check    only say whether there is one
#
# It looks up the newest release of Waveglass Station and Waveglass Core on GitHub. When
# either checkout doesn't have it yet, it moves the checkout to that release, builds and
# restarts the station, and then waits for the dashboard to answer. If the build fails or
# the station doesn't stay up, it puts the previous program and checkouts back, and skips
# that release from then on. The log is in: journalctl --user -u waveglass-station-update
set -e

SRC=${WAVEGLASS_SRC:-$HOME/waveglass-station}
CORE=${WAVEGLASS_CORE:-$HOME/waveglass-core}
ID=waveglass-station
BIN="$HOME/.local/bin/$ID"
STATE="${XDG_DATA_HOME:-$HOME/.local/share}/$ID/update-skip"
PORT=8457
CHECK=""
for a in "$@"; do
    case "$a" in
    --check) CHECK=1 ;;
    -h|--help) sed -n '2,13p' "$0"; exit 0 ;;
    *) echo "Unknown option: $a"; exit 2 ;;
    esac
done

latest() {   # latest REPO: the newest release's tag
    curl -fsS --max-time 30 "https://api.github.com/repos/ErikThiart/$1/releases/latest" |
        sed -n 's/^ *"tag_name": *"\([^"]*\)".*/\1/p'
}
behind() {   # behind DIR TAG: true when the checkout doesn't contain that release yet
    git -C "$1" fetch -q origin "refs/tags/$2:refs/tags/$2" || { echo "Couldn't download $2 into $1."; exit 1; }
    ! git -C "$1" merge-base --is-ancestor "$2" HEAD
}

for d in "$SRC" "$CORE"; do
    [ -d "$d/.git" ] || { echo "$d isn't a git checkout; reinstall with get.sh to get updates."; exit 1; }
done
ST=$(latest waveglass-station) && CT=$(latest waveglass-core) && [ -n "$ST" ] && [ -n "$CT" ] ||
    { echo "Couldn't reach GitHub to look for a new release. Trying again next time."; exit 0; }

todo=""
behind "$SRC" "$ST" && todo="$todo station"
behind "$CORE" "$CT" && todo="$todo core"
if [ -z "$todo" ]; then echo "Up to date (Station $ST, Core $CT)."; exit 0; fi
if [ "$(cat "$STATE" 2>/dev/null)" = "$ST $CT" ]; then
    echo "Station $ST with Core $CT didn't work here last time, so it's skipped. Waiting for the next release."
    exit 0
fi
echo "New release:${todo} (Station $ST, Core $CT)."
[ -n "$CHECK" ] && exit 0

# where to go back to
src_ref=$(git -C "$SRC" symbolic-ref -q --short HEAD || echo main); src_was=$(git -C "$SRC" rev-parse HEAD)
core_ref=$(git -C "$CORE" symbolic-ref -q --short HEAD || echo main); core_was=$(git -C "$CORE" rev-parse HEAD)
cp -p "$BIN" "$BIN.previous"

move() {   # move DIR BRANCH COMMIT: put the checkout's branch on that commit
    git -C "$1" checkout -q -f -B "$2" "$3"
    git -C "$1" branch -q --set-upstream-to="origin/$2" "$2" 2>/dev/null || true
}
roll_back() {
    echo "$1 Going back to the version that was running."
    move "$SRC" "$src_ref" "$src_was"
    move "$CORE" "$core_ref" "$core_was"
    install -m 755 "$BIN.previous" "$BIN"
    systemctl --user restart "$ID"
    mkdir -p "$(dirname "$STATE")"
    echo "$ST $CT" > "$STATE"
    exit 1
}

case "$todo" in *station*) move "$SRC" main "$ST" ;; esac
case "$todo" in *core*) move "$CORE" main "$CT" ;; esac
# install.sh builds before it stops the running station, so a failed build changes nothing
WAVEGLASS_CORE="$CORE" sh "$SRC/install.sh" || roll_back "The new version didn't build or start."

# the dashboard has to answer, and the station has to still be running a minute later
ok=""
for _ in $(seq 30); do
    if curl -fs --max-time 5 -o /dev/null "http://127.0.0.1:$PORT/api/live"; then ok=1; break; fi
    sleep 2
done
[ -n "$ok" ] || roll_back "The new version's dashboard didn't answer."
sleep 60
systemctl --user is-active --quiet "$ID" &&
    curl -fs --max-time 5 -o /dev/null "http://127.0.0.1:$PORT/api/live" ||
    roll_back "The new version stopped within a minute."
rm -f "$STATE"
echo "Updated: $("$BIN" -V)."
