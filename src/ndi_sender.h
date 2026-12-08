// Link
#pragma once

#include <windows.h>

#include <string>

#include <Processing.NDI.Lib.h>

namespace link {
inline constexpr wchar_t kNdiRuntimeDownloadUrl[] = L"https://ndi.link/NDIRedistV6";
// NDI SDK documentation, Licensing: NDI® on first use with this statement near it, and a link to ndi.video
// close to every place NDI is used in the product (Status and Settings show both).
inline constexpr wchar_t kNdiInfoUrl[] = L"https://ndi.video/";
inline constexpr wchar_t kNdiTrademarkNotice[] = L"NDI® is a registered trademark of Vizrt NDI AB.";
// Local-network disclosure (Settings, first-run notification). States what NDI does; no security claims.
inline constexpr wchar_t kNdiNetworkNotice[] =
    L"Link sends your picture and audio over your local network with NDI\x00AE. NDI-compatible software "
    L"on the same network can find and view the stream while it is live.";
// Where Processing.NDI.Lib.x64.dll is looked for, in order (machine-wide locations before the exe folder):
// the explicit support setting, Program Files\NDI\NDI 6 Runtime\v6, NDI_RUNTIME_DIR_V6 from the machine
// environment (HKLM), from this process, from the user environment (HKCU), and last the executable's folder.
std::wstring FindNdiRuntimeDir(const std::wstring &configured = {});

// The runtime DLL is loaded only when its Authenticode signature verifies (WinVerifyTrust, no UI, no
// online revocation lookup) and the signer is an NDI publisher (IsTrustedNdiSigner). `signer` receives the
// signer's name when there is one; `why` a short reason when the check fails.
bool VerifyNdiRuntime(const std::wstring &dllPath, std::wstring &signer, std::string &why);
bool IsTrustedNdiSigner(const std::wstring &signerName); // "Vizrt ..." (NDI 6) or "NewTek ..." (earlier runtimes)

// The NDI runtime, loaded dynamically from a folder (NDI_RUNTIME_DIR_V6 or an explicit path);
// nothing is linked at build time. Must outlive every NdiSender created from it.
class NdiLibrary {
public:
    NdiLibrary() = default;
    ~NdiLibrary();
    NdiLibrary(const NdiLibrary &) = delete;
    NdiLibrary &operator=(const NdiLibrary &) = delete;

    bool Load(const std::wstring &runtimeDir);
    bool Loaded() const { return initialized_; }
    const NDIlib_v6 *Api() const { return lib_; }
    // User-facing reason of the last failed Load when it is more specific than "runtime missing" (a refused
    // signature); empty otherwise.
    const std::string &LastError() const { return lastError_; }

private:
    HMODULE module_ = nullptr;
    const NDIlib_v6 *lib_ = nullptr;
    bool initialized_ = false;
    std::string lastError_;
};

// One NDI source. Video is optional: audio-only sources simply never send video.
class NdiSender {
public:
    explicit NdiSender(const NdiLibrary &library) : library_(library) {}
    ~NdiSender();
    NdiSender(const NdiSender &) = delete;
    NdiSender &operator=(const NdiSender &) = delete;

    bool Create(const std::string &name);
    const std::string &Name() const { return name_; }

    // The buffer in `frame` must stay unchanged until the next video call.
    void SendVideoAsync(const NDIlib_video_frame_v2_t &frame);
    void FlushVideo();
    void SendAudio(const NDIlib_audio_frame_v3_t &frame);
    int Connections();

private:
    const NdiLibrary &library_;
    const NDIlib_v6 *lib_ = nullptr; // set by Create, after the library is loaded
    NDIlib_send_instance_t sender_ = nullptr;
    std::string name_;
};

} // namespace link
