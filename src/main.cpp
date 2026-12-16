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

constexpr UINT kTrayId = 1;
constexpr int IDC_TOGGLE = 101;
constexpr int IDC_DEVICE = 102;
constexpr int IDC_MINIMIZE = 103;
constexpr int IDC_CLOSE = 104;
constexpr int IDM_OPEN = 201;
constexpr int IDM_AUTOSTART = 202;
constexpr int IDM_EXIT = 203;
constexpr int IDM_DEVICE_ALL = 204;
constexpr int IDM_TOPMOST = 205;
constexpr int IDM_DEVICE_FIRST = 1000;

// Window layout, in 96-dpi units: a title bar, then one row with the button and the list.
constexpr int kWidth = 200, kHeight = 70, kHeader = 26;
constexpr RECT kMinimizeRect = {144, 0, 172, 26};
constexpr RECT kCloseRect = {172, 0, 200, 26};
constexpr RECT kToggleRect = {6, 32, 38, 64};
constexpr RECT kDeviceRect = {42, 32, 194, 64};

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

HWND g_wnd, g_btnToggle, g_btnDevice, g_btnMinimize, g_btnClose, g_hover;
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

template <class T>
void Release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

int Scale(int v) { return MulDiv(v, static_cast<int>(g_dpi), 96); }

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
    RoundRect(path, RectF(0, 0, w - 1, h - 1), w * 0.2f);
    Gdiplus::SolidBrush fill(c), white(Color(255, 255, 255));
    g.FillPath(&fill, &path);
    if (g_muted && available) {  // play = resume
        Gdiplus::PointF tri[] = {{w * 0.36f, h * 0.27f}, {w * 0.36f, h * 0.71f}, {w * 0.72f, h * 0.49f}};
        g.FillPolygon(&white, tri, 3);
    } else {  // bars = pause
        g.FillRectangle(&white, RectF(w * 0.32f, h * 0.29f, w * 0.11f, h * 0.40f));
        g.FillRectangle(&white, RectF(w * 0.54f, h * 0.29f, w * 0.11f, h * 0.40f));
    }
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

void DrawCaptionButton(Gdiplus::Graphics& g, const Theme& t, REAL w, REAL h, bool hover, bool close) {
    g.Clear(!hover ? t.header : close ? kPaused : t.border);
    Gdiplus::Pen pen(hover && close ? Color(255, 255, 255) : t.text, Scale(5) / 4.0f);
    REAL cx = w / 2, cy = h / 2, r = static_cast<REAL>(Scale(4));
    if (close) {
        g.DrawLine(&pen, cx - r, cy - r, cx + r, cy + r);
        g.DrawLine(&pen, cx - r, cy + r, cx + r, cy - r);
    } else {
        g.DrawLine(&pen, cx - r, cy, cx + r, cy);
    }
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
    else
        DrawCaptionButton(g, t, fw, fh, hover, di->CtlID == IDC_CLOSE);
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
        const wchar_t* title = g_mics.empty() ? L"VoicePause" : g_muted ? L"VoicePause: paused" : L"VoicePause: live";
        DrawLabel(g, title,
                  RectF(static_cast<REAL>(Scale(6)), 0, static_cast<REAL>(Scale(kMinimizeRect.left - 6)),
                        static_cast<REAL>(Scale(kHeader))),
                  static_cast<REAL>(Scale(12)), t.text, Gdiplus::StringAlignmentNear);
        Gdiplus::Graphics screen(dc);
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
    // Window text is what screen readers announce for the custom-drawn buttons.
    SetWindowTextW(g_btnToggle, g_muted ? L"Resume microphone" : L"Pause microphone");
    SetWindowTextW(g_btnDevice, (L"Microphone: " + g_currentName).c_str());
    EnableWindow(g_btnToggle, !g_mics.empty());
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
    auto place = [](HWND button, const RECT& rect) {
        RECT r = Scale(rect);
        MoveWindow(button, r.left, r.top, r.right - r.left, r.bottom - r.top, FALSE);
    };
    place(g_btnToggle, kToggleRect);
    place(g_btnDevice, kDeviceRect);
    place(g_btnMinimize, kMinimizeRect);
    place(g_btnClose, kCloseRect);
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

    int w = Scale(kWidth), h = Scale(kHeight), gap = Scale(12);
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
            return pt.y < Scale(kHeader) ? HTCAPTION : HTCLIENT;
        }
        case WM_DPICHANGED: {  // dragged to a monitor with another scale
            g_dpi = HIWORD(wp);
            const RECT* r = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(wnd, nullptr, r->left, r->top, Scale(kWidth), Scale(kHeight),
                         SWP_NOZORDER | SWP_NOACTIVATE);
            LayoutButtons();
            RedrawWindow(wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
            return 0;
        }
        case WM_SETFOCUS:
            SetFocus(g_mics.empty() ? g_btnDevice : g_btnToggle);
            return 0;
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
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kWndClass;
    if (!RegisterClassExW(&wc)) return false;
    g_wnd = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_CONTROLPARENT, kWndClass, kAppName,
                            WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN, 0, 0, kWidth, kHeight, nullptr,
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
    ReleaseMics();
    Release(g_enum);
    if (g_trayIcon) DestroyIcon(g_trayIcon);
    Gdiplus::GdiplusShutdown(gdiToken);
    CoUninitialize();
    return 0;
}
