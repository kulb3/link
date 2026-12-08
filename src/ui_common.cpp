// Link
#include "ui_common.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace link {

HICON MakeStateIcon(int size, COLORREF color, bool ring, bool exclamation)
{
    BITMAPV5HEADER header{};
    header.bV5Size = sizeof(header);
    header.bV5Width = size;
    header.bV5Height = -size;
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5RedMask = 0x00FF0000;
    header.bV5GreenMask = 0x0000FF00;
    header.bV5BlueMask = 0x000000FF;
    header.bV5AlphaMask = 0xFF000000;
    void *bits = nullptr;
    HDC screen = GetDC(nullptr);
    HBITMAP colorBitmap = CreateDIBSection(screen, reinterpret_cast<BITMAPINFO *>(&header), DIB_RGB_COLORS, &bits,
                                           nullptr, 0);
    ReleaseDC(nullptr, screen);
    HBITMAP maskBitmap = CreateBitmap(size, size, 1, 1, nullptr);
    auto *pixels = static_cast<uint32_t *>(bits);
    const float center = size / 2.0f, radius = size * 0.42f, ringWidth = std::max(1.5f, size * 0.14f);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const float d = std::hypot(x + 0.5f - center, y + 0.5f - center);
            float alpha = std::clamp(radius + 0.5f - d, 0.0f, 1.0f);
            if (ring)
                alpha *= std::clamp(d - (radius - ringWidth) + 0.5f, 0.0f, 1.0f);
            float r = GetRValue(color) / 255.0f, g = GetGValue(color) / 255.0f, b = GetBValue(color) / 255.0f;
            if (exclamation) {
                const float px = x + 0.5f - center, py = y + 0.5f - center, half = size * 0.07f;
                const bool bar = std::fabs(px) <= half && py >= -radius * 0.6f && py <= radius * 0.15f;
                const bool dot = std::fabs(px) <= half && py >= radius * 0.32f && py <= radius * 0.55f;
                if (bar || dot)
                    r = g = b = 0.12f;
            }
            const auto channel = [&](float value) { return uint32_t(value * alpha * 255.0f + 0.5f); };
            pixels[y * size + x] = (uint32_t(alpha * 255.0f + 0.5f) << 24) | (channel(r) << 16) | (channel(g) << 8) |
                                   channel(b);
        }
    }
    ICONINFO info{TRUE, 0, 0, maskBitmap, colorBitmap};
    HICON icon = CreateIconIndirect(&info);
    DeleteObject(colorBitmap);
    DeleteObject(maskBitmap);
    return icon;
}

void StateIcons::Create(int size)
{
    stopped = MakeStateIcon(size, RGB(0xA1, 0xA1, 0xA9), true, false); // palette: secondary text
    live = MakeStateIcon(size, RGB(0xE5, 0x53, 0x4B), false, false);   // error red = live
    problem = MakeStateIcon(size, RGB(0xD9, 0xA9, 0x54), false, true); // warning amber
}

void StateIcons::Destroy()
{
    for (HICON *icon : {&stopped, &live, &problem}) {
        if (*icon)
            DestroyIcon(*icon);
        *icon = nullptr;
    }
}

std::wstring Widen(const std::string &utf8)
{
    const int size = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    std::wstring result(size_t(std::max(size, 1)) - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, result.data(), size);
    return result;
}

} // namespace link
