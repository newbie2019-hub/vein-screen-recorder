<p align="center"><img src="assets/icon/icon-1024.png" width="128" alt="Vein icon"></p>

# Vein

A fast, open-source screen recorder for macOS (Windows next), written in
[Blood](https://github.com/anomalyco/blood). It records clean, then applies zooms, blurs,
drawings and cursor effects when it exports, so videos come out small and polished and you can
re-export with different settings.

## What it does

- **Record a screen or one app window.** Every display and every app window is offered when
  you press record; press the record hotkey twice to record the screen with the mouse.
- **Small files.** A share-ready H.264 1080p export is typically 2–5× smaller than the macOS
  recorder's; a `small` HEVC preset halves that again.
- **Zoom on the mouse.** Hold the zoom hotkey to zoom in while you hold it, or tap it to stay
  zoomed. Zoom the whole video in, or put a round or square magnifier over it (Settings has
  the style, its size and how much it magnifies). Either way it follows the mouse smoothly.
- **Blur secrets.** Drag a blur box while recording, and after you stop Vein reads the screen
  (text recognition, on device) to find emails, API keys, tokens, card numbers and passwords.
  You review the finds before export.
- **Draw on the screen.** Pen, line, arrow, box and ellipse in six colours; select to move,
  resize, recolour or delete. Drawings play back in the video as you drew them.
- **Microphone and system sound** as separate tracks, each switchable on and off while
  recording, mixed at export with their own volumes.
- **Hotkeys you can change**, a library of your recordings, and start-at-login.

## Hotkeys

| Default | Does |
|---|---|
| ⌃⌥R | Record (choose what) / stop. Press twice to record the screen with the mouse |
| ⌃⌥Z | Zoom on the mouse: hold, or tap to stay zoomed |
| ⌃⌥B | Drag a blur box |
| ⌃⌥D | Draw on the screen |
| ⌃⌥M / ⌃⌥S | Microphone / system sound on and off |
| ⌃⌥V | Show or hide the toolbar |

Change them in `~/Library/Application Support/Vein/settings.json` (Settings → Edit hotkeys),
then press Reload.

## Build

Needs macOS 15+, [Blood](https://github.com/anomalyco/blood) and FFmpeg (Homebrew):

```sh
brew install ffmpeg
scripts/dev-ffmpeg.sh          # copies FFmpeg's headers and libraries into third_party/
blood pkg lock
blood test && blood build -o vein
./vein                         # or: ./vein --background
```

macOS asks for **Screen Recording** (and Microphone) permission the first time.

## Build the app

`Vein.app` carries its own libraries, so it runs on a Mac without Homebrew (macOS 15+, Apple
Silicon):

```sh
scripts/ffmpeg-lgpl.sh   # once: builds a small LGPL FFmpeg into third_party/ffmpeg (about a minute)
scripts/bundle.sh        # builds dist/Vein.app
scripts/dmg.sh           # optional: dist/Vein-0.1.0.dmg
```

The app is ad-hoc signed. A downloaded copy is blocked on first launch: choose Open Anyway in
System Settings → Privacy & Security, or run `xattr -dr com.apple.quarantine /Applications/Vein.app`.
To sign with your own certificate (hardened runtime, ready to notarise):
`VEIN_SIGN_ID="Developer ID Application: Your Name (TEAMID)" scripts/bundle.sh`.

`scripts/dev-ffmpeg.sh` uses Homebrew's FFmpeg instead, which is fine for development, but don't
share that build: Homebrew's FFmpeg is GPL and is built only for your version of macOS.

## Command line

```
vein [--background]                    open the recorder
vein targets                           list the displays and windows that can be recorded
vein record DIR SECONDS [--display ID | --window ID] [--no-mic] [--no-system]
vein scan DIR                          find secrets on screen and blur them in DIR/events.json
vein export DIR OUT.mp4 [--preset share|small] [--cursor SIZE] [--system GAIN] [--mic GAIN]
vein login on|off                      start Vein (in the background) when you log in
```

A recording is a folder: `screen.mp4` (native resolution, no cursor) and `events.json`
(cursor, zooms, blurs, drawings). Edit `events.json` and export again any time.

## How it's built

| File | What it does |
|---|---|
| `capture_mac.m` | ScreenCaptureKit capture, cursor sampling (C/ObjC) |
| `source.c`, `media.c` | FFmpeg: writing the source recording, decoding and encoding exports |
| `ocr_mac.m` | Vision text recognition for auto-blur |
| `main.blood` | Recording sessions, the exporter, the command line |
| `timeline.blood`, `draw.blood`, `marks.blood` | Effects, zoom maths, rendering into frames |
| `secrets.blood` | Detecting secrets in recognised text |
| `app.blood`, `settings.blood` | The app's windows, hotkeys and settings |

## Licence

[MIT](LICENSE). Vein uses [FFmpeg](https://ffmpeg.org) under the LGPL 2.1: the licence is in
`Vein.app/Contents/Resources/licenses`, and `scripts/ffmpeg-lgpl.sh` is the exact build recipe.
