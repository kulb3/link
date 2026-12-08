// Link
#include "wgc_capture.h"

#include "common.h"

#include <dxgi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>

namespace link {

using winrt::Windows::Graphics::SizeInt32;
using winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame;
using winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool;
using winrt::Windows::Graphics::Capture::GraphicsCaptureAccess;
using winrt::Windows::Graphics::Capture::GraphicsCaptureAccessKind;
using winrt::Windows::Graphics::Capture::GraphicsCaptureItem;
using winrt::Windows::Graphics::Capture::GraphicsCaptureSession;
using winrt::Windows::Graphics::DirectX::DirectXPixelFormat;
using winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice;

namespace {

// One buffer held for rendering, one newest pending, one free for the next arrival.
constexpr int32_t kPoolBuffers = 3;
constexpr DirectXPixelFormat kPixelFormat = DirectXPixelFormat::B8G8R8A8UIntNormalized;

const char *AccessName(int status)
{
    switch (status) {
    case 0: return "DeniedBySystem";
    case 1: return "NotDeclaredByApp";
    case 2: return "DeniedByUser";
    case 3: return "UserPromptRequired";
    case 4: return "Allowed";
    default: return "unknown";
    }
}

} // namespace

WgcCapabilities QueryWgcCapabilities()
{
    WgcCapabilities caps;
    // API presence cannot change while the process runs: query it once.
    static const WgcCapabilities apis = [] {
        WgcCapabilities result;
        using winrt::Windows::Foundation::Metadata::ApiInformation;
        const wchar_t *session = L"Windows.Graphics.Capture.GraphicsCaptureSession";
        try {
            result.captureSupported = GraphicsCaptureSession::IsSupported();
            result.borderToggleApi = ApiInformation::IsPropertyPresent(session, L"IsBorderRequired");
            result.cursorToggleApi = ApiInformation::IsPropertyPresent(session, L"IsCursorCaptureEnabled");
            result.minIntervalApi = ApiInformation::IsPropertyPresent(session, L"MinUpdateInterval");
        } catch (winrt::hresult_error const &e) {
            Logf("WGC: capability query failed 0x%08X: %ls", uint32_t(e.code().value), e.message().c_str());
            result = WgcCapabilities{};
        }
        return result;
    }();
    caps = apis;
    // The border-free permission can change at any time: request it on every call.
    if (caps.borderToggleApi) {
        try {
            const auto status = GraphicsCaptureAccess::RequestAccessAsync(GraphicsCaptureAccessKind::Borderless).get();
            caps.borderlessAccess = int(status);
            caps.borderlessAccessName = AccessName(caps.borderlessAccess);
        } catch (winrt::hresult_error const &e) {
            Logf("WGC: RequestAccessAsync(Borderless) failed 0x%08X: %ls", uint32_t(e.code().value),
                 e.message().c_str());
            caps.borderlessAccessName = "request failed";
        }
    }
    return caps;
}

bool WgcCapture::Start(ID3D11Device *device, HMONITOR monitor, const WgcCapabilities &caps, bool cursor,
                       int64_t minUpdateInterval100ns)
{
    Stop(); // never two captures on one object
    auto state = std::make_shared<State>();
    try {
        winrt::com_ptr<IDXGIDevice> dxgiDevice;
        winrt::check_hresult(device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put())));
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(
            dxgiDevice.get(), reinterpret_cast<::IInspectable **>(winrt::put_abi(state->device))));

        auto interop = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::check_hresult(
            interop->CreateForMonitor(monitor, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item_)));

        state->poolSize = item_.Size();
        pool_ = Direct3D11CaptureFramePool::CreateFreeThreaded(state->device, kPixelFormat, kPoolBuffers, state->poolSize);
        session_ = pool_.CreateCaptureSession(item_);

        // Only reached when borderless access was granted; the caller refuses otherwise.
        session_.IsBorderRequired(false);
        if (caps.cursorToggleApi)
            session_.IsCursorCaptureEnabled(cursor);
        double defaultIntervalMs = -1, effectiveIntervalMs = -1;
        if (caps.minIntervalApi) {
            defaultIntervalMs = session_.MinUpdateInterval().count() / 10000.0;
            if (minUpdateInterval100ns > 0)
                session_.MinUpdateInterval(winrt::Windows::Foundation::TimeSpan{minUpdateInterval100ns});
            effectiveIntervalMs = session_.MinUpdateInterval().count() / 10000.0;
        }
        Logf("WGC: MinUpdateInterval default %.3f ms, requested %s, effective %.3f ms", defaultIntervalMs,
             minUpdateInterval100ns > 0 ? "override" : "none", effectiveIntervalMs);

        // The handlers hold the state weakly: nothing in them refers to this object.
        state_ = state;
        std::weak_ptr<State> weak = state;
        arrivedToken_ = pool_.FrameArrived([weak](Direct3D11CaptureFramePool const &pool, winrt::Windows::Foundation::IInspectable const &) {
            if (const std::shared_ptr<State> live = weak.lock())
                OnFrameArrived(live, pool);
        });
        closedToken_ = item_.Closed([weak](auto &&, auto &&) {
            if (const std::shared_ptr<State> live = weak.lock())
                live->itemClosed = true;
        });
        session_.StartCapture();
        Logf("WGC: capturing monitor %dx%d (border required: %s, cursor: %s, min interval: %.2f ms)",
             state->poolSize.Width, state->poolSize.Height, session_.IsBorderRequired() ? "yes" : "no",
             cursor ? "on" : "off", minUpdateInterval100ns / 10000.0);
        startErrorLogged_ = false;
        return true;
    } catch (winrt::hresult_error const &e) {
        // A display that keeps refusing capture is retried every two seconds; the same failure is logged once.
        if (!startErrorLogged_ || e.code().value != loggedStartError_) {
            Logf("WGC: start failed 0x%08X: %ls (retrying; identical failures are not logged again)",
                 uint32_t(e.code().value), e.message().c_str());
            startErrorLogged_ = true;
            loggedStartError_ = e.code().value;
        }
        state_ = state; // so Stop releases what was created
        Stop();
        return false;
    }
}

void WgcCapture::Stop()
{
    if (state_) {
        std::lock_guard lock(state_->mutex);
        state_->stopping = true; // from here on a callback does nothing; one in flight finishes under the lock first
    }
    try {
        if (pool_ && arrivedToken_.value)
            pool_.FrameArrived(arrivedToken_);
        if (item_ && closedToken_.value)
            item_.Closed(closedToken_);
        if (session_)
            session_.Close();
        if (pool_)
            pool_.Close();
    } catch (winrt::hresult_error const &e) {
        Logf("WGC: stop 0x%08X: %ls", uint32_t(e.code().value), e.message().c_str());
    }
    arrivedToken_ = {};
    closedToken_ = {};

    if (held_)
        held_.Close();
    held_ = nullptr;
    heldTexture_ = nullptr;
    if (state_) {
        std::lock_guard lock(state_->mutex);
        if (state_->pending)
            state_->pending.Close();
        state_->pending = nullptr;
        state_->device = nullptr;
        arrivalsBefore_ += state_->arrivals.load();
        recreatesBefore_ += state_->recreates.load();
    }
    state_ = nullptr; // a callback still holding its copy releases the state when it returns
    session_ = nullptr;
    pool_ = nullptr;
    item_ = nullptr;
}

void WgcCapture::OnFrameArrived(const std::shared_ptr<State> &state, Direct3D11CaptureFramePool const &pool)
{
    try {
        std::lock_guard lock(state->mutex);
        if (state->stopping)
            return;
        while (auto frame = pool.TryGetNextFrame()) {
            state->arrivals++;
            if (state->pending)
                state->pending.Close(); // return the superseded buffer to the pool immediately
            state->pending = frame;

            const SizeInt32 size = frame.ContentSize();
            if (size.Width > 0 && size.Height > 0 &&
                (size.Width != state->poolSize.Width || size.Height != state->poolSize.Height)) {
                state->poolSize = size;
                pool.Recreate(state->device, kPixelFormat, kPoolBuffers, size);
                state->recreates++;
            }
        }
    } catch (winrt::hresult_error const &e) {
        Logf("WGC: frame arrival 0x%08X: %ls", uint32_t(e.code().value), e.message().c_str());
    }
}

WgcCapture::Frame WgcCapture::Acquire()
{
    Frame result;
    if (!state_)
        return result;
    Direct3D11CaptureFrame next{nullptr};
    {
        std::lock_guard lock(state_->mutex);
        next = state_->pending;
        state_->pending = nullptr;
    }
    if (next) {
        if (held_)
            held_.Close();
        held_ = next;
        heldTexture_ = nullptr;
        try {
            auto access = held_.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(heldTexture_.put())));
            heldSize_ = held_.ContentSize();
            result.fresh = true;
        } catch (winrt::hresult_error const &e) {
            Logf("WGC: surface access 0x%08X", uint32_t(e.code().value));
            heldTexture_ = nullptr;
        }
    }
    result.texture = heldTexture_.get();
    result.contentWidth = heldSize_.Width;
    result.contentHeight = heldSize_.Height;
    return result;
}

} // namespace link
