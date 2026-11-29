<h1 align="center">YT3D</h1>

<p align="center">
  An unofficial video client for the Nintendo 3DS, with a small helper server that does the heavy lifting.
</p>

<p align="center">
  <a href="https://github.com/meerok/YT3D/actions/workflows/build.yml"><img src="https://github.com/meerok/YT3D/actions/workflows/build.yml/badge.svg" alt="Build status"></a>
  <a href="https://github.com/meerok/YT3D/releases/latest"><img src="https://img.shields.io/github/v/release/meerok/YT3D" alt="Latest release"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/meerok/YT3D" alt="License"></a>
</p>

<p align="center">
  <img src="docs/qr-cia.svg" alt="QR code that installs YT3D.cia" width="220"><br>
  <sub>Scan with FBI: Remote Install, then Scan QR Code</sub>
</p>

## Overview

A 3DS cannot decode modern web video, and its browser cannot run the site. YT3D splits the work in two:

- **The 3DS app** (C, libctru, citro2d) handles search, browsing, playback and controls. It decodes small JPEG frames and plays raw audio.
- **The helper server** (Python, yt-dlp, ffmpeg) runs on a computer on your home network. It looks up the video, converts it to a size the 3DS can handle, and streams it over plain HTTP.

```
 3DS app  <--- HTTP, local network --->  helper server  <--->  video site
 search, thumbnails, controls            yt-dlp + ffmpeg
 MJPEG frames + PCM audio                transcodes on demand
```

## Features

- Search with the system keyboard, results with thumbnails
- Video on the top screen, touch controls on the bottom screen
- Pause, seek in 10 second steps, tap the progress bar to jump, volume control
- Three quality profiles so older consoles can pick a lighter stream
- Video presentation follows the audio clock, and late frames are dropped instead of slowing playback down
- Works on Old and New 3DS family consoles (New models run the decoder faster)

## Install the app

You need a 3DS with custom firmware.

1. Scan the QR code above with FBI (Remote Install, then Scan QR Code), or download `YT3D.cia` from the [latest release](https://github.com/meerok/YT3D/releases/latest), copy it to the SD card and install it with FBI.
2. For audio, `sdmc:/3ds/dspfirm.cdc` must exist. If it does not, dump it with the DSP1 homebrew app. Without it the app still plays video, silently.
3. A `.3dsx` build for the Homebrew Launcher is attached to each release as well.

## Run the helper server

Requirements: Python 3.9 or newer, [ffmpeg](https://ffmpeg.org/), and [yt-dlp](https://github.com/yt-dlp/yt-dlp).

```sh
pip install -r requirements.txt
python3 server/yt3d_server.py
```

The server listens on port 8765 and only accepts clients from private network ranges unless you pass `--allow-public`. It is meant for your own network, so keep it off the open internet.

yt-dlp changes often because video sites change. If lookups start failing, update it first:

```sh
pip install -U "yt-dlp[default]"
```

Recent yt-dlp releases may also ask for a JavaScript runtime such as Deno. If you see a message about one, follow the yt-dlp installation notes.

Find the computer's local address (for example `192.168.1.20`) and enter it in the app.

## Using the app

On first launch the app asks for the server address. It is saved to `sdmc:/3ds/YT3D/config.txt`.

| Where | Control | Action |
| --- | --- | --- |
| Results | Y | Search |
| Results | D-pad, L, R | Move selection, jump four rows |
| Results | A, tap a row | Play |
| Results | X | Change server address |
| Results | SELECT | Cycle quality profile |
| Player | A, play button | Pause or resume |
| Player | L, R, side buttons | Seek 10 seconds back or forward |
| Player | Tap progress bar | Jump to a position |
| Player | D-pad up and down | Volume |
| Player | B | Back to results |
| Anywhere | START | Exit |

### Quality profiles

| Profile | Frame size | Frame rate | Intended for |
| --- | --- | --- | --- |
| Fast | 256 x 144 | 12 | Old 3DS family |
| Balanced | 320 x 180 | 15 | New 3DS family (default there) |
| Sharp | 400 x 224 | 15 | New 3DS family, short clips |

The app picks Fast on Old consoles and Balanced on New consoles the first time it runs. Press SELECT to change it.

## Build from source

The app needs devkitARM, libctru, citro2d, citro3d and `3ds-libjpeg-turbo` from [devkitPro](https://devkitpro.org/). Building the CIA also needs [makerom](https://github.com/3DSGuy/Project_CTR) and [bannertool](https://github.com/Steveice10/bannertool) on your `PATH`, plus Python 3 for the icon generator.

```sh
export DEVKITPRO=/opt/devkitpro
export DEVKITARM=$DEVKITPRO/devkitARM

make 3dsx      # output/YT3D.3dsx
make cia       # output/YT3D.cia
make test      # host side tests, no 3DS toolchain needed
```

The GitHub Actions workflow in `.github/workflows/build.yml` runs the same steps inside the `devkitpro/devkitarm` image and publishes the release files.

## Server protocol

All requests are plain `GET`. The 3DS app uses these endpoints:

| Path | Response |
| --- | --- |
| `/health` | `YT3D 1` |
| `/search?q=TEXT&n=15` | Tab separated lines: id, title, channel, duration in seconds |
| `/thumb/ID` | 128 x 64 raw ABGR image, 32768 bytes |
| `/v/ID?t=0&w=320&h=180&fps=15&q=6` | `YT3V`, then width, height and fps as little endian 16 bit values, then repeated frames of a 32 bit length followed by a JPEG |
| `/a/ID?t=0` | Raw signed 16 bit little endian mono PCM at 22050 Hz |

`t` is the start offset in seconds. Audio and video are separate requests, and the app keeps them in step with the audio clock.

## Project layout

```
source/    3DS application (main UI, player, HTTP client, stream buffer, pure helpers)
server/    helper server
tests/     host tests for the pure helpers and the server
tools/     icon and banner generator
app.rsf    CIA metadata template
```

## Known limitations

- Live streams are not supported.
- The helper server must be reachable from the console, so both need to be on the same network.
- Only IPv4 addresses are accepted as the server address.
- Playback speed on an Old 3DS depends on the profile and the video. Use Fast if frames are dropped.
- This is an early release. The helper functions and the server pipeline are covered by automated tests; behavior on real hardware is still being checked, so please open an issue with your model and firmware if something misbehaves.

## Disclaimer

YT3D is an independent project. It is not affiliated with, endorsed by, or sponsored by YouTube, Google, or Nintendo. All trademarks belong to their owners.

## License

MIT. See [LICENSE](LICENSE) and [NOTICE](NOTICE).
