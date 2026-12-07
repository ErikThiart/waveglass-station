#!/bin/sh
# Install Waveglass Transcriber on a Linux server or PC: build it with whisper.cpp, fetch
# the model, and run it now and at every boot (systemd). Run as root, or with sudo.
#
#   sudo ./install.sh                        install or update (large-v3-turbo, 1.6 GB)
#   sudo ./install.sh --model=small          a smaller model for a smaller machine
#   sudo ./install.sh --port=8458            another port
#   sudo ./install.sh --no-auto-update       don't update itself every night
#   sudo ./install.sh --remove               stop it and remove it (keeps /var/lib/waveglass-transcriber)
#
# Then let a Station in:   sudo waveglass-transcriber add "Kitchen" --address your-server-name
# and paste the code it prints into that Station's dashboard.
set -e
cd "$(dirname "$0")"

ID=waveglass-transcriber
DATA=/var/lib/$ID
SRC=/opt/$ID
BIN=/usr/local/bin/$ID
UNIT=/etc/systemd/system/$ID.service
MODEL=large-v3-turbo
PORT=8458
WHISPER_TAG=v1.9.6
AUTO_UPDATE=1

for a in "$@"; do
    case "$a" in
    --remove)
        systemctl disable --now "$ID" "$ID-update.timer" 2>/dev/null || true
        rm -f "$BIN" "$BIN.previous" "$UNIT" "/usr/local/sbin/$ID-update" "/etc/systemd/system/$ID-update.service" "/etc/systemd/system/$ID-update.timer"
        systemctl daemon-reload
        echo "Removed. Its certificate, Station list and models are still in $DATA."
        exit 0 ;;
    --model=*) MODEL="${a#*=}" ;;
    --port=*) PORT="${a#*=}" ;;
    --no-auto-update) AUTO_UPDATE="" ;;
    -h|--help) sed -n '2,13p' "$0"; exit 0 ;;
    *) echo "Unknown option: $a"; exit 2 ;;
    esac
done
[ "$(id -u)" = 0 ] || { echo "Run it as root: sudo $0 $*"; exit 1; }

missing=""
for t in cc c++ cmake make git curl; do command -v $t >/dev/null || missing="$missing $t"; done
[ -f /usr/include/openssl/ssl.h ] || missing="$missing openssl-headers"
if [ -n "$missing" ]; then
    if command -v apt-get >/dev/null; then
        echo "Installing what it needs to build (build-essential cmake git curl libssl-dev)..."
        apt-get update -q >/dev/null && apt-get install -y -q build-essential cmake git curl libssl-dev >/dev/null
    else
        echo "Missing:$missing. Install a C compiler, cmake, git, curl and the OpenSSL headers, then run this again."
        exit 1
    fi
fi

mkdir -p "$SRC" "$DATA/models"
chmod 700 "$DATA"
if [ "$(git -C "$SRC/whisper.cpp" describe --tags 2>/dev/null)" != "$WHISPER_TAG" ]; then
    echo "Fetching whisper.cpp $WHISPER_TAG..."
    rm -rf "$SRC/whisper.cpp"
    git clone -q --depth 1 --branch "$WHISPER_TAG" https://github.com/ggml-org/whisper.cpp "$SRC/whisper.cpp"
fi
CMAKE_EXTRA=""
if command -v nvidia-smi >/dev/null && command -v nvcc >/dev/null; then
    echo "NVIDIA card and CUDA found: building with CUDA."
    CMAKE_EXTRA="-DGGML_CUDA=ON"
fi
echo "Building (a few minutes the first time)..."
make -s WHISPER="$SRC/whisper.cpp" WHISPER_CMAKE="$CMAKE_EXTRA" >/dev/null
systemctl stop "$ID" 2>/dev/null || true
install -m 755 build/$ID "$BIN"

fetch() {   # fetch FILE URL
    [ -f "$DATA/models/$1" ] && return
    echo "Downloading $1..."
    curl -fL --progress-bar -o "$DATA/models/$1.part" "$2"
    mv "$DATA/models/$1.part" "$DATA/models/$1"
}
fetch "ggml-$MODEL.bin" "https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-$MODEL.bin"
fetch ggml-silero-v5.1.2.bin "https://huggingface.co/ggml-org/whisper-vad/resolve/main/ggml-silero-v5.1.2.bin"

cat > "$UNIT" <<UNIT
[Unit]
Description=Waveglass Transcriber (large-model transcripts for Waveglass Stations)
After=network-online.target
Wants=network-online.target

[Service]
ExecStart=$BIN serve -d $DATA -p $PORT -m $DATA/models/ggml-$MODEL.bin -v $DATA/models/ggml-silero-v5.1.2.bin
Nice=5
Restart=on-failure
RestartSec=10
NoNewPrivileges=yes
ProtectSystem=strict
ProtectHome=yes
PrivateTmp=yes
ReadWritePaths=$DATA

[Install]
WantedBy=multi-user.target
UNIT
systemctl daemon-reload
systemctl enable --now "$ID" >/dev/null
sleep 2
systemctl is-active --quiet "$ID" || { journalctl -u "$ID" -n 20 --no-pager; exit 1; }
if [ -n "$AUTO_UPDATE" ]; then sh update.sh --install
else systemctl disable --now "$ID-update.timer" 2>/dev/null || true; fi
echo
echo "Waveglass Transcriber is running on port $PORT with $MODEL."
echo "Let a Station in (use the name or address the Station can reach this computer on):"
echo
echo "  sudo $ID add \"Kitchen\" --address $(hostname -f 2>/dev/null || hostname)"
echo
echo "If a firewall is on, open port $PORT/tcp to your Stations."
