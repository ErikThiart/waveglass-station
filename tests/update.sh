#!/bin/sh
# The nightly updater (update.sh) against local repositories and a pretend GitHub:
# a new release installs, a release that doesn't build or doesn't answer is rolled back
# and skipped, and a new Core release moves the Core checkout.
#   tests/update.sh ../waveglass-core
set -e
CORE_SRC=$(cd "${1:?usage: $0 path/to/waveglass-core}" && pwd)
STATION_SRC=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/bin" "$T/home" "$T/remote"

# GitHub's API, the dashboard, and systemd, pretended
cat > "$T/bin/curl" <<'EOF'
#!/bin/sh
for a in "$@"; do case "$a" in
  *api.github.com*waveglass-station*) printf '{\n  "tag_name": "%s",\n' "$ST"; exit 0 ;;
  *api.github.com*waveglass-core*) printf '{\n  "tag_name": "%s",\n' "$CT"; exit 0 ;;
  http://127.0.0.1*) [ -z "$HEALTH_FAIL" ] ;;
esac; done
EOF
printf '#!/bin/sh\nexit 0\n' > "$T/bin/systemctl"
printf '#!/bin/sh\nexit 0\n' > "$T/bin/sleep"
printf '#!/bin/sh\necho yes\n' > "$T/bin/loginctl"
chmod +x "$T/bin/"*

g() { git -c user.name=t -c user.email=t@t -c init.defaultBranch=main "$@"; }
repo() {   # repo SRC NAME TAG: a remote with one commit of SRC, tagged
    mkdir "$T/$2"
    (cd "$1" && git ls-files -z | xargs -0 tar cf -) | tar xf - -C "$T/$2"
    (cd "$T/$2" && g init -q && g add -A && g commit -qm first && g tag "$3" && g clone -q --bare . "$T/remote/$2.git")
}
release() {   # release NAME TAG [file to break]: a new commit on the remote, tagged
    (cd "$T/$1" && { [ -z "$3" ] || echo 'not C' >> "$3"; } && g commit -qam "$2" --allow-empty &&
     g tag "$2" && g push -q "$T/remote/$1.git" main "$2")
}
repo "$CORE_SRC" core v1.0.0
repo "$STATION_SRC" station v0.1.0

export HOME="$T/home" PATH="$T/bin:$PATH" XDG_DATA_HOME="" ST=v0.1.0 CT=v1.0.0
UP="$HOME/.local/bin/waveglass-station-update"
g clone -q --depth 1 "file://$T/remote/station.git" "$HOME/waveglass-station"
g clone -q --depth 1 "file://$T/remote/core.git" "$HOME/waveglass-core"
(cd "$HOME/waveglass-station" && WAVEGLASS_CORE="$HOME/waveglass-core" sh install.sh >/dev/null)
test -x "$UP"
test -f "$HOME/.config/systemd/user/waveglass-station-update.timer"
at() { git -C "$HOME/$1" log -1 --format=%s; }
fail() { echo "FAIL: $*"; exit 1; }

"$UP" | grep -q "Up to date" || fail "nothing new should be up to date"

ST=v0.2.0; release station v0.2.0
"$UP" >/dev/null || fail "v0.2.0 should install"
[ "$(at waveglass-station)" = v0.2.0 ] || fail "station checkout should be at v0.2.0"

ST=v0.3.0; release station v0.3.0 src/main.c
before=$(md5sum < "$HOME/.local/bin/waveglass-station")
"$UP" >/dev/null 2>&1 && fail "a release that doesn't build should fail"
[ "$(at waveglass-station)" = v0.2.0 ] || fail "a failed build should put the checkout back"
[ "$(md5sum < "$HOME/.local/bin/waveglass-station")" = "$before" ] || fail "a failed build should keep the program"
"$UP" | grep -q "skipped" || fail "a failed release should be skipped the next night"

ST=v0.4.0; (cd "$T/station" && git checkout -q HEAD~1 -- src/main.c && g commit -qam fix); release station v0.4.0
HEALTH_FAIL=1 "$UP" >/dev/null 2>&1 && fail "a release whose dashboard doesn't answer should fail"
[ "$(at waveglass-station)" = v0.2.0 ] || fail "a failed start should put the checkout back"

ST=v0.5.0; release station v0.5.0
CT=v1.1.0; release core v1.1.0
"$UP" >/dev/null || fail "v0.5.0 with Core v1.1.0 should install"
[ "$(at waveglass-station)" = v0.5.0 ] || fail "station checkout should be at v0.5.0"
[ "$(at waveglass-core)" = v1.1.0 ] || fail "core checkout should be at v1.1.0"
test ! -f "$HOME/.local/share/waveglass-station/update-skip" || fail "a good update should clear the skip"
"$UP" | grep -q "Up to date" || fail "should be up to date after updating"
echo "update.sh: install, roll back a bad build, roll back a dead start, skip, Core release: ok"
