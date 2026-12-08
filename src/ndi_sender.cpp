// Link
#include "ndi_sender.h"

#include "common.h"
#include <shlobj.h>
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>

#include <cwctype>
#include <vector>

namespace link {

namespace {

std::string NarrowUtf8(const std::wstring &text)
{
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string result(size_t(std::max(size, 1)) - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, result.data(), size, nullptr, nullptr);
    return result;
}

} // namespace

std::wstring FindNdiRuntimeDir(const std::wstring &configured)
{
    // Explicit support setting wins. No development folder is ever guessed.
    if (!configured.empty()) return configured;
    auto hasRuntime=[](const std::wstring &folder) {
        const DWORD attrs=GetFileAttributesW((folder+L"\\Processing.NDI.Lib.x64.dll").c_str());
        return attrs!=INVALID_FILE_ATTRIBUTES && !(attrs&FILE_ATTRIBUTE_DIRECTORY);
    };
    // Machine-wide locations first (Program Files, then the machine environment), the exe folder last.
    PWSTR programFiles=nullptr;
    if(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles,0,nullptr,&programFiles))) {
        const std::wstring standard=std::wstring(programFiles)+L"\\NDI\\NDI 6 Runtime\\v6";
        CoTaskMemFree(programFiles);
        if(hasRuntime(standard))return standard;
    }
    // Read the installed environment too: a runtime installed while Link is open is visible on Retry.
    // RRF_RT_REG_SZ also reads a REG_EXPAND_SZ value, expanded (with RRF_RT_REG_EXPAND_SZ the call would need
    // RRF_NOEXPAND and fail without it).
    wchar_t environment[32768]={};
    DWORD size=sizeof(environment);
    if(RegGetValueW(HKEY_LOCAL_MACHINE,L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment",L"NDI_RUNTIME_DIR_V6",
                    RRF_RT_REG_SZ,nullptr,environment,&size)==ERROR_SUCCESS && hasRuntime(environment))return environment;
    const DWORD length=GetEnvironmentVariableW(L"NDI_RUNTIME_DIR_V6",environment,DWORD(std::size(environment)));
    if(length>0 && length<std::size(environment) && hasRuntime(environment))return environment;
    size=sizeof(environment);
    if(RegGetValueW(HKEY_CURRENT_USER,L"Environment",L"NDI_RUNTIME_DIR_V6",RRF_RT_REG_SZ,nullptr,environment,&size)==ERROR_SUCCESS && hasRuntime(environment))return environment;
    wchar_t exe[32768]={};GetModuleFileNameW(nullptr,exe,DWORD(std::size(exe)));
    std::wstring executable=exe;executable.resize(executable.find_last_of(L"\\/"));
    if(hasRuntime(executable))return executable;
    return {};
}

bool IsTrustedNdiSigner(const std::wstring &signerName)
{
    std::wstring lower = signerName;
    for (auto &c : lower)
        c = wchar_t(std::towlower(c));
    // NDI 6 runtimes are signed by Vizrt (observed subject "Vizrt AG"; the NDI company is Vizrt NDI AB); runtimes
    // before the Vizrt acquisition by NewTek, Inc. The whole name must match: a certificate whose name only
    // contains one of these words is not an NDI publisher.
    for (const wchar_t *publisher : {L"vizrt ag", L"vizrt ndi ab", L"newtek, inc.", L"newtek inc", L"newtek, inc"})
        if (lower == publisher)
            return true;
    return false;
}

bool VerifyNdiRuntime(const std::wstring &dllPath, std::wstring &signer, std::string &why)
{
    signer.clear();
    why.clear();
    WINTRUST_FILE_INFO file{};
    file.cbStruct = sizeof(file);
    file.pcwszFilePath = dllPath.c_str();
    WINTRUST_DATA data{};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &file;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_REVOCATION_CHECK_NONE; // never waits for the network
    GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG status = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &policy, &data);
    bool ok = false;
    if (status == ERROR_SUCCESS) {
        if (CRYPT_PROVIDER_DATA *provider = WTHelperProvDataFromStateData(data.hWVTStateData))
            if (CRYPT_PROVIDER_SGNR *sgnr = WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0))
                if (CRYPT_PROVIDER_CERT *cert = WTHelperGetProvCertFromChain(sgnr, 0)) {
                    wchar_t name[256] = {};
                    CertGetNameStringW(cert->pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, DWORD(std::size(name)));
                    signer = name;
                }
        ok = IsTrustedNdiSigner(signer);
        if (!ok)
            why = "signed by '" + NarrowUtf8(signer) + "', which is not an NDI publisher";
    } else if (status == TRUST_E_NOSIGNATURE || status == TRUST_E_SUBJECT_FORM_UNKNOWN || status == TRUST_E_PROVIDER_UNKNOWN) {
        why = "not signed"; // no signature, or not even a signable file
    } else {
        char code[32];
        snprintf(code, sizeof(code), "0x%08lX", static_cast<unsigned long>(status));
        why = std::string(status == TRUST_E_BAD_DIGEST ? "modified after signing" : "not verifiable") + " (" + code + ")";
    }
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &policy, &data);
    return ok;
}


NdiLibrary::~NdiLibrary()
{
    if (initialized_)
        lib_->destroy();
    if (module_)
        FreeLibrary(module_);
}

bool NdiLibrary::Load(const std::wstring &runtimeDir)
{
    if (initialized_)
        return true;
    if (module_) { // an earlier attempt failed after loading; start over
        FreeLibrary(module_);
        module_ = nullptr;
        lib_ = nullptr;
    }
    lastError_.clear();
    if (runtimeDir.empty()) {
        Logf("NDI: no runtime folder (set NDI_RUNTIME_DIR_V6 or --ndi-dir)");
        return false;
    }
    const std::wstring path = runtimeDir + L"\\Processing.NDI.Lib.x64.dll";
    if (const DWORD attributes = GetFileAttributesW(path.c_str()); attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        Logf("NDI: runtime not found at %ls", path.c_str());
        return false; // missing, not refused: the generic "install the runtime" message applies
    }
    // Only an NDI-signed runtime is loaded into this process. A refusal is logged with the signer and shown
    // with instructions; nothing is prompted.
    std::wstring signer;
    std::string why;
    if (!VerifyNdiRuntime(path, signer, why)) {
        Logf("NDI: runtime %ls refused: %s (signer '%ls')", path.c_str(), why.c_str(), signer.c_str());
        lastError_ = "The NDI\xC2\xAE runtime in " + NarrowUtf8(runtimeDir) + " is " + why +
                     ", so Link does not load it. Reinstall the official NDI\xC2\xAE 6 Runtime from https://ndi.video/, then choose Check again.";
        return false;
    }
    Logf("NDI: runtime signature verified (signer '%ls')", signer.c_str());
    module_ = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module_) {
        Logf("NDI: cannot load %ls (error %lu)", path.c_str(), GetLastError());
        return false;
    }
    using LoadFn = const NDIlib_v6 *(*)(void);
    auto load = reinterpret_cast<LoadFn>(GetProcAddress(module_, "NDIlib_v6_load"));
    lib_ = load ? load() : nullptr;
    if (!lib_) {
        Logf("NDI: NDIlib_v6_load unavailable in %ls", path.c_str());
        return false;
    }
    if (!lib_->is_supported_CPU()) {
        Logf("NDI: CPU not supported by the NDI runtime");
        return false;
    }
    if (!lib_->initialize()) {
        Logf("NDI: initialize failed");
        return false;
    }
    initialized_ = true;
    Logf("NDI: runtime %s loaded from %ls", lib_->version(), runtimeDir.c_str());
    return true;
}

NdiSender::~NdiSender()
{
    if (sender_) {
        FlushVideo();
        lib_->send_destroy(sender_);
    }
}

bool NdiSender::Create(const std::string &name)
{
    NDIlib_send_create_t desc{};
    desc.p_ndi_name = name.c_str();
    desc.p_groups = nullptr;
    // We pace video ourselves and timestamp all streams from one clock.
    desc.clock_video = false;
    desc.clock_audio = false;
    lib_ = library_.Api();
    sender_ = lib_ ? lib_->send_create(&desc) : nullptr;
    if (!sender_) {
        Logf("NDI: send_create failed for '%s'", name.c_str());
        return false;
    }
    name_ = name;
    Logf("NDI: sender '%s' created", name.c_str());
    return true;
}

void NdiSender::SendVideoAsync(const NDIlib_video_frame_v2_t &frame) { lib_->send_send_video_async_v2(sender_, &frame); }

void NdiSender::FlushVideo()
{
    if (sender_)
        lib_->send_send_video_async_v2(sender_, nullptr);
}

void NdiSender::SendAudio(const NDIlib_audio_frame_v3_t &frame) { lib_->send_send_audio_v3(sender_, &frame); }

int NdiSender::Connections() { return sender_ ? lib_->send_get_no_connections(sender_, 0) : 0; }

} // namespace link
