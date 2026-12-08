// Link
#pragma once

#include <unknwn.h>
#include <d3d11.h>

#include <atomic>
#include <memory>
#include <mutex>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

namespace link {

// What this Windows build and user permission allow for WGC.
struct WgcCapabilities {
    bool captureSupported = false;
    bool borderToggleApi = false;  // GraphicsCaptureSession.IsBorderRequired
    bool cursorToggleApi = false;  // GraphicsCaptureSession.IsCursorCaptureEnabled
    bool minIntervalApi = false;   // GraphicsCaptureSession.MinUpdateInterval
    int borderlessAccess = -1;     // AppCapabilityAccessStatus, -1 = not requested
    const char *borderlessAccessName = "not requested";

    bool BorderlessAllowed() const { return borderToggleApi && borderlessAccess == 4; }
};

// Queries API presence and requests Borderless access. Must be called on an MTA thread.
WgcCapabilities QueryWgcCapabilities();

// Monitor capture through Windows.Graphics.Capture only.
// Frames arrive on a free-threaded pool; only the newest frame is kept, with no copy.
// Start/Stop/Acquire belong to one owning thread (the video thread); the pool's callbacks run on their own
// threads and only ever touch a shared State they hold through a weak_ptr: a callback that runs while or
// after Stop finds the stopping flag (or nothing) and never reaches this object.
class WgcCapture {
public:
    struct Frame {
        ID3D11Texture2D *texture = nullptr; // owned by the capture, valid until the next Acquire
        int contentWidth = 0;
        int contentHeight = 0;
        bool fresh = false;
    };

    ~WgcCapture() { Stop(); }

    bool Start(ID3D11Device *device, HMONITOR monitor, const WgcCapabilities &caps, bool cursor,
               int64_t minUpdateInterval100ns);
    void Stop();

    // Releases the previously held frame and takes the newest arrived one, if any.
    // The caller must have finished GPU work on the previous texture.
    Frame Acquire();

    bool ItemClosed() const { return state_ && state_->itemClosed.load(); }
    uint64_t Arrivals() const { return arrivalsBefore_ + (state_ ? state_->arrivals.load() : 0); }
    uint64_t PoolRecreates() const { return recreatesBefore_ + (state_ ? state_->recreates.load() : 0); }

private:
    struct State {
        std::mutex mutex;
        bool stopping = false; // set by Stop under `mutex` before the session and pool are closed
        winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice device{nullptr};
        winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame pending{nullptr};
        winrt::Windows::Graphics::SizeInt32 poolSize{};
        std::atomic<bool> itemClosed{false};
        std::atomic<uint64_t> arrivals{0};
        std::atomic<uint64_t> recreates{0};
    };
    static void OnFrameArrived(const std::shared_ptr<State> &state,
                               winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool const &pool);

    std::shared_ptr<State> state_;
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item_{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool pool_{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session_{nullptr};
    winrt::event_token arrivedToken_{};
    winrt::event_token closedToken_{};

    // Owner thread only.
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame held_{nullptr};
    winrt::com_ptr<ID3D11Texture2D> heldTexture_;
    winrt::Windows::Graphics::SizeInt32 heldSize_{};
    uint64_t arrivalsBefore_ = 0, recreatesBefore_ = 0; // totals of earlier captures of this object
    bool startErrorLogged_ = false;                     // "start failed" once per distinct HRESULT
    int32_t loggedStartError_ = 0;
};

} // namespace link
