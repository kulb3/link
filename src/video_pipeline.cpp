// Link
#include "video_pipeline.h"

#include "common.h"
#include "display_identity.h"

#include <avrt.h>
#include <d2d1_1.h>
#include <d3d11_4.h>
#include <dwrite.h>
#include <dxgi1_2.h>

#include <cmath>
#include <cstring>

#include "ps_main.h"
#include "ps_preview.h"
#include "vs_main.h"

namespace link {

namespace {

struct alignas(16) ShaderParams {
    float sourceSize[2];
    float outputSize[2];
    float targetRect[4];
    float hasSource;
    float padding[3];
    float signatureRect[4];
    float signatureOpacity;
    float padding2[3];
};
static_assert(sizeof(ShaderParams) == 80);

// The live signature: "Link ▌ @kulb_" (the white accent bar between the words).
constexpr wchar_t kSignatureBrand[] = L"Link";
constexpr wchar_t kSignatureSite[] = L"@kulb_";
constexpr double kSignatureFadeInMs = 180.0;

struct alignas(16) PreviewParams {
    float outputSize[2];
    float viewOrigin[2];
    float viewSize[2];
    float padding[2];
};
static_assert(sizeof(PreviewParams) == 32);

constexpr float kPreviewBackground[4] = {0.047f, 0.047f, 0.055f, 1.0f};
constexpr int kPreviewFps = 30;

// Picture rectangle inside the output: fill, or keep aspect ratio centred with black bars.
void ComputeTargetRect(int sourceWidth, int sourceHeight, int outputWidth, int outputHeight, bool stretch, float rect[4])
{
    if (stretch || sourceWidth <= 0 || sourceHeight <= 0) {
        rect[0] = 0;
        rect[1] = 0;
        rect[2] = float(outputWidth);
        rect[3] = float(outputHeight);
        return;
    }
    const double scale = std::min(double(outputWidth) / sourceWidth, double(outputHeight) / sourceHeight);
    // Even horizontal offset keeps chroma pairs of the bars clean.
    const double x0 = std::floor((outputWidth - sourceWidth * scale) / 4.0) * 2.0;
    const double y0 = std::floor((outputHeight - sourceHeight * scale) / 2.0);
    rect[0] = float(x0);
    rect[1] = float(y0);
    rect[2] = float(outputWidth - x0);
    rect[3] = float(outputHeight - y0);
}

} // namespace

int64_t CaptureIntervalFor(int fpsNum, int fpsDen)
{
    const double fps = double(fpsNum) / std::max(1, fpsDen);
    if (std::fabs(fps - 60.0) < 0.5)
        return 83'000; // 8.3 ms
    if (std::fabs(fps - 90.0) < 0.5)
        return 55'000; // 5.5 ms (validated)
    if (std::fabs(fps - 120.0) < 0.5)
        return 42'000; // 4.2 ms
    return std::clamp(int64_t(5'000'000.0 / fps), int64_t(40'000), int64_t(160'000)); // half a frame period
}

bool VideoPipeline::Start(const VideoConfig &config, const WgcCapabilities &caps, NdiSender *ndi, PreviewHost *preview)
{
    config_ = config;
    if (config_.minUpdateInterval100ns < 0) {
        config_.minUpdateInterval100ns = CaptureIntervalFor(config_.fpsNum, config_.fpsDen);
        Logf("Capture cadence: %.1f ms for %g fps output (automatic)", config_.minUpdateInterval100ns / 10000.0,
             double(config_.fpsNum) / config_.fpsDen);
    }
    caps_ = caps;
    ndi_ = ndi;
    preview_ = preview;
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    thread_ = std::thread([this] { Run(); });
    WaitForSingleObject(ready_, INFINITE);
    if (!startOk_) {
        Stop();
        return false;
    }
    return true;
}

void VideoPipeline::Stop()
{
    if (thread_.joinable()) {
        SetEvent(stop_);
        thread_.join();
    }
    if (stop_) {
        CloseHandle(stop_);
        stop_ = nullptr;
    }
    if (ready_) {
        CloseHandle(ready_);
        ready_ = nullptr;
    }
}

void VideoPipeline::SelectDisplay()
{
    const std::vector<DisplayInfo> displays = EnumerateDisplays();
    // Resolved again only while it names no display yet: nothing attached at Start, or a legacy index that
    // named no attached display (it may appear later). Once it names a display, it is kept for the session.
    if (!displayResolved_ || sessionDisplay_.empty() || IsUnresolvedLegacyDisplay(sessionDisplay_)) {
        sessionDisplay_ = ResolveSessionDisplay(displays, config_.displayId, config_.monitorIndex);
        displayResolved_ = true;
    }
    monitor_ = FindDisplay(displays, sessionDisplay_);
}

void VideoPipeline::SetProblem(VideoProblem problem)
{
    if (int(problem) == problem_.exchange(int(problem)))
        return;
    switch (problem) {
    case VideoProblem::None: Logf("Video: capturing the selected display"); break;
    case VideoProblem::DisplayUnavailable:
        Logf("Video: selected display is not attached; sending black and retrying the same display"); break;
    case VideoProblem::CaptureUnavailable: Logf("Video: screen capture did not start; sending black and retrying"); break;
    case VideoProblem::DeviceLost: Logf("Video: graphics device lost; no video until it is rebuilt"); break;
    }
}

void VideoPipeline::UpdateProblem()
{
    SetProblem(!monitor_ ? VideoProblem::DisplayUnavailable
               : captureRunning_ ? VideoProblem::None
                                 : VideoProblem::CaptureUnavailable);
}

bool VideoPipeline::InitGraphics()
{
    // Every failure path leaves nothing half-built behind. After a device loss this runs once a second until it
    // succeeds; a leftover device, context or texture from a failed attempt would otherwise leak on every retry.
    struct Rollback {
        VideoPipeline *self;
        bool ok = false;
        ~Rollback()
        {
            if (!ok)
                self->ReleaseGraphics();
        }
    } rollback{this};
    SelectDisplay();

    // Create the device on the adapter that drives the captured monitor.
    winrt::com_ptr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())))) {
        Logf("D3D11: CreateDXGIFactory1 failed");
        return false;
    }
    winrt::com_ptr<IDXGIAdapter1> chosen;
    for (UINT a = 0; !chosen; ++a) {
        winrt::com_ptr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, adapter.put()) == DXGI_ERROR_NOT_FOUND)
            break;
        for (UINT o = 0;; ++o) {
            winrt::com_ptr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, output.put()) == DXGI_ERROR_NOT_FOUND)
                break;
            DXGI_OUTPUT_DESC desc;
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor_) {
                chosen = adapter;
                break;
            }
        }
    }

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL level{};
    HRESULT hr = D3D11CreateDevice(chosen.get(), chosen ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, UINT(std::size(levels)),
                                   D3D11_SDK_VERSION, device_.put(), &level, context_.put());
    if (FAILED(hr)) {
        Logf("D3D11: device creation failed 0x%08X", uint32_t(hr));
        return false;
    }
    if (chosen) {
        DXGI_ADAPTER_DESC1 desc;
        chosen->GetDesc1(&desc);
        Logf("D3D11: device on '%ls' (feature level %x)", desc.Description, unsigned(level));
    }
    // The free-threaded WGC frame pool touches the device from its own thread.
    if (auto multithread = context_.try_as<ID3D11Multithread>())
        multithread->SetMultithreadProtected(TRUE);

    const UINT texelWidth = UINT(config_.width / 2);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = texelWidth;
    desc.Height = UINT(config_.height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, target_.put())) ||
        FAILED(device_->CreateRenderTargetView(target_.get(), nullptr, targetView_.put())) ||
        FAILED(device_->CreateShaderResourceView(target_.get(), nullptr, targetShaderView_.put()))) {
        Logf("D3D11: render target creation failed");
        return false;
    }
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, staging_.put()))) {
        Logf("D3D11: staging texture creation failed");
        return false;
    }
    D3D11_BUFFER_DESC bufferDesc{};
    bufferDesc.ByteWidth = sizeof(ShaderParams);
    bufferDesc.Usage = D3D11_USAGE_DEFAULT;
    bufferDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(device_->CreateBuffer(&bufferDesc, nullptr, params_.put())) ||
        FAILED(device_->CreateVertexShader(g_vs_main, sizeof(g_vs_main), nullptr, vertexShader_.put())) ||
        FAILED(device_->CreatePixelShader(g_ps_main, sizeof(g_ps_main), nullptr, pixelShader_.put()))) {
        Logf("D3D11: shader/constant buffer creation failed");
        return false;
    }
    bufferDesc.ByteWidth = sizeof(PreviewParams);
    if (FAILED(device_->CreateBuffer(&bufferDesc, nullptr, previewParams_.put())) ||
        FAILED(device_->CreatePixelShader(g_ps_preview, sizeof(g_ps_preview), nullptr, previewShader_.put()))) {
        Logf("D3D11: preview shader creation failed");
        return false;
    }

    // "Link ▌ @kulb_" (the white accent bar between the words) signature: part of every session with a UI. Blended only while PreviewHost::signature
    // is set: the Link window is hidden from the stream and is the active window on the captured display.
    if (preview_ && !CreateSignature())
        Logf("Signature: could not be created; continuing without it");

    for (auto &buffer : buffers_)
        buffer.assign(size_t(config_.width) * 2 * size_t(config_.height), 0);

    captureRunning_ =
        monitor_ && capture_.Start(device_.get(), monitor_, caps_, config_.cursor, config_.minUpdateInterval100ns);
    captureRetryAt_ = QpcNow() + 2 * QpcFrequency();
    if (preview_)
        preview_->capturedMonitor = monitor_; // the UI shows the signature only for this display
    UpdateProblem();
    rollback.ok = true;
    return true;
}

namespace {

// The plate's layout for an output height: shared by CreateSignature (which draws it) and MeasureSignature
// (which the UI self-test checks at 720p to 2160p). Every size scales with the output height.
struct SignatureLayout {
    struct Run {
        const wchar_t *text;
        DWRITE_FONT_WEIGHT weight;
        float alpha;
        winrt::com_ptr<IDWriteTextLayout> layout;
        float width = 0;
    } runs[2] = {{kSignatureBrand, DWRITE_FONT_WEIGHT_SEMI_BOLD, 0.96f},
                 {kSignatureSite, DWRITE_FONT_WEIGHT_NORMAL, 0.88f}};
    float height = 0, fontSize = 0, accentX = 0, accentWidth = 0, padLeft = 0, gap = 0, width = 0;
};

bool LayoutSignature(int outputHeight, SignatureLayout &out)
{
    out.height = std::max(24.0f, std::round(outputHeight * 52.0f / 1080.0f));
    out.fontSize = std::round(out.height * 0.40f);
    winrt::com_ptr<IDWriteFactory> dwrite;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<::IUnknown **>(dwrite.put()))))
        return false;
    for (auto &run : out.runs) {
        winrt::com_ptr<IDWriteTextFormat> format;
        if (FAILED(dwrite->CreateTextFormat(L"Segoe UI Variable Display", nullptr, run.weight, DWRITE_FONT_STYLE_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL, out.fontSize, L"en-us", format.put())) ||
            FAILED(dwrite->CreateTextLayout(run.text, UINT32(wcslen(run.text)), format.get(), 4096.0f, out.height,
                                            run.layout.put())))
            return false;
        run.layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DWRITE_TEXT_METRICS metrics{};
        run.layout->GetMetrics(&metrics);
        run.width = metrics.widthIncludingTrailingWhitespace;
    }
    // "Link", the white accent bar, "@kulb_": equal gaps around the bar, equal padding left and right.
    out.accentWidth = std::max(2.0f, std::round(out.height * 0.06f));
    out.gap = std::round(out.fontSize * 0.55f);
    const float pad = std::round(out.height * 0.46f);
    const float content = out.runs[0].width + out.gap + out.accentWidth + out.gap + out.runs[1].width;
    out.width = std::ceil((content + 2 * pad) / 2.0f) * 2.0f; // even width keeps UYVY chroma pairs aligned
    out.padLeft = (out.width - content) / 2.0f;               // the even-width rounding is split evenly
    out.accentX = std::round(out.padLeft + out.runs[0].width + out.gap);
    return true;
}

// Draws the plate into a target of exactly layout.width x layout.height (transparent outside the plate).
void DrawSignature(ID2D1DeviceContext *dc, const SignatureLayout &layout)
{
    const float height = layout.height, width = layout.width;
    winrt::com_ptr<ID2D1SolidColorBrush> brush;
    dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0), brush.put());
    const float radius = std::round(height * 0.18f);
    const D2D1_ROUNDED_RECT plate{D2D1::RectF(0, 0, width, height), radius, radius};
    brush->SetColor(D2D1::ColorF(0.043f, 0.043f, 0.055f, 0.80f));
    dc->FillRoundedRectangle(plate, brush.get());
    brush->SetColor(D2D1::ColorF(1, 1, 1, 0.08f));
    dc->DrawRoundedRectangle(D2D1_ROUNDED_RECT{D2D1::RectF(0.5f, 0.5f, width - 0.5f, height - 0.5f), radius, radius},
                             brush.get(), 1.0f);
    brush->SetColor(D2D1::ColorF(1, 1, 1, layout.runs[0].alpha));
    dc->DrawTextLayout(D2D1::Point2F(layout.padLeft, 0), layout.runs[0].layout.get(), brush.get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
    brush->SetColor(D2D1::ColorF(1, 1, 1, 0.70f)); // the accent bar: neutral white at 70 %
    const float accentTop = std::round(height * 0.28f), accentWidth = layout.accentWidth;
    dc->FillRoundedRectangle(D2D1_ROUNDED_RECT{D2D1::RectF(layout.accentX, accentTop, layout.accentX + accentWidth, height - accentTop),
                                               accentWidth / 2, accentWidth / 2},
                             brush.get());
    brush->SetColor(D2D1::ColorF(1, 1, 1, layout.runs[1].alpha));
    dc->DrawTextLayout(D2D1::Point2F(layout.accentX + accentWidth + layout.gap, 0), layout.runs[1].layout.get(), brush.get(),
                       D2D1_DRAW_TEXT_OPTIONS_NONE);
}

} // namespace

// Development check: draws the plate for an output height with the same code as the live path, over a flat
// grey backdrop (24 px around it), and writes a 32-bit BMP. link-proto --signature-bmp uses it.
bool RenderSignatureBmp(int outputHeight, const std::wstring &path)
{
    SignatureLayout layout;
    if (!LayoutSignature(outputHeight, layout))
        return false;
    const UINT width = UINT(layout.width), height = UINT(layout.height), border = 24;
    winrt::com_ptr<ID3D11Device> device;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                 D3D11_SDK_VERSION, device.put(), nullptr, nullptr)))
        return false;
    winrt::com_ptr<ID3D11DeviceContext> context;
    device->GetImmediateContext(context.put());
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    winrt::com_ptr<ID3D11Texture2D> texture, staging;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, texture.put())))
        return false;
    desc.BindFlags = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, staging.put())))
        return false;
    winrt::com_ptr<ID2D1Factory1> d2d;
    winrt::com_ptr<ID2D1Device> d2dDevice;
    winrt::com_ptr<ID2D1DeviceContext> dc;
    winrt::com_ptr<ID2D1Bitmap1> bitmap;
    const D2D1_FACTORY_OPTIONS options{};
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &options, d2d.put_void())) ||
        FAILED(d2d->CreateDevice(device.as<IDXGIDevice>().get(), d2dDevice.put())) ||
        FAILED(d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, dc.put())) ||
        FAILED(dc->CreateBitmapFromDxgiSurface(texture.as<IDXGISurface>().get(), &props, bitmap.put())))
        return false;
    dc->SetTarget(bitmap.get());
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));
    DrawSignature(dc.get(), layout);
    if (FAILED(dc->EndDraw()))
        return false;
    context->CopyResource(staging.get(), texture.get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped)))
        return false;
    const UINT outW = width + 2 * border, outH = height + 2 * border;
    std::vector<uint8_t> pixels(size_t(outW) * outH * 4);
    for (UINT y = 0; y < outH; ++y)
        for (UINT x = 0; x < outW; ++x) {
            uint8_t *out = &pixels[(size_t(outH - 1 - y) * outW + x) * 4]; // bottom-up BMP rows
            float b = 0.36f, g = 0.38f, r = 0.42f;                         // backdrop: a mid grey like a desktop
            if (x >= border && y >= border && x < border + width && y < border + height) {
                const uint8_t *in = static_cast<const uint8_t *>(mapped.pData) + size_t(y - border) * mapped.RowPitch + (x - border) * 4;
                const float a = in[3] / 255.0f; // premultiplied over the backdrop
                b = in[0] / 255.0f + b * (1 - a);
                g = in[1] / 255.0f + g * (1 - a);
                r = in[2] / 255.0f + r * (1 - a);
            }
            out[0] = uint8_t(b * 255 + 0.5f), out[1] = uint8_t(g * 255 + 0.5f), out[2] = uint8_t(r * 255 + 0.5f), out[3] = 255;
        }
    context->Unmap(staging.get(), 0);
    BITMAPFILEHEADER file{};
    BITMAPINFOHEADER info{sizeof(info)};
    info.biWidth = LONG(outW);
    info.biHeight = LONG(outH);
    info.biPlanes = 1;
    info.biBitCount = 32;
    file.bfType = 0x4D42;
    file.bfOffBits = sizeof(file) + sizeof(info);
    file.bfSize = DWORD(file.bfOffBits + pixels.size());
    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const bool ok = WriteFile(handle, &file, sizeof(file), &written, nullptr) && WriteFile(handle, &info, sizeof(info), &written, nullptr) &&
                    WriteFile(handle, pixels.data(), DWORD(pixels.size()), &written, nullptr);
    CloseHandle(handle);
    return ok;
}

SignaturePlate MeasureSignature(int outputHeight)
{
    SignatureLayout layout;
    if (!LayoutSignature(outputHeight, layout))
        return {};
    SignaturePlate plate;
    plate.ok = true;
    plate.width = layout.width;
    plate.height = layout.height;
    plate.margin = std::round(outputHeight * 32.0f / 1080.0f);
    plate.left = std::floor(plate.margin / 2.0f) * 2.0f;
    return plate;
}

// "Link ▌ @kulb_" (the white accent bar between the words) on a dark rounded plate with a thin accent, drawn once with Direct2D/DirectWrite into a
// texture at 1:1 output pixels (crisp at any output resolution).
bool VideoPipeline::CreateSignature()
{
    SignatureLayout layout;
    if (!LayoutSignature(config_.height, layout))
        return false;
    const float height = layout.height, width = layout.width;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = UINT(width);
    desc.Height = UINT(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, signatureTexture_.put())))
        return false;

    winrt::com_ptr<ID2D1Factory1> d2d;
    winrt::com_ptr<ID2D1Device> d2dDevice;
    winrt::com_ptr<ID2D1DeviceContext> dc;
    winrt::com_ptr<ID2D1Bitmap1> bitmap;
    const D2D1_FACTORY_OPTIONS options{};
    const D2D1_BITMAP_PROPERTIES1 bitmapProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &options, d2d.put_void())) ||
        FAILED(d2d->CreateDevice(device_.as<IDXGIDevice>().get(), d2dDevice.put())) ||
        FAILED(d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, dc.put())) ||
        FAILED(dc->CreateBitmapFromDxgiSurface(signatureTexture_.as<IDXGISurface>().get(), &bitmapProps, bitmap.put()))) {
        signatureTexture_ = nullptr;
        return false;
    }
    dc->SetTarget(bitmap.get());
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE); // transparent target: no ClearType
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(0, 0, 0, 0));
    DrawSignature(dc.get(), layout);
    if (FAILED(dc->EndDraw()) ||
        FAILED(device_->CreateShaderResourceView(signatureTexture_.get(), nullptr, signatureView_.put()))) {
        signatureTexture_ = nullptr;
        return false;
    }

    // Bottom-left, inset from the frame edges; even x for clean chroma.
    const float margin = std::round(config_.height * 32.0f / 1080.0f);
    const float left = std::floor(margin / 2.0f) * 2.0f;
    signatureRect_[0] = left;
    signatureRect_[1] = float(config_.height) - margin - height;
    signatureRect_[2] = left + width;
    signatureRect_[3] = float(config_.height) - margin;
    Logf("Signature: ready (%.0fx%.0f at %.0f,%.0f; shown only while the hidden Link window is active on this display)", width,
         height, signatureRect_[0], signatureRect_[1]);
    return true;
}

float VideoPipeline::SignatureOpacity(int64_t tickQpc)
{
    const bool wanted = preview_ && signatureView_ && preview_->signature.load();
    if (wanted && !signatureWanted_)
        signatureSinceQpc_ = tickQpc;
    signatureWanted_ = wanted;
    if (!wanted)
        return 0.0f; // disappears on the very next frame
    return float(std::clamp(QpcToMs(tickQpc - signatureSinceQpc_) / kSignatureFadeInMs, 0.0, 1.0));
}

void VideoPipeline::ReleaseGraphics()
{
    if (preview_)
        preview_->capturedMonitor = nullptr;
    signatureView_ = nullptr;
    signatureTexture_ = nullptr;
    signatureWanted_ = false;
    lastSignatureOpacity_ = 0;
    ReleasePreview();
    previewShader_ = nullptr;
    previewParams_ = nullptr;
    targetShaderView_ = nullptr;
    capture_.Stop();
    captureRunning_ = false;
    if (ndi_)
        ndi_->FlushVideo(); // NDI must release our buffers before they are reused or freed
    ndiHeld_ = -1;
    lastHadSource_ = false;
    views_.clear();
    viewWidth_ = viewHeight_ = 0;
    copyView_ = nullptr;
    copyTexture_ = nullptr;
    staging_ = nullptr;
    targetView_ = nullptr;
    target_ = nullptr;
    params_ = nullptr;
    pixelShader_ = nullptr;
    vertexShader_ = nullptr;
    if (context_)
        context_->ClearState();
    context_ = nullptr;
    device_ = nullptr;
}

ID3D11ShaderResourceView *VideoPipeline::SourceView(ID3D11Texture2D *texture)
{
    D3D11_TEXTURE2D_DESC desc;
    texture->GetDesc(&desc);
    if (desc.Width != viewWidth_ || desc.Height != viewHeight_) {
        views_.clear();
        copyView_ = nullptr;
        copyTexture_ = nullptr;
        viewWidth_ = desc.Width;
        viewHeight_ = desc.Height;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
    viewDesc.Format = desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ? DXGI_FORMAT_B8G8R8A8_UNORM : desc.Format;
    viewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    viewDesc.Texture2D.MipLevels = 1;

    if (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) {
        // Sample the WGC surface directly: no per-frame copy.
        for (auto &cached : views_)
            if (cached.texture == texture)
                return cached.view.get();
        if (views_.size() >= 8)
            views_.clear();
        winrt::com_ptr<ID3D11ShaderResourceView> view;
        if (FAILED(device_->CreateShaderResourceView(texture, &viewDesc, view.put())))
            return nullptr;
        if (!loggedSourcePath_) {
            Logf("Render: sampling WGC surfaces directly (no copy)");
            loggedSourcePath_ = true;
        }
        views_.push_back({texture, view});
        return views_.back().view.get();
    }

    // Surface not bindable: one copy per rendered output frame (never per WGC arrival).
    if (!copyTexture_) {
        D3D11_TEXTURE2D_DESC copyDesc = desc;
        copyDesc.Usage = D3D11_USAGE_DEFAULT;
        copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        copyDesc.CPUAccessFlags = 0;
        copyDesc.MiscFlags = 0;
        if (FAILED(device_->CreateTexture2D(&copyDesc, nullptr, copyTexture_.put())) ||
            FAILED(device_->CreateShaderResourceView(copyTexture_.get(), &viewDesc, copyView_.put())))
            return nullptr;
        if (!loggedSourcePath_) {
            Logf("Render: WGC surface not bindable; copying once per output frame");
            loggedSourcePath_ = true;
        }
    }
    context_->CopyResource(copyTexture_.get(), texture);
    return copyView_.get();
}

double VideoPipeline::Send(int bufferIndex, int64_t tickQpc)
{
    NDIlib_video_frame_v2_t frame{};
    frame.xres = config_.width;
    frame.yres = config_.height;
    frame.FourCC = NDIlib_FourCC_video_type_UYVY;
    frame.frame_rate_N = config_.fpsNum;
    frame.frame_rate_D = config_.fpsDen;
    frame.picture_aspect_ratio = float(config_.width) / float(config_.height);
    frame.frame_format_type = NDIlib_frame_format_type_progressive;
    // Same clock domain as WASAPI u64QPCPosition, so the receiver can align A/V.
    frame.timecode = QpcTo100ns(tickQpc);
    frame.p_data = buffers_[bufferIndex].data();
    frame.line_stride_in_bytes = config_.width * 2;
    frame.p_metadata = nullptr;
    frame.timestamp = 0;
    const int64_t start = QpcNow();
    ndi_->SendVideoAsync(frame);
    ndiHeld_ = bufferIndex;
    return QpcToMs(QpcNow() - start);
}

VideoPipeline::TickResult VideoPipeline::Tick(int64_t tickQpc)
{
    const int64_t workStart = QpcNow();

    if (captureRunning_ && capture_.ItemClosed()) {
        Logf("WGC: capture item closed; restarting capture");
        capture_.Stop();
        captureRunning_ = false;
        // The cached views would keep the closed pool's surfaces (up to 8 at output size) alive in VRAM.
        views_.clear();
        viewWidth_ = viewHeight_ = 0;
        copyView_ = nullptr;
        copyTexture_ = nullptr;
        captureRetryAt_ = workStart + QpcFrequency() / 2;
        captureRestarts_++;
    }
    if (!captureRunning_ && workStart >= captureRetryAt_) {
        SelectDisplay(); // the same display again; never another one in its place
        captureRunning_ =
            monitor_ && capture_.Start(device_.get(), monitor_, caps_, config_.cursor, config_.minUpdateInterval100ns);
        captureRetryAt_ = workStart + 2 * QpcFrequency();
        if (preview_)
            preview_->capturedMonitor = monitor_;
        UpdateProblem();
    }

    const float signatureOpacity = SignatureOpacity(tickQpc);
    const WgcCapture::Frame frame = captureRunning_ ? capture_.Acquire() : WgcCapture::Frame{};
    bool hasSource = frame.texture != nullptr && frame.contentWidth > 0 && frame.contentHeight > 0;
    int sourceWidth = 0, sourceHeight = 0;
    if (hasSource) {
        D3D11_TEXTURE2D_DESC desc;
        frame.texture->GetDesc(&desc);
        // Content can be smaller than the surface until the pool is recreated at the new size.
        sourceWidth = std::min(frame.contentWidth, int(desc.Width));
        sourceHeight = std::min(frame.contentHeight, int(desc.Height));
    }

    // Nothing new on screen (and no signature change): resend the last frame without GPU work.
    if (!frame.fresh && ndiHeld_ >= 0 && hasSource == lastHadSource_ && sourceWidth == lastWidth_ &&
        sourceHeight == lastHeight_ && signatureOpacity == lastSignatureOpacity_) {
        // A removed device delivers no new frames, so this path would resend the last picture forever while
        // looking healthy: check the device about once a second here too.
        if (workStart >= nextDeviceCheck_) {
            nextDeviceCheck_ = workStart + QpcFrequency();
            if (device_->GetDeviceRemovedReason() != S_OK)
                return TickResult::DeviceLost;
        }
        const double sendMs = Send(ndiHeld_, tickQpc);
        Record(0, QpcToMs(QpcNow() - workStart), sendMs, false, true, !hasSource);
        return UpdatePreview(false) ? TickResult::Ok : TickResult::DeviceLost;
    }

    ID3D11ShaderResourceView *view = hasSource ? SourceView(frame.texture) : nullptr;
    if (!view)
        hasSource = false;

    ShaderParams params{};
    params.sourceSize[0] = float(sourceWidth);
    params.sourceSize[1] = float(sourceHeight);
    params.outputSize[0] = float(config_.width);
    params.outputSize[1] = float(config_.height);
    ComputeTargetRect(sourceWidth, sourceHeight, config_.width, config_.height, config_.stretch, params.targetRect);
    params.hasSource = hasSource ? 1.0f : 0.0f;
    std::memcpy(params.signatureRect, signatureRect_, sizeof(signatureRect_));
    params.signatureOpacity = signatureOpacity;
    context_->UpdateSubresource(params_.get(), 0, nullptr, &params, 0, 0);

    if (hasSource && (sourceWidth != sourceWidth_ || sourceHeight != sourceHeight_)) {
        Logf("Fit: source %dx%d -> picture (%.0f,%.0f)-(%.0f,%.0f) in %dx%d%s", sourceWidth, sourceHeight,
             params.targetRect[0], params.targetRect[1], params.targetRect[2], params.targetRect[3], config_.width,
             config_.height, config_.stretch ? " (stretch)" : "");
        std::lock_guard lock(statsMutex_);
        sourceWidth_ = sourceWidth;
        sourceHeight_ = sourceHeight;
        std::memcpy(rect_, params.targetRect, sizeof(rect_));
    }

    const D3D11_VIEWPORT viewport{0, 0, float(config_.width / 2), float(config_.height), 0, 1};
    ID3D11RenderTargetView *rtv = targetView_.get();
    ID3D11Buffer *constants = params_.get();
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->RSSetViewports(1, &viewport);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertexShader_.get(), nullptr, 0);
    context_->PSSetShader(pixelShader_.get(), nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, &constants);
    ID3D11ShaderResourceView *views[2] = {view, signatureOpacity > 0 ? signatureView_.get() : nullptr};
    context_->PSSetShaderResources(0, 2, views);
    context_->Draw(3, 0);
    ID3D11ShaderResourceView *nullViews[2] = {};
    context_->PSSetShaderResources(0, 2, nullViews);
    context_->CopyResource(staging_.get(), target_.get());
    lastSignatureOpacity_ = signatureOpacity;

    // Blocking map: waits only for our own small pass, keeping video latency to about one render.
    const int64_t waitStart = QpcNow();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr = context_->Map(staging_.get(), 0, D3D11_MAP_READ, 0, &mapped);
    const double gpuWaitMs = QpcToMs(QpcNow() - waitStart);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
        return TickResult::DeviceLost;
    if (FAILED(hr)) {
        Logf("D3D11: staging map failed 0x%08X", uint32_t(hr));
        return device_->GetDeviceRemovedReason() != S_OK ? TickResult::DeviceLost : TickResult::Ok;
    }

    const int writeIndex = ndiHeld_ == 0 ? 1 : 0;
    const size_t rowBytes = size_t(config_.width) * 2;
    uint8_t *destination = buffers_[writeIndex].data();
    const uint8_t *sourceRow = static_cast<const uint8_t *>(mapped.pData);
    for (int y = 0; y < config_.height; ++y)
        std::memcpy(destination + rowBytes * y, sourceRow + size_t(mapped.RowPitch) * y, rowBytes);
    context_->Unmap(staging_.get(), 0);

    const double sendMs = Send(writeIndex, tickQpc);
    lastHadSource_ = hasSource;
    lastWidth_ = sourceWidth;
    lastHeight_ = sourceHeight;
    Record(gpuWaitMs, QpcToMs(QpcNow() - workStart), sendMs, true, false, !hasSource);
    // The frame has left for NDI; the preview (if visible) is drawn afterwards so it never delays the stream.
    return UpdatePreview(true) ? TickResult::Ok : TickResult::DeviceLost;
}

void VideoPipeline::ReleasePreview()
{
    previewView_ = nullptr;
    swapChain_ = nullptr;
    previewWindow_ = nullptr;
    previewWidth_ = previewHeight_ = 0;
    previewOccluded_ = false;
    if (preview_)
        preview_->attached = false; // the UI thread may now join this thread (StatusWindow::DetachPreview)
}

bool VideoPipeline::UpdatePreview(bool freshFrame)
{
    if (!preview_)
        return true;
    HWND window = preview_->window.load();
    const UINT width = preview_->width.load(), height = preview_->height.load();
    if (!preview_->visible.load() || !window || width == 0 || height == 0) {
        if (swapChain_)
            ReleasePreview(); // hidden or minimized: no swap chain, no drawing
        return true;
    }
    const uint32_t generation = preview_->generation.load();
    const bool dirty = generation != previewGeneration_ || window != previewWindow_ || !swapChain_;
    const int64_t now = QpcNow();
    if (!dirty && (!freshFrame || now - lastPreviewQpc_ < QpcFrequency() / kPreviewFps))
        return true;
    if (previewOccluded_ && !dirty) {
        // Fully covered windows (e.g. behind a fullscreen game) are not drawn; re-test twice a second.
        if (now < nextOcclusionTestQpc_)
            return true;
        nextOcclusionTestQpc_ = now + QpcFrequency() / 2;
        if (swapChain_->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED)
            return true;
        previewOccluded_ = false;
    }

    if (window != previewWindow_)
        ReleasePreview();
    if (!swapChain_) {
        winrt::com_ptr<IDXGIDevice> dxgiDevice = device_.as<IDXGIDevice>();
        winrt::com_ptr<IDXGIAdapter> adapter;
        winrt::com_ptr<IDXGIFactory2> factory;
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = width;
        desc.Height = height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        if (FAILED(dxgiDevice->GetAdapter(adapter.put())) || FAILED(adapter->GetParent(IID_PPV_ARGS(factory.put()))) ||
            FAILED(factory->CreateSwapChainForHwnd(device_.get(), window, &desc, nullptr, nullptr, swapChain_.put()))) {
            Logf("Preview: swap chain creation failed");
            ReleasePreview();
            return device_->GetDeviceRemovedReason() == S_OK;
        }
        factory->MakeWindowAssociation(window, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
        previewWindow_ = window;
        previewWidth_ = width;
        previewHeight_ = height;
        preview_->attached = true;
    } else if (width != previewWidth_ || height != previewHeight_) {
        previewView_ = nullptr;
        if (FAILED(swapChain_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0))) {
            ReleasePreview();
            return device_->GetDeviceRemovedReason() == S_OK;
        }
        previewWidth_ = width;
        previewHeight_ = height;
    }
    if (!previewView_) {
        winrt::com_ptr<ID3D11Texture2D> backBuffer;
        if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(backBuffer.put()))) ||
            FAILED(device_->CreateRenderTargetView(backBuffer.get(), nullptr, previewView_.put()))) {
            ReleasePreview();
            return device_->GetDeviceRemovedReason() == S_OK;
        }
    }

    // Fit the output frame (with its own bars) into the window, keeping its aspect ratio.
    const double scale = std::min(double(width) / config_.width, double(height) / config_.height);
    const float viewWidth = float(std::floor(config_.width * scale)), viewHeight = float(std::floor(config_.height * scale));
    PreviewParams params{};
    params.outputSize[0] = float(config_.width);
    params.outputSize[1] = float(config_.height);
    params.viewOrigin[0] = std::floor((float(width) - viewWidth) / 2.0f);
    params.viewOrigin[1] = std::floor((float(height) - viewHeight) / 2.0f);
    params.viewSize[0] = viewWidth;
    params.viewSize[1] = viewHeight;
    context_->UpdateSubresource(previewParams_.get(), 0, nullptr, &params, 0, 0);

    ID3D11RenderTargetView *rtv = previewView_.get();
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->ClearRenderTargetView(rtv, kPreviewBackground);
    const D3D11_VIEWPORT viewport{params.viewOrigin[0], params.viewOrigin[1], viewWidth, viewHeight, 0, 1};
    ID3D11Buffer *constants = previewParams_.get();
    ID3D11ShaderResourceView *sent = targetShaderView_.get();
    context_->RSSetViewports(1, &viewport);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertexShader_.get(), nullptr, 0);
    context_->PSSetShader(previewShader_.get(), nullptr, 0);
    context_->PSSetConstantBuffers(1, 1, &constants);
    context_->PSSetShaderResources(0, 1, &sent);
    context_->Draw(3, 0);
    ID3D11ShaderResourceView *nullView = nullptr;
    context_->PSSetShaderResources(0, 1, &nullView);

    const HRESULT hr = swapChain_->Present(0, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
        return false;
    if (hr == DXGI_STATUS_OCCLUDED) {
        previewOccluded_ = true;
        nextOcclusionTestQpc_ = now + QpcFrequency() / 2;
    }
    previewGeneration_ = generation;
    lastPreviewQpc_ = now;
    std::lock_guard lock(statsMutex_);
    interval_.previewFrames++;
    total_.previewFrames++;
    return true;
}

void VideoPipeline::Record(double gpuWaitMs, double workMs, double sendMs, bool rendered, bool repeated, bool black)
{
    std::lock_guard lock(statsMutex_);
    for (Stats *s : {&interval_, &total_}) {
        s->rendered += rendered;
        s->repeated += repeated;
        s->black += black;
        s->gpuWaitSum += gpuWaitMs;
        s->gpuWaitMax = std::max(s->gpuWaitMax, gpuWaitMs);
        s->workSum += workMs;
        s->workMax = std::max(s->workMax, workMs);
        s->sendSum += sendMs;
        s->sendMax = std::max(s->sendMax, sendMs);
        s->sendSlow += sendMs > 5.0;
    }
}

void VideoPipeline::Run()
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    SetThreadDescription(GetCurrentThread(), L"link-video");
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Capture", &taskIndex);

    startOk_ = InitGraphics();
    SetEvent(ready_);
    if (startOk_) {
        PreciseTimer timer;
        const int64_t frequency = QpcFrequency();
        const int64_t num = config_.fpsNum, den = config_.fpsDen;
        int64_t origin = QpcNow();
        int64_t index = 0;
        auto tickTime = [&](int64_t i) { return origin + (i * frequency * den) / num; };
        const int64_t period = tickTime(1) - origin;

        for (;;) {
            int64_t target = tickTime(index);
            if (!timer.WaitUntil(target, stop_))
                break;
            const int64_t now = QpcNow();
            uint64_t skipped = 0;
            if (now - target >= period) {
                const int64_t current = ((now - origin) * num) / (frequency * den);
                skipped = uint64_t(current - index);
                index = current;
                target = tickTime(index);
            }
            const double latenessMs = QpcToMs(now - target);
            {
                std::lock_guard lock(statsMutex_);
                for (Stats *s : {&interval_, &total_}) {
                    s->ticks++;
                    s->skipped += skipped;
                    s->late2ms += latenessMs > 2.0;
                    s->latenessSum += latenessMs;
                    s->latenessMax = std::max(s->latenessMax, latenessMs);
                }
            }

            if (Tick(target) == TickResult::DeviceLost) {
                Logf("D3D11: device lost (reason 0x%08X); rebuilding",
                     device_ ? uint32_t(device_->GetDeviceRemovedReason()) : 0u);
                SetProblem(VideoProblem::DeviceLost);
                ReleaseGraphics();
                deviceResets_++;
                bool rebuilt = false;
                while (!rebuilt && WaitForSingleObject(stop_, 1000) == WAIT_TIMEOUT)
                    rebuilt = InitGraphics();
                if (!rebuilt)
                    break;
                origin = QpcNow();
                index = 0;
                continue;
            }
            ++index;
        }
    }

    ReleaseGraphics();
    if (mmcss)
        AvRevertMmThreadCharacteristics(mmcss);
    winrt::uninit_apartment();
}

void VideoPipeline::LogStats(const char *label, const Stats &s, double seconds, uint64_t arrivals)
{
    const double ticks = double(std::max<uint64_t>(1, s.ticks));
    const double rendered = double(std::max<uint64_t>(1, s.rendered));
    Logf("%s %.1fs: frames %llu (rendered %llu, repeated %llu, black %llu) | skipped ticks %llu, late>2ms %llu | "
         "lateness avg %.2f max %.2f ms | gpu wait avg %.2f max %.2f ms | work avg %.2f max %.2f ms | "
         "ndi send avg %.3f max %.2f ms (>5ms %llu) | preview frames %llu | "
         "wgc arrivals %llu (%.1f/s) | source %dx%d -> (%.0f,%.0f)-(%.0f,%.0f) | NDI connections %d",
         label, seconds, s.rendered + s.repeated, s.rendered, s.repeated, s.black, s.skipped, s.late2ms,
         s.latenessSum / ticks, s.latenessMax, s.gpuWaitSum / rendered, s.gpuWaitMax, s.workSum / ticks, s.workMax,
         s.sendSum / ticks, s.sendMax, s.sendSlow, s.previewFrames, arrivals, arrivals / std::max(0.001, seconds), sourceWidth_,
         sourceHeight_, rect_[0], rect_[1], rect_[2], rect_[3], ndi_ ? ndi_->Connections() : 0);
}

void VideoPipeline::LogInterval(double seconds)
{
    const uint64_t arrivals = capture_.Arrivals();
    std::lock_guard lock(statsMutex_);
    LogStats("video", interval_, seconds, arrivals - lastArrivals_);
    lastArrivals_ = arrivals;
    interval_ = Stats{};
}

void VideoPipeline::LogSummary(double seconds)
{
    std::lock_guard lock(statsMutex_);
    LogStats("video total", total_, seconds, capture_.Arrivals());
    Logf("video total: pool recreates %llu, capture restarts %llu, device resets %llu", capture_.PoolRecreates(),
         captureRestarts_, deviceResets_);
}

} // namespace link
