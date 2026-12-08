// Link
#pragma once

#include "ndi_sender.h"
#include "preview_host.h"
#include "wgc_capture.h"

#include <d3d11.h>
#include <dxgi1_2.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace link {

struct VideoConfig {
    int width = 1920;
    int height = 1080;
    int fpsNum = 90;
    int fpsDen = 1;
    bool stretch = false;      // false = keep aspect ratio (black bars), true = fill
    std::wstring displayId;    // selected display (DisplayInfo::id); empty: monitorIndex, else the main display
    int monitorIndex = -1;     // legacy index (settings from 0.4.1 and earlier, CLI harness); -1 = main display
    bool cursor = true;
    // WGC MinUpdateInterval. Internal: -1 = chosen automatically from the output frame rate
    // (CaptureIntervalFor). Windows' own default (16 ms) caps delivery at ~60 frames/s. 0 = Windows default.
    int64_t minUpdateInterval100ns = -1;
};

// WGC capture cadence for an output frame rate: about half the output frame period, so nearly every
// output frame is fresh without asking DWM for more frames than needed (see docs/WGC-CADENCE.md;
// 5.5 ms was validated for 90 fps: ~161 deliveries/s, 99% fresh output frames).
int64_t CaptureIntervalFor(int fpsNum, int fpsDen);

// The live signature plate for an output height, in output pixels, from the same DirectWrite layout that
// VideoPipeline draws (bottom-left: x = left, y = output height - margin - height). ok is false when
// DirectWrite is unavailable. Used by the UI self-test to check that the plate fits at every output size.
struct SignaturePlate {
    bool ok = false;
    float width = 0, height = 0, left = 0, margin = 0;
};
SignaturePlate MeasureSignature(int outputHeight);
bool RenderSignatureBmp(int outputHeight, const std::wstring &path); // development check (link-proto --signature-bmp)

// Why a live video source is not sending the captured display (the stream carries black meanwhile).
enum class VideoProblem {
    None,
    DisplayUnavailable, // the selected display is not attached (A2)
    CaptureUnavailable, // the display is attached but Windows capture does not start; retried
    DeviceLost,         // the graphics device was removed or reset (driver update, TDR); being rebuilt
};

// Paced render thread: newest WGC frame -> fit/scale/UYVY on the GPU -> readback -> NDI.
// Optionally draws the sent frame into a preview window while that window is visible.
// The captured display is chosen once per Start and never replaced by another display: while it is not
// attached the stream sends black and capture retries that same display.
class VideoPipeline {
public:
    ~VideoPipeline() { Stop(); }

    bool Start(const VideoConfig &config, const WgcCapabilities &caps, NdiSender *ndi,
               PreviewHost *preview = nullptr);
    void Stop();
    VideoProblem Problem() const { return VideoProblem(problem_.load()); }

    void LogInterval(double seconds);
    void LogSummary(double seconds);

private:
    struct Stats {
        uint64_t ticks = 0, rendered = 0, repeated = 0, black = 0, skipped = 0, late2ms = 0;
        double latenessSum = 0, latenessMax = 0;
        double gpuWaitSum = 0, gpuWaitMax = 0;
        double workSum = 0, workMax = 0;
        double sendSum = 0, sendMax = 0; // NDI send_video_async call duration
        uint64_t sendSlow = 0;           // calls blocking > 5 ms
        uint64_t previewFrames = 0;
    };
    enum class TickResult { Ok, DeviceLost };

    void Run();
    void SelectDisplay(); // monitor_ = the session's display if attached, else nullptr
    void UpdateProblem(); // from monitor_ and captureRunning_ (logged when it changes)
    void SetProblem(VideoProblem problem);
    bool InitGraphics();
    void ReleaseGraphics();
    TickResult Tick(int64_t tickQpc);
    ID3D11ShaderResourceView *SourceView(ID3D11Texture2D *texture);
    double Send(int bufferIndex, int64_t tickQpc); // returns send-call duration in ms
    void Record(double gpuWaitMs, double workMs, double sendMs, bool rendered, bool repeated, bool black);
    void LogStats(const char *label, const Stats &stats, double seconds, uint64_t arrivals);
    bool UpdatePreview(bool freshFrame); // false only when the device was lost
    void ReleasePreview();
    bool CreateSignature();
    float SignatureOpacity(int64_t tickQpc);

    VideoConfig config_;
    WgcCapabilities caps_;
    NdiSender *ndi_ = nullptr;
    PreviewHost *preview_ = nullptr;
    HANDLE stop_ = nullptr;
    HANDLE ready_ = nullptr;
    bool startOk_ = false;
    std::thread thread_;

    HMONITOR monitor_ = nullptr;
    std::wstring sessionDisplay_; // identity chosen at Start (ResolveSessionDisplay); kept for the session
    bool displayResolved_ = false;
    std::atomic<int> problem_{int(VideoProblem::None)};
    winrt::com_ptr<ID3D11Device> device_;
    winrt::com_ptr<ID3D11DeviceContext> context_;
    winrt::com_ptr<ID3D11VertexShader> vertexShader_;
    winrt::com_ptr<ID3D11PixelShader> pixelShader_;
    winrt::com_ptr<ID3D11Buffer> params_;
    winrt::com_ptr<ID3D11Texture2D> target_;
    winrt::com_ptr<ID3D11RenderTargetView> targetView_;
    winrt::com_ptr<ID3D11ShaderResourceView> targetShaderView_; // the sent UYVY frame, read by the preview
    winrt::com_ptr<ID3D11Texture2D> staging_;
    winrt::com_ptr<ID3D11Texture2D> copyTexture_;
    winrt::com_ptr<ID3D11ShaderResourceView> copyView_;
    struct CachedView {
        ID3D11Texture2D *texture;
        winrt::com_ptr<ID3D11ShaderResourceView> view;
    };
    std::vector<CachedView> views_;
    UINT viewWidth_ = 0, viewHeight_ = 0;
    bool loggedSourcePath_ = false;

    // Preview (only while the window is visible)
    winrt::com_ptr<ID3D11PixelShader> previewShader_;
    winrt::com_ptr<ID3D11Buffer> previewParams_;
    winrt::com_ptr<IDXGISwapChain1> swapChain_;
    winrt::com_ptr<ID3D11RenderTargetView> previewView_;
    HWND previewWindow_ = nullptr;
    UINT previewWidth_ = 0, previewHeight_ = 0;
    uint32_t previewGeneration_ = 0;
    int64_t lastPreviewQpc_ = 0;
    bool previewOccluded_ = false;
    int64_t nextOcclusionTestQpc_ = 0;

    // Signature (created once per device; blended only while PreviewHost::signature is true)
    winrt::com_ptr<ID3D11Texture2D> signatureTexture_;
    winrt::com_ptr<ID3D11ShaderResourceView> signatureView_;
    float signatureRect_[4] = {};
    bool signatureWanted_ = false;
    int64_t signatureSinceQpc_ = 0;
    float lastSignatureOpacity_ = 0;

    WgcCapture capture_;
    bool captureRunning_ = false;
    int64_t captureRetryAt_ = 0;
    int64_t nextDeviceCheck_ = 0; // resend path: device-removed check about once a second

    std::vector<uint8_t> buffers_[2];
    int ndiHeld_ = -1; // buffer index NDI currently owns (async send)
    bool lastHadSource_ = false;
    int lastWidth_ = 0, lastHeight_ = 0;

    std::mutex statsMutex_;
    Stats interval_, total_;
    uint64_t lastArrivals_ = 0;
    uint64_t deviceResets_ = 0, captureRestarts_ = 0;
    int sourceWidth_ = 0, sourceHeight_ = 0;
    float rect_[4] = {};
};

} // namespace link
