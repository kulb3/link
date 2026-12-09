// Link. CLI-only access to window internals for the UI tests (cli_*.cpp).
// Linked only into link-proto.exe, never into Link.exe.
#pragma once
#include "status_window.h"
#include "ui_common.h"
#include <fstream>
#include <string>
#include <vector>
#include <cstdint>
namespace link {
struct WindowTestAccess {
    static HWND Handle(StatusWindow &w){return w.window_;}
    static std::wstring StateText(StatusWindow &w){return w.stateText_;}
    static std::wstring WarningText(StatusWindow &w){return w.warningText_;}
    static std::wstring DetailText(StatusWindow &w){return w.detailText_;}
    static std::wstring DisplayChoice(StatusWindow &w){const auto &d=w.settings_.display_;return d.selected>=0&&d.selected<int(d.options.size())?d.options[size_t(d.selected)]:std::wstring();}
    static bool DisplayPickerVisible(StatusWindow &w){return w.settings_.display_.visible;}
    static bool SettingsPage(StatusWindow &w){return w.page_==StatusWindow::Page::Settings;}
    static void ShowStreamPage(StatusWindow &w){w.SetPage(StatusWindow::Page::Stream);}
    static bool RuntimeInstall(StatusWindow &w){return w.ndiMissing_ && w.toggleButton_.text==L"Install NDI Runtime";}
    // NDI attribution (NDI SDK documentation, Licensing): statement + clickable https://ndi.video/ where NDI is named.
    static bool StreamNdiNotice(StatusWindow &w){
        bool linked=false;for(auto *item:w.HitWidgets()) linked|=item==&w.ndiLink_;
        return w.ndiNotice_&&linked&&w.ndiLink_.text==kNdiInfoUrl&&w.ndiLink_.rect.right>w.ndiLink_.rect.left;
    }
    static void ClickStreamNdiLink(StatusWindow &w){w.ndiLink_.Click({});}
    static bool SettingsNdiNotice(StatusWindow &w){
        bool statement=false,marked=false,linked=false;
        for(const auto &label:w.settings_.labels_){statement|=label.text==kNdiTrademarkNotice;marked|=label.text.find(L"NDI® source")!=std::wstring::npos;}
        for(auto *item:w.settings_.Widgets()) linked|=item==&w.settings_.ndiLink_;
        return statement&&marked&&linked&&w.settings_.ndiLink_.text==kNdiInfoUrl&&w.settings_.ndiLink_.rect.right>w.settings_.ndiLink_.rect.left;
    }
    static void ClickSettingsNdiLink(StatusWindow &w){w.settings_.ndiLink_.Click({});}
    static bool SettingsNetworkNotice(StatusWindow &w){for(const auto &label:w.settings_.labels_) if(label.text==kNdiNetworkNotice)return true;return false;}
    static void ScrollSettingsToEnd(StatusWindow &w){w.settings_.Scroll(100000);w.Layout();InvalidateRect(w.window_,nullptr,FALSE);}
    // "Hide window from stream" in Settings.
    static bool HideToggleListed(StatusWindow &w){for(auto *x:w.settings_.Widgets()) if(x==&w.settings_.hideToggle_)return true;return false;}
    static bool HideToggleOn(StatusWindow &w){return w.settings_.hideToggle_.on;}
    static void ClickHideToggle(StatusWindow &w){w.settings_.hideToggle_.Click({});}
    static DWORD Affinity(StatusWindow &w){DWORD a=0;GetWindowDisplayAffinity(w.window_,&a);return a;}
    // Input audio source in Settings.
    static bool InputListed(StatusWindow &w,const ui::Widget *item){for(auto *x:w.settings_.Widgets()) if(x==item)return true;return false;}
    static bool InputOffState(StatusWindow &w){
        auto &s=w.settings_;bool label=false;for(const auto &l:s.labels_) label|=l.text==L"Input device source";
        return label&&!s.inputToggle_.on&&InputListed(w,&s.inputToggle_)&&!InputListed(w,&s.inputDevice_)&&!IsWindowVisible(s.inputName_.Hwnd());
    }
    static void ToggleInput(StatusWindow &w){w.settings_.inputToggle_.Click({});w.settings_.Layout(w.settings_.Viewport(),w.dpi_,w.canvas_);}
    static bool InputOnState(StatusWindow &w,const char *expectedName){
        auto &s=w.settings_;
        return s.inputToggle_.on&&s.config_.input.enabled&&InputListed(w,&s.inputDevice_)&&s.inputDevice_.text==L"Default input device"&&
               s.config_.input.name==expectedName&&s.inputName_.Text()==link::Widen(expectedName)&&s.inputCard_.bottom>s.inputCard_.top;
    }
    static bool InputPickerHasDefaultRow(StatusWindow &w){
        auto &s=w.settings_;s.inputDevice_.Click({});s.Layout(s.Viewport(),w.dpi_,w.canvas_);
        const bool ok=s.inputPickerOpen_&&!s.inputRows_.empty()&&s.inputRows_[0]->text==L"Default input device"&&s.inputRows_[0]->tag==L"Selected"&&InputListed(w,s.inputRows_[0].get());
        s.inputDevice_.Click({});s.Layout(s.Viewport(),w.dpi_,w.canvas_);return ok&&!s.inputPickerOpen_;
    }
    static void Snapshot(StatusWindow &w,const std::wstring &file){
        HWND h=w.window_;UpdateWindow(h);RECT rect;GetClientRect(h,&rect);const int width=rect.right,height=rect.bottom;
        HDC dc=GetDC(h),memory=CreateCompatibleDC(dc);
        BITMAPINFO info{};info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);info.bmiHeader.biWidth=width;info.bmiHeader.biHeight=-height;info.bmiHeader.biPlanes=1;info.bmiHeader.biBitCount=32;
        void *pixels=nullptr;HBITMAP bitmap=CreateDIBSection(dc,&info,DIB_RGB_COLORS,&pixels,nullptr,0);auto old=SelectObject(memory,bitmap);
        BitBlt(memory,0,0,width,height,dc,0,0,SRCCOPY);
        BITMAPFILEHEADER header{};header.bfType=0x4d42;header.bfOffBits=sizeof(header)+sizeof(BITMAPINFOHEADER);header.bfSize=header.bfOffBits+width*height*4;
        std::ofstream out(file,std::ios::binary);out.write(reinterpret_cast<const char *>(&header),sizeof(header));out.write(reinterpret_cast<const char *>(&info.bmiHeader),sizeof(info.bmiHeader));out.write(reinterpret_cast<const char *>(pixels),width*height*4);
        SelectObject(memory,old);DeleteObject(bitmap);DeleteDC(memory);ReleaseDC(h,dc);
    }
    // Runs the message loop for `ms` (paints and timers as in the app, no forced UpdateWindow), then reads the
    // client area as shown and returns the share of dark pixels (each channel below 64), 0..1. Saves it as a BMP.
    static double DarkShareAfter(StatusWindow &w,DWORD ms,const std::wstring &file){
        MSG message;for(ULONGLONG until=GetTickCount64()+ms;GetTickCount64()<until;){
            while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE)){TranslateMessage(&message);DispatchMessageW(&message);}Sleep(10);}
        HWND h=w.window_;RECT rect;GetClientRect(h,&rect);const int width=rect.right,height=rect.bottom;
        if(width<=0||height<=0)return 0;
        HDC dc=GetDC(h),memory=CreateCompatibleDC(dc);
        BITMAPINFO info{};info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);info.bmiHeader.biWidth=width;info.bmiHeader.biHeight=-height;info.bmiHeader.biPlanes=1;info.bmiHeader.biBitCount=32;
        void *pixels=nullptr;HBITMAP bitmap=CreateDIBSection(dc,&info,DIB_RGB_COLORS,&pixels,nullptr,0);auto old=SelectObject(memory,bitmap);
        BitBlt(memory,0,0,width,height,dc,0,0,SRCCOPY);
        const auto *p=static_cast<const unsigned char *>(pixels);size_t dark=0;const size_t total=size_t(width)*height;
        for(size_t i=0;i<total;++i)dark+=p[i*4]<64&&p[i*4+1]<64&&p[i*4+2]<64;
        BITMAPFILEHEADER header{};header.bfType=0x4d42;header.bfOffBits=sizeof(header)+sizeof(BITMAPINFOHEADER);header.bfSize=header.bfOffBits+width*height*4;
        std::ofstream out(file,std::ios::binary);out.write(reinterpret_cast<const char *>(&header),sizeof(header));out.write(reinterpret_cast<const char *>(&info.bmiHeader),sizeof(info.bmiHeader));out.write(reinterpret_cast<const char *>(pixels),width*height*4);
        SelectObject(memory,old);DeleteObject(bitmap);DeleteDC(memory);ReleaseDC(h,dc);
        return double(dark)/double(total);
    }
    static void Hide(StatusWindow &w){ShowWindow(w.window_,SW_HIDE);}
};
} // namespace link
