#!/bin/sh
# Waveglass Transcriber's container start: fetch the model into /data once, then serve.
set -e
mkdir -p /data/models
cd /data/models
get() {
    [ -f "$1" ] && return
    echo "Downloading $1..."
    curl -fL -o "$1.part" "$2"
    mv "$1.part" "$1"
}
get "ggml-$MODEL.bin" "https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-$MODEL.bin"
get ggml-silero-v5.1.2.bin "https://huggingface.co/ggml-org/whisper-vad/resolve/main/ggml-silero-v5.1.2.bin"
exec waveglass-transcriber serve -m "/data/models/ggml-$MODEL.bin" -v /data/models/ggml-silero-v5.1.2.bin --name "${NAME:-$(hostname)}"
