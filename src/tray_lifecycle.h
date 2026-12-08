// Link
#pragma once

#include <windows.h>

#include <functional>

namespace link {

// WM_ENDSESSION for the tray window. When the session really ends (wParam TRUE): logoff, shutdown, or a
// Restart Manager close (lParam has ENDSESSION_CLOSEAPP, e.g. an installer replacing a file Link has
// loaded), stop everything and destroy the window, so the message loop ends, the single-instance mutex is
// released and the process exits. Stopping without destroying the window used to leave a hidden process
// that ignored relaunches and --exit. Returns true when the session is ending.
bool HandleEndSession(HWND window, WPARAM ending, LPARAM flags, const std::function<void(const char *)> &shutdown);

} // namespace link
