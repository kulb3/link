// Link
#pragma once

#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <share.h>
#include <string>

namespace link {

inline int64_t QpcFrequency()
{
    static const int64_t frequency = [] {
        LARGE_INTEGER value;
        QueryPerformanceFrequency(&value);
        return value.QuadPart;
    }();
    return frequency;
}

inline int64_t QpcNow()
{
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

// QPC ticks -> 100 ns units, the same unit WASAPI uses for u64QPCPosition.
inline int64_t QpcTo100ns(int64_t qpc)
{
    const int64_t f = QpcFrequency();
    return (qpc / f) * 10'000'000 + ((qpc % f) * 10'000'000) / f;
}

inline double QpcToMs(int64_t ticks) { return double(ticks) * 1000.0 / double(QpcFrequency()); }

struct LogState {
    std::mutex mutex;
    FILE *file = nullptr;
    std::string profile; // the user's profile folder (UTF-8), masked in every line
};

// Replaces every occurrence of `profile` (case-insensitive) with %USERPROFILE%, so log lines carry no
// Windows account name. Pure, for the selftest.
inline std::string MaskUserProfile(std::string text, const std::string &profile)
{
    if (profile.size() < 4)
        return text;
    auto lower = [](std::string value) {
        for (auto &c : value)
            if (c >= 'A' && c <= 'Z')
                c = char(c - 'A' + 'a');
        return value;
    };
    const std::string needle = lower(profile);
    std::string haystack = lower(text);
    for (size_t at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at)) {
        text.replace(at, needle.size(), "%USERPROFILE%");
        haystack.replace(at, needle.size(), "%userprofile%");
        at += 13;
    }
    return text;
}

inline LogState &GetLogState()
{
    static LogState state;
    return state;
}

inline void LogOpen(const std::wstring &path)
{
    auto &state = GetLogState();
    std::lock_guard lock(state.mutex);
    state.file = _wfsopen(path.c_str(), L"w", _SH_DENYWR); // readable while running
    wchar_t profile[MAX_PATH] = {};
    const DWORD length = GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
    if (length > 0 && length < MAX_PATH) {
        const int size = WideCharToMultiByte(CP_UTF8, 0, profile, int(length), nullptr, 0, nullptr, nullptr);
        state.profile.resize(size_t(size));
        WideCharToMultiByte(CP_UTF8, 0, profile, int(length), state.profile.data(), size, nullptr, nullptr);
    }
}

inline void LogClose()
{
    auto &state = GetLogState();
    std::lock_guard lock(state.mutex);
    if (state.file) {
        fclose(state.file);
        state.file = nullptr;
    }
}

inline void Logf(const char *format, ...)
{
    char message[2048];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);

    SYSTEMTIME now;
    GetLocalTime(&now);
    char line[2200];
    snprintf(line, sizeof(line), "%02u:%02u:%02u.%03u %s\n", now.wHour, now.wMinute, now.wSecond,
             now.wMilliseconds, message);

    auto &state = GetLogState();
    std::lock_guard lock(state.mutex);
    const std::string masked = MaskUserProfile(line, state.profile);
    fputs(masked.c_str(), stdout);
    fflush(stdout);
    if (state.file) {
        fputs(masked.c_str(), state.file);
        fflush(state.file);
    }
}

// Waits on an absolute QPC deadline using a high-resolution waitable timer. Without one (both creations
// failed; `useWaitableTimer = false` in tests) it falls back to a plain timed wait on `stop`: coarser,
// never a busy spin.
class PreciseTimer {
public:
    explicit PreciseTimer(bool useWaitableTimer = true)
    {
        if (!useWaitableTimer)
            return;
        handle_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!handle_)
            handle_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
    ~PreciseTimer()
    {
        if (handle_)
            CloseHandle(handle_);
    }
    PreciseTimer(const PreciseTimer &) = delete;
    PreciseTimer &operator=(const PreciseTimer &) = delete;

    // Returns false when `stop` became signalled.
    bool WaitUntil(int64_t deadlineQpc, HANDLE stop)
    {
        const int64_t remaining = deadlineQpc - QpcNow();
        if (remaining <= 0)
            return WaitForSingleObject(stop, 0) != WAIT_OBJECT_0;
        if (!handle_) { // no waitable timer: sleep on the stop event for the remaining time, rounded up
            const int64_t ms = (remaining * 1000 + QpcFrequency() - 1) / QpcFrequency();
            return WaitForSingleObject(stop, DWORD(std::clamp<int64_t>(ms, 1, 1000))) != WAIT_OBJECT_0;
        }
        LARGE_INTEGER due;
        due.QuadPart = -std::max<int64_t>(1, remaining * 10'000'000 / QpcFrequency());
        SetWaitableTimerEx(handle_, &due, 0, nullptr, nullptr, nullptr, 0);
        HANDLE handles[2] = {stop, handle_};
        return WaitForMultipleObjects(2, handles, FALSE, INFINITE) != WAIT_OBJECT_0;
    }

private:
    HANDLE handle_ = nullptr;
};

} // namespace link
