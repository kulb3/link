# In-app settings (2026-09-30)

## Apply model

- Every change is written to `%APPDATA%\Link\settings.ini` immediately (toggles and segments on
  click, text fields on Enter or when focus leaves; Esc reverts the field).
- Changes take effect on the next Start. A running stream is never reconfigured.
- While live, the status window compares the saved settings with the running session (session
  fingerprint: source name, output size, FPS, fit, display, cursor, desktop audio, and audio
  routes that have apps). When they differ, a "Restart streaming to apply" button appears in the
  header. It stops and starts the session once. Reverting the change hides the button again.
  "Launch with Windows", "Start streaming at logon" and "Hide window from stream" apply without a restart.
- `settings.ini` stays the source of truth. Values that the UI does not offer (for example a custom
  width/height or FPS) are kept, and no segment is selected.

## Content

- **Video:** Display (only shown with more than one monitor), Resolution 720p / 1080p / 1440p,
  Frame rate 60 / 90 / 120 fps, Picture Fit / Stretch, Mouse cursor (`Cursor`, default on).
- **Audio:** Desktop audio (main source). App audio sources: one card per route with its name,
  app chips (click × to remove), "+ Add app" (lists apps that have audio open now, active ones tagged
  "Playing"; Windows components are hidden) or a typed program name (`.exe` is added). "+ Add audio
  source" creates a new route. A route without apps is saved but not started.
- **General:** Source name, Launch with Windows (shows when Windows Startup apps has disabled it),
  Start streaming at logon, Hide window from stream (`[Window] HideFromStream`, default off).
- **Hide window from stream:** off (default), the Link window is captured like any other window, so it can
  appear in the stream; its preview then shows itself (the mirror effect of any capture app's own preview).
  On, the window is excluded from all screen capture (`WDA_EXCLUDEFROMCAPTURE`, honoured by WGC) at once, as
  in OBS's "Hide OBS windows from display capture", and the signature plate stands in for it (`docs/TRAY-HOST.md`).
- Hide/Show preview is on the Stream page (`[Window] ShowPreview`).

## Advanced keys (not shown in the app)

Every setting a user needs is on the Settings page. The `[Advanced]` keys in `settings.ini` stay supported
for troubleshooting only, with safe defaults, and are not shown in the app:

| Key | Default | Purpose |
|---|---|---|
| `NdiRuntimeDir` | empty | Folder with `Processing.NDI.Lib.x64.dll`. Empty: next to `Link.exe`, then the installed NDI 6 Runtime (`NDI_RUNTIME_DIR_V6`). |
| `NdiConfigDir` | empty | NDI configuration for Link only. Empty: the configuration made with NDI Access Manager. |
| `AudioRouteLatencyMs` | 30 | Mixing delay for app audio sources (10–500 ms). |

Why not a page: none of these is something a user tunes (runtime discovery is automatic; NDI network
setup belongs in NDI Access Manager; the mixing delay is a timing constant), and a wrong value only breaks
streaming. The raw file is opened with "Open settings file (support)" in the tray menu, which appears
only while Shift is held when the menu opens. It never contains secrets or developer paths.

## Capture cadence (not a setting)

The user picks only the output FPS. Link sets WGC `MinUpdateInterval` from it:
60 → 8.3 ms, 90 → 5.5 ms (validated, `docs/WGC-CADENCE.md`), 120 → 4.2 ms; other rates use half the
frame period, clamped to 4–16 ms. The value is logged on every Start
("Capture cadence: … (automatic)"). `MinUpdateIntervalMs` was removed from the settings file (an old key
is deleted on the next video save). `--min-update-ms` remains as a CLI-only development override.

## UI kit (`src/ui_kit.*`, `src/settings_view.*`)

- Native Win32 + Direct2D/DirectWrite, no WebView, no common-controls styling. One `Theme` (colours,
  radius, font) and a `Canvas`. The theme is a graphite palette: shell `#09090B` (header band
  and Windows 11 title bar), content `#0D0D10`, inputs `#0F0F12`, cards `#131316` with `#232327`
  hairlines, raised `#1A1A1E`; text `#ECECEF` / `#A1A1A9` / muted `#85858D` / disabled `#5E5E66`; control
  borders `#6A6A72` (hover `#8E8E96`); 4 px radius. The one main action is off-white `#ECECEF` with a dark
  label (hover `#FFFFFF`, pressed `#CDCDD2`); Stop streaming is a quiet red button that fills red only
  under the pointer. Colour is for status only: live `#E5534B`, warning `#D9A954`, "Playing" `#5BC88E`. Retained widgets: Button, Tab, Toggle, Segmented, Chip, ListRow, laid
  out in DIPs. Text input is a native EDIT control (IME, clipboard, caret) drawn borderless inside a
  canvas-painted frame.
- The canvas is a **software** Direct2D render target. A hardware target cost ~56 MB and ~26 threads for
  a mostly static form. With the software target, opening the window costs ~15 MB and 14 threads, and
  closing or minimizing releases the target (~2 MB left). The live preview is unaffected: it stays on
  its own DXGI swap chain drawn by the video thread.
- The Settings page hides the preview (no preview frames are drawn while Settings is shown).
- Structural changes (adding or removing apps or routes) are rebuilt after the click handler returns.
  Mouse wheel scrolls the page.

## Verified (2026-09-30, 125 % DPI)

- Selecting 120 fps while live saved `FPS=120` and offered the restart. Restart applied it (log: "Capture
  cadence: 4.2 ms for 120 fps output (automatic)"), and the button hid once the settings matched. Back to 90 fps.
- The app picker listed audio apps (active tagged), with Windows components filtered out. Adding or removing
  app chips, adding a route, typed app names (`obs64` → `obs64.exe`), removing a route, and the source name
  (Enter) all saved correctly.
- Regression (window excluded from capture, affinity 0x11): 5 Start/Stop cycles. Stream page preview on;
  switching to Settings while live turned the preview off; window closed while live gave 0 preview frames.
  After every Stop: private 48–53 MB, handles 420–434, threads ≤ 21, GDI 39, USER ~29.
- Not measured: in-game performance at 120 fps / 4.2 ms.
