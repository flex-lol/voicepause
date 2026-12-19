// VoicePause - tray app that pauses/resumes (mutes/unmutes) microphones.
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define NOMINMAX
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>
#include <windowsx.h>
#include <initguid.h>
#include <objidl.h>
#include <shellapi.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <string>
#include <vector>
using std::max;
using std::min;
#include <gdiplus.h>

#include "voice_link.h"

// Windows has no public API for changing the default audio device. This is the
// interface its own Sound settings use; only SetDefaultEndpoint is called here, and
// the other methods are placeholders that keep it at the right vtable position.
// It must stay outside the anonymous namespace: there, GCC assumes no other code can
// implement it and optimizes the virtual call into a crash.
struct IPolicyConfig : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat() = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR id, ERole role) = 0;
};

namespace {

constexpr wchar_t kAppName[] = L"VoicePause";
constexpr wchar_t kWndClass[] = L"VoicePauseWindow";
constexpr wchar_t kSettingsKey[] = L"Software\\VoicePause";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kBackgroundArg[] = L"--background";

constexpr UINT WM_APP_TRAY = WM_APP + 1;     // tray icon callback
constexpr UINT WM_APP_DEVICES = WM_APP + 2;  // device list changed
constexpr UINT WM_APP_MUTE = WM_APP + 3;     // mute state changed
constexpr UINT WM_APP_SHOW = WM_APP + 4;     // second instance asks us to show
constexpr UINT WM_APP_LINK = WM_APP + 5;     // the pitch stream stopped by itself

constexpr UINT kTrayId = 1;
constexpr int IDC_TOGGLE = 101;
constexpr int IDC_DEVICE = 102;
constexpr int IDC_MINIMIZE = 103;
constexpr int IDC_CLOSE = 104;
constexpr int IDC_PITCH = 105;
constexpr int IDC_SLIDER = 106;
constexpr int IDC_MODE = 107;
constexpr int IDC_RESET = 108;
constexpr UINT_PTR kNoticeTimer = 2;
constexpr int kResetPitch = -1;
constexpr UINT_PTR kLinkTimer = 1;
constexpr int kMaxPitch = 12;  // semitones, up or down
constexpr int IDM_OPEN = 201;
constexpr int IDM_AUTOSTART = 202;
constexpr int IDM_EXIT = 203;
constexpr int IDM_DEVICE_ALL = 204;
constexpr int IDM_TOPMOST = 205;
constexpr int IDM_DEVICE_FIRST = 1000;

// Window layout, in 96-dpi units. The main window has every control; the small one has
// only the pause button. The title bar buttons keep their distance from the right edge.
constexpr int kHeader = 26, kCaptionButton = 24;
constexpr SIZE kMainSize = {200, 126}, kSmallSize = {112, 70};
constexpr RECT kToggleRect = {6, 32, 38, 64};
constexpr RECT kSmallToggleRect = {6, 32, 106, 64};
constexpr RECT kDeviceRect = {42, 32, 194, 64};
constexpr RECT kPitchRect = {6, 68, 46, 92};
constexpr RECT kSliderRect = {48, 68, 168, 92};
constexpr RECT kPitchValueRect = {166, 68, 196, 92};
constexpr RECT kResetRect = {6, 96, 194, 120};
struct Device {
    std::wstring id;
    std::wstring name;
    bool muted = false;
    bool pausable = true;
};

struct Mic {
    std::wstring id;
    IAudioEndpointVolume* volume;
};

HWND g_wnd, g_btnToggle, g_btnDevice, g_btnMinimize, g_btnClose, g_btnPitch, g_slider, g_btnMode, g_btnReset, g_hover;
bool g_small;             // showing the small window
const wchar_t* g_notice;  // short message shown in the title bar, or null
UINT g_dpi = 96;
UINT g_msgTaskbarCreated;
HICON g_trayIcon;
bool g_placed;  // the window has been positioned once; keep where the user drags it

IMMDeviceEnumerator* g_enum;
std::vector<Mic> g_mics;               // the microphones the button controls
std::vector<std::wstring> g_pausedIds;  // muted by us, so to be unmuted on resume
std::wstring g_wantedId;                // the user's saved choice; empty = all microphones
bool g_all = true;                      // controlling all microphones
std::wstring g_currentName;
bool g_muted;                           // every controlled microphone is muted

VoiceLink g_link;       // microphone -> pitch shift -> virtual cable
bool g_pitchOn;         // the user's choice; the link may still be unable to run
int g_pitch = kResetPitch;  // semitones
const wchar_t* g_linkProblem;  // why the link is not running, or null

template <class T>
void Release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

int Scale(int v) { return MulDiv(v, static_cast<int>(g_dpi), 96); }

SIZE WindowSize() {
    const SIZE& s = g_small ? kSmallSize : kMainSize;
    return {Scale(static_cast<int>(s.cx)), Scale(static_cast<int>(s.cy))};
}

RECT Scale(const RECT& r) {
    return {Scale(static_cast<int>(r.left)), Scale(static_cast<int>(r.top)),
            Scale(static_cast<int>(r.right)), Scale(static_cast<int>(r.bottom))};
}

// ---------------------------------------------------------------- settings

std::wstring RegRead(const wchar_t* key, const wchar_t* name) {
    wchar_t buf[1024];
    DWORD size = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ, nullptr, buf, &size)) return {};
    return buf;
}

bool RegWrite(const wchar_t* key, const wchar_t* name, const std::wstring& value) {
    return RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_SZ, value.c_str(),
                           static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

bool AutostartEnabled() { return !RegRead(kRunKey, kAppName).empty(); }

void SetAutostart(bool on) {
    if (on) {
        wchar_t path[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return;
        RegWrite(kRunKey, kAppName, L"\"" + std::wstring(path) + L"\" " + kBackgroundArg);
    } else {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kAppName);
    }
}

// Enabled on first run; after that the user's choice is kept, and the path is
// refreshed in case the exe was moved.
void InitAutostart() {
    bool firstRun = RegRead(kSettingsKey, L"Initialized").empty();
    if (firstRun) RegWrite(kSettingsKey, L"Initialized", L"1");
    if (firstRun || AutostartEnabled()) SetAutostart(true);
}

// ---------------------------------------------------------------- audio

// Both callbacks run on system threads, so they only post to the window.
// They are static objects that live as long as the process.
class VolumeCallback : public IAudioEndpointVolumeCallback {
public:
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IAudioEndpointVolumeCallback)) {
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 1; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP OnNotify(AUDIO_VOLUME_NOTIFICATION_DATA*) override {
        PostMessageW(g_wnd, WM_APP_MUTE, 0, 0);
        return S_OK;
    }
} g_volumeCallback;

class DeviceCallback : public IMMNotificationClient {
    static HRESULT Notify() {
        PostMessageW(g_wnd, WM_APP_DEVICES, 0, 0);
        return S_OK;
    }

public:
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) {
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 1; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override { return Notify(); }
    STDMETHODIMP OnDeviceAdded(LPCWSTR) override { return Notify(); }
    STDMETHODIMP OnDeviceRemoved(LPCWSTR) override { return Notify(); }
    STDMETHODIMP OnDefaultDeviceChanged(EDataFlow flow, ERole, LPCWSTR) override {
        return flow == eCapture ? Notify() : S_OK;
    }
    STDMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
} g_deviceCallback;

IAudioEndpointVolume* OpenVolume(IMMDevice* dev) {
    IAudioEndpointVolume* vol = nullptr;
    if (FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                             reinterpret_cast<void**>(&vol))))
        return nullptr;
    return vol;
}

std::wstring DeviceId(IMMDevice* dev) {
    LPWSTR id = nullptr;
    if (FAILED(dev->GetId(&id)) || !id) return {};
    std::wstring s = id;
    CoTaskMemFree(id);
    return s;
}

std::wstring DeviceName(IMMDevice* dev) {
    std::wstring name = L"Unknown microphone";
    IPropertyStore* props = nullptr;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props))) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal)
            name = v.pwszVal;
        PropVariantClear(&v);
        Release(props);
    }
    return name;
}

// VB-Audio virtual cables report that they are muted but keep passing sound at
// full level, so they must never be shown as paused.
bool IgnoresMute(const std::wstring& name) { return name.find(L"VB-Audio") != std::wstring::npos; }

std::vector<Device> ListMicrophones() {
    std::vector<Device> out;
    IMMDeviceCollection* list = nullptr;
    if (FAILED(g_enum->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &list))) return out;
    UINT count = 0;
    list->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        IMMDevice* dev = nullptr;
        if (FAILED(list->Item(i, &dev))) continue;
        Device d{DeviceId(dev), DeviceName(dev)};
        d.pausable = !IgnoresMute(d.name);
        if (IAudioEndpointVolume* vol = OpenVolume(dev)) {
            BOOL m = FALSE;
            vol->GetMute(&m);
            d.muted = m;
            Release(vol);
        }
        Release(dev);
        out.push_back(std::move(d));
    }
    Release(list);
    return out;
}

// ---------------------------------------------------------------- startup defaults

constexpr GUID kPolicyConfigClient = {0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
constexpr GUID kPolicyConfigIid = {0xf8679f50, 0x850a, 0x41cf, {0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8}};

bool SetDefaultDevice(const std::wstring& id) {
    IPolicyConfig* policy = nullptr;
    if (FAILED(CoCreateInstance(kPolicyConfigClient, nullptr, CLSCTX_ALL, kPolicyConfigIid,
                                reinterpret_cast<void**>(&policy))))
        return false;
    bool ok = true;
    for (ERole role : {eConsole, eMultimedia, eCommunications})
        if (FAILED(policy->SetDefaultEndpoint(id.c_str(), role))) ok = false;
    Release(policy);
    return ok;
}

// The first active device whose name contains `name`.
IMMDevice* FindDevice(EDataFlow flow, const std::wstring& name) {
    IMMDeviceCollection* list = nullptr;
    if (FAILED(g_enum->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &list))) return nullptr;
    UINT count = 0;
    list->GetCount(&count);
    IMMDevice* found = nullptr;
    for (UINT i = 0; i < count && !found; ++i) {
        IMMDevice* dev = nullptr;
        if (FAILED(list->Item(i, &dev))) continue;
        if (DeviceName(dev).find(name) != std::wstring::npos) found = dev;
        else Release(dev);
    }
    Release(list);
    return found;
}

// Makes the device named in the StartupDevice setting the default for playback. The
// default recording device is left alone.
bool ApplyPlaybackDefault(const std::wstring& name) {
    IMMDevice* dev = FindDevice(eRender, name);
    if (!dev) return false;
    bool ok = SetDefaultDevice(DeviceId(dev));
    Release(dev);
    return ok;
}

// Sets that device's microphone to the StartupMicVolume setting (0-100), if there is one.
bool ApplyMicLevel(const std::wstring& name) {
    IMMDevice* dev = FindDevice(eCapture, name);
    if (!dev) return false;
    bool ok = true;
    std::wstring level = RegRead(kSettingsKey, L"StartupMicVolume");
    if (!level.empty()) {
        int percent = min(100, max(0, _wtoi(level.c_str())));
        IAudioEndpointVolume* vol = OpenVolume(dev);
        ok = vol && SUCCEEDED(vol->SetMasterVolumeLevelScalar(percent / 100.0f, nullptr));
        Release(vol);
    }
    Release(dev);
    return ok;
}

// Applies both once per launch. Called again when devices change, because a USB device
// may not be ready yet at login.
void ApplyStartupDefaults() {
    static bool playbackDone = false, micDone = false;
    if (playbackDone && micDone) return;
    std::wstring name = RegRead(kSettingsKey, L"StartupDevice");
    if (!playbackDone) playbackDone = name.empty() || ApplyPlaybackDefault(name);
    if (!micDone) micDone = name.empty() || ApplyMicLevel(name);
}
// ---------------------------------------------------------------- drawing

using Gdiplus::Color;
using Gdiplus::REAL;
using Gdiplus::RectF;

struct Theme {
    Color bg, header, card, cardHover, border, text, subtext;
};

Theme CurrentTheme() {
    DWORD light = 1, size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    if (light)
        return {Color(250, 250, 250), Color(238, 239, 241), Color(255, 255, 255), Color(240, 241, 243),
                Color(205, 207, 211), Color(28, 29, 32), Color(95, 98, 105)};
    return {Color(32, 33, 36), Color(42, 43, 47), Color(48, 50, 54), Color(60, 62, 67),
            Color(78, 81, 87), Color(240, 241, 243), Color(170, 173, 180)};
}

const Color kLive(22, 128, 74), kLiveHover(18, 108, 62);
const Color kPaused(200, 45, 45), kPausedHover(174, 36, 36);
const Color kDisabled(140, 143, 149);

void RoundRect(Gdiplus::GraphicsPath& p, RectF r, REAL radius) {
    REAL d = radius * 2;
    p.AddArc(r.X, r.Y, d, d, 180, 90);
    p.AddArc(r.GetRight() - d, r.Y, d, d, 270, 90);
    p.AddArc(r.GetRight() - d, r.GetBottom() - d, d, d, 0, 90);
    p.AddArc(r.X, r.GetBottom() - d, d, d, 90, 90);
    p.CloseFigure();
}

void DrawLabel(Gdiplus::Graphics& g, const std::wstring& s, const RectF& r, REAL px, Color color,
               Gdiplus::StringAlignment align, int style = Gdiplus::FontStyleRegular) {
    Gdiplus::FontFamily family(L"Segoe UI");
    Gdiplus::Font font(&family, px, style, Gdiplus::UnitPixel);
    Gdiplus::StringFormat fmt(Gdiplus::StringFormatFlagsNoWrap);
    fmt.SetAlignment(align);
    fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    Gdiplus::SolidBrush brush(color);
    g.DrawString(s.c_str(), -1, &font, r, &fmt, &brush);
}

// Microphone glyph, with a slash through it when paused.
HICON MakeTrayIcon(int size, bool paused, bool available) {
    Gdiplus::Bitmap bmp(size, size, PixelFormat32bppARGB);
    Gdiplus::Graphics g(&bmp);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    REAL u = size / 32.0f;
    {
        Gdiplus::GraphicsPath back;
        RoundRect(back, RectF(0, 0, 32 * u - 0.5f, 32 * u - 0.5f), 8 * u);
        Gdiplus::SolidBrush fill(!available ? kDisabled : paused ? kPaused : kLive);
        g.FillPath(&fill, &back);
    }
    Gdiplus::SolidBrush white(Color(255, 255, 255));
    Gdiplus::Pen pen(Color(255, 255, 255), 2.6f * u);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    Gdiplus::GraphicsPath body;
    RoundRect(body, RectF(12 * u, 5 * u, 8 * u, 14 * u), 4 * u);
    g.FillPath(&white, &body);
    g.DrawArc(&pen, RectF(8.5f * u, 8 * u, 15 * u, 15 * u), 0, 180);
    g.DrawLine(&pen, 16 * u, 23 * u, 16 * u, 27 * u);
    if (paused && available) {
        Gdiplus::Pen gap(kPaused, 6.5f * u);
        g.DrawLine(&gap, 6 * u, 5 * u, 26 * u, 27 * u);
        g.DrawLine(&pen, 6 * u, 5 * u, 26 * u, 27 * u);
    }
    HICON icon = nullptr;
    bmp.GetHICON(&icon);
    return icon;
}

void DrawToggle(Gdiplus::Graphics& g, REAL w, REAL h, bool hover, bool pressed) {
    bool available = !g_mics.empty();
    Color c = !available ? kDisabled
              : g_muted  ? (hover || pressed ? kPausedHover : kPaused)
                         : (hover || pressed ? kLiveHover : kLive);
    Gdiplus::GraphicsPath path;
    RoundRect(path, RectF(0, 0, w - 1, h - 1), h * 0.2f);
    Gdiplus::SolidBrush fill(c), white(Color(255, 255, 255));
    g.FillPath(&fill, &path);
    g.TranslateTransform((w - h) / 2, 0);  // centre the symbol when the button is wide
    w = h;
    if (g_muted && available) {  // play = resume
        Gdiplus::PointF tri[] = {{w * 0.36f, h * 0.27f}, {w * 0.36f, h * 0.71f}, {w * 0.72f, h * 0.49f}};
        g.FillPolygon(&white, tri, 3);
    } else {  // bars = pause
        g.FillRectangle(&white, RectF(w * 0.32f, h * 0.29f, w * 0.11f, h * 0.40f));
        g.FillRectangle(&white, RectF(w * 0.54f, h * 0.29f, w * 0.11f, h * 0.40f));
    }
    g.ResetTransform();
}

void DrawDeviceButton(Gdiplus::Graphics& g, const Theme& t, REAL w, REAL h, bool hover) {
    Gdiplus::GraphicsPath path;
    RoundRect(path, RectF(0, 0, w - 1, h - 1), static_cast<REAL>(Scale(6)));
    Gdiplus::SolidBrush fill(hover ? t.cardHover : t.card);
    Gdiplus::Pen border(t.border, 1);
    g.FillPath(&fill, &path);
    g.DrawPath(&border, &path);
    REAL pad = static_cast<REAL>(Scale(8)), arrow = static_cast<REAL>(Scale(4));
    DrawLabel(g, g_currentName, RectF(pad, 0, w - pad * 3 - arrow, h), static_cast<REAL>(Scale(12)), t.text,
              Gdiplus::StringAlignmentNear);
    Gdiplus::Pen pen(t.subtext, Scale(3) / 2.0f);
    REAL cx = w - pad - arrow, cy = h / 2 - arrow / 2;
    Gdiplus::PointF chevron[] = {{cx - arrow, cy}, {cx, cy + arrow}, {cx + arrow, cy}};
    g.DrawLines(&pen, chevron, 3);
}

void DrawCaptionButton(Gdiplus::Graphics& g, const Theme& t, REAL w, REAL h, bool hover, UINT id) {
    bool close = id == IDC_CLOSE;
    g.Clear(!hover ? t.header : close ? kPaused : t.border);
    Color ink = hover && close ? Color(255, 255, 255) : t.text;
    Gdiplus::Pen pen(ink, Scale(5) / 4.0f);
    REAL cx = w / 2, cy = h / 2, r = static_cast<REAL>(Scale(4));
    if (close) {
        g.DrawLine(&pen, cx - r, cy - r, cx + r, cy + r);
        g.DrawLine(&pen, cx - r, cy + r, cx + r, cy - r);
    } else if (id == IDC_MINIMIZE) {
        g.DrawLine(&pen, cx - r, cy, cx + r, cy);
    } else {  // a window outline, with a small window inside when that is what you switch to
        g.DrawRectangle(&pen, cx - r - 1, cy - r, 2 * r + 2, 2 * r);
        Gdiplus::SolidBrush fill(ink);
        if (!g_small) g.FillRectangle(&fill, cx, cy, r + 1, r);
    }
}

void DrawResetButton(Gdiplus::Graphics& g, const Theme& t, REAL w, REAL h, bool hover) {
    Gdiplus::GraphicsPath path;
    RoundRect(path, RectF(0, 0, w - 1, h - 1), static_cast<REAL>(Scale(6)));
    Gdiplus::SolidBrush fill(hover ? t.cardHover : t.card);
    Gdiplus::Pen border(t.border, 1);
    g.FillPath(&fill, &path);
    g.DrawPath(&border, &path);
    DrawLabel(g, L"Reset", RectF(0, 0, w, h), static_cast<REAL>(Scale(12)), t.text, Gdiplus::StringAlignmentCenter);
}
void DrawPitchButton(Gdiplus::Graphics& g, const Theme& t, REAL w, REAL h, bool hover) {
    Gdiplus::GraphicsPath path;
    RoundRect(path, RectF(0, 0, w - 1, h - 1), static_cast<REAL>(Scale(6)));
    Color on = g_linkProblem ? kPaused : hover ? kLiveHover : kLive;
    Gdiplus::SolidBrush fill(g_pitchOn ? on : hover ? t.cardHover : t.card);
    Gdiplus::Pen border(g_pitchOn ? on : t.border, 1);
    g.FillPath(&fill, &path);
    g.DrawPath(&border, &path);
    DrawLabel(g, L"Pitch", RectF(0, 0, w, h), static_cast<REAL>(Scale(12)),
              g_pitchOn ? Color(255, 255, 255) : t.text, Gdiplus::StringAlignmentCenter);
}

// Paints the whole slider: a track with a mark at zero, and a round thumb.
LRESULT OnDrawSlider(const NMCUSTOMDRAW* cd) {
    if (cd->dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    RECT rc, channel, thumb;
    GetClientRect(g_slider, &rc);
    SendMessageW(g_slider, TBM_GETCHANNELRECT, 0, reinterpret_cast<LPARAM>(&channel));
    SendMessageW(g_slider, TBM_GETTHUMBRECT, 0, reinterpret_cast<LPARAM>(&thumb));
    if (rc.right <= 0 || rc.bottom <= 0) return CDRF_SKIPDEFAULT;
    Theme t = CurrentTheme();
    Gdiplus::Bitmap buffer(rc.right, rc.bottom, PixelFormat32bppPARGB);
    Gdiplus::Graphics g(&buffer);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.Clear(t.bg);
    REAL cy = rc.bottom / 2.0f, half = (thumb.right - thumb.left) / 2.0f, r = static_cast<REAL>(Scale(6));
    REAL left = channel.left + half, right = channel.right - half, mid = (left + right) / 2;
    REAL x = (thumb.left + thumb.right) / 2.0f;
    Gdiplus::Pen track(t.border, static_cast<REAL>(Scale(3))), tick(t.subtext, 1);
    g.DrawLine(&track, left, cy, right, cy);
    g.DrawLine(&tick, mid, cy - Scale(5), mid, cy + Scale(5));
    Gdiplus::SolidBrush knob(g_pitchOn && !g_linkProblem ? kLive : t.subtext);
    g.FillEllipse(&knob, x - r, cy - r, 2 * r, 2 * r);
    if (GetFocus() == g_slider) {
        Gdiplus::Pen ring(t.text, 1.5f);
        g.DrawEllipse(&ring, x - r, cy - r, 2 * r, 2 * r);
    }
    Gdiplus::Graphics screen(cd->hdc);
    screen.DrawImage(&buffer, 0, 0, static_cast<INT>(rc.right), static_cast<INT>(rc.bottom));
    return CDRF_SKIPDEFAULT;
}

void OnDrawItem(const DRAWITEMSTRUCT* di) {
    int w = di->rcItem.right, h = di->rcItem.bottom;
    if (w <= 0 || h <= 0) return;
    Theme t = CurrentTheme();
    Gdiplus::Bitmap buffer(w, h, PixelFormat32bppPARGB);
    Gdiplus::Graphics g(&buffer);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    g.Clear(t.bg);
    bool hover = g_hover == di->hwndItem;
    REAL fw = static_cast<REAL>(w), fh = static_cast<REAL>(h);
    if (di->CtlID == IDC_TOGGLE)
        DrawToggle(g, fw, fh, hover, di->itemState & ODS_SELECTED);
    else if (di->CtlID == IDC_DEVICE)
        DrawDeviceButton(g, t, fw, fh, hover);
    else if (di->CtlID == IDC_RESET)
        DrawResetButton(g, t, fw, fh, hover);
    else if (di->CtlID == IDC_PITCH)
        DrawPitchButton(g, t, fw, fh, hover);
    else
        DrawCaptionButton(g, t, fw, fh, hover, di->CtlID);
    if ((di->itemState & ODS_FOCUS) && !(di->itemState & ODS_NOFOCUSRECT)) {
        Gdiplus::GraphicsPath ring;
        REAL in = static_cast<REAL>(Scale(3));
        RoundRect(ring, RectF(in, in, fw - 2 * in - 1, fh - 2 * in - 1), static_cast<REAL>(Scale(4)));
        Gdiplus::Pen pen(di->CtlID == IDC_TOGGLE ? Color(255, 255, 255) : t.subtext, 1);
        g.DrawPath(&pen, &ring);
    }
    Gdiplus::Graphics screen(di->hDC);
    screen.DrawImage(&buffer, 0, 0, w, h);
}

void OnPaint(HWND wnd) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(wnd, &ps);
    RECT rc;
    GetClientRect(wnd, &rc);
    if (rc.right > 0 && rc.bottom > 0) {
        Theme t = CurrentTheme();
        Gdiplus::Bitmap buffer(rc.right, rc.bottom, PixelFormat32bppPARGB);
        Gdiplus::Graphics g(&buffer);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        g.Clear(t.bg);
        Gdiplus::SolidBrush header(t.header);
        g.FillRectangle(&header, 0, 0, static_cast<INT>(rc.right), Scale(kHeader));
        if (!g_small) {  // the small window has no room for text
            const wchar_t* title = g_notice         ? g_notice
                                   : g_linkProblem  ? g_linkProblem
                                   : g_mics.empty() ? L"VoicePause"
                                   : g_muted        ? L"VoicePause: paused"
                                                    : L"VoicePause: live";
            DrawLabel(g, title,
                      RectF(static_cast<REAL>(Scale(6)), 0, static_cast<REAL>(rc.right - Scale(6 + 3 * kCaptionButton)),
                            static_cast<REAL>(Scale(kHeader))),
                      static_cast<REAL>(Scale(12)), t.text, Gdiplus::StringAlignmentNear);
            RECT v = Scale(kPitchValueRect);
            std::wstring value = (g_pitch > 0 ? L"+" : L"") + std::to_wstring(g_pitch);
            DrawLabel(g, value,
                      RectF(static_cast<REAL>(v.left), static_cast<REAL>(v.top), static_cast<REAL>(v.right - v.left),
                            static_cast<REAL>(v.bottom - v.top)),
                      static_cast<REAL>(Scale(12)), t.text, Gdiplus::StringAlignmentCenter);
        }        Gdiplus::Graphics screen(dc);
        screen.DrawImage(&buffer, 0, 0, static_cast<INT>(rc.right), static_cast<INT>(rc.bottom));
    }
    EndPaint(wnd, &ps);
}

// ---------------------------------------------------------------- tray

void UpdateTray() {
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_wnd;
    nid.uID = kTrayId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    HICON icon = MakeTrayIcon(GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem()), g_muted, !g_mics.empty());
    nid.hIcon = icon;
    std::wstring tip = g_mics.empty() ? L"VoicePause: no microphone"
                                 : (g_muted ? L"Paused: " : L"Live: ") + g_currentName;
    lstrcpynW(nid.szTip, tip.c_str(), ARRAYSIZE(nid.szTip));
    if (!Shell_NotifyIconW(NIM_MODIFY, &nid) && Shell_NotifyIconW(NIM_ADD, &nid)) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }
    if (g_trayIcon) DestroyIcon(g_trayIcon);
    g_trayIcon = icon;
}

void RemoveTray() {
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_wnd;
    nid.uID = kTrayId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

// ---------------------------------------------------------------- state

bool IsMuted(const Mic& mic) {
    BOOL muted = FALSE;
    return SUCCEEDED(mic.volume->GetMute(&muted)) && muted;
}

void Refresh() {
    g_muted = !g_mics.empty() && std::all_of(g_mics.begin(), g_mics.end(), IsMuted);
    g_link.silent = g_muted;  // the pitch source may not be one of the muted microphones
    // Window text is what screen readers announce for the custom-drawn buttons.
    SetWindowTextW(g_btnToggle, g_muted ? L"Resume microphone" : L"Pause microphone");
    SetWindowTextW(g_btnDevice, (L"Microphone: " + g_currentName).c_str());
    EnableWindow(g_btnToggle, !g_mics.empty());
    SetWindowTextW(g_btnPitch, g_pitchOn ? L"Turn pitch change off" : L"Turn pitch change on");
    RedrawWindow(g_wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
    UpdateTray();
}

// The ids we muted are saved, so resume still works after a restart.
void SavePausedIds() {
    std::wstring joined;
    for (const auto& id : g_pausedIds) joined += id + L"|";
    RegWrite(kSettingsKey, L"PausedIds", joined);
}

void LoadPausedIds() {
    std::wstring joined = RegRead(kSettingsKey, L"PausedIds");
    for (size_t start = 0, end; (end = joined.find(L'|', start)) != std::wstring::npos; start = end + 1)
        g_pausedIds.push_back(joined.substr(start, end - start));
}

bool PausedByUs(const std::wstring& id) {
    return std::find(g_pausedIds.begin(), g_pausedIds.end(), id) != g_pausedIds.end();
}

// Mutes every controlled microphone that is live. Returns false if any refused.
bool PauseAll() {
    bool ok = true;
    for (const Mic& mic : g_mics) {
        if (IsMuted(mic)) continue;
        if (FAILED(mic.volume->SetMute(TRUE, nullptr))) ok = false;
        else if (!PausedByUs(mic.id)) g_pausedIds.push_back(mic.id);
    }
    SavePausedIds();
    return ok;
}

// Unmutes the microphones we muted. If none of them were muted by us, unmutes them all.
bool ResumeAll() {
    bool any = std::any_of(g_mics.begin(), g_mics.end(), [](const Mic& m) { return PausedByUs(m.id); });
    bool ok = true;
    for (const Mic& mic : g_mics) {
        if (any && !PausedByUs(mic.id)) continue;
        if (FAILED(mic.volume->SetMute(FALSE, nullptr))) ok = false;
        else g_pausedIds.erase(std::remove(g_pausedIds.begin(), g_pausedIds.end(), mic.id), g_pausedIds.end());
    }
    SavePausedIds();
    return ok;
}

void ReleaseMics() {
    for (Mic& mic : g_mics) {
        mic.volume->UnregisterControlChangeNotify(&g_volumeCallback);
        Release(mic.volume);
    }
    g_mics.clear();
}

// The microphone to pitch-shift: the one named in the PitchSource setting if there is
// one, else the one chosen in the list, else the StartupDevice one, else the Windows
// default. Never the cable itself, which would loop.
std::wstring PitchSourceId() {
    std::wstring source = RegRead(kSettingsKey, L"PitchSource");
    if (!source.empty()) {
        IMMDevice* mic = FindDevice(eCapture, source);
        if (!mic) return {};
        std::wstring micId = IgnoresMute(DeviceName(mic)) ? std::wstring() : DeviceId(mic);
        Release(mic);
        return micId;
    }
    if (!g_all) return g_wantedId;
    std::wstring name = RegRead(kSettingsKey, L"StartupDevice");
    IMMDevice* dev = name.empty() ? nullptr : FindDevice(eCapture, name);
    if (!dev && FAILED(g_enum->GetDefaultAudioEndpoint(eCapture, eConsole, &dev))) return {};
    std::wstring id = IgnoresMute(DeviceName(dev)) ? std::wstring() : DeviceId(dev);
    Release(dev);
    return id;
}

// Starts, restarts or stops the pitch stream to match the settings and devices.
void UpdateLink() {
    KillTimer(g_wnd, kLinkTimer);
    g_linkProblem = nullptr;
    g_link.semitones = static_cast<float>(g_pitch);
    if (!g_pitchOn) {
        g_link.Stop();
        return;
    }
    std::wstring source = PitchSourceId(), target;
    if (IMMDevice* cable = FindDevice(eRender, L"CABLE Input")) {
        target = DeviceId(cable);
        Release(cable);
    }
    if (source.empty() || target.empty()) {
        g_link.Stop();
        g_linkProblem = source.empty() ? L"Pitch: no mic" : L"Pitch: no cable";
    } else if (!g_link.Running() || !g_link.Connects(source, target)) {
        g_link.Start(source, target, g_wnd, WM_APP_LINK);
    }
}

void TogglePitch() {
    g_pitchOn = !g_pitchOn;
    RegWrite(kSettingsKey, L"PitchOn", g_pitchOn ? L"1" : L"0");
    UpdateLink();
    Refresh();
}

void SetPitch(int semitones) {
    g_pitch = semitones;
    g_link.semitones = static_cast<float>(semitones);
    SendMessageW(g_slider, TBM_SETPOS, TRUE, semitones);
    RegWrite(kSettingsKey, L"Pitch", std::to_wstring(semitones));
}

// The Reset button: the standard pitch, default speakers and microphone level.
void ResetAudio() {
    SetPitch(kResetPitch);
    std::wstring name = RegRead(kSettingsKey, L"StartupDevice");
    bool ok = true;
    if (!name.empty()) {
        bool playback = ApplyPlaybackDefault(name), mic = ApplyMicLevel(name);
        ok = playback && mic;
    }
    g_notice = ok ? L"Reset done" : L"Device not found";
    SetTimer(g_wnd, kNoticeTimer, 2000, nullptr);
    Refresh();
}

void LoadPitch() {
    g_pitchOn = RegRead(kSettingsKey, L"PitchOn") == L"1";
    std::wstring saved = RegRead(kSettingsKey, L"Pitch");
    if (!saved.empty()) g_pitch = min(kMaxPitch, max(-kMaxPitch, _wtoi(saved.c_str())));
    SendMessageW(g_slider, TBM_SETPOS, TRUE, g_pitch);
}

// Attach to the chosen microphone, or to all of them if none is chosen or it is absent.
void AttachMics() {
    bool keepPaused = g_all && g_muted;
    ReleaseMics();

    std::vector<Device> devices = ListMicrophones();
    auto chosen = std::find_if(devices.begin(), devices.end(),
                               [](const Device& d) { return d.pausable && d.id == g_wantedId; });
    g_all = chosen == devices.end();
    g_currentName = g_all ? L"All microphones" : chosen->name;
    for (const Device& d : devices) {
        if (!d.pausable || (!g_all && d.id != g_wantedId)) continue;
        IMMDevice* dev = nullptr;
        if (FAILED(g_enum->GetDevice(d.id.c_str(), &dev))) continue;
        if (IAudioEndpointVolume* vol = OpenVolume(dev)) {
            vol->RegisterControlChangeNotify(&g_volumeCallback);
            g_mics.push_back({d.id, vol});
        }
        Release(dev);
    }
    if (g_mics.empty()) g_currentName = L"No microphone";
    // A microphone plugged in while everything is paused must not go live.
    if (keepPaused && g_all) PauseAll();
    UpdateLink();
    Refresh();
}

void ToggleMute() {
    if (g_mics.empty()) return;
    Refresh();
    if (!(g_muted ? ResumeAll() : PauseAll())) MessageBeep(MB_ICONERROR);
    Refresh();
}

// ---------------------------------------------------------------- window

// On unless the user has turned it off.
bool TopmostEnabled() { return RegRead(kSettingsKey, L"AlwaysOnTop") != L"0"; }

void ApplyTopmost() {
    SetWindowPos(g_wnd, TopmostEnabled() ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void LayoutButtons() {
    auto place = [](HWND control, RECT r, bool visible) {
        r = Scale(r);
        MoveWindow(control, r.left, r.top, r.right - r.left, r.bottom - r.top, FALSE);
        ShowWindow(control, visible ? SW_SHOWNA : SW_HIDE);
    };
    LONG right = (g_small ? kSmallSize : kMainSize).cx;
    for (HWND button : {g_btnClose, g_btnMinimize, g_btnMode}) {
        place(button, {right - kCaptionButton, 0, right, kHeader}, true);
        right -= kCaptionButton;
    }
    place(g_btnToggle, g_small ? kSmallToggleRect : kToggleRect, true);
    place(g_btnDevice, kDeviceRect, !g_small);
    place(g_btnPitch, kPitchRect, !g_small);
    place(g_slider, kSliderRect, !g_small);
    place(g_btnReset, kResetRect, !g_small);
    SendMessageW(g_slider, TBM_SETTHUMBLENGTH, Scale(14), 0);
    SetWindowTextW(g_btnMode, g_small ? L"Switch to main window" : L"Switch to small window");
}

// Switches between the main and the small window. The top right corner stays put, so the
// button can be clicked again without moving the mouse, unless that would go off screen.
void SetSmall(bool small) {
    g_small = small;
    RegWrite(kSettingsKey, L"SmallWindow", small ? L"1" : L"0");
    if (!g_placed) return;  // PlaceWindow will use the new size
    if (IsIconic(g_wnd)) ShowWindow(g_wnd, SW_RESTORE);
    RECT r;
    GetWindowRect(g_wnd, &r);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromWindow(g_wnd, MONITOR_DEFAULTTONEAREST), &mi);
    SIZE size = WindowSize();
    LONG x = max(mi.rcWork.left, min(r.right, mi.rcWork.right) - size.cx);
    LONG y = max(mi.rcWork.top, min(r.top, mi.rcWork.bottom - size.cy));
    if (small) SetFocus(g_btnToggle);  // the focused control may be about to disappear
    SetWindowPos(g_wnd, nullptr, x, y, size.cx, size.cy, SWP_NOZORDER | SWP_NOACTIVATE);
    LayoutButtons();
    RedrawWindow(g_wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}
// Puts the window next to the taskbar, on the monitor that has the cursor.
void PlaceWindow() {
    POINT pt;
    GetCursorPos(&pt);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi);
    // Moving first makes Windows update the window's dpi for that monitor.
    SetWindowPos(g_wnd, nullptr, mi.rcWork.left, mi.rcWork.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    g_dpi = GetDpiForWindow(g_wnd);

    SIZE size = WindowSize();
    int w = size.cx, h = size.cy, gap = Scale(12);
    bool taskbarLeft = mi.rcWork.left > mi.rcMonitor.left;
    bool taskbarTop = mi.rcWork.top > mi.rcMonitor.top;
    int x = taskbarLeft ? mi.rcWork.left + gap : mi.rcWork.right - w - gap;
    int y = taskbarTop ? mi.rcWork.top + gap : mi.rcWork.bottom - h - gap;
    SetWindowPos(g_wnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    LayoutButtons();
    g_placed = true;
}

void OpenWindow() {
    if (IsIconic(g_wnd)) ShowWindow(g_wnd, SW_RESTORE);
    // Also re-place it if its monitor has been disconnected.
    if (!g_placed || !MonitorFromWindow(g_wnd, MONITOR_DEFAULTTONULL)) PlaceWindow();
    Refresh();
    ShowWindow(g_wnd, SW_SHOW);
    ApplyTopmost();
    SetForegroundWindow(g_wnd);
}

void ShowDeviceMenu() {
    std::vector<Device> mics = ListMicrophones();
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | (g_all ? MF_CHECKED : 0), IDM_DEVICE_ALL, L"All microphones");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    for (size_t i = 0; i < mics.size(); ++i) {
        std::wstring label;
        for (wchar_t c : mics[i].name) label.append(c == L'&' ? 2 : 1, c);
        if (!mics[i].pausable) label += L" - can't be paused";
        else if (mics[i].muted) label += L" (paused)";
        UINT flags = MF_STRING | (mics[i].pausable ? 0 : MF_GRAYED) |
                     (!g_all && mics[i].id == g_wantedId ? MF_CHECKED : 0);
        AppendMenuW(menu, flags, IDM_DEVICE_FIRST + i, label.c_str());
    }
    RECT r;
    GetWindowRect(g_btnDevice, &r);
    TPMPARAMS avoid = {sizeof(avoid), r};
    int cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_VERTICAL, r.left, r.bottom, g_wnd, &avoid);
    DestroyMenu(menu);
    if (cmd == IDM_DEVICE_ALL) g_wantedId.clear();
    else if (cmd >= IDM_DEVICE_FIRST) g_wantedId = mics[cmd - IDM_DEVICE_FIRST].id;
    else return;
    RegWrite(kSettingsKey, L"Device", g_wantedId);
    AttachMics();
}

void ShowTrayMenu(int x, int y) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, IDM_OPEN, L"Open");
    AppendMenuW(menu, MF_STRING | (g_mics.empty() ? MF_GRAYED : 0), IDC_TOGGLE,
                g_muted ? L"Resume microphone" : L"Pause microphone");
    AppendMenuW(menu, MF_STRING | (g_pitchOn ? MF_CHECKED : 0), IDC_PITCH, L"Change pitch");
    AppendMenuW(menu, MF_STRING, IDC_RESET, L"Reset");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_small ? MF_CHECKED : 0), IDC_MODE, L"Small window");
    AppendMenuW(menu, MF_STRING | (TopmostEnabled() ? MF_CHECKED : 0), IDM_TOPMOST, L"Always on top");
    AppendMenuW(menu, MF_STRING | (AutostartEnabled() ? MF_CHECKED : 0), IDM_AUTOSTART, L"Start with Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit");
    SetMenuDefaultItem(menu, IDM_OPEN, FALSE);
    SetForegroundWindow(g_wnd);  // so the menu closes when clicking elsewhere
    int cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, x, y, g_wnd, nullptr);
    PostMessageW(g_wnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (cmd) PostMessageW(g_wnd, WM_COMMAND, cmd, 0);
}

LRESULT CALLBACK ButtonProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_MOUSEMOVE && g_hover != wnd) {
        g_hover = wnd;
        TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, wnd, 0};
        TrackMouseEvent(&tme);
        InvalidateRect(wnd, nullptr, FALSE);
    } else if (msg == WM_MOUSELEAVE) {
        if (g_hover == wnd) g_hover = nullptr;
        InvalidateRect(wnd, nullptr, FALSE);
    } else if (msg == WM_ERASEBKGND) {
        return 1;
    }
    return DefSubclassProc(wnd, msg, wp, lp);
}

LRESULT CALLBACK WndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g_msgTaskbarCreated && msg != 0) {  // Explorer (re)started
        UpdateTray();
        return 0;
    }
    switch (msg) {
        case WM_APP_TRAY:
            if (LOWORD(lp) == NIN_SELECT || LOWORD(lp) == NIN_KEYSELECT || LOWORD(lp) == WM_CONTEXTMENU)
                ShowTrayMenu(GET_X_LPARAM(wp), GET_Y_LPARAM(wp));
            return 0;
        case WM_APP_DEVICES:
            ApplyStartupDefaults();
            AttachMics();
            return 0;
        case WM_APP_MUTE:
            Refresh();
            return 0;
        case WM_APP_SHOW:
            OpenWindow();
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case IDC_TOGGLE: ToggleMute(); break;
                case IDC_PITCH: TogglePitch(); break;
                case IDC_RESET: ResetAudio(); break;
                case IDC_MODE: SetSmall(!g_small); break;
                case IDC_DEVICE: ShowDeviceMenu(); break;
                case IDC_MINIMIZE: ShowWindow(wnd, SW_MINIMIZE); break;
                case IDC_CLOSE: ShowWindow(wnd, SW_HIDE); break;
                case IDOK:  // Enter activates the focused button
                    if (HWND focus = GetFocus(); focus && focus != wnd) SendMessageW(focus, BM_CLICK, 0, 0);
                    break;
                case IDCANCEL: ShowWindow(wnd, SW_HIDE); break;  // Esc
                case IDM_OPEN: OpenWindow(); break;
                case IDM_AUTOSTART: SetAutostart(!AutostartEnabled()); break;
                case IDM_TOPMOST:
                    RegWrite(kSettingsKey, L"AlwaysOnTop", TopmostEnabled() ? L"0" : L"1");
                    ApplyTopmost();
                    break;
                case IDM_EXIT: DestroyWindow(wnd); break;
            }
            return 0;
        case WM_NCHITTEST: {  // the title bar drags the window
            POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(wnd, &pt);
            return pt.y < Scale(kHeader) || g_small ? HTCAPTION : HTCLIENT;
        }
        case WM_DPICHANGED: {  // dragged to a monitor with another scale
            g_dpi = HIWORD(wp);
            const RECT* r = reinterpret_cast<const RECT*>(lp);
            SIZE size = WindowSize();
            SetWindowPos(wnd, nullptr, r->left, r->top, size.cx, size.cy, SWP_NOZORDER | SWP_NOACTIVATE);
            LayoutButtons();
            RedrawWindow(wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
            return 0;
        }
        case WM_SETFOCUS:
            SetFocus(g_mics.empty() ? g_btnDevice : g_btnToggle);
            return 0;
        case WM_APP_LINK:  // try again shortly, e.g. while a device is reconfigured
            if (g_pitchOn && !g_link.Running()) {
                g_linkProblem = L"Pitch: audio error";
                Refresh();
                SetTimer(wnd, kLinkTimer, 2000, nullptr);
            }
            return 0;
        case WM_TIMER:
            if (wp == kNoticeTimer) {
                KillTimer(wnd, kNoticeTimer);
                g_notice = nullptr;
                InvalidateRect(wnd, nullptr, FALSE);
            } else if (wp == kLinkTimer) {
                UpdateLink();
                Refresh();
            }
            return 0;
        case WM_HSCROLL:
            g_pitch = static_cast<int>(SendMessageW(g_slider, TBM_GETPOS, 0, 0));
            g_link.semitones = static_cast<float>(g_pitch);
            if (LOWORD(wp) == TB_ENDTRACK) RegWrite(kSettingsKey, L"Pitch", std::to_wstring(g_pitch));
            InvalidateRect(wnd, nullptr, FALSE);
            return 0;
        case WM_NOTIFY: {
            auto* hdr = reinterpret_cast<const NMHDR*>(lp);
            if (hdr->idFrom == IDC_SLIDER && hdr->code == static_cast<UINT>(NM_CUSTOMDRAW))
                return OnDrawSlider(reinterpret_cast<const NMCUSTOMDRAW*>(lp));
            break;
        }
        case WM_DRAWITEM:
            OnDrawItem(reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
            return TRUE;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            OnPaint(wnd);
            return 0;
        case WM_CLOSE:  // keep running in the tray
            ShowWindow(wnd, SW_HIDE);
            return 0;
        case WM_DESTROY:
            RemoveTray();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

bool CreateUi(HINSTANCE inst) {
    INITCOMMONCONTROLSEX controls = {sizeof(controls), ICC_BAR_CLASSES};
    InitCommonControlsEx(&controls);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kWndClass;
    if (!RegisterClassExW(&wc)) return false;
    g_wnd = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_CONTROLPARENT, kWndClass, kAppName,
                            WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN, 0, 0, kMainSize.cx, kMainSize.cy, nullptr,
                            nullptr, inst, nullptr);
    if (!g_wnd) return false;
    DWORD round = 2;  // DWMWCP_ROUND (Windows 11; ignored on Windows 10)
    DwmSetWindowAttribute(g_wnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round, sizeof(round));

    auto button = [&](int id, const wchar_t* text) {
        HWND b = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 10, 10,
                                 g_wnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), inst, nullptr);
        SetWindowSubclass(b, ButtonProc, 0, 0);
        return b;
    };
    g_btnToggle = button(IDC_TOGGLE, L"");
    g_btnDevice = button(IDC_DEVICE, L"");
    g_btnPitch = button(IDC_PITCH, L"");
    g_slider = CreateWindowExW(0, TRACKBAR_CLASSW, L"Pitch in semitones",
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_HORZ | TBS_BOTH | TBS_NOTICKS | TBS_FIXEDLENGTH,
                               0, 0, 10, 10, g_wnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_SLIDER)), inst,
                               nullptr);
    SendMessageW(g_slider, TBM_SETRANGEMIN, FALSE, -kMaxPitch);
    SendMessageW(g_slider, TBM_SETRANGEMAX, FALSE, kMaxPitch);
    SendMessageW(g_slider, TBM_SETPAGESIZE, 0, 1);
    g_btnReset = button(IDC_RESET, L"Reset");
    g_btnMode = button(IDC_MODE, L"");
    g_btnMinimize = button(IDC_MINIMIZE, L"Minimize");
    g_btnClose = button(IDC_CLOSE, L"Close to tray");
    return true;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdLine, int) {
    bool background = wcsstr(cmdLine, kBackgroundArg) != nullptr;

    CreateMutexW(nullptr, FALSE, L"Local\\VoicePause.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(kWndClass, nullptr);
        if (other && !background) {
            DWORD pid = 0;
            GetWindowThreadProcessId(other, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(other, WM_APP_SHOW, 0, 0);
        }
        return 0;
    }

    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    Gdiplus::GdiplusStartupInput gdiInput;
    ULONG_PTR gdiToken = 0;
    Gdiplus::GdiplusStartup(&gdiToken, &gdiInput, nullptr);

    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&g_enum)))) {
        MessageBoxW(nullptr, L"Windows audio is not available.", kAppName, MB_ICONERROR);
        return 1;
    }

    g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (!CreateUi(inst)) return 1;
    InitAutostart();
    g_wantedId = RegRead(kSettingsKey, L"Device");
    LoadPausedIds();
    LoadPitch();
    g_small = RegRead(kSettingsKey, L"SmallWindow") == L"1";
    ApplyStartupDefaults();
    AttachMics();
    g_enum->RegisterEndpointNotificationCallback(&g_deviceCallback);
    if (!background) OpenWindow();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(g_wnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_enum->UnregisterEndpointNotificationCallback(&g_deviceCallback);
    g_link.Stop();
    ReleaseMics();
    Release(g_enum);
    if (g_trayIcon) DestroyIcon(g_trayIcon);
    Gdiplus::GdiplusShutdown(gdiToken);
    CoUninitialize();
    return 0;
}
