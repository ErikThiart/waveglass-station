# Waveglass Station

[![CI](https://github.com/ErikThiart/waveglass-station/actions/workflows/ci.yml/badge.svg)](https://github.com/ErikThiart/waveglass-station/actions/workflows/ci.yml)

Waveglass Station is a radio logger for Linux and the Raspberry Pi. Leave it running with a USB receiver plugged in and it scans the bands around the clock, logs every transmission, records and transcribes the channels you choose, and shows the lot on a web page you open from your phone.

![The dashboard's Now page, running on the built-in simulator](docs/img/station-now.png)

[Website](https://erikthiart.com/waveglass/station/) · [Guide](docs/GUIDE.md) · [Waveglass Core](https://github.com/ErikThiart/waveglass-core) · [Paper](https://doi.org/10.5281/zenodo.24787758)

## Install

On Raspberry Pi OS or Linux (64-bit), as your normal user, with the receiver plugged in:

```bash
curl -fsSL https://erikthiart.com/waveglass/station/get.sh | sh
```

The script asks for your password once to install build tools and give your user access to the receiver. It then clones this repository and [Waveglass Core](https://github.com/ErikThiart/waveglass-core) into your home folder, builds them, starts the station as a service, and prints the dashboard's address, such as `http://192.168.1.20:8457/`. Every night it checks for a new release, installs it, and goes back to the previous version if the new one doesn't come up.

To transcribe recordings as well, add `--with-transcripts`. This builds [whisper.cpp](https://github.com/ggml-org/whisper.cpp) and downloads a speech model (142 MB), which takes a few minutes:

```bash
curl -fsSL https://erikthiart.com/waveglass/station/get.sh | sh -s -- --with-transcripts
```

To build from source instead, see [Installing from source](docs/GUIDE.md#installing-from-source).

## First run

Open the address on any device on the same network. The first visit asks for a name for the station, which bands to scan, whether to record, roughly where it is (a grid square), and whether to share an anonymous daily summary with the [Waveglass Atlas](https://erikthiart.com/waveglass/atlas/) map. Sharing is on by default and that page has the switch to turn it off.

Without a receiver, you can try the dashboard against the built-in simulator. From the source folder (`~/waveglass-station` after the one-line install):

```bash
make
build/waveglass-station -r sim -p 9000 -d /tmp/station-sim
```

Then open `http://localhost:9000/`. The `-d` keeps the simulator's history apart from your real one.

## What it does

The station scans FM broadcast, aircraft, marine, PMR446 walkie-talkie, two-way radio, amateur and shortwave bands in a sweep that takes a couple of seconds. Each transmission goes into a log with its time, channel and length, and a week of hourly activity is kept for every channel.

On channels you star it records each call as a WAV file and, with whisper.cpp, transcribes it on the same machine, so you can search what was said. A Pi only has room for a small model, so for transcripts you can actually read, run [Waveglass Transcriber](transcriber/) on a server or PC of yours, or let the Waveglass Mac app redo them. It can send an ntfy or Telegram alert when a starred channel comes on air, a new regular transmitter appears, or a new aircraft is heard.

It tells transmitters on the same channel apart by their frequency error and signal strength, reads RDS names from FM stations, decodes ADS-B on 1090 MHz for one minute in ten, and ships' AIS reports on 162 MHz for one minute in ten. The history exports as CSV, or as a file the Waveglass Mac app can open. A paired Mac can also listen live through the station's receiver.

The [guide](docs/GUIDE.md) covers each of these in detail.

## Hardware

| | Status |
|---|---|
| MSi2500 receivers (SDRplay RSP1 and the "MSI.SDR" clones) | Runs around the clock on the author's station. |
| RTL-SDR dongles (RTL2832U with R820T or R828D) | Supported through librtlsdr. Tested against the simulator, not yet on a real dongle. |
| Raspberry Pi 4 or 5, Raspberry Pi OS 64-bit | Runs around the clock on a Pi 4 (4 GB) with an MSi2500. Starts in light scanning (2.4 MS/s) to suit the Pi. |
| Linux PC or laptop, x86_64 | Ran around the clock on a laptop with Linux Mint. |
| Raspberry Pi 3, 32-bit systems | Not supported. |

If both kinds of receiver are plugged in, the station uses the MSi2500. Settings → Receiver changes that. A Pi 4 needs a good power supply; [contrib/pi4-usb-watchdog](contrib/pi4-usb-watchdog/) resets the Pi 4's USB by itself when its hub drops off the bus or the receiver stops sending.

## Privacy and security

Everything the station hears stays on the device, unless you set up your own transcriber, which gets the recordings to transcribe and keeps none of them. The only thing it sends out is the daily Atlas summary: busy hours per channel, how far it hears aircraft, and a grid square about 5 km across, never audio, transcripts, names or exact times. [Waveglass Atlas](docs/GUIDE.md#waveglass-atlas) in the guide lists every field, and the dashboard shows the exact file before it goes.

The dashboard has no password. Anyone on your network can open it, play recordings and change settings, so keep it off the internet. To reach it from elsewhere, use a private network such as [Tailscale](https://tailscale.com/).

The rules on receiving, recording and sharing radio traffic differ by country. Check yours before you record anything.

## Documentation

- [docs/GUIDE.md](docs/GUIDE.md): recordings, alerts, Atlas, off-grid use, files, exports, command-line options
- [docs/REMOTE.md](docs/REMOTE.md): the protocol the Mac app uses to pair and listen
- [transcriber/](transcriber/): Waveglass Transcriber, large-model transcripts on a computer of yours
- [Research log](https://github.com/ErikThiart/waveglass-core/blob/main/docs/research/log.md): how the recording and transcription chain was measured and tuned

## Related projects

Waveglass Station is part of [Waveglass](https://erikthiart.com/waveglass/).

- [Waveglass Core](https://github.com/ErikThiart/waveglass-core) is the MSi2500 driver and signal-processing library the station is built on.
- [Waveglass for Mac](https://erikthiart.com/waveglass/) is the desktop app. It can pair with a station and listen through it.
- [Waveglass Atlas](https://erikthiart.com/waveglass/atlas/) is the public map of band activity that stations contribute to.

## Citing

The driver and the station's recording chain are described in:

> Thiart, E. (2026). *Waveglass Core: an open, clean-room driver and signal-processing stack for the Mirics MSi2500/MSi001 USB receiver, with measurements of a low-cost unit.* Zenodo. https://doi.org/10.5281/zenodo.24787758

## Contributing

Bug reports and ideas are welcome as [issues](https://github.com/ErikThiart/waveglass-station/issues). Problems with the receiver itself belong in [Waveglass Core](https://github.com/ErikThiart/waveglass-core/issues).

## Licence

MIT. Copyright 2026 Erik Thiart. See [LICENSE](LICENSE).
