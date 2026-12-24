<p align="center"><img src="assets/icon/icon-1024.png" width="128" alt="Vein icon"></p>

# Vein

A fast, open-source screen recorder for macOS (Windows coming), written in
[Blood](https://github.com/anomalyco/blood). It records clean, then applies zooms, blurs,
drawings and cursor effects when it exports, so videos come out small and polished and you can
re-export with different settings.

## Download

Get `Vein-<version>.dmg` from [Releases](https://github.com/newbie2019-hub/vein-screen-recorder/releases),
open it and drag Vein to Applications. It needs macOS 15 or later on an Apple Silicon Mac.

The app is ad-hoc signed, not notarised, so macOS blocks it the first time. Open it, then
choose **Open Anyway** in System Settings → Privacy & Security, or run
`xattr -dr com.apple.quarantine /Applications/Vein.app`. macOS then asks for Screen
Recording permission (and Microphone, Camera and Input Monitoring for those features).

## What it does

- **Record a screen, a window or an area**, after an optional 3, 5 or 10 second countdown.
  Pick what to record on the Record page, which shows a live preview.
- **Pause and resume** from the toolbar or a hotkey; the video carries on without a gap.
- **Small files.** Presets from a small 1080p HEVC export to a sharp 60 fps one. A
  share-ready 1080p export is typically 2–5× smaller than the macOS recorder's.
- **Zoom on the mouse.** Hold the zoom hotkey to zoom in while you hold it, or tap it to stay
  zoomed. Zoom the whole video, or put a round or square magnifier over it.
- **Blur secrets.** Drag a blur box while recording. After you stop, Vein reads the screen
  (text recognition, on device) to find emails, API keys, tokens, card numbers and passwords,
  and you review the finds before export. In Settings → Recording you can have it blur every
  find without asking, or not look at all.
- **Draw on the screen.** Pen, line, arrow, box, ellipse and text in six colours. Select to
  move, resize, recolour or delete. Drawings play back in the video as you drew them.
- **Camera bubble** you drag and resize on screen: circle, rounded square or 16:9, mirrored
  or not.
- **Keystrokes** shown on screen and in the video, all keys or only shortcuts, styled as you
  like. Nothing typed into password fields is shown.
- **Cursor effects**: a bigger or hidden cursor, and click animations (ripple, pulse, halo,
  spotlight).
- **Backgrounds**: put the recording on a gradient, a colour or your own picture, with
  padding, rounded corners and a shadow.
- **Microphone and system sound** as separate tracks, each switchable while recording.
- **After export**, copy the video to paste into a chat or an email, show it in Finder or
  open it.
- A library of your recordings, a menu-bar item, and start at login.

## Hotkeys

| Default | Does |
|---|---|
| ⌃⌥R | Open the Record page, then record, then stop |
| ⌃⌥P | Pause or resume |
| ⌃⌥Z | Zoom on the mouse: hold, or tap to stay zoomed |
| ⌃⌥B | Drag a blur box |
| ⌃⌥D | Draw on the screen |
| ⌃⌥M / ⌃⌥S | Microphone / system sound on and off |
| ⌃⌥V | Show or hide the toolbar |

To change one, click it in Settings → Shortcuts and press the new keys. While drawing, ⌘P,
⌘L, ⌘A, ⌘B, ⌘O, ⌘T, ⌘S and ⌘E pick the pen, line, arrow, box, ellipse, text, select and
eraser tools; Esc finishes and Delete removes the selection.

## Windows

An early Windows build, `Vein-<version>-windows-x64.zip`, is on the
[Releases](https://github.com/newbie2019-hub/vein-screen-recorder/releases) page. Unzip it and
run `vein.exe`; it needs 64-bit Windows 10 (2004 or later) or Windows 11. It isn't signed, so
SmartScreen may warn you: choose **More info**, then **Run anyway**.

It's built and checked on GitHub's Windows machines (a real recording and export each time),
but hasn't been tried by people yet. The camera, the automatic secrets scan and pause aren't
there yet on Windows. [docs/windows.md](docs/windows.md) has how to build it and what still
needs testing.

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
| `app.blood`, `home.blood`, `widgets.blood` | The app's windows, its pages and controls |
| `settings.blood` | Settings and hotkeys |
| `camera.blood`, `keys.blood`, `cursor_fx.blood`, `background.blood`, `zoom_fx.blood` | The camera bubble, keystrokes, cursor effects, backgrounds and zoom lens |
| `capture_win.c`, `stubs_win.c` | The Windows side |

## Licence

[MIT](LICENSE). Vein uses [FFmpeg](https://ffmpeg.org) under the LGPL 2.1: the licence is in
`Vein.app/Contents/Resources/licenses`, and `scripts/ffmpeg-lgpl.sh` is the exact build recipe.
