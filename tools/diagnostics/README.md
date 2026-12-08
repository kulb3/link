# Link Diagnostics (portable collector)

`Link-Diagnostics.exe` is a separate, single-file tool for investigating capture
problems (for example the Windows yellow capture border) on a user's PC without giving
them a different Link build. It shares no code with `Link.exe`.

- No installer, no administrator rights (`asInvoker`), no runtime (static CRT).
- Read-only: it never writes to the registry, to Link's files or settings, and
  never captures the screen. It writes exactly one ZIP.

## For the user

Double-click it. If Link is not streaming yet it waits ("Waiting for Link
streaming..."), continues on its own when streaming starts, observes for 60 seconds
(Yes/No buttons: "is the yellow border visible right now?"), then finishes when
streaming stops or after 10 minutes, or on **Finish now**. It saves
`Link-Diagnostics-YYYYMMDD-HHMMSS.zip` next to itself (else on the Desktop, else
in Temp) and opens Explorer with it selected. The user sends that ZIP back.

## What it collects

`report.txt`: Windows release and build, local/remote session, elevation of Link
and of the collector; Link's install entry, running version and capture settings
(`[Stream]` Monitor/Width/Height/FPS/Fit/Cursor only); Windows Graphics Capture API
presence; GPUs, driver versions and which GPU drives which display; GPU scheduling and
MPO overrides; monitors (name, connection incl. virtual/indirect drivers, resolution,
refresh, scaling, HDR); Game Bar capture settings; Windows' screen-capture consent
settings and policy, and the consent store's records of which apps captured during the
run (Link's border-free use is recorded there by Windows); executable names of
running capture-related apps; foreground app executable name and full-screen state;
a timeline of changes; the user's Yes/No answers; Link's capture-related log lines.
`link-log-excerpt.txt`: allowlisted lines of Link's logs from the run (and the one before).
`link-capture-history.txt`: the same allowlisted lines of older Link logs.

Link's raw logs never leave the PC. The allowlist (`IsRelevantLogLine`) keeps capture/WGC/D3D,
session, audio-route, environment and tray start/stop lines. Periodic statistics, UI lines and every
other line are left out.

The Windows user name, profile folder and PC name are removed everywhere. Not
collected: screen content, window titles, command lines, messages, browsing data,
documents, credentials, the full process list.

## Build and test

```powershell
.\tools\diagnostics\build-diagnostics.ps1   # -> build\diagnostics\Link-Diagnostics.exe
.\tools\diagnostics\test-diagnostics.ps1    # --selftest checks + ZIP verified with .NET's reader
```

Test-only options: `--out DIR`, `--wait S`, `--observe S`, `--follow S`, `--auto-close`,
`--selftest DIR` (writes a throwaway HKCU test key and deletes it; a normal run never
writes to the registry).
