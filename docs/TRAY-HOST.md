# Tray-first host and session lifecycle (2026-09-29)

## Behaviour

- `Link.exe` launches with Windows (per-user Run entry `Link` →
  `"...\Link.exe" --autostart`, enabled on first run) and waits in the tray, stopped.
- One action (left click, or menu Start/Stop) starts or stops streaming. Start creates the main NDI
  source (video + desktop audio) and every audio route; Stop destroys all of them, so every Link NDI
  source disappears from the network.
- "Start streaming at logon" (settings `[Startup] StartStreamingAtLogon`, default 0) starts streaming
  ~3 s after a launch by Windows; it never applies to manual launches.
- States: stopped (grey ring), live (red dot, tooltip/menu show receiver count), problem (amber "!",
  Windows notification with the reason). Border-free capture is re-checked on every Start; when denied,
  clicking the notification opens `ms-settings:privacy-graphicscapturewithoutborder`.
- Settings: `%APPDATA%\Link\settings.ini` (UTF-16, commented), re-read on every Start.
  Logs: `%LOCALAPPDATA%\Link\logs\link-*.log` (resource line after every Stop). Retention at
  startup (`PruneLogs`): previous logs older than 14 days go, except the 5 most recent; at most 100 files
  and 100 MB (the most recent previous log always stays); the active log is never touched.
- Start/Stop run on one MTA worker thread; the UI thread never waits on capture/NDI setup. Exit (Quit) clears
  the command queue and runs first: no queued Start runs during Exit or `WM_ENDSESSION` (a Start that
  succeeds records a Link use).
  Single instance; `--start/--stop/--toggle/--exit` are forwarded to the running instance through a
  registered window message sent synchronously with the sender's process ID, honoured only from a process
  running the same `Link.exe` (the second instance waits up to 2 s for the first instance's window at
  logon). A plain `WM_COMMAND` to the tray window is ignored; menu choices come back through
  `TPM_RETURNCMD`. A Start that came from the command line (`--start`, `--toggle`) is announced with a
  tray notification once the stream is live.
  The icon is re-added after an Explorer restart; logoff/shutdown stops the session cleanly.

## Status window and live preview

- Opened from the tray menu ("Open Link"), by launching the app again, or `--show`.
  Closing (X) or Esc only hides it; streaming and the tray continue. Exit stays in the tray menu.
- One fixed size: a 672×540 DIP client area at every DPI (1008×810 px at 150 %). No sizing border and no
  maximize box, so no resize cursor, title-bar double-click, Win+Up or snap maximizes it; the Settings page
  scrolls.
- Content: preview, state (Live / Stopped / Starting… / Can't start streaming), then one line each for
  the connection ("Streaming PC connected" / "Waiting for the Streaming PC to connect") and the audio
  sources ("Audio sources: n of m connected"), a smaller line with the main source name and output
  format, and a Start/Stop button with a quiet "Hide preview" / "Show preview" button under it.
  Diagnostics (fresh frames, timings) stay in the logs.
- Hide preview (`[Window] ShowPreview`, remembered across launches) removes the preview window and shows
  "Preview hidden · Streaming continues normally." The video thread then draws nothing and releases its
  swap chain; capture, NDI output and the signature are unaffected. Show preview redraws at once (the
  last sent frame, then live).
- The preview is the exact sent frame: the video thread decodes the final UYVY output texture (the one
  read back for NDI) to RGB, so framing, scaling, black bars and 4:2:2 chroma match the receiver.
  It is drawn after the NDI send, only for fresh output frames, at most 30 fps, and only while the
  window is shown, not minimized, and streaming. Hidden/minimized: no drawing and the swap chain is
  released; fully covered windows (DXGI occlusion) are not drawn either. Visibility is published on
  window events and re-checked every 500 ms.
- By default the window is captured like any other window: on the captured display it appears in the
  stream, and its preview then shows itself (the mirror effect of a capture app's own preview).
  "Hide window from stream" (Settings, `[Window] HideFromStream`, default off) excludes it from all capture
  at once (`SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)`, verified affinity 0x11), so neither it nor
  its preview appears in the stream; off again restores `WDA_NONE`.

Measured (desktop content, tray host, 1920×1080 @ 90): window closed/minimized → 0 preview frames;
window visible → ~25 preview frames/s, sender GPU 3D roughly +0.5–1 point (noisy: 2.1→3.2%, 2.3→2.9%),
sender CPU unchanged (~1.5%). 10 Start/Stop cycles with the window opened/closed: 10/10, preview on/off
15/15, no failures, GDI/USER objects stable.

Hide preview (2026-09-30, moving test content so every output frame is fresh, 1080p90, 2 audio routes,
20 s per state, hidden → visible → hidden): preview frames 0 / ~25 per s / 0; app private memory 118.1 /
125.9 / 117.8 MB; app GPU 3D 2.99 / 3.38 / 2.99 %; app GPU dedicated memory 74.8 / 77.4 / 74.7 MB;
DWM GPU 3D and app CPU unchanged (4.6 %, ~23 % of one core for the whole live session). The preview
costs ~8 MB RAM, ~3 MB GPU memory and ~0.4 GPU points while shown.

## Signature ("Link", white accent bar, "@kulb_")

- Appears in the outgoing video only while **all** of these hold: "Hide window from stream" is on (the plate
  stands in for the hidden window), streaming is live, the Link window is shown and not minimized, it is the
  foreground (active) window, and it is on the captured display (`MonitorFromWindow` = the monitor WGC
  captures). A game cannot hold focus at the same time, so the signature can never appear during active
  gameplay; Link used on a non-captured monitor never shows it. With hiding off (the default) the window is
  in the stream itself and there is no plate. No timers, no periodic reveals, no desktop/Alt+Tab heuristics.
- Re-evaluated on window activation, app activation, move/size/show changes, and the 500 ms status
  refresh, and when "Hide window from stream" changes; every change is logged with its reason
  ("Signature: off - window not active", "Signature: off - window not hidden from stream").
- Look: broadcast-style name strip, bottom-left (32 px inset at 1080p), 52 px tall: dark rounded plate
  (80%), hairline border; "Link" semibold, a thin rounded white accent bar (70 % opacity) with equal gaps on both sides, "@kulb_" regular, in Segoe UI Variable; equal padding left and right. Plate sizes: 122×35 at 720p, 182×52 at 1080p,
  242×69 at 1440p, 362×104 at 2160p (UI self-test, `MeasureSignature`); `link-proto --signature-bmp 1080 <file.bmp>` draws it as a picture.
  Drawn once per session with Direct2D/DirectWrite into a texture at 1:1 output pixels; blended in the
  existing UYVY pass. 180 ms fade-in; removed on the very next frame when any condition fails.
- Cost: none while not shown (one uniform branch); while shown, the blend covers only its ~182×52 px area (1080p).
  The preview shows it too (it decodes the sent frame).
- No switch of its own: it follows "Hide window from stream" and the conditions above.

## Lifecycle stability (automated)

| Test | Result |
|---|---|
| Engine, 100 × Start/Stop (main + desktop audio + 2 routes, 2 s on / 0.5 s off) | 100/100, 0 failures |
| Tray host, 20 × `--start`/`--stop` (real settings, Streaming PC receiver) | 20/20, receiver reconnected all 3 sources every time |
| Simulated logon (`--autostart`), "Start streaming at logon" on / off | live ~3 s after launch / stayed stopped |
| First run | settings file created, Run entry registered, "ready" notification |

Manual (user, Streaming PC): tray Start/Stop, all Link NDI sources appear on Start and disappear on Stop,
receiver reconnects, state icon/tooltip, right-click menu, live receiver count: passed. Real
reboot/logon and the border-free-denied notification path are deferred to final QA.

Resource trend (engine, 100 cycles, after the fix below): private memory 34.6 MB after the first
session, rising while runtime/driver caches warm up and flat at ~52–54 MB from cycle 50 to 100;
threads 9–12; GDI/USER 0/1 (tray adds 13/10 for its icons). Handles grow by ~1 per Start.

Isolation found the handle growth in the per-Start border-free permission check:
`ApiInformation::IsPropertyPresent` (~1 handle/call, now queried once per process) and
`GraphicsCaptureAccess::RequestAccessAsync(Borderless)` (~1 handle/call, inside Windows). The latter
stays per Start because the permission can change at any time; ~1 handle per Start is negligible in
practice. Video/NDI/audio lifecycles themselves did not show per-cycle handle growth.
