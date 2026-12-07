# Waveglass Transcriber

A Raspberry Pi can run a small Whisper model, and on radio audio a small model mostly
tells you that someone said something, not what they said. Waveglass Transcriber runs a
large model on a computer of yours that has the room for it, and your Stations send their
recordings to it.

On 8 real recordings from a Station (174 s of audio), large-v3-turbo on a 4-core AMD EPYC
VPS with no graphics card took 141 s, starting whisper afresh for each recording. The
transcriber loads the model once and keeps it loaded, so it is quicker than that. It got
the airband callsigns ("Globe 165", "And runway 1-0") that base.en on the Pi missed.

## Install

On the server or PC, from this folder:

```sh
sudo ./install.sh
```

That builds it with whisper.cpp 1.9.6, downloads large-v3-turbo (1.6 GB) and the Silero
voice detector, and starts it as a systemd service on port 8458. It needs about 3 GB of
free memory. `--model=small` suits a smaller machine; with an NVIDIA card and the CUDA
toolkit installed it builds with CUDA.

With Docker instead (no compiler needed on the host), from the repository's top folder:

```sh
docker build -f transcriber/Dockerfile -t waveglass-transcriber .
docker run -d --name waveglass-transcriber --restart unless-stopped \
  -e NAME=my-server -p 8458:8458 -v /var/lib/waveglass-transcriber:/data waveglass-transcriber
```

## Updates

The transcriber updates itself. Between 03:30 and 05:30 every night,
`waveglass-transcriber-update` checks for a new Waveglass release, builds it, and starts it
with the same model, port and Station list. If it doesn't build, or doesn't answer within
five minutes and stay up for one more, the previous version goes back and that release is
skipped. install.sh sets this up (`--no-auto-update` leaves it out). With Docker, set it up
once from the repository's top folder:

```sh
sudo sh transcriber/update.sh --install
```

It rebuilds the image and starts the new container with the old one's volume, network,
ports, `NAME` and `MODEL`, and keeps the old container until the new one is healthy.
`sudo waveglass-transcriber-update --check` says whether there is a new release;
`journalctl -u waveglass-transcriber-update` shows what it did.

## Let a Station in

```sh
sudo waveglass-transcriber add "Kitchen" --address my-server.example.com
# Docker: docker exec waveglass-transcriber waveglass-transcriber add "Kitchen" --address my-server.example.com
```

It prints a connect code like `https://my-server.example.com:8458#3f…c1.9d…98`. In the
Station's dashboard, go to **Settings ▸ Recordings ▸ Your own transcriber**, paste it,
and press **Save**. New recordings go to the transcriber from then on, and the
transcriber also redoes the recordings the Station transcribed itself, newest first.

`waveglass-transcriber list` shows the Stations and how much each has sent;
`waveglass-transcriber remove "Kitchen"` shuts one out.

The address is the name or IP address the Station reaches this computer on. For a VPS
that is its public name; at home it is the PC's address on your network. Open port
8458/tcp in the server's firewall.

## How it stays private

- **Only your Stations.** Each Station gets its own random 256-bit token from `add`.
  Anything without one is turned away.
- **Encrypted, without a domain or a certificate authority.** The transcriber makes its own
  certificate on first start. The connect code carries the fingerprint of its key, and the
  Station accepts that key and no other, the way SSH remembers a server.
- **Nothing kept.** Recordings are transcribed in memory and never written to disk. The
  log has one line per recording with its length and text, for checking it works
  (`journalctl -u waveglass-transcriber`).
- `--plain` serves plain http, for a private network or behind a proxy that does https.
  A Station only accepts a plain http code for an address on its own network or
  Tailscale.

## When the transcriber is away

The Station keeps its recordings waiting and asks again every minute or so, backing off to
every 10 minutes. After 30 minutes without an answer it writes transcripts itself with its
own whisper (if it has one), and the transcriber redoes them once it is back. Each
transcript says which model and which computer wrote it.

## The API

All requests need `Authorization: Bearer <token>`.

| Method | Path | |
|---|---|---|
| GET | `/v1/status` | `{app, version, model, server, busy, waiting, languages}` |
| POST | `/v1/transcribe` | body: a 16-bit PCM WAV (any rate, mono or stereo); header `X-Language: en`, `af` or `auto`. Answers `{text, language, model, server, audio, seconds}`; `text` is empty when nobody spoke. 415 for audio it can't read, 503 when 16 are already waiting |

Whisper runs with the Silero voice detector, beam search, and no temperature fallback
(the fallback is what runs on into loops on radio noise). A segment that is one short
phrase said three or more times is left out, and so is a transcript that is only
"Thank you." or the like, which large models write over hiss.
