# Remote access

Waveglass Station can lend its radio to the Waveglass Mac app: the app finds the
station on the network, pairs with it once, and can then listen through its
receiver, watch the waterfall, and read the station's log, recordings,
transcripts and alerts. This page describes how that works and how to use it
away from home without opening anything to the internet.

## In short

- **Discovery.** The station advertises itself over Bonjour (mDNS) as
  `_waveglass._tcp` on the dashboard's port (8457). It has its own small
  responder, so it works next to Avahi and needs no root. If multicast doesn't
  reach the Mac, add the station by address instead.
- **Pairing.** In the dashboard, Settings ▸ Remote access ▸ **Pair a Mac** shows
  a 6-digit code for 5 minutes. The app trades it for a random 256-bit key. The
  code works once; five wrong tries cancel it. Paired apps are listed there and
  can be removed; the keys are kept in `remote.json` in the station's data folder
  (mode 0600).
- **Listening pauses scanning.** One receiver can't scan and listen at once. While
  any app listens, the scanner, FM name reading, aircraft sessions and call
  recording stand aside; the dashboard shows who is listening and has a
  **Resume scanning** button that ends the session. Scanning resumes about four
  seconds after the last app stops (the pause rides out a reconnect).
- **Bandwidth.** Audio is IMA ADPCM (64 kbit/s for voice at 16 kHz, 192 kbit/s
  for broadcast FM at 48 kHz) and the spectrum is 1024 bins of 8-bit dB about 17
  times a second, roughly 200 kbit/s in all: fine over Tailscale or a phone
  hotspot. I/Q is only sent on request: the channel at 240 kS/s (16-bit, about
  8 Mbit/s) or the whole 2.4 MHz window (8-bit, about 40 Mbit/s, for the home
  network).

## Away from home: Tailscale

The station never opens a port on your router, and you shouldn't forward one to
it: the dashboard itself has no login. To reach it from elsewhere, put both
machines on a private network such as [Tailscale](https://tailscale.com):

1. On the station: `curl -fsSL https://tailscale.com/install.sh | sh`, then
   `sudo tailscale up`, and sign in with the link it prints.
2. On the Mac: install Tailscale from the App Store and sign in with the same
   account.
3. In Waveglass, right-click the station in the sidebar, choose **Change
   address…** and enter its Tailscale name, for example
   `waveglass.tail1234.ts.net`, or its `100.x.y.z` address. (A station you
   haven't paired yet: **Add a station ▸ Enter an address instead**, with a code
   from its dashboard.)

The key from pairing keeps working over Tailscale. WireGuard or ZeroTier work
the same way; any private network that gives the Mac a route to the station
does.

## The API

All endpoints are on the dashboard's port. Requests marked **key** need
`Authorization: Bearer <key>`.

| Method | Path | | |
|---|---|---|---|
| GET | `/api/remote/hello` | | `{app, version, api: 1, id, name, receiver, receiverPresent, paired, pairing}`; `paired` says whether the key sent (if any) is valid |
| POST | `/api/remote/pair` | | `{code, client, name}` → `{token, station: {id, name}}` |
| GET | `/api/remote/stream` | key | the stream (below). Query: `freq`, `mode` (WFM, NFM, AM, USB, LSB), `bw` (Hz, 0 = default), `squelch` (dBFS, -150 = open), `gain` (-1 = automatic, else 0–102), `iq` (`narrow` or `wide`) |
| POST | `/api/remote/tune` | key | `{freq, mode, bw, squelch, gain}` (any subset); applies to everyone listening |
| POST | `/api/remote/unpair` | key | forget this app's key |
| GET | `/api/remote/transcripts/todo` | key | recordings a bigger model could redo, newest first: waiting for a transcript, or transcribed by the station's own whisper. Query: `limit` (default 50, at most 500). `{clips: [{file, start, duration, freq, band, state, text, by}]}`; the audio is at `/clips/<file>` |
| POST | `/api/remote/transcripts` | key | `{file, text, model}`: replaces the recording's transcript, labelled "`model` on `the app's name`". Empty `text` means nobody spoke: a recording still waiting is removed, one with text keeps its recording |
| GET | `/api/alerts` | | the last 100 alerts: `{alerts: [{t, title, body}]}`, newest first |
| POST | `/api/remote/pair-start` | dashboard | show a new pairing code |
| GET | `/api/remote/clients` | dashboard | the code, paired apps and who is listening |
| POST | `/api/remote/forget` | dashboard | `{id}`: remove a paired app (its stream ends) |
| POST | `/api/remote/resume` | dashboard | end remote listening now |

The dashboard's own data (`/api/live`, `/api/history`, `/api/clips`,
`/clips/…`) is what the app reads for the log, recordings and transcripts.

### The stream

`GET /api/remote/stream` answers `200` with `Content-Type:
application/vnd.waveglass.stream` and keeps the connection open. The body is a
sequence of frames, little endian:

```
u8 type | u8 flags (0) | u16 reserved (0) | u32 payload length | payload
```

| Type | Payload |
|---|---|
| 1 status | JSON. `{"state": "starting" \| "listening" \| "ended", ...}`. While listening, twice a second: `freq, mode, bw, centre, rate, power` (channel dBFS), `squelchOpen, gain, squelch, audioRate, lost, listeners, band, controller, receiver`. `ended` carries a `message` and is the last frame. |
| 2 spectrum | `f64 centre, f64 span, f32 floor_db, f32 step_db, u16 bins, u16 0`, then `bins` bytes: level = floor_db + byte × step_db (−130 dBFS, 0.5 dB) |
| 3 audio | `u32 rate (16000 or 48000), u16 samples, i16 predictor, u8 step index, 3 × u8 0`, then IMA ADPCM, two samples a byte, low nibble first. Each block starts from the state in its header, so a lost or skipped block costs nothing else. |
| 4 I/Q | `f64 centre, f64 rate, u8 format (1 = int8, 2 = int16), 7 × u8 0`, then interleaved I/Q. Narrow is centred on the channel. |

A client that falls behind skips ahead (the station keeps about three seconds
of frames). Closing the connection is how a client stops listening.
