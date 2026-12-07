#!/bin/sh
# Bring Waveglass Transcriber up to the newest Waveglass Station release, and go back if it
# doesn't come up. Works for both ways of installing it: install.sh (systemd) and Docker.
#
#   sudo sh transcriber/update.sh --install     install this updater, run every night
#   sudo waveglass-transcriber-update           update now if there is a newer release
#   sudo waveglass-transcriber-update --check   only say whether there is one
#
# It downloads the release's source, builds it (install.sh, or a new Docker image), starts
# it with the same model, port and Station list, and waits for it to answer. If the build
# fails or the transcriber doesn't stay up, the previous one is put back and that release
# is skipped from then on. The log is in: journalctl -u waveglass-transcriber-update
# (or /var/log/waveglass-transcriber-update.log where systemd isn't running)
set -e

ID=waveglass-transcriber
REPO=ErikThiart/waveglass-station
WORK=/opt/$ID
BIN=/usr/local/bin/$ID
UNIT=/etc/systemd/system/$ID.service
UPDATER=/usr/local/sbin/$ID-update
CHECK=""

[ "$(id -u)" = 0 ] || { echo "Run it as root: sudo $0 $*"; exit 1; }
for a in "$@"; do
    case "$a" in
    --check) CHECK=1 ;;
    --install)
        # a new file rather than an overwrite, because this may be the copy that's running
        install -m 755 "$0" "$UPDATER.new" && mv -f "$UPDATER.new" "$UPDATER"
        cat > "/etc/systemd/system/$ID-update.service" <<UNIT
[Unit]
Description=Update Waveglass Transcriber to the newest release
After=network-online.target
Wants=network-online.target

[Service]
Type=oneshot
ExecStart=$UPDATER
Nice=10
UNIT
        cat > "/etc/systemd/system/$ID-update.timer" <<UNIT
[Unit]
Description=Look for a new Waveglass Transcriber release every night

[Timer]
OnCalendar=*-*-* 03:30
RandomizedDelaySec=2h
Persistent=true

[Install]
WantedBy=timers.target
UNIT
        if [ -d /run/systemd/system ]; then
            rm -f "/etc/cron.d/$ID-update"
            systemctl daemon-reload
            systemctl enable --now "$ID-update.timer" >/dev/null 2>&1
            echo "It looks for a new release every night (systemctl list-timers $ID-update)."
        else
            # no systemd running (sysvinit, or a systemctl stand-in): the timer would never fire
            m=$(awk 'BEGIN { srand(); print int(rand() * 120) }')
            printf '%s %s * * * root %s >>/var/log/%s-update.log 2>&1\n' \
                $(( (m + 30) % 60 )) $(( 2 + (m + 30) / 60 )) "$UPDATER" "$ID" > "/etc/cron.d/$ID-update"
            echo "It looks for a new release every night (cron, /etc/cron.d/$ID-update; log in /var/log/$ID-update.log)."
        fi
        exit 0 ;;
    -h|--help) sed -n '2,13p' "$0"; exit 0 ;;
    *) echo "Unknown option: $a"; exit 2 ;;
    esac
done

if command -v docker >/dev/null && docker inspect "$ID" >/dev/null 2>&1; then MODE=docker
elif [ -f "$UNIT" ]; then MODE=systemd
else echo "Waveglass Transcriber isn't installed here (no $UNIT and no Docker container called $ID)."; exit 1
fi

TAG=$(curl -fsS --max-time 30 "https://api.github.com/repos/$REPO/releases/latest" |
      sed -n 's/^ *"tag_name": *"\([^"]*\)".*/\1/p')
[ -n "$TAG" ] || { echo "Couldn't reach GitHub to look for a new release. Trying again next time."; exit 0; }
mkdir -p "$WORK"
if [ "$(cat "$WORK/release" 2>/dev/null)" = "$TAG" ]; then echo "Up to date ($TAG)."; exit 0; fi
if [ "$(cat "$WORK/skip" 2>/dev/null)" = "$TAG" ]; then
    echo "$TAG didn't work here last time, so it's skipped. Waiting for the next release."
    exit 0
fi
echo "New release: $TAG."
[ -n "$CHECK" ] && exit 0

SRC="$WORK/release-src"
rm -rf "$SRC"; mkdir -p "$SRC"
curl -fsSL --max-time 300 "https://github.com/$REPO/archive/refs/tags/$TAG.tar.gz" | tar xz -C "$SRC" --strip-components=1

skip() { echo "$TAG" > "$WORK/skip"; echo "$1 The previous version is still running."; exit 1; }

answers() {   # the transcriber answers on its port (a Station-less request gets 401: that's fine)
    for scheme in https http; do
        code=$(curl -sk --max-time 5 -o /dev/null -w '%{http_code}' "$scheme://127.0.0.1:$PORT/v1/status") || true
        case "$code" in 200|401) return 0 ;; esac
    done
    return 1
}
healthy() {   # up within 5 minutes (a big model takes a while to load), and still up a minute later
    i=0
    until answers; do i=$((i + 1)); [ $i -lt 60 ] || return 1; sleep 5; done
    sleep 60
    running && answers
}

if [ "$MODE" = systemd ]; then
    MODEL=$(sed -n 's/.* -m [^ ]*ggml-\([^ ]*\)\.bin.*/\1/p' "$UNIT")
    PORT=$(sed -n 's/.* -p \([0-9]*\) .*/\1/p' "$UNIT")
    running() { systemctl is-active --quiet "$ID"; }
    cp -p "$BIN" "$BIN.previous"
    if ! sh "$SRC/transcriber/install.sh" --model="${MODEL:-large-v3-turbo}" --port="${PORT:-8458}" || ! healthy; then
        install -m 755 "$BIN.previous" "$BIN"
        systemctl restart "$ID"
        skip "$TAG didn't build or didn't stay up, so the previous program is back."
    fi
else
    # start the new container the way the running one was started
    ARGS="$WORK/docker-args"
    docker inspect -f '{{range .HostConfig.Binds}}-v
{{.}}
{{end}}{{if eq .HostConfig.NetworkMode "host"}}--network
host
{{end}}{{range $p, $b := .HostConfig.PortBindings}}{{range $b}}-p
{{.HostPort}}:{{$p}}
{{end}}{{end}}{{range .Config.Env}}{{$k := index (split . "=") 0}}{{if or (eq $k "NAME") (eq $k "MODEL")}}-e
{{.}}
{{end}}{{end}}' "$ID" > "$ARGS"
    PORT=$(docker inspect -f '{{range $p, $b := .HostConfig.PortBindings}}{{range $b}}{{.HostPort}} {{end}}{{end}}' "$ID" | cut -d' ' -f1)
    PORT=${PORT:-8458}
    POLICY=$(docker inspect -f '{{.HostConfig.RestartPolicy.Name}}' "$ID")
    case "$POLICY" in ""|no) POLICY=unless-stopped ;; esac
    running() { [ "$(docker inspect -f '{{.State.Running}} {{.RestartCount}}' "$ID" 2>/dev/null)" = "true 0" ]; }

    # a container on the host network usually means Docker's own network has no way out
    # (a firewall that drops Docker's rules), so the build needs the host network too
    NET=default
    [ "$(docker inspect -f '{{.HostConfig.NetworkMode}}' "$ID")" = host ] && NET=host
    docker build -q --network "$NET" -f "$SRC/transcriber/Dockerfile" -t "$ID:$TAG" "$SRC" >/dev/null ||
        skip "$TAG didn't build."
    docker rm -f "$ID-previous" >/dev/null 2>&1 || true
    docker rename "$ID" "$ID-previous"
    docker stop "$ID-previous" >/dev/null
    set --
    # the inspect template ends with a blank line; an empty argument would be taken as the image
    while IFS= read -r line; do if [ -n "$line" ]; then set -- "$@" "$line"; fi; done < "$ARGS"
    if ! docker run -d --name "$ID" --restart "$POLICY" "$@" "$ID:$TAG" >/dev/null || ! healthy; then
        docker logs --tail 20 "$ID" 2>&1 || true
        docker rm -f "$ID" >/dev/null 2>&1 || true
        docker rename "$ID-previous" "$ID"
        docker start "$ID" >/dev/null
        skip "$TAG didn't start or didn't stay up, so the previous container is back."
    fi
    old_image=$(docker inspect -f '{{.Image}}' "$ID-previous")
    docker rm "$ID-previous" >/dev/null
    docker tag "$ID:$TAG" "$ID:latest"
    docker rmi "$old_image" >/dev/null 2>&1 || true
    docker images "$ID" --format '{{.Tag}}' | grep -vx -e "$TAG" -e latest |
        while read -r t; do docker rmi "$ID:$t" >/dev/null 2>&1 || true; done
fi

echo "$TAG" > "$WORK/release"
rm -f "$WORK/skip" "$WORK/docker-args"
rm -rf "$SRC"
echo "Updated to $TAG."
