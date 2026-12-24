# Vein on Windows

**Status: written and compiled, never run.** The Windows code was written on a Mac. The Blood
code compiles for `x86_64-pc-windows-msvc`, and the C shims compile for a Windows target
against the mingw-w64 headers. Nothing here has been linked into a `vein.exe` or started on
Windows yet. The first run on a real machine will find bugs; [What to test](#what-to-test-on-a-real-machine)
is the list to work through.

The app is the same Blood code as on macOS. Only the OS calls differ, and they sit behind the
same C functions:

| File | What it is |
|---|---|
| `capture_win.c` | Recording, the list of displays and windows and their pictures, the microphone's name: the same `vein_rec_*`, `vein_key_*`, `vein_mic_name`, `vein_exe_path` and `vein_open_path` functions as `capture_mac.m` |
| `nv12.h` | The BGRA → NV12 conversion `capture_win.c` uses |
| `keys_win.c`, `keycodes_win.h` | Keystrokes for the keystroke display, and the text drawn into exports (`keys_mac.m`'s functions) |
| `tray_win.c` | The tray icon and its menu (`capture_mac.m`'s menu bar item) |
| `stills_win.c` | Recording thumbnails and background images, read with FFmpeg; the dialog for choosing a background |
| `stubs_win.c` | What isn't built for Windows yet (reading text for auto-blur, the camera), answering "not available" |
| `source.c`, `media.c` | Shared with macOS: the recording writer and the export (FFmpeg) |

## Build

You need a 64-bit Windows 10 (version 2004 or later) or Windows 11 PC with an AVX2 CPU, and:

- **LLVM** (Clang 16 or newer, with `lld-link.exe`), **Visual Studio Build Tools** with the C++
  desktop workload and a Windows SDK, and **PowerShell 7**. These are Blood's own requirements.
- **Blood for Windows.** Windows is experimental in Blood 0.x, and the 0.0.19 release has no
  Windows download. Until a release has `blood-<version>-windows-x86_64.zip`, build Blood
  from source: the first step runs on a Mac or Linux machine that already has Blood, the rest
  on Windows. Follow `docs/windows-bootstrap.md` in the Blood repository.

Then, in a checkout with LF line endings (`git clone -c core.autocrlf=false -c core.eol=lf ...`):

```powershell
pwsh -File scripts\dev-ffmpeg-win.ps1    # FFmpeg 9.x (LGPL, shared) into third_party\ffmpeg; DLLs beside vein.exe
blood check
blood test
blood build -o vein.exe
```

`dev-ffmpeg-win.ps1` downloads BtbN's `win64-lgpl-shared` build of the FFmpeg major version
the macOS build uses (9: `avcodec-63.dll`), checks its SHA-256 against the release's checksum
file, and copies `include`, `lib` and `bin` into `third_party\ffmpeg`. `-Major 10` picks
another version; `-License gpl` picks the build that also has libx264 and libx265.

`vein.exe` needs the FFmpeg DLLs in its own folder (the script puts them beside it) or on `PATH`.

## Run

```powershell
.\vein.exe targets                         # displays and windows that can be recorded
.\vein.exe record C:\tmp\rec 5             # 5 seconds of the main display
.\vein.exe export C:\tmp\rec C:\tmp\out.mp4
.\vein.exe                                 # the app
```

Start with the three commands above, in that order, before opening the app: each one
exercises less, so a failure is easier to place.

Where things are on Windows:

| | |
|---|---|
| Finished videos | `%USERPROFILE%\Videos\Vein` |
| Settings | `%APPDATA%\Vein\settings.json` |
| Start at login (`vein login on`) | `Vein.cmd` in the Startup folder |

Hotkeys are written the same way in `settings.json` on both systems. On Windows `ctrl` is
Ctrl, `opt` or `alt` is Alt and `cmd` or `win` is the Windows key, so the default record
hotkey `ctrl+opt+r` is Ctrl+Alt+R.

`VEIN_ENCODER` (for example `set VEIN_ENCODER=h264_nvenc`) forces one FFmpeg encoder for both
recording and export, to try another one without rebuilding.

## How it works on Windows

- **A display** is recorded with DXGI Desktop Duplication, on the GPU the display is plugged
  into. The picture has no mouse pointer; Vein draws it at export, as on macOS. Frames arrive
  only when the screen changes, and at most 60 a second.
- **A window** is recorded as the part of its display that it covers, following the window as
  it moves. This is a fallback: see [Known limits](#known-limits).
- **An area** (drag over part of a display) is that part of the display's picture, cropped on
  the capture thread.
- **The Record page's pictures**: a display is copied from the screen with GDI (`StretchBlt`),
  a window draws itself with `PrintWindow`, both on a pool thread. For a display's picture
  Vein's own windows are hidden from capture first (the picture waits up to a second for
  that), and stay hidden while the page keeps asking (about 4 seconds after its last picture).
- **Vein's own windows** are left out with `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)`.
  The toolbar and overlays ask for it through `ui`; `capture_win.c` does it for the others
  while a recording runs, and undoes it afterwards (on the app's own thread).
- **System sound** is WASAPI loopback on the default output device. **The microphone** is
  WASAPI capture on the default input device, opened only while the microphone is switched on.
- **The mouse** is sampled 120 times a second with `GetCursorPos` and `GetAsyncKeyState`.
- **Times** are on `QueryPerformanceCounter`, which is also the clock WASAPI stamps audio with.
- **Encoding**: `source.c` tries encoders in order and uses the first that really opens at the
  recording's size: `h264_mf` (Media Foundation), `h264_nvenc`, `h264_qsv`, `h264_amf`, then
  `libopenh264`, `libx264`. HEVC (the `small` export preset) tries `hevc_mf`, `hevc_nvenc`,
  `hevc_qsv`, `hevc_amf`, then `libx265`. The source recording is H.264 on Windows (HEVC on
  macOS), because every Windows has an H.264 encoder and HEVC needs the right GPU.
- **Windows, panels, overlays and global hotkeys** come from Blood's `ui` package, which has a
  Windows host (Win32, Direct3D 12, DirectWrite).
- **The tray icon** (`Shell_NotifyIcon`) is a ring with a dot, red while recording, with the
  time in its tooltip. A left or right click opens the menu: Start/Stop Recording, Show/Hide
  Toolbar, Open Vein, Quit Vein. It has its own thread and hidden window.
- **Keystrokes** come from a low-level keyboard hook (`WH_KEYBOARD_LL`) on its own thread,
  installed only while a recording with the keystroke display runs. Keys are handed to Blood
  as macOS key codes with ⌘ for the Windows key, ⌥ for Alt and ⌃ for Ctrl, so `keys.blood` is
  the same on both systems. AltGr combinations that type a character count as typing. Keys
  sent by other programs (a password manager typing for you) are ignored.
- **Password fields**: Windows has no "secure input" switch like macOS, so a second thread
  asks UI Automation 25 times a second whether the focused control is a password field. A key
  is passed on only if that was false both before and after it (so it arrives about a tenth
  of a second late); if UI Automation can't answer, the key is dropped, and if UI Automation
  isn't there at all, keystrokes stay off. See [Known limits](#known-limits) for what it can't see.
- **Text in exports** (key caps and the drawing tool's text) is drawn with GDI in Segoe UI
  Semibold, or the font family named in `settings.json` (`"Consolas"`), with symbols the font
  lacks (⌘ ⌥ ⌫ …) taken from Segoe UI Symbol.
- **Recording thumbnails and background images** are read with FFmpeg, which is already there
  for export. Choosing a background opens the standard open dialog (`GetOpenFileName`).
- **The microphone's name** on the Record page is the default capture device's friendly name.

## Not built yet

Each of these answers "not available" through `stubs_win.c`, and the app runs without it:

| Feature | On Windows today | What would build it |
|---|---|---|
| Auto-blur of secrets (text recognition) | Finds nothing; says so on stderr. Blur boxes drawn by hand work | `Windows.Media.Ocr`. It is a WinRT API: from C it needs the Windows SDK's `windows.media.ocr.h`, which mingw-w64 doesn't have, so it couldn't even be compiled on the Mac this was written on. Write `ocr_win.c` on a Windows machine: `RoGetActivationFactory` → `IOcrEngineStatics::TryCreateFromUserProfileLanguages` → a `SoftwareBitmap` of the frame's luma (`vein_media_luma`) → `RecognizeAsync`, polled through `IAsyncInfo`; each `OcrWord` has the rectangle and text `ocr_mac.m` writes out |
| Camera bubble | Off | Media Foundation capture (`IMFSourceReader`) into its own encoder, and a layered window for the bubble that can be dragged and resized: all of `camera_mac.m`'s 700 lines. Its last part, reading `camera.mp4` back at export, is plain FFmpeg and can move to a shared file as it is |

After adding a feature with a macOS shim, run `scripts/check-win-symbols.sh`: it lists every
function the Blood code binds that the Windows sources don't define yet.

## Known limits

- **Window recording shows whatever is in front of the window**, because it is a crop of the
  display. It also stays on the display where it started, and keeps its first size.
  `Windows.Graphics.Capture` (`CreateForWindow`) fixes all three; it is a WinRT API and wasn't
  written blind from C.
- **A console window opens with the app** when `vein.exe` is started by double-click, because
  Blood links console programs. For a release, `editbin /SUBSYSTEM:WINDOWS vein.exe` should
  remove it (untested; the command line then prints nothing to a terminal).
- **Start at login** uses a script in the Startup folder, which flashes a console at login.
- **Ctrl+Alt is AltGr** on many European keyboards, so the default hotkeys can take a
  character away (AltGr+R, AltGr+Z ...). Change them in `settings.json`.
- **Rotated displays** are recorded sideways, and **HDR displays** as the SDR picture Windows
  hands out, whose colours can look off.
- **Display names** are "Display 1", not the monitor's model name.
- **Key caps use the macOS symbols**: Ctrl+Shift+K shows as "⌃⇧K" and the Windows key as "⌘",
  because the labels are made in `keys.blood` (`mods_label`), which doesn't know about Windows
  yet. Alt with a letter (a menu accelerator) shows nothing.
- **Passwords the keystroke display can't recognise**: one typed into a terminal (`sudo`,
  `ssh`), or into an app that draws its own password field and tells UI Automation nothing
  (some games and remote-desktop windows). Typing ahead into a slow app can also get a
  character in before its password field has the focus. Use "shortcuts" mode, or switch the
  keystroke display off, when recording those.
- **A dead key and the letter after it** show as the plain letter ("e", not "é").
- **Keys typed into a program running as administrator** aren't seen (Windows keeps them
  from a hook in an ordinary program), so they aren't shown.
- **Remapped keys** (PowerToys, AutoHotkey) show as the key pressed, not what it was turned into.
- **Asking Chrome or Edge about the focus** switches on their accessibility support, which
  makes them a little slower while a recording with keystrokes runs.
- **Vein's windows can't be screenshotted while the Record page shows a display** (and for
  about 4 seconds after), because they are hidden from capture for its live picture.
- **A window's picture on the Record page** comes out small in a corner for an old app that
  Windows scales (one that isn't DPI aware) on a scaled display.
- **Background images need an FFmpeg that reads images** (JPEG, PNG, WebP, BMP, GIF, TIFF).
  The build `dev-ffmpeg-win.ps1` fetches does; a cut-down one like macOS's
  (`scripts/ffmpeg-lgpl.sh`) would have to add the `image2` demuxer and those decoders. A
  phone photo stored sideways (EXIF orientation) is drawn sideways. HEIC isn't read.
- **A recording's thumbnail** is its key frame at or before 1 second, usually the first frame.
- **Export text** is GDI's grey antialiasing at whole-pixel sizes: a little softer than
  macOS's, and emoji are one colour.
- **The tray icon can linger** after a crash until the mouse passes over it.
- **Switching the default sound device** mid-recording loses system sound until the old
  device is unplugged (an unplugged device is replaced within two seconds).
- **BGRA → NV12 runs on the CPU.** It should take a few milliseconds a frame at 4K; if 4K at
  60 fps can't keep up, convert on the GPU.
- **`h264_mf` is tried first.** FFmpeg should open Microsoft's software encoder for it unless
  its `hw_encoding` option is set (not confirmed on a real machine), so a large display may
  drop frames. If it does, try `VEIN_ENCODER=h264_nvenc`, `h264_qsv` or `h264_amf` for your GPU, and change the
  order in `source.c` if that's better.

## What to test on a real machine

Roughly in the order to try them. None of this has been run.

1. **It builds**: `blood build -o vein.exe` with the Windows SDK headers. The C was only
   compiled against mingw-w64's headers, which differ in small ways.
2. **`vein targets`**: every display and app window is listed, titles with non-ASCII
   characters read correctly, and Vein's own windows and the desktop aren't listed.
3. **`vein record`** of the main display: `screen.mp4` plays, its size is the display's pixel
   size, and the colours match the screen (BT.709, limited range).
4. **Which encoder opened**, and whether 1440p and 4K keep up at 60 fps.
5. **Sound**: system sound and microphone are both there and in sync with the picture; a
   machine with no microphone still records; unplugging headphones mid-recording recovers.
6. **`vein export`**: the pointer and click ripples land where the mouse really was, at 100%,
   150% and 200% display scaling.
7. **A second display**, with a different scaling from the first: the right one is recorded,
   and the overlay covers it exactly.
8. **A window**: it's followed as it moves; the pointer lines up.
9. **The app**: the toolbar and Home open; hotkeys register (Ctrl+Alt+R) and say so when
   taken; blur boxes and drawings land where they were drawn.
   - **Record page**: every display and window has a picture; a display's picture doesn't
     show Vein itself; the microphone's name is right; a second display's countdown and area
     selection appear on that display.
   - **Recordings page**: each recording has a thumbnail with the right colours and length.
   - **An area**: the recording is exactly the part dragged, at 100% and 150% scaling.
   - **Tray icon**: it appears, turns red with a running time in its tooltip, each menu item
     works, it comes back after Explorer restarts, and it goes when Vein quits.
   - **Text**: a text mark and key caps are drawn in the export, with ⌘ ⌥ ⇧ ⌃ ⌫ ↩ as symbols
     and not boxes.
   - **Keystrokes**: typing, shortcuts, arrows and a held modifier show up live and in the
     export; Vein's own hotkeys don't; AltGr characters and Caps Lock type correctly; typing
     in other apps isn't slowed or changed (dead keys still work).
   - **Password fields**: nothing typed into one is in `events.json`: try a web page in
     Chrome, Edge and Firefox, the Windows sign-in options dialog, and a UAC prompt. Type right
     up to pressing Tab or Enter.
   - **Background image**: choosing one works, also from a path with non-ASCII letters or "%".
10. **Vein's windows are not in the recording** (toolbar, overlays, Home), and Home can be
    screenshotted again once the recording stops.
11. **The drawing layers stack correctly**: the palette must stay clickable above the drawing
    layer. On Windows every floating level is "topmost", so their order isn't guaranteed.
12. **Lock the PC, or accept a UAC prompt, mid-recording**: the recording should pause its
    picture and carry on (the display is re-opened for up to 30 seconds).
13. **Change the display resolution mid-recording**: the file stays valid.
14. **Stop and quit paths**: stopping right after starting, quitting while recording, and
    recording twice in one session all leave complete files.
15. **`vein login on`**, then sign out and in.

## Checks that run without Windows

```sh
scripts/check-win-symbols.sh     # every function Blood binds has a Windows definition
scripts/test-win-pipeline.sh     # the conversion and source.c, fed the way capture_win.c feeds them
scripts/test-win-shims.sh        # key codes against the Blood tables; thumbnails and background images
blood test settings.blood        # Windows hotkey codes, modifiers and labels
blood build --emit ir --target windows-x64 -o ir-win    # the Blood code compiles for Windows
```

To compile the C for a Windows target on a Mac, Apple's clang is enough once it has Windows
headers, for example the `mingw-w64-x86_64-headers-git` package from MSYS2 unpacked somewhere
(7 MB), plus an empty `pthread_time.h`:

```sh
clang --target=x86_64-w64-mingw32 -Wall -Wextra -DCOBJMACROS -DNOMINMAX -c \
    -isystem <headers>/mingw64/include -isystem <dir with the empty pthread_time.h> \
    -I. -Ithird_party/ffmpeg/include capture_win.c keys_win.c tray_win.c stills_win.c stubs_win.c source.c media.c
```

`test-win-shims.sh` checks background images only against an FFmpeg that reads images; the
small one macOS ships doesn't, so run it once more with Homebrew's:
`FFMPEG_DIR="$(brew --prefix ffmpeg)" scripts/test-win-shims.sh`.

A full `vein.exe` can't be linked on a Mac: that needs `lld-link` and the Windows SDK and CRT
libraries, and Blood only documents linking on Windows.
