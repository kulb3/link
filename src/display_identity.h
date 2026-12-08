// Link
#pragma once

#include <windows.h>

#include <string>
#include <vector>

namespace link {

// One attached display. `id` is stable across reconnects, sleep and re-enumeration: the monitor's
// display-configuration device path, or "gdi:" + its GDI device name when Windows reports no path (display
// configuration unavailable). `aliases` holds every identity that also names this display: all target paths
// of a cloned (duplicate) display, and its "gdi:" name, so an identity saved in either form still finds it.
struct DisplayInfo {
    HMONITOR monitor = nullptr;
    std::wstring id;
    bool primary = false;
    int width = 0, height = 0;
    std::vector<std::wstring> aliases;
};

std::vector<DisplayInfo> EnumerateDisplays(); // in EnumDisplayMonitors order

// A legacy index (settings from 0.4.1 and earlier) that named no attached display when it was resolved.
constexpr wchar_t kLegacyIndexPrefix[] = L"legacy-index:";
inline bool IsUnresolvedLegacyDisplay(const std::wstring &id) { return id.rfind(kLegacyIndexPrefix, 0) == 0; }

// Identity a session captures, chosen once at Start and kept for the whole session:
//  - a configured identity is returned as is, attached or not;
//  - otherwise a legacy index names the display at that position; an index that names no attached display
//    stays unavailable ("legacy-index:N") and is resolved again later (see the caller), never replaced;
//  - otherwise (follow the main display) the main display's identity, or "" when no display is attached.
// Never another display in place of the configured one.
std::wstring ResolveSessionDisplay(const std::vector<DisplayInfo> &displays, const std::wstring &configuredId,
                                   int legacyIndex);

// The attached display with this identity (its id or any alias), or nullptr. Never a substitute.
HMONITOR FindDisplay(const std::vector<DisplayInfo> &displays, const std::wstring &id);

} // namespace link
