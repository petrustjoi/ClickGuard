// ClickGuard - settings window, tray icon and app lifecycle.
//
// The window is fully custom-drawn with GDI+ (anti-aliased, DPI-aware) and
// follows the Windows light/dark app theme.
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <objbase.h>
#include <gdiplus.h>

#include <string>

#include "engine.h"
#include "install.h"
#include "resource.h"
#include "version.h"

using namespace Gdiplus;

namespace {

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------
const wchar_t* kClass = L"ClickGuardWnd";
const wchar_t* kMutex = L"Local\\ClickGuard.SingleInstance";
const wchar_t* kSettingsKey = L"Software\\ClickGuard";

enum { WM_TRAY = WM_APP + 10, WM_APP_SHOW, WM_APP_EXIT, WM_APP_UPDATER };
static_assert(WM_APP_EXIT == Inst::kMsgAppExit, "WM_APP_EXIT must match Inst::kMsgAppExit");
enum { TIMER_ANIM = 1, TIMER_REFRESH, TIMER_SAVE, TIMER_TRAY_RETRY };

#ifndef WM_WTSSESSION_CHANGE
#define WM_WTSSESSION_CHANGE 0x02B1
#endif
#ifndef WTS_CONSOLE_CONNECT
#define WTS_CONSOLE_CONNECT 0x1
#endif
#ifndef WTS_REMOTE_CONNECT
#define WTS_REMOTE_CONNECT 0x3
#endif
#ifndef WTS_SESSION_LOGON
#define WTS_SESSION_LOGON 0x5
#endif
#ifndef WTS_SESSION_UNLOCK
#define WTS_SESSION_UNLOCK 0x8
#endif
#ifndef PBT_POWERSETTINGCHANGE
#define PBT_POWERSETTINGCHANGE 0x8013
#endif
#ifndef PBT_APMRESUMECRITICAL
#define PBT_APMRESUMECRITICAL 0x0006
#endif

const GUID kGuidConsoleDisplayState = {
    0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}
};

enum Id {
    ID_NONE = 0, ID_MASTER, ID_SLIDER,
    ID_CHIP0, ID_CHIP1, ID_CHIP2, ID_CHIP3, ID_CHIP4, ID_CHIP5,
    ID_PILL_L, ID_PILL_R, ID_PILL_M, ID_STARTUP, ID_DRAG, ID_RESET,
    ID_INSTALL, ID_REINSTALL, ID_UNINSTALL, ID_CHECK_UPDATE, ID_COUNT
};

enum {
    CMD_OPEN = 100, CMD_TOGGLE, CMD_DRAG, CMD_STARTUP, CMD_CHECK_UPDATE,
    CMD_INSTALL, CMD_REINSTALL, CMD_UNINSTALL, CMD_EXIT, CMD_TH_BASE = 1000
};

const REAL W = 460, H = 588;  // client size in DIPs
const int TH_MIN = 10, TH_MAX = 250;
const int kChips[6] = {30, 50, 80, 100, 120, 150};
const int kMenuPresets[] = {30, 50, 60, 80, 100, 120, 150, 200};
const REAL SL_X0 = 38, SL_X1 = 422, SL_Y = 164;

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
struct Settings {
    bool enabled = true;
    int threshold = 80;
    DWORD buttons = Engine::BTN_LEFT;
    bool dragSafe = true;
    bool trayHintShown = false;
} S;

struct Palette {
    Color bg, card, border, text, muted, accent, accent2, track, toggleOff, knobOff, hover,
        chip, danger, success, warn;
} P;

enum class UpdStage { Idle, Checking, Downloading, Installing, UpToDate, Error };

HINSTANCE g_inst;
HWND g_hwnd;
HANDLE g_mutex;
NOTIFYICONDATAW g_nid;
bool g_trayAdded = false;
UINT WM_TASKBARCREATED;
HICON g_icoTray, g_icoTrayPaused, g_icoLarge, g_icoHeader;
REAL g_scale = 1.0f;
bool g_dark = true;
bool g_installed = false, g_fromInstall = false, g_startup = false, g_updateAvailable = false;
std::wstring g_installedVer;
int g_hover = ID_NONE, g_pressed = ID_NONE;
bool g_dragSlider = false, g_tracking = false;
bool g_noSave = false;
LONG g_lastBlocked = -1;
float g_anim[ID_COUNT];

UpdStage g_updStage = UpdStage::Idle;
int g_uiUpdPct = -1;
std::wstring g_uiUpdVer;
int g_updPct = -1;
std::wstring g_updVer, g_updPath, g_updErr;
SRWLOCK g_updLock = SRWLOCK_INIT;
volatile LONG g_updBusy = 0, g_updCancel = 0;
HANDLE g_updThread = nullptr;

HMODULE g_wtsMod = nullptr;
bool g_wtsRegistered = false;
HPOWERNOTIFY g_suspendNotify = nullptr;
HPOWERNOTIFY g_displayNotify = nullptr;
bool g_displayWasOff = false;

FontFamily *g_famRegular, *g_famSemi;
Font *fTitle, *fBody, *fSub, *fValue, *fUnit, *fChip, *fStat;

HDC g_bufDc = nullptr;
HBITMAP g_bufBmp = nullptr;
HGDIOBJ g_bufOld = nullptr;
int g_bufW = 0, g_bufH = 0;

void FreeBackbuffer() {
    if (g_bufDc) {
        if (g_bufOld) { SelectObject(g_bufDc, g_bufOld); g_bufOld = nullptr; }
        if (g_bufBmp) { DeleteObject(g_bufBmp); g_bufBmp = nullptr; }
        DeleteDC(g_bufDc);
        g_bufDc = nullptr;
    }
    g_bufW = 0;
    g_bufH = 0;
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
template <class T> T Clamp(T v, T lo, T hi) { return v < lo ? lo : (v > hi ? hi : v); }

Color A(const Color& c, BYTE a) { return Color(a, c.GetR(), c.GetG(), c.GetB()); }
Color Mix(const Color& a, const Color& b, float t) {
    auto L = [t](BYTE x, BYTE y) { return (BYTE)(x + (y - x) * t + 0.5f); };
    return Color(L(a.GetA(), b.GetA()), L(a.GetR(), b.GetR()), L(a.GetG(), b.GetG()),
                 L(a.GetB(), b.GetB()));
}

void RoundRect(GraphicsPath& p, const RectF& r, REAL rad) {
    rad = Clamp(rad, 0.5f, (r.Height < r.Width ? r.Height : r.Width) / 2);
    REAL d = rad * 2;
    p.AddArc(r.X, r.Y, d, d, 180, 90);
    p.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
    p.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
    p.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
    p.CloseFigure();
}

void FillRound(Graphics& g, const RectF& r, REAL rad, const Brush& b) {
    GraphicsPath p;
    RoundRect(p, r, rad);
    g.FillPath(&b, &p);
}
void StrokeRound(Graphics& g, const RectF& r, REAL rad, const Color& c, REAL w = 1) {
    GraphicsPath p;
    RoundRect(p, r, rad);
    Pen pen(c, w);
    g.DrawPath(&pen, &p);
}

enum Align { LEFT, CENTER, RIGHT };
void Text(Graphics& g, const std::wstring& s, Font* f, const Color& c, RectF r, Align al = LEFT,
          bool vcenter = false) {
    StringFormat sf(StringFormat::GenericTypographic());
    sf.SetFormatFlags(sf.GetFormatFlags() | StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
    sf.SetAlignment(al == LEFT ? StringAlignmentNear
                               : al == CENTER ? StringAlignmentCenter : StringAlignmentFar);
    sf.SetLineAlignment(vcenter ? StringAlignmentCenter : StringAlignmentNear);
    sf.SetTrimming(StringTrimmingEllipsisCharacter);
    SolidBrush b(c);
    g.DrawString(s.c_str(), (INT)s.size(), f, r, &sf, &b);
}
void Text(Graphics& g, const std::wstring& s, Font* f, const Color& c, REAL x, REAL y) {
    Text(g, s, f, c, RectF(x, y, 2000, 200));
}
REAL TextWidth(Graphics& g, const std::wstring& s, Font* f) {
    RectF out;
    g.MeasureString(s.c_str(), (INT)s.size(), f, PointF(0, 0), StringFormat::GenericTypographic(),
                    &out);
    return out.Width;
}

std::wstring Fmt(const wchar_t* fmt, long v) {
    wchar_t b[128];
    swprintf(b, 128, fmt, v);
    return b;
}
std::wstring Thousands(long v) {
    std::wstring s = Fmt(L"%ld", v), out;
    int n = 0;
    for (int i = (int)s.size() - 1; i >= 0; --i) {
        out.insert(out.begin(), s[i]);
        if (++n % 3 == 0 && i > 0) out.insert(out.begin(), L',');
    }
    return out;
}

// ---------------------------------------------------------------------------
// Settings persistence
// ---------------------------------------------------------------------------
DWORD RegDw(const wchar_t* name, DWORD def) {
    DWORD v = 0, sz = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, name, RRF_RT_REG_DWORD, nullptr, &v, &sz) ==
        ERROR_SUCCESS)
        return v;
    return def;
}
void RegSetDw(const wchar_t* name, DWORD v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, name, REG_DWORD, &v, sizeof(v));
}
void LoadSettings() {
    S.enabled = RegDw(L"Enabled", 1) != 0;
    S.threshold = Clamp((int)RegDw(L"ThresholdMs", 80), TH_MIN, TH_MAX);
    S.buttons = RegDw(L"Buttons", Engine::BTN_LEFT) & 7;
    S.dragSafe = RegDw(L"DragSafe", 1) != 0;
    S.trayHintShown = RegDw(L"TrayHintShown", 0) != 0;
}
void SaveSettings() {
    if (g_noSave) return;
    RegSetDw(L"Enabled", S.enabled);
    RegSetDw(L"ThresholdMs", S.threshold);
    RegSetDw(L"Buttons", S.buttons);
    RegSetDw(L"DragSafe", S.dragSafe);
    RegSetDw(L"TrayHintShown", S.trayHintShown);
}

bool RefreshInstallState(bool queryStartup = false) {
    const bool prevInstalled = g_installed;
    const bool prevFromInstall = g_fromInstall;
    const bool prevUpdate = g_updateAvailable;
    const bool prevStartup = g_startup;
    const std::wstring prevVer = g_installedVer;

    g_installed = Inst::IsInstalled();
    g_fromInstall = Inst::RunningFromInstall();
    if (g_installed) {
        Inst::Ver iv = Inst::InstalledVersion();
        g_installedVer = iv.valid ? iv.ToString() : L"";
        g_updateAvailable = !g_fromInstall && (!iv.valid || Inst::SelfVersion().Compare(iv) > 0);
    } else {
        g_installedVer.clear();
        g_updateAvailable = false;
    }
    if (queryStartup) g_startup = Inst::GetStartup();
    return g_installed != prevInstalled || g_fromInstall != prevFromInstall ||
           g_updateAvailable != prevUpdate || g_startup != prevStartup ||
           g_installedVer != prevVer;
}

// ---------------------------------------------------------------------------
// Theme
// ---------------------------------------------------------------------------
bool SystemIsDark() {
    DWORD v = 1, sz = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &sz);
    return v == 0;
}

DWORD WinBuild() {
    typedef LONG(WINAPI * RtlGetVersionFn)(PRTL_OSVERSIONINFOW);
    RTL_OSVERSIONINFOW vi = {sizeof(vi)};
    auto fn = (RtlGetVersionFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    if (fn && fn(&vi) == 0) return vi.dwBuildNumber;
    return 0;
}

void LoadPalette() {
    g_dark = SystemIsDark();
    if (g_dark) {
        P.bg = Color(255, 24, 24, 28);
        P.card = Color(255, 34, 34, 40);
        P.border = Color(255, 46, 46, 54);
        P.text = Color(255, 244, 244, 247);
        P.muted = Color(255, 155, 155, 167);
        P.accent = Color(255, 124, 108, 255);
        P.accent2 = Color(255, 46, 139, 255);
        P.track = Color(255, 52, 52, 62);
        P.toggleOff = Color(255, 58, 58, 68);
        P.knobOff = Color(255, 200, 200, 210);
        P.hover = Color(255, 42, 42, 49);
        P.chip = Color(255, 44, 44, 52);
        P.danger = Color(255, 255, 107, 122);
        P.success = Color(255, 74, 222, 156);
        P.warn = Color(255, 245, 184, 76);
    } else {
        P.bg = Color(255, 244, 244, 247);
        P.card = Color(255, 255, 255, 255);
        P.border = Color(255, 229, 229, 236);
        P.text = Color(255, 23, 23, 28);
        P.muted = Color(255, 110, 110, 122);
        P.accent = Color(255, 106, 90, 249);
        P.accent2 = Color(255, 46, 123, 246);
        P.track = Color(255, 227, 227, 234);
        P.toggleOff = Color(255, 212, 212, 220);
        P.knobOff = Color(255, 255, 255, 255);
        P.hover = Color(255, 246, 246, 250);
        P.chip = Color(255, 240, 240, 245);
        P.danger = Color(255, 229, 72, 77);
        P.success = Color(255, 24, 160, 88);
        P.warn = Color(255, 217, 142, 4);
    }
}

void ApplyWindowTheme(HWND hwnd) {
    BOOL dark = g_dark;
    if (FAILED(DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark))))  // IMMERSIVE_DARK_MODE
        DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));          // pre-20H1 value
    COLORREF cap = RGB(P.bg.GetR(), P.bg.GetG(), P.bg.GetB());
    COLORREF txt = RGB(P.text.GetR(), P.text.GetG(), P.text.GetB());
    COLORREF brd = RGB(P.border.GetR(), P.border.GetG(), P.border.GetB());
    DwmSetWindowAttribute(hwnd, 35, &cap, sizeof(cap));  // CAPTION_COLOR (Win11)
    DwmSetWindowAttribute(hwnd, 36, &txt, sizeof(txt));  // TEXT_COLOR
    DwmSetWindowAttribute(hwnd, 34, &brd, sizeof(brd));  // BORDER_COLOR

    // Dark popup menus (undocumented uxtheme ordinals, guarded by build).
    if (WinBuild() >= 18362) {
        HMODULE ux = GetModuleHandleW(L"uxtheme.dll");
        if (!ux) ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (ux) {
            typedef int(WINAPI * SetPreferredAppModeFn)(int);
            typedef void(WINAPI * FlushMenuThemesFn)();
            auto setMode = (SetPreferredAppModeFn)GetProcAddress(ux, MAKEINTRESOURCEA(135));
            auto flush = (FlushMenuThemesFn)GetProcAddress(ux, MAKEINTRESOURCEA(136));
            if (setMode) setMode(g_dark ? 2 /*ForceDark*/ : 3 /*ForceLight*/);
            if (flush) flush();
        }
    }
}

FontFamily* PickFamily(std::initializer_list<const wchar_t*> names) {
    for (auto n : names) {
        auto* f = new FontFamily(n);
        if (f->GetLastStatus() == Ok && f->IsAvailable()) return f;
        delete f;
    }
    return FontFamily::GenericSansSerif()->Clone();
}

void CreateFonts() {
    g_famRegular = PickFamily({L"Segoe UI", L"Tahoma", L"Arial"});
    FontFamily* semi = PickFamily({L"Segoe UI Semibold", L"Segoe UI"});
    bool semiReal = true;
    {
        WCHAR name[LF_FACESIZE] = {};
        semi->GetFamilyName(name);
        semiReal = wcsstr(name, L"Semibold") != nullptr;
    }
    g_famSemi = semi;
    int semiStyle = semiReal ? FontStyleRegular : FontStyleBold;
    fTitle = new Font(g_famSemi, 20, semiStyle, UnitPixel);
    fBody = new Font(g_famSemi, 13.5f, semiStyle, UnitPixel);
    fSub = new Font(g_famRegular, 12, FontStyleRegular, UnitPixel);
    fValue = new Font(g_famSemi, 30, semiStyle, UnitPixel);
    fUnit = new Font(g_famRegular, 13, FontStyleRegular, UnitPixel);
    fChip = new Font(g_famSemi, 12, semiStyle, UnitPixel);
    fStat = new Font(g_famSemi, 20, semiStyle, UnitPixel);
}

// ---------------------------------------------------------------------------
// DPI
// ---------------------------------------------------------------------------
UINT DpiFor(HWND hwnd) {
    typedef UINT(WINAPI * Fn)(HWND);
    static Fn fn = (Fn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    if (fn && hwnd) return fn(hwnd);
    HDC dc = GetDC(nullptr);
    UINT d = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(nullptr, dc);
    return d;
}

RECT WindowRectFor(UINT dpi, DWORD style, DWORD ex) {
    RECT r = {0, 0, (LONG)(W * dpi / 96.0f + 0.5f), (LONG)(H * dpi / 96.0f + 0.5f)};
    typedef BOOL(WINAPI * Fn)(LPRECT, DWORD, BOOL, DWORD, UINT);
    static Fn fn = (Fn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "AdjustWindowRectExForDpi");
    if (fn) fn(&r, style, FALSE, ex, dpi);
    else AdjustWindowRectEx(&r, style, FALSE, ex);
    return r;
}

void LoadHeaderIcon() {
    if (g_icoHeader) DestroyIcon(g_icoHeader);
    int px = (int)(44 * g_scale + 0.5f);
    g_icoHeader = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, px, px, 0);
}

// ---------------------------------------------------------------------------
// Layout (DIPs)
// ---------------------------------------------------------------------------
RectF CardA() { return RectF(20, 84, 420, 160); }
RectF CardB() { return RectF(20, 258, 420, 188); }
RectF CardC() { return RectF(20, 460, 420, 56); }
RectF RowB(int i) { return RectF(20, 262 + 60.0f * i, 420, 60); }

RectF GetRect(int id) {
    if (id >= ID_CHIP0 && id <= ID_CHIP5) return RectF(38 + (id - ID_CHIP0) * 58.0f, 192, 50, 28);
    switch (id) {
        case ID_MASTER: return RectF(W - 20 - 50, 28, 50, 28);
        case ID_SLIDER: return RectF(SL_X0 - 10, SL_Y - 14, SL_X1 - SL_X0 + 20, 28);
        case ID_PILL_L:
        case ID_PILL_R:
        case ID_PILL_M: return RectF(236 + (id - ID_PILL_L) * 64.0f, RowB(0).Y + 16, 58, 28);
        case ID_STARTUP: return RowB(1);
        case ID_DRAG: return RowB(2);
        case ID_RESET: return RectF(362, 474, 60, 28);
        case ID_INSTALL: return g_installed ? RectF() : RectF(336, 532, 104, 36);
        case ID_REINSTALL: return g_installed ? RectF(340, 532, 100, 36) : RectF();
        case ID_UNINSTALL: return g_installed ? RectF(236, 532, 96, 36) : RectF();
        case ID_CHECK_UPDATE:
            if (!(g_updateAvailable && g_updStage == UpdStage::Idle) &&
                (g_updStage == UpdStage::Idle || g_updStage == UpdStage::UpToDate ||
                 g_updStage == UpdStage::Error)) {
                return RectF(34, 549, g_installed ? 194.0f : 230.0f, 22.0f);
            }
            return RectF();
    }
    return RectF();
}

int HitTest(REAL x, REAL y) {
    for (int id = ID_MASTER; id < ID_COUNT; ++id) {
        RectF r = GetRect(id);
        if (r.Width > 0 && r.Contains(x, y)) return id;
    }
    return ID_NONE;
}

REAL ThresholdToX(int v) { return SL_X0 + (REAL)(v - TH_MIN) / (TH_MAX - TH_MIN) * (SL_X1 - SL_X0); }
int XToThreshold(REAL x) {
    REAL t = Clamp((x - SL_X0) / (SL_X1 - SL_X0), 0.0f, 1.0f);
    return TH_MIN + (int)(t * (TH_MAX - TH_MIN) + 0.5f);
}

// ---------------------------------------------------------------------------
// Tray
// ---------------------------------------------------------------------------
void UpdateTray() {
    if (!g_trayAdded) return;
    g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    g_nid.hIcon = S.enabled ? g_icoTray : g_icoTrayPaused;
    swprintf(g_nid.szTip, ARRAYSIZE(g_nid.szTip), L"ClickGuard \x2014 %ls\n%d ms \x00B7 %ls blocked",
             S.enabled ? L"Active" : L"Paused", S.threshold,
             Thousands(Engine::BlockedCount()).c_str());
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

void TrayAdd() {
    ZeroMemory(&g_nid, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon = S.enabled ? g_icoTray : g_icoTrayPaused;
    swprintf(g_nid.szTip, ARRAYSIZE(g_nid.szTip), L"ClickGuard \x2014 %ls\n%d ms \x00B7 %ls blocked",
             S.enabled ? L"Active" : L"Paused", S.threshold,
             Thousands(Engine::BlockedCount()).c_str());
    g_trayAdded = Shell_NotifyIconW(NIM_ADD, &g_nid) != FALSE;
    if (g_trayAdded) {
        g_nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
        if (g_hwnd) KillTimer(g_hwnd, TIMER_TRAY_RETRY);
    } else if (g_hwnd) {
        SetTimer(g_hwnd, TIMER_TRAY_RETRY, 1500, nullptr);
    }
}

void TrayRemove() {
    if (!g_trayAdded) return;
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    g_trayAdded = false;
}

void Notify(const wchar_t* title, const wchar_t* msg) {
    if (!g_trayAdded) return;
    NOTIFYICONDATAW n = g_nid;
    n.uFlags = NIF_INFO;
    lstrcpynW(n.szInfoTitle, title, ARRAYSIZE(n.szInfoTitle));
    lstrcpynW(n.szInfo, msg, ARRAYSIZE(n.szInfo));
    n.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON;
    n.hBalloonIcon = g_icoLarge;
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------
void Invalidate() {
    if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
}

void StartAnim() { SetTimer(g_hwnd, TIMER_ANIM, 15, nullptr); }

void ApplyAll(bool saveNow = true) {
    Engine::Config c;
    c.enabled = S.enabled;
    c.thresholdMs = S.threshold;
    c.buttons = S.buttons;
    c.dragSafe = S.dragSafe;
    Engine::Apply(c);
    if (saveNow) {
        SaveSettings();
        UpdateTray();
    } else {
        SetTimer(g_hwnd, TIMER_SAVE, 400, nullptr);
    }
    StartAnim();
    Invalidate();
}

void SetThreshold(int v, bool saveNow) {
    v = Clamp(v, TH_MIN, TH_MAX);
    if (v == S.threshold) return;
    S.threshold = v;
    ApplyAll(saveNow);
}

void ShowMain() {
    RefreshInstallState(false);
    if (IsIconic(g_hwnd)) ShowWindow(g_hwnd, SW_RESTORE);
    else if (!IsWindowVisible(g_hwnd)) ShowWindow(g_hwnd, SW_SHOW);
    SetForegroundWindow(g_hwnd);
    Invalidate();
}

void HideToTray() {
    ShowWindow(g_hwnd, SW_HIDE);
    if (!S.trayHintShown) {
        S.trayHintShown = true;
        SaveSettings();
        Notify(L"ClickGuard is still running",
               L"It keeps protecting your clicks from the tray. Right-click the icon for options.");
    }
}

void QuitApp() { DestroyWindow(g_hwnd); }

bool ResumeEngine() {
    const bool ok = Engine::Start();
    Engine::Config ec;
    ec.enabled = S.enabled;
    ec.thresholdMs = S.threshold;
    ec.buttons = S.buttons;
    ec.dragSafe = S.dragSafe;
    Engine::Apply(ec);
    return ok;
}

void DoInstall() {
    const bool wasFromInstall = Inst::RunningFromInstall();
    const bool wasInstalled = Inst::IsInstalled();
    // Unhook before replacing files, running COM registration, or spawning the new exe
    // so Defender scans and IPC never stall the live cursor hook.
    if (!wasFromInstall) Engine::Stop();

    const Inst::InstallResult res = Inst::InstallOrUpdate(g_hwnd);

    if (res.status == Inst::InstallStatus::Canceled) {
        if (!wasFromInstall) ResumeEngine();
        return;
    }
    if (res.status == Inst::InstallStatus::Failed) {
        if (!wasFromInstall) ResumeEngine();
        MessageBoxW(g_hwnd, res.message.c_str(), L"ClickGuard Update", MB_ICONERROR | MB_OK);
        return;
    }
    if (res.status == Inst::InstallStatus::StagedReboot) {
        if (res.rebootInitiated) {
            QuitApp();
        } else {
            if (!wasFromInstall) ResumeEngine();
            Notify(L"Update waiting for restart",
                   L"ClickGuard v" APP_VERSION_W L" keeps running now and finishes updating on restart.");
        }
        return;
    }

    if (wasFromInstall) {
        RefreshInstallState(true);
        Invalidate();
        Notify(L"ClickGuard reinstalled", L"Shortcut, startup and uninstall entries were refreshed.");
        return;
    }

    // Hand over to the installed/updated copy (engine is already stopped).
    TrayRemove();
    if (g_mutex) { ReleaseMutex(g_mutex); CloseHandle(g_mutex); g_mutex = nullptr; }
    std::wstring exe = Inst::InstalledExe();
    std::wstring flag = (res.wasUpdate || wasInstalled) ? L"--updated" : L"--installed";
    std::wstring cmd = L"\"" + exe + L"\" " + flag;
    std::wstring dir = Inst::InstallDir();
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si,
                       &pi)) {
        AllowSetForegroundWindow(pi.dwProcessId);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        QuitApp();
        return;
    }
    // Could not launch the installed copy: keep running here.
    g_mutex = CreateMutexW(nullptr, TRUE, kMutex);
    ResumeEngine();
    UpdateTray();
    TrayAdd();
    MessageBoxW(g_hwnd, L"ClickGuard was updated, but the installed copy could not be started.",
                L"ClickGuard", MB_ICONWARNING);
}

bool ConfirmUninstall(HWND owner) {
    return MessageBoxW(owner,
                       L"Remove ClickGuard from this PC?\n\n"
                       L"This removes the startup entry, Start menu shortcut, settings "
                       L"and installed files.",
                       L"Uninstall ClickGuard",
                       MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SETFOREGROUND) == IDYES;
}

void DoUninstall() {
    if (!ConfirmUninstall(g_hwnd)) return;
    Engine::Stop();
    g_noSave = true;
    Inst::RemoveRegistration();
    TrayRemove();
    ShowWindow(g_hwnd, SW_HIDE);
    MessageBoxW(nullptr, L"ClickGuard has been uninstalled.", L"ClickGuard",
                MB_ICONINFORMATION | MB_OK | MB_SETFOREGROUND);
    Inst::RemoveFiles();  // after the dialog, so self-delete timing is reliable
    QuitApp();
}

void UpdaterProgressCb(bool downloading, const std::wstring& verStr, int percent, void* user) {
    HWND hwnd = reinterpret_cast<HWND>(user);
    AcquireSRWLockExclusive(&g_updLock);
    g_updVer = verStr;
    g_updPct = percent;
    ReleaseSRWLockExclusive(&g_updLock);
    if (hwnd) PostMessageW(hwnd, WM_APP_UPDATER, 0, downloading ? 1 : 0);
}

DWORD WINAPI UpdaterThreadProc(LPVOID param) {
    HWND hwnd = reinterpret_cast<HWND>(param);
    Inst::OnlineUpdateResult res =
        Inst::CheckAndDownloadGitHubUpdate(UpdaterProgressCb, hwnd, &g_updCancel);
    AcquireSRWLockExclusive(&g_updLock);
    g_updVer = res.remoteVer.valid ? res.remoteVer.ToString() : L"";
    g_updPath = res.downloadedExe;
    g_updErr = res.error;
    ReleaseSRWLockExclusive(&g_updLock);
    if (g_updCancel == 0 && hwnd)
        PostMessageW(hwnd, WM_APP_UPDATER, 1, (LPARAM)res.status);
    InterlockedExchange(&g_updBusy, 0);
    return 0;
}

void StartOnlineUpdate() {
    if (InterlockedCompareExchange(&g_updBusy, 1, 0) != 0) return;
    if (g_updThread) {
        CloseHandle(g_updThread);
        g_updThread = nullptr;
    }
    InterlockedExchange(&g_updCancel, 0);
    AcquireSRWLockExclusive(&g_updLock);
    g_updPct = -1;
    g_updVer.clear();
    g_updPath.clear();
    g_updErr.clear();
    ReleaseSRWLockExclusive(&g_updLock);
    g_uiUpdPct = -1;
    g_uiUpdVer.clear();
    g_updStage = UpdStage::Checking;
    Invalidate();

    g_updThread = CreateThread(nullptr, 0, UpdaterThreadProc, g_hwnd, 0, nullptr);
    if (!g_updThread) {
        InterlockedExchange(&g_updBusy, 0);
        g_updStage = UpdStage::Error;
        Invalidate();
    }
}

void OnUpdaterMessage(HWND hwnd, WPARAM wp, LPARAM lp) {
    if (wp == 0) {
        AcquireSRWLockShared(&g_updLock);
        g_uiUpdVer = g_updVer;
        g_uiUpdPct = g_updPct;
        ReleaseSRWLockShared(&g_updLock);
        g_updStage = (lp != 0) ? UpdStage::Downloading : UpdStage::Checking;
        Invalidate();
        return;
    }

    std::wstring ver, path, err;
    AcquireSRWLockShared(&g_updLock);
    ver = g_updVer;
    path = g_updPath;
    err = g_updErr;
    ReleaseSRWLockShared(&g_updLock);

    const auto st = static_cast<Inst::OnlineCheckStatus>(lp);
    if (st == Inst::OnlineCheckStatus::Canceled) {
        g_updStage = UpdStage::Idle;
        Invalidate();
        return;
    }
    if (st == Inst::OnlineCheckStatus::UpToDate) {
        g_updStage = UpdStage::UpToDate;
        Invalidate();
        Notify(L"ClickGuard is up to date",
               L"You are running the latest version (v" APP_VERSION_W L").");
        return;
    }
    if (st == Inst::OnlineCheckStatus::Failed) {
        g_updStage = UpdStage::Error;
        Invalidate();
        MessageBoxW(hwnd, err.empty() ? L"Could not check for updates on GitHub." : err.c_str(),
                    L"ClickGuard Update Check", MB_ICONWARNING | MB_OK);
        return;
    }

    // Downloaded: shut down hook/tray cleanly and hand off to the new exe.
    g_uiUpdVer = ver;
    g_updStage = UpdStage::Installing;
    Invalidate();
    UpdateWindow(hwnd);

    SaveSettings();
    Engine::Stop();
    TrayRemove();
    if (g_mutex) { ReleaseMutex(g_mutex); CloseHandle(g_mutex); g_mutex = nullptr; }

    size_t slash = path.find_last_of(L'\\');
    std::wstring dir = (slash == std::wstring::npos) ? L"" : path.substr(0, slash);
    std::wstring cmd =
        L"\"" + path + L"\" --apply-update " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(path.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr,
                       dir.empty() ? nullptr : dir.c_str(), &si, &pi)) {
        AllowSetForegroundWindow(pi.dwProcessId);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        QuitApp();
        return;
    }

    // Policy fallback: if running from %TEMP% is blocked, install directly from this process.
    Inst::InstallResult ir = Inst::InstallFromFile(path, hwnd);
    if (ir.status == Inst::InstallStatus::UpdatedLive) {
        std::wstring dst = Inst::InstalledExe();
        std::wstring dstDir = Inst::InstallDir();
        std::wstring dstCmd = L"\"" + dst + L"\" --updated";
        STARTUPINFOW si2 = {sizeof(si2)};
        PROCESS_INFORMATION pi2 = {};
        if (CreateProcessW(dst.c_str(), &dstCmd[0], nullptr, nullptr, FALSE, 0, nullptr,
                           dstDir.c_str(), &si2, &pi2)) {
            AllowSetForegroundWindow(pi2.dwProcessId);
            CloseHandle(pi2.hThread);
            CloseHandle(pi2.hProcess);
            QuitApp();
            return;
        }
    }

    g_mutex = CreateMutexW(nullptr, TRUE, kMutex);
    ResumeEngine();
    TrayAdd();
    UpdateTray();
    g_updStage = UpdStage::Error;
    Invalidate();
    MessageBoxW(hwnd,
                ir.message.empty() ? L"Update downloaded, but could not start the installer."
                                   : ir.message.c_str(),
                L"ClickGuard Update", MB_ICONERROR | MB_OK);
}

void OnClick(int id) {
    if (id >= ID_CHIP0 && id <= ID_CHIP5) { SetThreshold(kChips[id - ID_CHIP0], true); return; }
    switch (id) {
        case ID_MASTER: S.enabled = !S.enabled; ApplyAll(); break;
        case ID_DRAG: S.dragSafe = !S.dragSafe; ApplyAll(); break;
        case ID_PILL_L: S.buttons ^= Engine::BTN_LEFT; ApplyAll(); break;
        case ID_PILL_R: S.buttons ^= Engine::BTN_RIGHT; ApplyAll(); break;
        case ID_PILL_M: S.buttons ^= Engine::BTN_MIDDLE; ApplyAll(); break;
        case ID_STARTUP:
            Inst::SetStartup(!Inst::GetStartup());
            g_startup = Inst::GetStartup();
            StartAnim();
            Invalidate();
            break;
        case ID_RESET: Engine::ResetCount(); g_lastBlocked = -1; UpdateTray(); Invalidate(); break;
        case ID_INSTALL:
        case ID_REINSTALL: DoInstall(); break;
        case ID_UNINSTALL: DoUninstall(); break;
        case ID_CHECK_UPDATE: StartOnlineUpdate(); break;
    }
}

void ShowTrayMenu() {
    RefreshInstallState(true);
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, CMD_OPEN, L"Open ClickGuard");
    SetMenuDefaultItem(m, CMD_OPEN, FALSE);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (S.enabled ? MF_CHECKED : 0), CMD_TOGGLE, L"Protection enabled");

    HMENU th = CreatePopupMenu();
    bool custom = true;
    for (int v : kMenuPresets) {
        bool on = v == S.threshold;
        custom &= !on;
        AppendMenuW(th, MF_STRING | (on ? MF_CHECKED : 0), CMD_TH_BASE + v,
                    Fmt(v == 80 ? L"%ld ms  (default)" : L"%ld ms", v).c_str());
    }
    if (custom) {
        AppendMenuW(th, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(th, MF_STRING | MF_CHECKED | MF_DISABLED, 0,
                    Fmt(L"Custom: %ld ms", S.threshold).c_str());
    }
    AppendMenuW(m, MF_POPUP, (UINT_PTR)th, Fmt(L"Threshold  (%ld ms)", S.threshold).c_str());
    AppendMenuW(m, MF_STRING | (g_startup ? MF_CHECKED : 0), CMD_STARTUP, L"Start with Windows");
    AppendMenuW(m, MF_STRING | (S.dragSafe ? MF_CHECKED : 0), CMD_DRAG, L"Drag-safe mode");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, CMD_CHECK_UPDATE, L"Check update on GitHub");
    if (g_installed) {
        const wchar_t* actLabel = g_updateAvailable ? L"Update to v" APP_VERSION_W : L"Reinstall";
        AppendMenuW(m, MF_STRING, CMD_REINSTALL, actLabel);
        AppendMenuW(m, MF_STRING, CMD_UNINSTALL, L"Uninstall\x2026");
    } else {
        AppendMenuW(m, MF_STRING, CMD_INSTALL, L"Install");
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, CMD_EXIT, L"Exit");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_hwnd);
    UINT flags = TPM_RIGHTBUTTON | (GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN);
    TrackPopupMenuEx(m, flags, pt.x, pt.y, g_hwnd, nullptr);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

void OnCommand(int cmd) {
    if (cmd > CMD_TH_BASE && cmd <= CMD_TH_BASE + TH_MAX) { SetThreshold(cmd - CMD_TH_BASE, true); return; }
    switch (cmd) {
        case CMD_OPEN: ShowMain(); break;
        case CMD_TOGGLE: OnClick(ID_MASTER); break;
        case CMD_DRAG: OnClick(ID_DRAG); break;
        case CMD_STARTUP: OnClick(ID_STARTUP); break;
        case CMD_CHECK_UPDATE: ShowMain(); StartOnlineUpdate(); break;
        case CMD_INSTALL: DoInstall(); break;
        case CMD_REINSTALL: DoInstall(); break;
        case CMD_UNINSTALL: DoUninstall(); break;
        case CMD_EXIT: QuitApp(); break;
    }
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------
float AnimTarget(int id) {
    switch (id) {
        case ID_MASTER: return S.enabled ? 1.f : 0.f;
        case ID_DRAG: return S.dragSafe ? 1.f : 0.f;
        case ID_STARTUP: return g_startup ? 1.f : 0.f;
    }
    return 0.f;
}

void DrawCard(Graphics& g, const RectF& r) {
    SolidBrush b(P.card);
    FillRound(g, r, 14, b);
    StrokeRound(g, r, 14, P.border);
}

void DrawToggle(Graphics& g, const RectF& r, float t, bool hover) {
    SolidBrush off(hover ? Mix(P.toggleOff, P.muted, 0.18f) : P.toggleOff);
    FillRound(g, r, r.Height / 2, off);
    if (t > 0.001f) {
        BYTE a = (BYTE)(255 * t);
        LinearGradientBrush on(r, A(P.accent, a), A(P.accent2, a), LinearGradientModeHorizontal);
        FillRound(g, r, r.Height / 2, on);
    }
    REAL d = r.Height - 6;
    REAL x = r.X + 3 + t * (r.Width - r.Height);
    SolidBrush shadow(Color(50, 0, 0, 0));
    g.FillEllipse(&shadow, x, r.Y + 3.8f, d, d);
    SolidBrush knob(Mix(P.knobOff, Color(255, 255, 255, 255), t));
    g.FillEllipse(&knob, x, r.Y + 3, d, d);
}

void DrawChip(Graphics& g, const RectF& r, const std::wstring& label, bool selected, bool hover) {
    if (selected) {
        LinearGradientBrush b(r, P.accent, P.accent2, LinearGradientModeHorizontal);
        FillRound(g, r, 8, b);
        Text(g, label, fChip, Color(255, 255, 255, 255), r, CENTER, true);
    } else {
        SolidBrush b(hover ? Mix(P.chip, P.accent, 0.12f) : P.chip);
        FillRound(g, r, 8, b);
        if (hover) StrokeRound(g, r, 8, A(P.accent, 160));
        Text(g, label, fChip, P.text, r, CENTER, true);
    }
}

void DrawButton(Graphics& g, const RectF& r, const std::wstring& label, int kind /*0 primary,1 secondary,2 danger*/,
                bool hover, bool pressed) {
    if (kind == 0) {
        LinearGradientBrush b(r, P.accent, P.accent2, LinearGradientModeHorizontal);
        FillRound(g, r, 10, b);
        if (hover || pressed) {
            SolidBrush o(pressed ? Color(40, 0, 0, 0) : Color(28, 255, 255, 255));
            FillRound(g, r, 10, o);
        }
        Text(g, label, fBody, Color(255, 255, 255, 255), r, CENTER, true);
    } else {
        SolidBrush b(hover ? P.hover : P.card);
        FillRound(g, r, 10, b);
        Color edge = kind == 2 && hover ? A(P.danger, 170) : P.border;
        StrokeRound(g, r, 10, edge);
        Text(g, label, fBody, kind == 2 ? P.danger : P.text, r, CENTER, true);
    }
}

void Paint(HDC hdc) {
    if (IsIconic(g_hwnd)) return;
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    int pw = rc.right, ph = rc.bottom;
    if (pw <= 0 || ph <= 0) return;

    if (!g_bufDc || !g_bufBmp || pw != g_bufW || ph != g_bufH) {
        FreeBackbuffer();
        g_bufDc = CreateCompatibleDC(hdc);
        g_bufBmp = g_bufDc ? CreateCompatibleBitmap(hdc, pw, ph) : nullptr;
        if (!g_bufDc || !g_bufBmp) {
            FreeBackbuffer();
            return;
        }
        g_bufOld = SelectObject(g_bufDc, g_bufBmp);
        g_bufW = pw;
        g_bufH = ph;
    }
    {
        Graphics g(g_bufDc);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);
        g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
        g.Clear(P.bg);

        // App icon (GDI, device pixels, keeps per-pixel alpha)
        if (g_icoHeader) {
            HDC h = g.GetHDC();
            int px = (int)(44 * g_scale + 0.5f);
            DrawIconEx(h, (int)(20 * g_scale + 0.5f), (int)(20 * g_scale + 0.5f), g_icoHeader, px, px,
                       0, nullptr, DI_NORMAL);
            g.ReleaseHDC(h);
        }
        g.ScaleTransform(g_scale, g_scale);

        // ---- Header --------------------------------------------------------
        Text(g, L"ClickGuard", fTitle, P.text, 76, 19);
        Text(g, L"Double-click fix for worn-out mice", fSub, P.muted, 77, 48);

        RectF mr = GetRect(ID_MASTER);
        DrawToggle(g, mr, g_anim[ID_MASTER], g_hover == ID_MASTER);
        {
            std::wstring st = S.enabled ? L"Active" : L"Paused";
            REAL tw = TextWidth(g, st, fBody);
            REAL right = mr.X - 12;
            Text(g, st, fBody, S.enabled ? P.text : P.muted, RectF(right - tw, mr.Y, tw + 4, mr.Height),
                 LEFT, true);
            SolidBrush dot(S.enabled ? P.success : P.muted);
            g.FillEllipse(&dot, right - tw - 14, mr.Y + mr.Height / 2 - 4, 8.0f, 8.0f);
            if (S.enabled) {
                SolidBrush halo(A(P.success, 50));
                g.FillEllipse(&halo, right - tw - 17, mr.Y + mr.Height / 2 - 7, 14.0f, 14.0f);
            }
        }

        // ---- Card A: threshold --------------------------------------------
        DrawCard(g, CardA());
        Text(g, L"Chatter threshold", fBody, P.text, 38, 102);
        Text(g, L"Presses this soon after a release are ignored", fSub, P.muted, 38, 124);
        {
            std::wstring unit = L"ms";
            REAL uw = TextWidth(g, unit, fUnit);
            Text(g, unit, fUnit, P.muted, RectF(422 - uw - 1, 113, uw + 4, 20));
            Text(g, Fmt(L"%ld", S.threshold), fValue, P.text, RectF(222, 96, 422 - uw - 5 - 222, 40), RIGHT);
        }
        {
            bool hot = g_hover == ID_SLIDER || g_dragSlider;
            RectF track(SL_X0, SL_Y - 3, SL_X1 - SL_X0, 6);
            SolidBrush tb(P.track);
            FillRound(g, track, 3, tb);
            REAL tx = ThresholdToX(S.threshold);
            if (tx - SL_X0 > 1) {
                LinearGradientBrush fb(track, P.accent, P.accent2, LinearGradientModeHorizontal);
                FillRound(g, RectF(SL_X0, SL_Y - 3, tx - SL_X0, 6), 3, fb);
            }
            if (hot) {
                SolidBrush glow(A(P.accent, 55));
                g.FillEllipse(&glow, tx - 15, SL_Y - 15, 30.0f, 30.0f);
            }
            SolidBrush sh(Color(60, 0, 0, 0));
            g.FillEllipse(&sh, tx - 9, SL_Y - 8, 18.0f, 18.0f);
            SolidBrush knob(Color(255, 255, 255, 255));
            g.FillEllipse(&knob, tx - 9, SL_Y - 9, 18.0f, 18.0f);
            LinearGradientBrush core(RectF(tx - 4, SL_Y - 4, 8, 8), P.accent, P.accent2,
                                     LinearGradientModeHorizontal);
            g.FillEllipse(&core, tx - 4, SL_Y - 4, 8.0f, 8.0f);
        }
        for (int k = 0; k < 6; ++k) {
            int id = ID_CHIP0 + k;
            DrawChip(g, GetRect(id), Fmt(L"%ld", kChips[k]), S.threshold == kChips[k], g_hover == id);
        }
        Text(g, L"ms", fSub, P.muted, RectF(38 + 6 * 58.0f, 192, 40, 28), LEFT, true);

        // ---- Card B: behavior ---------------------------------------------
        DrawCard(g, CardB());
        {
            Pen sep(P.border, 1);
            g.DrawLine(&sep, 38.0f, RowB(1).Y, 422.0f, RowB(1).Y);
            g.DrawLine(&sep, 38.0f, RowB(2).Y, 422.0f, RowB(2).Y);
        }
        struct RowInfo { int id; const wchar_t* title; const wchar_t* sub; };
        RowInfo rows[3] = {
            {0, L"Protected buttons", L"Filter chatter on these"},
            {ID_STARTUP, L"Start with Windows", L"Run quietly in the tray after sign-in"},
            {ID_DRAG, L"Drag-safe mode", L"Hold releases briefly so drags never drop"},
        };
        for (int i = 0; i < 3; ++i) {
            RectF r = RowB(i);
            if (rows[i].id && g_hover == rows[i].id) {
                SolidBrush hb(P.hover);
                RectF hr(r.X + 6, r.Y + 5, r.Width - 12, r.Height - 10);
                FillRound(g, hr, 10, hb);
            }
            Text(g, rows[i].title, fBody, P.text, 38, r.Y + 12);
            Text(g, rows[i].sub, fSub, P.muted, 38, r.Y + 33);
            if (rows[i].id)
                DrawToggle(g, RectF(382, r.Y + 19, 40, 22), g_anim[rows[i].id], g_hover == rows[i].id);
        }
        DrawChip(g, GetRect(ID_PILL_L), L"Left", (S.buttons & Engine::BTN_LEFT) != 0, g_hover == ID_PILL_L);
        DrawChip(g, GetRect(ID_PILL_R), L"Right", (S.buttons & Engine::BTN_RIGHT) != 0, g_hover == ID_PILL_R);
        DrawChip(g, GetRect(ID_PILL_M), L"Middle", (S.buttons & Engine::BTN_MIDDLE) != 0, g_hover == ID_PILL_M);

        // ---- Card C: stats ------------------------------------------------
        DrawCard(g, CardC());
        Text(g, L"Bounces blocked", fBody, P.text, 38, 469);
        Text(g, L"Since ClickGuard started", fSub, P.muted, 38, 489);
        Text(g, Thousands(Engine::BlockedCount()), fStat, P.text, RectF(180, 460, 170, 56), RIGHT, true);
        {
            RectF rr = GetRect(ID_RESET);
            SolidBrush b(g_hover == ID_RESET ? Mix(P.chip, P.accent, 0.12f) : P.chip);
            FillRound(g, rr, 8, b);
            Text(g, L"Reset", fChip, g_hover == ID_RESET ? P.text : P.muted, rr, CENTER, true);
        }

        // ---- Footer ---------------------------------------------------------
        {
            Color dc = !g_installed ? P.warn : (g_updateAvailable ? P.accent : P.success);
            std::wstring t1, t2;
            const bool linkActive = GetRect(ID_CHECK_UPDATE).Width > 0;
            Color subCol = P.muted;

            if (!g_installed) {
                t1 = L"Portable \x00B7 v" APP_VERSION_W;
            } else if (g_updateAvailable && g_updStage == UpdStage::Idle) {
                t1 = L"Update to v" APP_VERSION_W;
            } else if (g_fromInstall) {
                t1 = L"Installed \x00B7 v" APP_VERSION_W;
            } else {
                t1 = L"Portable \x00B7 v" APP_VERSION_W;
            }

            switch (g_updStage) {
                case UpdStage::Checking:
                    dc = P.accent;
                    t2 = L"Checking GitHub";
                    break;
                case UpdStage::Downloading:
                    dc = P.accent;
                    t2 = (g_uiUpdPct >= 0)
                             ? (L"Downloading v" + g_uiUpdVer + L" \x00B7 " +
                                std::to_wstring(g_uiUpdPct) + L"%")
                             : (L"Downloading v" + g_uiUpdVer);
                    break;
                case UpdStage::Installing:
                    dc = P.accent;
                    t2 = L"Installing v" + g_uiUpdVer;
                    break;
                case UpdStage::UpToDate:
                    dc = P.success;
                    t2 = L"Up to date \x00B7 Check again";
                    break;
                case UpdStage::Error:
                    dc = P.warn;
                    t2 = L"Check failed \x00B7 Retry";
                    break;
                case UpdStage::Idle:
                    if (g_updateAvailable) {
                        t2 = g_installedVer.empty() ? L"Old version installed"
                                                    : (L"Installed: v" + g_installedVer);
                    } else {
                        t2 = L"Check update on GitHub";
                    }
                    break;
            }

            SolidBrush dot(dc);
            g.FillEllipse(&dot, 22.0f, 538.0f, 8.0f, 8.0f);

            REAL maxW = (g_installed ? 236.0f : 336.0f) - 36 - 8;
            if (linkActive) {
                subCol = (g_updStage == UpdStage::Error) ? P.warn : P.accent;
                if (g_hover == ID_CHECK_UPDATE) subCol = Mix(subCol, P.text, 0.35f);
            }
            Text(g, t1, fBody, P.text, RectF(36, 532, maxW, 20));
            Text(g, t2, fSub, subCol, RectF(36, 552, maxW, 18));
            if (linkActive && g_hover == ID_CHECK_UPDATE) {
                REAL tw = TextWidth(g, t2, fSub);
                if (tw > maxW) tw = maxW;
                Pen ul(subCol, 1.0f);
                g.DrawLine(&ul, 36.0f, 567.0f, 36.0f + tw, 567.0f);
            }
        }
        if (g_installed) {
            DrawButton(g, GetRect(ID_UNINSTALL), L"Uninstall", 2, g_hover == ID_UNINSTALL, g_pressed == ID_UNINSTALL);
            if (g_updateAvailable)
                DrawButton(g, GetRect(ID_REINSTALL), L"Update", 0, g_hover == ID_REINSTALL, g_pressed == ID_REINSTALL);
            else
                DrawButton(g, GetRect(ID_REINSTALL), L"Reinstall", 1, g_hover == ID_REINSTALL, g_pressed == ID_REINSTALL);
        } else {
            DrawButton(g, GetRect(ID_INSTALL), L"Install", 0, g_hover == ID_INSTALL, g_pressed == ID_INSTALL);
        }
    }
    BitBlt(hdc, 0, 0, pw, ph, g_bufDc, 0, 0, SRCCOPY);
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------
void ToDip(LPARAM lp, REAL& x, REAL& y) {
    x = GET_X_LPARAM(lp) / g_scale;
    y = GET_Y_LPARAM(lp) / g_scale;
}

void RegisterHealthNotifications(HWND hwnd) {
    g_wtsMod = LoadLibraryExW(L"wtsapi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (g_wtsMod) {
        typedef BOOL(WINAPI * WtsRegFn)(HWND, DWORD);
        auto fn = reinterpret_cast<WtsRegFn>(GetProcAddress(g_wtsMod, "WTSRegisterSessionNotification"));
        if (fn && fn(hwnd, 0 /*NOTIFY_FOR_THIS_SESSION*/)) g_wtsRegistered = true;
    }
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        typedef HPOWERNOTIFY(WINAPI * RegSuspendFn)(HANDLE, DWORD);
        auto regSusp = reinterpret_cast<RegSuspendFn>(GetProcAddress(u32, "RegisterSuspendResumeNotification"));
        if (regSusp) g_suspendNotify = regSusp(hwnd, DEVICE_NOTIFY_WINDOW_HANDLE);

        typedef HPOWERNOTIFY(WINAPI * RegPowerFn)(HANDLE, LPCGUID, DWORD);
        auto regPow = reinterpret_cast<RegPowerFn>(GetProcAddress(u32, "RegisterPowerSettingNotification"));
        if (regPow) g_displayNotify = regPow(hwnd, &kGuidConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);
    }
}

void UnregisterHealthNotifications(HWND hwnd) {
    if (g_wtsRegistered && g_wtsMod) {
        typedef BOOL(WINAPI * WtsUnregFn)(HWND);
        auto fn = reinterpret_cast<WtsUnregFn>(GetProcAddress(g_wtsMod, "WTSUnRegisterSessionNotification"));
        if (fn) fn(hwnd);
        g_wtsRegistered = false;
    }
    if (g_wtsMod) {
        FreeLibrary(g_wtsMod);
        g_wtsMod = nullptr;
    }
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        typedef BOOL(WINAPI * UnregSuspendFn)(HPOWERNOTIFY);
        auto unregSusp = reinterpret_cast<UnregSuspendFn>(GetProcAddress(u32, "UnregisterSuspendResumeNotification"));
        if (unregSusp && g_suspendNotify) {
            unregSusp(g_suspendNotify);
            g_suspendNotify = nullptr;
        }
        typedef BOOL(WINAPI * UnregPowerFn)(HPOWERNOTIFY);
        auto unregPow = reinterpret_cast<UnregPowerFn>(GetProcAddress(u32, "UnregisterPowerSettingNotification"));
        if (unregPow && g_displayNotify) {
            unregPow(g_displayNotify);
            g_displayNotify = nullptr;
        }
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TASKBARCREATED && WM_TASKBARCREATED) {
        g_trayAdded = false;
        TrayAdd();
        return 0;
    }
    switch (msg) {
        case WM_CREATE:
            g_hwnd = hwnd;
            RegisterHealthNotifications(hwnd);
            return 0;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            Paint(hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;

        case WM_MOUSEMOVE: {
            REAL x, y;
            ToDip(lp, x, y);
            if (!g_tracking) {
                TRACKMOUSEEVENT t = {sizeof(t), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&t);
                g_tracking = true;
            }
            if (g_dragSlider) { SetThreshold(XToThreshold(x), false); return 0; }
            int h = HitTest(x, y);
            if (h != g_hover) { g_hover = h; Invalidate(); }
            return 0;
        }
        case WM_MOUSELEAVE:
            g_tracking = false;
            if (!g_dragSlider && g_hover) { g_hover = ID_NONE; Invalidate(); }
            return 0;

        case WM_LBUTTONDOWN: {
            REAL x, y;
            ToDip(lp, x, y);
            int h = HitTest(x, y);
            SetCapture(hwnd);
            if (h == ID_SLIDER) {
                g_dragSlider = true;
                SetThreshold(XToThreshold(x), false);
                Invalidate();
            } else {
                g_pressed = h;
                Invalidate();
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            REAL x, y;
            ToDip(lp, x, y);
            // Snapshot state first: ReleaseCapture() sends WM_CAPTURECHANGED,
            // which resets g_pressed / g_dragSlider.
            const bool wasSlider = g_dragSlider;
            const int p = g_pressed;
            g_dragSlider = false;
            g_pressed = ID_NONE;
            ReleaseCapture();
            if (wasSlider) {
                SaveSettings();
                g_hover = HitTest(x, y);
                Invalidate();
                return 0;
            }
            int h = HitTest(x, y);
            Invalidate();
            if (p != ID_NONE && p == h) OnClick(h);
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (g_dragSlider) { g_dragSlider = false; SaveSettings(); }
            g_pressed = ID_NONE;
            Invalidate();
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                SetCursor(LoadCursor(nullptr, (g_hover != ID_NONE || g_dragSlider) ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_MOUSEWHEEL: {
            POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pt);
            REAL x = pt.x / g_scale, y = pt.y / g_scale;
            if (CardA().Contains(x, y)) {
                int step = (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) ? 10 : 1;
                SetThreshold(S.threshold + (GET_WHEEL_DELTA_WPARAM(wp) > 0 ? step : -step), false);
            }
            return 0;
        }
        case WM_KEYDOWN: {
            int step = (GetKeyState(VK_SHIFT) & 0x8000) ? 10 : 1;
            if (wp == VK_LEFT || wp == VK_DOWN) SetThreshold(S.threshold - step, false);
            else if (wp == VK_RIGHT || wp == VK_UP) SetThreshold(S.threshold + step, false);
            else if (wp == VK_ESCAPE) HideToTray();
            return 0;
        }

        case WM_TIMER:
            if (wp == TIMER_ANIM) {
                if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
                    for (int id : {ID_MASTER, ID_DRAG, ID_STARTUP}) g_anim[id] = AnimTarget(id);
                    KillTimer(hwnd, TIMER_ANIM);
                } else {
                    bool busy = false;
                    for (int id : {ID_MASTER, ID_DRAG, ID_STARTUP}) {
                        float t = AnimTarget(id), &a = g_anim[id];
                        float d = t - a;
                        if (d > 0.002f || d < -0.002f) { a += d * 0.3f; busy = true; }
                        else a = t;
                    }
                    Invalidate();
                    if (!busy) KillTimer(hwnd, TIMER_ANIM);
                }
            } else if (wp == TIMER_REFRESH) {
                Engine::CheckHealth();
                LONG b = Engine::BlockedCount();
                if (b != g_lastBlocked) {
                    g_lastBlocked = b;
                    UpdateTray();
                    if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) Invalidate();
                }
            } else if (wp == TIMER_SAVE) {
                KillTimer(hwnd, TIMER_SAVE);
                SaveSettings();
                UpdateTray();
            } else if (wp == TIMER_TRAY_RETRY) {
                if (!g_trayAdded) TrayAdd();
                else KillTimer(hwnd, TIMER_TRAY_RETRY);
            }
            return 0;

        case WM_TRAY:
            switch (LOWORD(lp)) {
                case WM_CONTEXTMENU: ShowTrayMenu(); break;
                case NIN_SELECT:
                case NIN_KEYSELECT:
                case WM_LBUTTONDBLCLK: ShowMain(); break;
            }
            return 0;

        case WM_COMMAND:
            OnCommand(LOWORD(wp));
            return 0;

        case WM_APP_SHOW:
            ShowMain();
            return 0;
        case WM_APP_EXIT:
            QuitApp();
            return 0;
        case WM_APP_UPDATER:
            OnUpdaterMessage(hwnd, wp, lp);
            return 0;

        case WM_ACTIVATE:
            if (LOWORD(wp) != WA_INACTIVE && !IsIconic(hwnd)) {
                if (RefreshInstallState(false)) Invalidate();
            }
            break;

        case WM_DPICHANGED: {
            g_scale = HIWORD(wp) / 96.0f;
            RECT* r = (RECT*)lp;
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            LoadHeaderIcon();
            Invalidate();
            return 0;
        }

        case WM_SETTINGCHANGE:
            if (lp && lstrcmpiW((LPCWSTR)lp, L"ImmersiveColorSet") == 0) {
                LoadPalette();
                ApplyWindowTheme(hwnd);
                Invalidate();
            }
            break;

        case WM_WTSSESSION_CHANGE:
            if (wp == WTS_SESSION_UNLOCK || wp == WTS_CONSOLE_CONNECT ||
                wp == WTS_REMOTE_CONNECT || wp == WTS_SESSION_LOGON) {
                Engine::NotifyWake();
            }
            break;

        case WM_POWERBROADCAST:
            if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND ||
                wp == PBT_APMRESUMECRITICAL) {
                Engine::NotifyWake();
            } else if (wp == PBT_POWERSETTINGCHANGE && lp) {
                const POWERBROADCAST_SETTING* ps = reinterpret_cast<const POWERBROADCAST_SETTING*>(lp);
                if (IsEqualGUID(ps->PowerSetting, kGuidConsoleDisplayState) &&
                    ps->DataLength >= sizeof(DWORD)) {
                    const DWORD state = *reinterpret_cast<const DWORD*>(ps->Data);
                    if (state == 0) {
                        g_displayWasOff = true;
                    } else if (g_displayWasOff) {
                        g_displayWasOff = false;
                        Engine::NotifyWake();
                    }
                }
            }
            break;

        case WM_CLOSE:
            HideToTray();
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, TIMER_SAVE);
            InterlockedExchange(&g_updCancel, 1);
            if (g_updThread) {
                WaitForSingleObject(g_updThread, 1500);
                CloseHandle(g_updThread);
                g_updThread = nullptr;
            }
            UnregisterHealthNotifications(hwnd);
            if (!g_noSave) SaveSettings();
            Engine::Stop();
            TrayRemove();
            FreeBackbuffer();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// Headless uninstall (from "Installed apps" / --uninstall)
// ---------------------------------------------------------------------------
int RunUninstallFlow() {
    if (!ConfirmUninstall(nullptr)) return 0;
    Inst::RemoveRegistration();
    MessageBoxW(nullptr, L"ClickGuard has been uninstalled.", L"ClickGuard",
                MB_ICONINFORMATION | MB_OK | MB_SETFOREGROUND);
    Inst::RemoveFiles();
    return 0;
}

bool HasArg(int argc, wchar_t** argv, const wchar_t* a) {
    for (int i = 1; i < argc; ++i)
        if (lstrcmpiW(argv[i], a) == 0) return true;
    return false;
}

std::wstring ArgValue(int argc, wchar_t** argv, const wchar_t* a) {
    for (int i = 1; i + 1 < argc; ++i)
        if (lstrcmpiW(argv[i], a) == 0) return argv[i + 1];
    return L"";
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    g_inst = inst;
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    const bool argTray = HasArg(argc, argv, L"--tray");
    const bool argUninstall = HasArg(argc, argv, L"--uninstall");
    const bool argInstalled = HasArg(argc, argv, L"--installed");
    const bool argUpdated = HasArg(argc, argv, L"--updated");
    const bool argFinishUpdate = HasArg(argc, argv, L"--finish-update");
    const bool argElevatedUpdate = HasArg(argc, argv, L"--elevated-update");
    const bool argApplyUpdate = HasArg(argc, argv, L"--apply-update");
    const std::wstring elevDst = argElevatedUpdate ? ArgValue(argc, argv, L"--elevated-update") : L"";
    const std::wstring applyPidStr = argApplyUpdate ? ArgValue(argc, argv, L"--apply-update") : L"";
    const std::wstring callerPidStr = ArgValue(argc, argv, L"--caller-pid");
    const std::wstring cleanupFile = ArgValue(argc, argv, L"--cleanup-file");
    LocalFree(argv);

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    if (argElevatedUpdate) {
        DWORD callerPid = callerPidStr.empty() ? 0 : (DWORD)wcstoul(callerPidStr.c_str(), nullptr, 10);
        std::wstring dst = elevDst.empty() ? Inst::InstalledExe() : elevDst;
        int rc = Inst::RunElevatedUpdate(dst, callerPid);
        CoUninitialize();
        return rc;
    }

    if (argApplyUpdate) {
        DWORD callerPid =
            !applyPidStr.empty() ? (DWORD)wcstoul(applyPidStr.c_str(), nullptr, 10)
                                 : (callerPidStr.empty()
                                        ? 0
                                        : (DWORD)wcstoul(callerPidStr.c_str(), nullptr, 10));
        if (callerPid) {
            HANDLE hOld = OpenProcess(SYNCHRONIZE, FALSE, callerPid);
            if (hOld) {
                WaitForSingleObject(hOld, 5000);
                CloseHandle(hOld);
            }
        }
        Inst::InstallResult r = Inst::InstallOrUpdate(nullptr);
        if (r.status == Inst::InstallStatus::UpdatedLive) {
            std::wstring dst = Inst::InstalledExe();
            std::wstring dir = Inst::InstallDir();
            std::wstring cmd =
                L"\"" + dst + L"\" --updated --cleanup-file \"" + Inst::SelfPath() + L"\"";
            STARTUPINFOW si = {sizeof(si)};
            PROCESS_INFORMATION pi = {};
            if (CreateProcessW(dst.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr,
                               dir.c_str(), &si, &pi)) {
                AllowSetForegroundWindow(pi.dwProcessId);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
            CoUninitialize();
            return 0;
        }
        if (r.status == Inst::InstallStatus::Failed) {
            MessageBoxW(nullptr, r.message.c_str(), L"ClickGuard Update",
                        MB_ICONERROR | MB_OK | MB_SETFOREGROUND);
            CoUninitialize();
            return 1;
        }
        CoUninitialize();
        return 0;
    }

    if (Inst::HandlePendingUpdateOnLaunch(argFinishUpdate, nullptr)) {
        CoUninitialize();
        return 0;
    }
    if (argFinishUpdate && !Inst::IsInstalled()) {
        CoUninitialize();
        return 0;
    }

    // ---- single instance --------------------------------------------------
    g_mutex = CreateMutexW(nullptr, TRUE, kMutex);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (argTray) {
            CloseHandle(g_mutex);
            CoUninitialize();
            return 0;
        }
        if (argUninstall) {
            HWND other = FindWindowW(kClass, nullptr);
            if (other) PostMessageW(other, WM_APP_EXIT, 0, 0);
            DWORD w = WaitForSingleObject(g_mutex, 8000);
            if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
                CloseHandle(g_mutex);
                CoUninitialize();
                return 1;
            }
        } else if (argInstalled || argUpdated) {
            // Previous copy is finishing shutdown; wait for it.
            DWORD w = WaitForSingleObject(g_mutex, 5000);
            if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
                CloseHandle(g_mutex);
                CoUninitialize();
                return 1;
            }
        } else {
            // Manual open: wake the existing window unless this copy is strictly newer.
            HWND other = FindWindowW(kClass, nullptr);
            bool acquired = false;
            if (!other) {
                DWORD w = WaitForSingleObject(g_mutex, 1200);
                if (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED) {
                    acquired = true;
                } else {
                    other = FindWindowW(kClass, nullptr);
                }
            }
            if (!acquired) {
                if (other && !Inst::ShouldReplaceRunningInstance(other)) {
                    DWORD pid = 0;
                    GetWindowThreadProcessId(other, &pid);
                    if (pid) AllowSetForegroundWindow(pid);
                    PostMessageW(other, WM_APP_SHOW, 0, 0);
                    CloseHandle(g_mutex);
                    CoUninitialize();
                    return 0;
                }
                Inst::StopOtherInstances(true, 0);
                DWORD w = WaitForSingleObject(g_mutex, 5000);
                if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
                    CloseHandle(g_mutex);
                    CoUninitialize();
                    return 1;
                }
            }
        }
    }
    if (argUninstall) {
        int rc = RunUninstallFlow();
        if (g_mutex) { ReleaseMutex(g_mutex); CloseHandle(g_mutex); }
        CoUninitialize();
        return rc;
    }

    // Finish UI/COM/window initialization before installing WH_MOUSE_LL so loader
    // locks and synchronous Task Scheduler RPCs never stall the mouse cursor.
    LoadSettings();
    Inst::CleanupStaleUpdateFiles();
    if (!cleanupFile.empty()) Inst::AsyncCleanupTempInstaller(cleanupFile);

    ULONG_PTR gdipToken;
    GdiplusStartupInput gsi;
    GdiplusStartup(&gdipToken, &gsi, nullptr);

    LoadPalette();
    CreateFonts();
    Inst::MigrateLegacyStartup();
    RefreshInstallState(true);
    WM_TASKBARCREATED = RegisterWindowMessageW(L"TaskbarCreated");

    LoadIconMetric(inst, MAKEINTRESOURCEW(IDI_APP), LIM_SMALL, &g_icoTray);
    LoadIconMetric(inst, MAKEINTRESOURCEW(IDI_PAUSED), LIM_SMALL, &g_icoTrayPaused);
    LoadIconMetric(inst, MAKEINTRESOURCEW(IDI_APP), LIM_LARGE, &g_icoLarge);
    if (!g_icoTray) g_icoTray = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP));
    if (!g_icoTrayPaused) g_icoTrayPaused = g_icoTray;
    if (!g_icoLarge) g_icoLarge = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP));

    WNDCLASSEXW wc = {sizeof(wc)};
    wc.style = 0;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hIcon = g_icoLarge;
    wc.hIconSm = g_icoTray;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    const DWORD exStyle = 0;
    HWND hwnd = CreateWindowExW(exStyle, kClass, L"ClickGuard", style, CW_USEDEFAULT, CW_USEDEFAULT, 100,
                                100, nullptr, nullptr, inst, nullptr);
    if (!hwnd) {
        if (g_mutex) { ReleaseMutex(g_mutex); CloseHandle(g_mutex); }
        GdiplusShutdown(gdipToken);
        CoUninitialize();
        return 1;
    }
    if (WM_TASKBARCREATED) ChangeWindowMessageFilterEx(hwnd, WM_TASKBARCREATED, MSGFLT_ALLOW, nullptr);

    // Size for this monitor's DPI and center on the work area.
    UINT dpi = DpiFor(hwnd);
    g_scale = dpi / 96.0f;
    RECT wr = WindowRectFor(dpi, style, exStyle);
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
    int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - ww) / 2;
    int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - wh) / 2;
    SetWindowPos(hwnd, nullptr, x, y, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
    // If the window landed on a monitor with a different DPI, WM_DPICHANGED fixes it up.

    ApplyWindowTheme(hwnd);
    LoadHeaderIcon();
    for (int id = 0; id < ID_COUNT; ++id) g_anim[id] = AnimTarget(id);

    TrayAdd();
    if (!argTray) {
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
        SetForegroundWindow(hwnd);
    }

    const bool hookOk = Engine::Start();
    {
        Engine::Config ec;
        ec.enabled = S.enabled;
        ec.thresholdMs = S.threshold;
        ec.buttons = S.buttons;
        ec.dragSafe = S.dragSafe;
        Engine::Apply(ec);
    }
    if (!hookOk && !argTray) {
        MessageBoxW(hwnd, L"Could not install the mouse hook. ClickGuard cannot filter clicks.",
                    L"ClickGuard", MB_ICONERROR);
    }
    SetTimer(hwnd, TIMER_REFRESH, 500, nullptr);

    if (argInstalled)
        Notify(L"ClickGuard installed", L"It now starts with Windows and lives in your system tray.");
    else if (argUpdated)
        Notify(L"ClickGuard updated to v" APP_VERSION_W,
               L"Your settings were kept and protection is active.");

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    if (g_mutex) { ReleaseMutex(g_mutex); CloseHandle(g_mutex); }
    GdiplusShutdown(gdipToken);
    CoUninitialize();
    return 0;
}
