// Link
#include "tray_lifecycle.h"

namespace link {

bool HandleEndSession(HWND window, WPARAM ending, LPARAM flags, const std::function<void(const char *)> &shutdown)
{
    if (!ending)
        return false; // the end of the session was cancelled
    shutdown((flags & ENDSESSION_CLOSEAPP) ? "closed by Windows (Restart Manager)" : "Windows session ending");
    DestroyWindow(window); // WM_DESTROY ends the message loop; main() then releases the single-instance mutex
    return true;
}

} // namespace link
