# Audio model and selected-application routes (2026-09-29)

## Model

- **Main NDI source** (`--name`, default in tests "Link Test"): video + all desktop audio
  (WASAPI loopback of the default output, unchanged path).
- **Audio routes** (`--audio-route "Name=app.exe[,app2.exe]"`, repeatable): one additional
  audio-only NDI source per route, carrying only the selected applications. Any executable works.
- On the receiver, mute the main source's audio to use only the route sources.

## How a route works

- Every second the process list is scanned; each running *root* process of a route's executables
  (topmost ancestor with the same name) gets a WASAPI process-loopback capture with
  `PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE`, so child processes (e.g. a browser's audio
  service) are included. Exited processes are closed and restarted ones re-captured automatically.
- Captures request 48 kHz float stereo (`AUTOCONVERTPCM`) and are placed on a QPC-anchored 10 ms
  timeline by their capture timestamps, mixed with a 30 ms delay, and sent as 48 kHz stereo on the
  route's own NDI sender. A route sends silence while its apps are not running.
- All sources (video, desktop audio, routes) carry timecodes from the same QPC clock.
- One NDI runtime (`NdiLibrary`) serves all senders; no custom driver, supported APIs only.

## Validation

Local: route capture opened in ~1 ms; restart recovery (exit → waiting → re-capture within one
1 s scan); test tone captured at exactly its −30 dBFS level; 0 gaps / 0 late frames / 100% continuous;
desktop audio unchanged.

Streaming PC (user-confirmed, routes "Game Audio" = cs2.exe and "Browser Audio" = chrome.exe):

- Main source still carries video + full desktop audio.
- Each route carries only its selected application; no other/system audio leaks into routes.
- Muting the main source's audio gives independent per-app control.
- Lip sync correct; application restart recovery works; audio-only NDI sources work.

## Input audio source (2026-10-07)

Optional and off by default (`[InputAudio] Enabled=0`; Settings > Audio > "Input device source").

- One Windows audio input device (microphone, line-in, audio interface, virtual input) is sent as its
  own audio-only NDI source (`[InputAudio] Name`, default "Link Input"), separate from the main
  source and the app routes, which are unchanged.
- `Device=` empty follows the Windows default input device; otherwise it is the device's endpoint ID
  (chosen in Settings; `--list-input-devices` in the CLI).
- Shared-mode WASAPI capture requested as 48 kHz float stereo (a mono input is duplicated), timestamped
  on the same QPC clock as video, desktop audio and the routes. No processing: filters belong in OBS.
- It never fails or stops the session: without the device, without microphone permission (Windows
  privacy setting) or while another app holds it exclusively, the source sends silence, logs the reason
  once and retries every 2 s or on a device change.
- Leave it off when the input is connected to the Streaming PC; OBS captures it there directly.
- CLI: `--input-audio [--input-device ID] [--input-name TEXT]`.

Validated locally (NDI 6.3.2): default device captured 11.99 s of 12.0 s with 0 timestamp errors;
a non-existent device kept the session live with 7.99 s of continuous silence in 8.0 s.
