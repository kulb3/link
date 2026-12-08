// Link
#pragma once

#include <windows.h>

#include <string>

namespace link {

// Anti-aliased state icons drawn at run time: stopped = grey ring, live = red dot, problem = amber dot with "!".
HICON MakeStateIcon(int size, COLORREF color, bool ring, bool exclamation);

struct StateIcons {
    HICON stopped = nullptr, live = nullptr, problem = nullptr;
    void Create(int size);
    void Destroy();
};

std::wstring Widen(const std::string &utf8);

} // namespace link
