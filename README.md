# Link

Link is for two-PC streaming without a capture card. It runs on the PC you play on. It captures one display and
its audio, compresses them with NDI®, and sends them over your local network. Your streaming PC receives them,
for example in OBS with an NDI plugin, and encodes the stream for the platform there.

Made by kulb. NDI® is a registered trademark of Vizrt NDI AB.

## Download

Get the installer from the [Releases](https://github.com/kulb3/link/releases) page. It is not code-signed, so
Windows SmartScreen shows a warning before it runs.

## Requirements

Gaming PC:
- Windows 11 x64
- a graphics card with DirectX 11
- the free NDI® 6 Runtime from NDI (https://ndi.video/). Link does not include it. If it is missing, Link
  shows a link to NDI's download.

Streaming PC:
- OBS with an NDI plugin and the NDI 6 Runtime, or other software that receives NDI sources.

Both PCs must be on the same local network. Any device on that network with NDI software can see and receive
the sources.

## What it sends

- One main NDI source with the picture and all desktop audio. Its default name is "Link".
- Optional extra sources with audio only: one per audio route (one or more apps you pick, for example a game or
  Discord), and one for an input device such as a microphone. See `docs/AUDIO-ROUTES.md`.
- All sources share one clock, so the receiver can keep picture and sound in sync.

How the picture is made:

```
Windows Graphics Capture ─► D3D11: scale and convert to UYVY ─► NDI video
WASAPI loopback (desktop audio, 48 kHz) ─────────────────────► NDI audio
WASAPI per-app loopback ─────────────────────────────────────► audio-only NDI sources
```

- Capture uses Windows Graphics Capture. Link asks Windows to turn off the yellow capture border. If Windows
  does not allow that, streaming does not start. On Windows 11 23H2 the border can still show on the monitor
  (see `docs/KNOWN-ISSUES.md`).
- Link sends the newest captured frame at each output tick. If the screen has not changed, it sends the last
  frame again.
- The output size stays fixed. If the game changes resolution, Link adjusts the capture and NDI keeps running.

## Using Link

- On its first start, Link turns on "Launch with Windows" (you can turn it off in Settings or in the tray
  menu). It sits in the notification area. Left-click the icon to
  start or stop streaming.
- Icon: grey ring = stopped, red dot = live, amber "!" = a problem. A Windows notification says what is wrong.
- The Link window shows a preview of the frame being sent, the state, and a Start/Stop button. Closing the
  window only hides it. The window has one fixed size.
- Settings: display, resolution, frame rate, fit, mouse cursor, audio sources, source name, start options and
  "Hide window from stream". Changes are saved at once to `%APPDATA%\Link\settings.ini` and apply the next
  time you start streaming.
- "Hide window from stream" is off by default. When it is on, the Link window is left out of the capture. While
  that window is active on the captured display during a live stream, a small "Link │ @kulb_" plate takes its
  place in the video. See `docs/TRAY-HOST.md`.
- Logs are in `%LOCALAPPDATA%\Link\logs\`. Your Windows user folder is replaced with a placeholder in every line.
- Command-line options (they go to the running Link): `--start`, `--stop`, `--toggle`, `--show`, `--exit`.
- Link loads the NDI runtime only if it is signed by NDI's publisher.

## Build from source

You need Visual Studio 2022 or its Build Tools with "Desktop development with C++" (MSVC v143 x64 and a Windows
11 SDK), and Windows PowerShell 5.1. The NDI SDK headers are in `third_party/ndi/include`; nothing else is needed.

```powershell
.\build.ps1                                # build\Link.exe and build\link-proto.exe
.\build\link-proto.exe --ui-selftest       # settings, UI, runtime and installer checks
.\build\link-proto.exe --duration 30       # stream as "Link Test" for 30 seconds from a console
.\build\link-proto.exe --help              # all options
```

`link-proto.exe` is a test tool. It is not part of the installer.

To build the installer (Inno Setup 6):

```powershell
.\installer\build-installer.ps1            # build\installer\Link-<version>-Setup.exe
```

The script needs a clean Git tree, checks that `Link.exe` carries the commit being built, and writes the SHA-256
of the setup and the app next to it. The script only accepts an `ISCC.exe` whose SHA-256 is listed in it
(today Inno Setup 6.7.3). To use another version, add its hash to `$pinnedInnoSetup` in the script.

The installer installs for the current user without administrator rights, to
`%LOCALAPPDATA%\Programs\Link`. Uninstall removes the start-up entry and asks whether to delete settings and logs.

## Diagnostics

`tools\diagnostics` builds a separate tool that collects information about capture problems. See its README.

## License

Link is licensed under the MIT License (`LICENSE`). The NDI SDK headers and the NDI Runtime are not covered by
it. Their terms are in `THIRD-PARTY-NOTICES.txt`. Link is not a product of NDI and is not endorsed by NDI.
