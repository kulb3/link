# WGC capture rate (measured 2026-09-29)

## Problem

At 90 fps output, Link received only about 60 new frames per second from Windows Graphics Capture (WGC)
during gameplay. Example: in 10 s, 900 output frames were 600 new and 300 repeated. Display: 2560×1440, 239 Hz.

## Cause

`GraphicsCaptureSession.MinUpdateInterval` defaults to 16 ms (value read back from Windows, build 26200).
This limits WGC to about 60 frames per second, whatever the display refresh rate or game frame rate. NDI and
Link's pipeline were not the limit: frames were counted as they arrived from WGC, the 3-buffer frame pool never
ran out, and every new frame was sent.

## Test

Same PC and receiver for all runs. Each run was one full CS2 benchmark map (2560×1440 borderless, Independent
Flip, tearing on). Link output: 1920×1080 at 90 fps, bicubic, UYVY, desktop audio. Values cover the about 130 s
benchmark part of each run: PresentMon 2.6 on cs2.exe, process counters once per second, Link's 10 s stats.

| | Default (16 ms) | 4.17 ms | 5.5 ms |
|---|---|---|---|
| WGC frames/s | 59.4 | 232.2 | 161.0 |
| Output new / repeated | 8,315 / 4,195 (66.5%) | 11,557 / 64 (99.4%) | 11,496 / 105 (99.1%) |
| Link CPU (of 16 threads) | 1.94% | 2.53% | 2.46% |
| Link GPU 3D | 2.14% | 3.05% | 3.00% |
| DWM GPU 3D | 0.96% | 3.11% | 2.25% |
| Link working set | 73 MB | 72 MB | 72 MB |
| CS2 average FPS | 475.1 | 448.2 | 420.9 |
| CS2 1% low FPS | 152.3 | 146.9 | 130.1 |
| CS2 frame time p50 / p99 / p99.9 | 2.07 / 4.97 / 7.59 ms | 2.19 / 5.64 / 7.97 ms | 2.34 / 5.91 / 8.23 ms |
| Present mode | Independent Flip | Independent Flip | Independent Flip |
| Skipped ticks / late by more than 2 ms | 14 / 69 | 10 / 51 | 20 / 43 |

## Findings

- WGC delivers about 1 / (interval + 0.7 ms) frames per second. With this game (tearing on) the rate is not tied
  to the 239 Hz refresh.
- Link's extra GPU use over the default (about 0.9 points) comes from sending 90 new frames instead of 60, not
  from the interval itself. The interval mostly changes DWM's cost: +2.15 points at 4.17 ms, +1.29 points at
  5.5 ms.
- CS2's FPS varied more between single runs (421 to 475) than the capture cost can explain. The third run had
  a lower capture cost but the lowest FPS. One run per setting is not enough to measure the effect on the game;
  that needs repeated, alternating runs.

## Result

Link sets `MinUpdateInterval` from the output frame rate: 60 fps → 8.3 ms, 90 fps → 5.5 ms (measured above),
120 fps → 4.2 ms (not measured in a game). It is not a user setting. The test tool's `--min-update-ms` overrides
it; `--min-update-ms 0` keeps the Windows default.

The raw measurement files are not in this repository.
