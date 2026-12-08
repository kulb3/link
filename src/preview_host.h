// Link
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>

namespace link {

// Shared between the UI thread (owns the preview window) and the video thread (draws into it).
// The video thread only draws while `visible` is true; otherwise it releases its swap chain.
struct PreviewHost {
    std::atomic<HWND> window{nullptr};   // child window that hosts the preview swap chain
    std::atomic<bool> visible{false};    // window shown, not minimized, streaming live
    std::atomic<uint32_t> width{0};      // client size in physical pixels
    std::atomic<uint32_t> height{0};
    std::atomic<uint32_t> generation{0}; // bumped on show/resize to force a redraw
    // True while the video thread holds a swap chain on `window`. Shutdown clears `visible` and waits for this
    // to drop (pumping the window's messages) before the video thread is joined, so a Present or ResizeBuffers
    // in flight can never wait for the UI thread that is waiting for it.
    std::atomic<bool> attached{false};

    // Signature: set by the UI only while the Link window is hidden from the stream, streaming, and the window
    // is shown, not minimized, the foreground window and on the captured display. Blended only while true.
    std::atomic<bool> signature{false};
    std::atomic<HMONITOR> capturedMonitor{nullptr}; // published by the video thread
};

} // namespace link
