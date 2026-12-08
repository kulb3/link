# Provenance

This file records every third-party input to this tree.

## Third-party material in this tree

| Item | Location | Source | License | Use |
|---|---|---|---|---|
| NDI SDK headers, NDI SDK for Windows 6.3.2.0 (17 `.h` files, unmodified) | `third_party/ndi/include/` | The official NDI 6 SDK 6.3.2.0 from NDI. Byte-identical to the SDK's `Include\*.h`; details and hashes in `third_party/ndi/VERSION.txt`. | MIT, per the notice at the top of each file ("applies to this file ONLY"); the SDK as a whole is under the NDI SDK License Agreement | Types and the `NDIlib_v6` dynamic-load table |

No other third-party source code, sample code or library is included or linked.

## Runtime dependencies (not in this tree, not bundled)

- NDI runtime `Processing.NDI.Lib.x64.dll` 6.x, loaded at run time from the installed NDI 6 Runtime. Not bundled: the
  installer packages only `Link.exe`, `LICENSE.txt` and `THIRD-PARTY-NOTICES.txt`, and the app sends the user to NDI's own
  download (`https://ndi.link/NDIRedistV6`). This is the alternative named in the NDI SDK 6.3.2 documentation,
  section 4.3 (Redistributables). Bundling it would need the SDK's `Redist` installer or `Bin` DLLs under that
  section's conditions (never a copy from an installed NDI Runtime).
- Windows system components only: D3D11/DXGI, Windows.Graphics.Capture (WinRT), WASAPI/MMDevice, AVRT,
  Direct2D/DirectWrite, DWM, Shell (notification area), WinTrust (Authenticode check of the NDI runtime). Static MSVC
  runtime (`/MT`).

## NDI SDK license compliance (NDI SDK License Agreement as shipped with 6.3.2.0)

- 2(b) latest SDK: re-check the headers against the latest NDI SDK at every release.
- 3(d) license terms: `THIRD-PARTY-NOTICES.txt` (installed) carries the required NDI restrictions, disclaimers,
  export and copyright terms.
- 3(g) copyright notices: `THIRD-PARTY-NOTICES.txt` carries the Vizrt NDI AB copyright, the NDI® trademark statement
  and the SDK header notice verbatim.
- 3(f) and the SDK documentation's Licensing section: NDI® on first use, "NDI® is a registered trademark of Vizrt NDI
  AB" and a link to https://ndi.video/ in the Status and Settings views (`kNdiTrademarkNotice`, `kNdiInfoUrl` in
  `src/ndi_sender.h`), the tray menu's About entry, the installer's runtime message and new `settings.ini` files.

## Original code

- UI: the settings/status UI kit (`src/ui_kit.*`, `src/settings_view.*`) is original code on Win32 +
  Direct2D/DirectWrite; no UI framework, WebView or third-party control library.
- Application icon: `assets/link-logo.png` (Link logo, original artwork), converted at build time by
  `tools/Make-AppIcon.ps1` into `app.ico` (16–256 px) for `Link.exe` and the installer.
- `src/cli_*.cpp` (CLI harness only): stress runs and isolated UI/runtime/settings checks. Not linked into the app.

## Build-time tools

- Visual Studio 2022 C++ build tools (MSVC v143) and a Windows 11 SDK (including C++/WinRT projection headers, `fxc`
  and `rc`).
- Windows PowerShell 5.1 with System.Drawing (icon generation).
- Inno Setup 6 (installer only; its own setup and uninstall runtime is embedded in the installer under the Inno Setup
  license).

## How the code was written

- Implemented from the Microsoft Learn API documentation (Windows.Graphics.Capture incl. `GraphicsCaptureAccess`,
  `IsBorderRequired`, `MinUpdateInterval`; `IGraphicsCaptureItemInterop`; Direct3D 11; WASAPI loopback and
  `IAudioCaptureClient::GetBuffer` timestamps; `IMMNotificationClient`; process loopback via
  `ActivateAudioInterfaceAsync` + `AUDIOCLIENT_ACTIVATION_PARAMS`; `IAudioSessionManager2` session enumeration; Tool
  Help process snapshots; WinVerifyTrust) and the NDI SDK headers and documentation. The patterns follow Microsoft's
  and NDI's published documentation and samples; no sample code was copied (Microsoft's ApplicationLoopback sample
  included).
- Standard published formulas only: ITU-R BT.709 Y'CbCr coefficients (limited range) and Keys cubic convolution
  (a = -0.5).
- No code from OBS Studio, libobs, DistroAV or any other GPL component was copied, ported or transliterated.
