// Link
#include "display_identity.h"

#include <algorithm>
#include <map>

namespace link {

namespace {

// GDI device name ("\\.\DISPLAY2") -> monitor device paths of every active target it drives (a cloned
// source drives several), sorted so the primary identity does not depend on Windows' path order.
std::map<std::wstring, std::vector<std::wstring>> MonitorDevicePaths()
{
    std::map<std::wstring, std::vector<std::wstring>> paths;
    std::vector<DISPLAYCONFIG_PATH_INFO> pathInfo;
    std::vector<DISPLAYCONFIG_MODE_INFO> modeInfo;
    LONG result = ERROR_INSUFFICIENT_BUFFER;
    for (int attempt = 0; attempt < 4 && result == ERROR_INSUFFICIENT_BUFFER; ++attempt) { // topology can change in between
        UINT32 pathCount = 0, modeCount = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
            return paths;
        pathInfo.resize(pathCount);
        modeInfo.resize(modeCount);
        result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, pathInfo.data(), &modeCount, modeInfo.data(), nullptr);
        pathInfo.resize(pathCount);
    }
    if (result != ERROR_SUCCESS)
        return paths; // callers fall back to the GDI name, which FindDisplay still matches via the alias
    for (const auto &path : pathInfo) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = path.sourceInfo.adapterId;
        source.header.id = path.sourceInfo.id;
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        target.header.size = sizeof(target);
        target.header.adapterId = path.targetInfo.adapterId;
        target.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) == ERROR_SUCCESS &&
            DisplayConfigGetDeviceInfo(&target.header) == ERROR_SUCCESS && target.monitorDevicePath[0])
            paths[source.viewGdiDeviceName].push_back(target.monitorDevicePath);
    }
    for (auto &[gdi, targets] : paths)
        std::sort(targets.begin(), targets.end());
    return paths;
}

} // namespace

std::vector<DisplayInfo> EnumerateDisplays()
{
    struct Context {
        std::map<std::wstring, std::vector<std::wstring>> paths;
        std::vector<DisplayInfo> displays;
    } context{MonitorDevicePaths(), {}};
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
            auto &ctx = *reinterpret_cast<Context *>(data);
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            if (!GetMonitorInfoW(monitor, &info))
                return TRUE;
            DisplayInfo display;
            display.monitor = monitor;
            const std::wstring gdi = std::wstring(L"gdi:") + info.szDevice;
            const auto path = ctx.paths.find(info.szDevice);
            if (path != ctx.paths.end())
                display.aliases = path->second;
            display.id = display.aliases.empty() ? gdi : display.aliases.front();
            display.aliases.push_back(gdi);
            display.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
            display.width = int(info.rcMonitor.right - info.rcMonitor.left);
            display.height = int(info.rcMonitor.bottom - info.rcMonitor.top);
            ctx.displays.push_back(std::move(display));
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&context));
    return context.displays;
}

std::wstring ResolveSessionDisplay(const std::vector<DisplayInfo> &displays, const std::wstring &configuredId,
                                   int legacyIndex)
{
    if (!configuredId.empty())
        return configuredId;
    if (legacyIndex >= 0)
        return legacyIndex < int(displays.size()) ? displays[size_t(legacyIndex)].id
                                                   : kLegacyIndexPrefix + std::to_wstring(legacyIndex);
    for (const auto &display : displays)
        if (display.primary)
            return display.id;
    return {};
}

HMONITOR FindDisplay(const std::vector<DisplayInfo> &displays, const std::wstring &id)
{
    if (id.empty() || IsUnresolvedLegacyDisplay(id))
        return nullptr;
    for (const auto &display : displays)
        if (display.id == id || std::find(display.aliases.begin(), display.aliases.end(), id) != display.aliases.end())
            return display.monitor;
    return nullptr;
}

} // namespace link
