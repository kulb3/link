# Known issues (open)

## Yellow WGC capture border on Windows 11 23H2

Link asks Windows to turn the capture border off. Even so, five people on Windows 11 23H2 saw the yellow
border on their monitor while Link was streaming; every 23H2 user seen so far has it. The cause is not proven.
Link works there otherwise. No fix has been found.
Nothing has been checked on 24H2 and later. Still open: whether the border also appears on the stream or only on
the gaming PC's monitor.

## WGC teardown: one failing step skips the remaining Close calls

`WgcCapture::Stop` (`src/wgc_capture.cpp`) runs its whole teardown in one `try`:
remove the FrameArrived handler, remove the Closed handler, `session.Close()`,
`pool.Close()`. If an early step throws, the later `Close()` calls are skipped and
the objects are only released. A capture session that is never explicitly closed
could keep capturing until the process exits. Never observed; the only trace today
is a single `WGC: stop 0x...` log line. It does **not** explain the reported
yellow-border case (there the border follows streaming on/off and survives a
restart of Link).

Planned fix:

- Close each object in its own `try`, so one failure cannot skip `session.Close()`.
- Log which teardown step failed with its HRESULT.
- Optionally number capture sessions in the log (display, border requested and read
  back, close) and log how many sessions the process still holds after Stop. This
  logs no personal data. A version of it was prototyped and deliberately not kept.

Environment details for capture-border reports (Windows build, GPU drivers,
monitors, capture consent, other capture apps, full-screen state) come from the
external collector in `tools/diagnostics`, not from Link's own log.

## WGC: one more handle per capture start/stop cycle

Each Start/Stop cycle leaves about one more ALPC port handle in the process, most likely in the Windows capture
stack. Cycles come from the user or display events, far below the handle limit; a restart of Link clears it.
