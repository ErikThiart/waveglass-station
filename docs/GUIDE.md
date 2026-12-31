# Waveglass Station guide

How the station behaves once it is running. The [README](../README.md) covers installing it.

- [Installing from source](#installing-from-source)
- [Keeping it running](#keeping-it-running)
- [Amateur bands by country](#amateur-bands-by-country)
- [Recordings and transcripts](#recordings-and-transcripts)
- [Alerts](#alerts)
- [Waveglass Atlas](#waveglass-atlas)
- [Listening from a Mac](#listening-from-a-mac)
- [Running off the grid](#running-off-the-grid)
- [Files](#files)
- [Exports](#exports)
- [Command line](#command-line)
- [How it shares the receiver](#how-it-shares-the-receiver)

## Installing from source

The one-line installer does these steps for you. To do them by hand, install the build tools:

```bash
sudo apt install build-essential libusb-1.0-0-dev pkg-config
sudo apt install librtlsdr2     # for RTL-SDR dongles (librtlsdr0 on Raspberry Pi OS)
sudo apt install cmake          # for transcripts
```

Clone [Waveglass Core](https://github.com/ErikThiart/waveglass-core) next to this repository, let your user reach the receiver without root (once), and run the installer:

```bash
git clone https://github.com/ErikThiart/waveglass-core
git clone https://github.com/ErikThiart/waveglass-station
sudo waveglass-core/linux/setup.sh
cd waveglass-station
./install.sh                    # or ./install.sh --with-transcripts
```

`install.sh` builds the station, installs it as a systemd user service that starts at login, and adds Waveglass Station to the applications menu. In a git checkout it also sets up the nightly update (below); `./install.sh --no-auto-update` leaves that out. `./install.sh --remove` uninstalls it and keeps the history.

`--with-transcripts` builds whisper.cpp and downloads the `base.en` speech model (142 MB) and the Silero voice detector. `--with-transcripts=tiny`, `base` or `small` picks another model.

If you ran the earlier Wavedesk Station, the installer replaces it and the history moves over by itself.

## Keeping it running

- After a restart, the service only starts once someone logs in, unless you run `sudo loginctl enable-linger $USER` once. The one-line installer does this.
- On a laptop, set it not to sleep when the lid closes on mains power. On Linux Mint: System Settings → Power Management → When the lid is closed (on A/C power) → Do nothing.
- Unplugging the receiver is fine. The station waits and carries on when it comes back.
- On a Raspberry Pi 4, the USB hub chip sometimes drops off the bus and every port goes dead; the station then says *No receiver* although one is plugged in. [contrib/pi4-usb-watchdog](../contrib/pi4-usb-watchdog/) resets the USB controller when that happens.

The service restarts itself whenever it stops, and logs to the system journal: `journalctl --user -u waveglass-station`.

## Updates

Between 02:30 and 04:30 every night, `waveglass-station-update` asks GitHub for the newest release of Waveglass Station and Waveglass Core. If either checkout is older, it moves it to that release, builds, and restarts the station. It then waits for the dashboard to answer and checks that the station is still running a minute later. If the build fails or the station doesn't stay up, it puts the previous program and checkouts back and skips that release until a newer one comes out. The history and settings are not touched.

- `waveglass-station-update --check` says whether there is a new release, and `waveglass-station-update` installs it now.
- `journalctl --user -u waveglass-station-update` shows what it did.
- `systemctl --user disable --now waveglass-station-update.timer` turns it off.

A checkout that is ahead of the newest release (on `main`, say) is left alone until a newer release comes out.

## Amateur bands by country

The 2 m and 70 cm amateur bands are not the same size everywhere. In Europe, Africa and the Middle East (ITU Region 1) they are 144 to 146 MHz and 430 to 440 MHz. In the Americas and in Asia and the Pacific (Regions 2 and 3) they are 144 to 148 MHz and 430 to 450 MHz, and the two-way radio bands make room for them. The station picks the region from its grid square. If that is wrong for your country, Settings → Listening → Amateur band limits sets it by hand. Until a grid square is set it uses Region 1.

## Recordings and transcripts

Star a channel (☆ on the Now or Busy times page) and set Settings → Recording to *Starred channels*. When someone talks on it, the scanner stays on the channel and saves the call as a 16 kHz mono WAV file until it has been quiet for two seconds, up to a minute. Then scanning carries on. *Every voice channel* records every call instead.

With whisper.cpp installed, each recording is transcribed in the background at the lowest priority, newest first. Silero VAD picks out the speech and whisper hears only those parts; recordings without any speech are deleted. Transcripts are in English. Whisper rates each stretch of text it writes, and a stretch it was less than 30% sure of is left out (`WG_MIN_CONFIDENCE` changes that), as is one short phrase said over and over, which is whisper stuck in a loop. Whisper gets at most three times the recording's length (at least 30 s) per recording, then that one is skipped (`WG_WHISPER_TIMEOUT`). The Recordings page plays them, shows the text and searches it. The buttons above the list show one type at a time, such as Walkie-talkies or Aircraft.

On the airband, a recording whose transcript names a flight the station saw on 1090 MHz around the same time shows that flight under the text: "Springbok three zero one" matches SAA301, and "Alpha Bravo Charlie" matches the light aircraft ZSABC.

The Aircraft page shows each aircraft's registration, type, operator, photo and route. Your browser looks these up at [adsbdb.com](https://www.adsbdb.com/) (free, no account), straight from the page, so nothing goes through the station, and keeps the answers for 30 days. The same lookup gives each airline's spoken callsign for the matching above.

Recordings are kept within a size limit (500 MB by default, about four hours of speech), oldest removed first, and stop while the disk has less than 300 MB free.

The station looks for whisper.cpp in its data folder (`whisper/whisper-cli` and a `ggml-*.bin` model), then for `whisper-cli` on the `PATH` with models in `~/whisper.cpp/models/`. On a Raspberry Pi it transcribes with 3 threads, leaving one core for the radio; a Pi 4 with all four cores transcribing restarted every time. Elsewhere it uses half the cores, at most 4. `WG_WHISPER_THREADS` overrides this.

Check the law where you live before you record. The rules on receiving radio traffic, and on recording, transcribing or passing it on, differ by country. In many places broadcast, amateur and aircraft signals are fine to receive, but private calls may not be recorded or shared.

## Alerts

Settings → Alerts. Either or both of:

- **ntfy.** Install the ntfy app, subscribe to a topic with a long random name, and paste its address (`https://ntfy.sh/your-topic`). Anyone who knows the topic name can read it, so make it hard to guess, or run your own ntfy server.
- **Telegram.** Create a bot with @BotFather, send it a message, and get your chat id from @userinfobot.

*Send a test* checks the setup. A starred channel alerts once per busy spell and not again until it has been quiet for 10 minutes. New-aircraft alerts are limited to one every 5 minutes.

## Waveglass Atlas

[Waveglass Atlas](https://erikthiart.com/waveglass/atlas/) is a public map of how busy the radio bands are, and an open dataset. Sharing is on by default. The first-run setup says so next to its off switch, and Settings → Waveglass Atlas turns it off at any time.

Once a day the station sends a `waveglass.spectrum-summary/1` file containing:

- busy seconds per band and per channel for each hour of the week, with each channel's mode and call count;
- transmitter counts;
- for aircraft on 1090 MHz: how many were heard per listening spell, by hour of the week, and the farthest position decoded in each 10° direction (how far your antenna reaches, not where any aircraft was);
- the same for ships on AIS;
- its grid square to 6 characters (about 5 km), or 8 characters (under 1 km) if you turn on *Share it to about 1 km*;
- your antenna description and a random station id.

It never contains recordings, transcripts, names, exact times or your exact position. *Find mine* turns the browser's position into an 8-character square in the browser and keeps only that. *See exactly what is sent* shows the file.

Nothing is sent until a grid square is set, and the first summary waits for a day of listening. A station that has run the simulator never sends anything.

## Listening from a Mac

The [Waveglass Mac app](https://erikthiart.com/waveglass/) can pair with a station and listen through its receiver: live audio, the spectrum and waterfall, tuning, and the station's log, recordings, transcripts and alerts. It can pair with several stations.

1. On the dashboard: Settings → Remote access → *Pair a Mac*. It shows a 6-digit code for 5 minutes.
2. In the app, the station appears under Stations when both are on the same network. Click it and type the code.

While a Mac listens, the station stops scanning and the dashboard says who is listening. Scanning resumes a few seconds after the last Mac stops, or straight away with *Resume scanning*. Audio and spectrum need about 0.2 Mbit/s, so a phone connection is enough. On the local network the Mac can also record raw I/Q.

Pairing gives the Mac a random 256-bit key. Settings → Remote access lists paired Macs and removes them. Nothing is encrypted, so don't forward the port to the internet. To listen from elsewhere, put the station and the Mac on [Tailscale](https://tailscale.com/) and use the station's Tailscale name as its address. The protocol is in [REMOTE.md](REMOTE.md).

## Running off the grid

The station is designed to be left somewhere with solar power and only occasional internet, such as a phone hotspot on a visit or a 4G dongle that comes and goes.

It needs no internet to work. Scanning, the log, recordings and transcripts all run on the device, and the dashboard works over local Wi-Fi.

Atlas summaries go into `outbox/` whether or not there is a connection, and are sent oldest first when the server can be reached. After a failed try the station waits 5 minutes, then 10, 20 and so on up to 6 hours, but tries at once when a network comes up. The server keeps one summary per station per day, so a summary sent twice is counted once. The outbox holds about two years. A summary the server refuses moves to `outbox/refused/` so it can't block the rest.

A Raspberry Pi 4 has no battery-backed clock. Started without internet, it resumes from the time it last saved, so activity lands in the wrong hours. The station counts hours spent with an unset clock and reports them in the summary, and the map leaves out stations whose hours can't be trusted. For an off-grid Pi 4, fit a DS3231 clock module or a GPS. A Pi 5 has a clock connector; fit its battery.

Every file is written in full and then swapped in, so a power cut leaves the old or the new version, never half of one. In light scanning, which is the default on a Pi, the history is saved every 5 minutes instead of every minute, to spare the SD card. The service starts again when power returns. Use an endurance SD card, and a supply or solar controller with a low-voltage cut-off.

Turning transcripts off saves the most power. Scheduling scanning for certain hours is not supported yet.

Add the Wi-Fi networks it may meet, such as your phone's hotspot, with `sudo nmtui` before you leave it.

## Files

Everything lives in `~/.local/share/waveglass-station/`:

| Path | Contents |
|---|---|
| `activity.json` | Channels, busy hours, the last week of transmissions, transmitters and FM stations. Same format as the Mac app's `activity.json`, plus RDS fields the app ignores. |
| `station.json` | The aircraft log and running totals. |
| `settings.json` | Settings, including the Telegram bot token, so only your user can read it. |
| `remote.json` | Keys of paired Macs. |
| `clips/`, `clips.json` | Recordings by day, and their transcripts. |
| `outbox/` | Atlas summaries waiting to be sent. |
| `whisper/` | whisper.cpp, its model and the Silero voice detector, if installed. |

## Exports

From Settings → Take the data with you, or directly:

| Address | Contents |
|---|---|
| `/export/activity.json` | The history, for the Mac app. Quit Waveglass and put it at `~/Library/Application Support/Waveglass/activity.json`. |
| `/export/spectrum-summary.json` | The anonymous Atlas summary (needs a grid square). |
| `/export/dataset.csv` | One row per channel per UTC hour of the week. |
| `/export/transmissions.csv` | Every transmission of the last week. |
| `/export/aircraft.csv` | Every aircraft heard. |
| `/export/ships.csv` | Every ship heard on AIS. |

The summary and the dataset only include channels heard at least three times, use UTC hours, and contain no times, recordings or names.

## Command line

```bash
make                        # needs ../waveglass-core, or make CORE=/path/to/waveglass-core
make test                   # simulator smoke test
build/waveglass-station     # dashboard on port 8457, all interfaces
build/waveglass-station -r sim -l 127.0.0.1 -p 9000 -d /tmp/test-history
```

| Option | Meaning |
|---|---|
| `-r auto\|msi2500\|rtlsdr\|sim` | Receiver, overriding the setting. `auto` prefers the MSi2500. |
| `-p <port>` | Dashboard port (default 8457). |
| `-l <address>` | Address to listen on (default: all). |
| `-d <dir>` | Data folder. |
| `-w <dir>` | Serve the dashboard from this folder instead of the copy built into the program. |
| `-T <wav>` | Transcribe one recording the way the station does, print the result as JSON, and exit. |
| `-V` | Print the version and exit. |

Logs go to standard error.

## How it shares the receiver

There is one receiver, so the station takes turns:

- **Scanning**, most of the time. On an MSi2500: 7.2 MS/s, hops of about 5.6 MHz, 16 averaged 8192-point spectra per hop, with the driver's settle hold so each hop starts on clean samples. On an RTL-SDR or in light scanning: 2.4 MS/s, hops of about 1.9 MHz, 8 averaged 4096-point spectra, dropping samples from before each retune. Gain is fixed so levels compare over time.
- **Recording.** When a starred channel is busy, the scanner stays there until the call ends.
- **FM names**, every few minutes: it tunes each station it has found and decodes RDS for up to 14 seconds, unnamed stations first.
- **Aircraft**, for the chosen minutes in every ten: 1090 MHz Mode S extended squitters, with positions from CPR pairs. The MSi2500 samples at 6 MS/s. An RTL-SDR samples at 2.4 MS/s and the envelope is resampled to 6 MS/s for the decoder; how many aircraft a real dongle catches has not been measured.
- **Ships**, for the chosen minutes in every ten, five minutes after the aircraft: AIS on 161.975 and 162.025 MHz. The receiver sits on 162.000 MHz at its scanning rate, mixes each channel down, brings it to 48 kHz and reads the 9600 bit/s GMSK with an FM discriminator, a bit clock and NRZI. Frames with a good CRC give position reports (types 1, 2, 3 and 18) and names and destinations (types 5 and 24). It has been tested on the simulator's ship; how far a real antenna hears ships has not been measured yet.
- **A Mac listening** comes before all of these, and they wait until it is done.

The scanner, activity log and transmitter fingerprints are ports of the Mac app's, so both produce the same kind of history.
