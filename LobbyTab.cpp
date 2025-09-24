
#include <windows.h>
#include <windowsx.h>
#include <gdiplus.h>
#include <string>
#include <algorithm>
#include <cwctype>
#include <vector>
#include <cmath>
#include <fstream>
#include <sstream>
#include <unordered_map>


#include "LobbyTab.h"

#include <d2d1.h>
#include <dxgiformat.h>
#include <dwrite.h>
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")

using namespace Gdiplus;
using namespace std;

// ==== Direct2D/DirectWrite singletons for preview text rendering ====
static ID2D1Factory* g_d2dFactory = nullptr;
static IDWriteFactory* g_dwFactory = nullptr;
static ID2D1DCRenderTarget* g_dcTarget = nullptr;
static IDWriteTextFormat* g_dwFormat = nullptr;

// Safe release helper
template<typename T> static void SafeRelease(T** pp) { if (pp && *pp) { (*pp)->Release(); *pp = nullptr; } }

static HRESULT EnsureD2D()
{
    if (!g_d2dFactory) {
        D2D1_FACTORY_OPTIONS fo{};
        auto hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), &fo, (void**)&g_d2dFactory);
        if (FAILED(hr)) return hr;
    }
    if (!g_dwFactory) {
        auto hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&g_dwFactory);
        if (FAILED(hr)) return hr;
    }
    if (!g_dcTarget) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        auto hr = g_d2dFactory->CreateDCRenderTarget(&props, &g_dcTarget);
        if (FAILED(hr)) return hr;
    }
    if (!g_dwFormat) {
        // Match the existing preview font
        auto hr = g_dwFactory->CreateTextFormat(
            L"Century Gothic", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            14.0f /* DIP font size */, L"en-us", &g_dwFormat);
        if (FAILED(hr)) return hr;
        g_dwFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        g_dwFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        g_dwFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    return S_OK;
}

// Create a GDI-compatible layout for measuring in GDI classic mode
static HRESULT CreateGdiClassicLayout(const wchar_t* txt, UINT32 len, IDWriteTextLayout** outLayout)
{
    if (!outLayout) return E_INVALIDARG;
    *outLayout = nullptr;
    // pixelsPerDip 1.0, transform null, useGdiNatural = FALSE -> classic
    return g_dwFactory->CreateGdiCompatibleTextLayout(
        txt, len, g_dwFormat, 4096.0f, 4096.0f, 1.0f, nullptr, FALSE, outLayout);
}

// Compute a consistent line height from font metrics (in DIPs)
static float DW_LineHeight()
{
    IDWriteTextLayout* tl = nullptr;
    if (FAILED(CreateGdiClassicLayout(L"A", 1, &tl))) return 16.0f;
    DWRITE_TEXT_METRICS m{};
    tl->GetMetrics(&m);
    tl->Release();
    // Slight breathing room like the old +2
    return ceilf(m.height);
}

// ---- Helpers for tab expansion parity with Format tab ----
static bool IsColorLetter(wchar_t c) {
    switch (c) {
    case L'B': case L'E': case L'G': case L'H': case L'L':
    case L'M': case L'P': case L'R': case L'S': case L'T':
    case L'W': case L'Y': case L'!':
        return true;
    default: return false;
    }
}

static std::wstring ExpandTabsForExport(const std::wstring& in, int tabSize) {
    const wchar_t DC1 = 0x0011, DC3 = 0x0013;
    std::wstring out; out.reserve(in.size());
    int col = 0;
    for (size_t i = 0; i < in.size();) {
        wchar_t ch = in[i];
        if (ch == L'\r') { out.push_back(ch); col = 0; ++i; continue; }
        if (ch == L'\n') { out.push_back(ch); col = 0; ++i; continue; }
        if (ch == L'\t') {
            int spaces = tabSize - (col % tabSize);
            if (spaces == 0) spaces = tabSize;
            out.append(spaces, L' ');
            col += spaces; ++i; continue;
        }
        if (ch == L'$' && (i + 1 < in.size()) && IsColorLetter(in[i + 1])) { out.push_back(ch); out.push_back(in[i + 1]); i += 2; continue; }
        if (ch == DC1 && (i + 1 < in.size()) && IsColorLetter(in[i + 1])) { out.push_back(ch); out.push_back(in[i + 1]); i += 2; continue; }
        if (ch == L'£') { size_t end = in.find(L'£', i + 1); if (end != std::wstring::npos) { out.append(in, i, end - i + 1); col += 1; i = end + 1; continue; } }
        if (ch == DC3) { out.push_back(ch); ++i; while (i < in.size()) { wchar_t c2 = in[i]; out.push_back(c2); ++i; if (c2 == DC3) break; } col += 1; continue; }
        out.push_back(ch); col += 1; ++i;
    }
    return out;
}


// --- Local helper: expand tabs to spaces for preview width matching (FormatTab parity) ---
static std::wstring ExpandTabsLocal(const std::wstring& s, int spacesPerTab) {
    if (spacesPerTab <= 0) spacesPerTab = 4;
    std::wstring out; out.reserve(s.size() + s.size() / 8);
    int col = 0;
    for (wchar_t c : s) {
        if (c == L'\t') {
            int rem = spacesPerTab - (col % spacesPerTab);
            if (rem <= 0) rem = spacesPerTab;
            out.append(rem, L' ');
            col += rem;
        }
        else {
            out.push_back(c);
            // crude column tracking; resets on newline
            if (c == L'\n' || c == L'\r') col = 0; else ++col;
        }
    }
    return out;
}



// Prototypes for interval/AFK queries used by Live Badge countdown
extern "C" int Lobby_GetIntervalSeconds();
extern "C" int Lobby_GetAfkIntervalSeconds();
extern "C" bool Lobby_IsAfkCurrently();



extern int lobbyKey;
// ===== Hotkey-controlled "Lobby ON" badge (no auto-show, no timers) =====
static HWND g_hLiveBadge = nullptr;
// Countdown state for Live Badge
static UINT_PTR g_liveBadgeTimerId = 0;
static DWORD    g_liveBadgePhaseStart = 0; // tick at which current cycle began
static int      g_liveBadgeIntervalMs = 1000; // resolved ms (AFK vs base)

static int LiveBadge_CurrentIntervalMs()
{
    int baseSec = Lobby_GetIntervalSeconds();
    int afkSec = Lobby_GetAfkIntervalSeconds();
    bool isAfk = Lobby_IsAfkCurrently();
    int useSec = (isAfk && afkSec > 0) ? afkSec : baseSec;
    if (useSec < 1) useSec = 1;
    return useSec * 1000;
}
static void LiveBadge_RecomputeInterval()
{
    g_liveBadgeIntervalMs = LiveBadge_CurrentIntervalMs();
}
static void LiveBadge_ResetPhase()
{
    g_liveBadgePhaseStart = GetTickCount();
}

static LRESULT CALLBACK LiveBadge_WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_TIMER:
        if (hWnd == g_hLiveBadge) {
            LiveBadge_RecomputeInterval();
            InvalidateRect(hWnd, nullptr, FALSE);
            return 0;
        }
        break;
    case WM_NCHITTEST:
        return HTTRANSPARENT; // fully click-through
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hWnd, &ps);
        Gdiplus::Graphics g(hdc);
        RECT rc; GetClientRect(hWnd, &rc);
        const int width = rc.right - rc.left;
        const int height = rc.bottom - rc.top;

        // Background
        Gdiplus::SolidBrush bg(Gdiplus::Color(165, 20, 20, 20));
        g.FillRectangle(&bg, Gdiplus::Rect(0, 0, width, height));

        // Fonts
        Gdiplus::FontFamily ff(L"Trebuchet MS");
        Gdiplus::Font fTitle(&ff, 16, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font fTimer(&ff, 13, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

        Gdiplus::StringFormat center; center.SetAlignment(Gdiplus::StringAlignmentCenter); center.SetLineAlignment(Gdiplus::StringAlignmentCenter);

        // Title
        Gdiplus::RectF rTop(0, 4, (Gdiplus::REAL)width, (Gdiplus::REAL)(height / 2 - 4));
        Gdiplus::RectF rTopShadow = rTop; rTopShadow.X += 1; rTopShadow.Y += 1;
        Gdiplus::SolidBrush shadow(Gdiplus::Color(200, 0, 0, 0));
        g.DrawString(L"Lobby ON", -1, &fTitle, rTopShadow, &center, &shadow);
        bool afkNow = Lobby_IsAfkCurrently();
        Gdiplus::SolidBrush neon(afkNow ? Gdiplus::Color(255, 255, 64, 64) : Gdiplus::Color(255, 57, 255, 20));
        g.DrawString(L"Lobby ON", -1, &fTitle, rTop, &center, &neon);

        // Countdown string
        std::wstring timerText;
        // Format HH:MM:SS.mmm
        if (g_liveBadgeIntervalMs <= 0) {
            timerText = L"00:00:00.000";
        }
        else {
            DWORD now = GetTickCount();
            DWORD elapsed = (g_liveBadgePhaseStart == 0) ? 0 : (now - g_liveBadgePhaseStart);
            int interval = (g_liveBadgeIntervalMs < 1) ? 1 : g_liveBadgeIntervalMs;
            DWORD remain = interval - (elapsed % interval);
            DWORD total = remain;
            DWORD hh = total / (1000 * 60 * 60); total %= (1000 * 60 * 60);
            DWORD mm = total / (1000 * 60);       total %= (1000 * 60);
            DWORD ss = total / 1000;              DWORD mmm = total % 1000;
            wchar_t buf[32];
            swprintf(buf, 32, L"%02u:%02u:%02u.%03u", hh, mm, ss, mmm);
            timerText.assign(buf);
        }
        // Timer area
        Gdiplus::RectF rBot(0, (Gdiplus::REAL)(height / 2 - 2), (Gdiplus::REAL)width, (Gdiplus::REAL)(height / 2 - 2));
        Gdiplus::SolidBrush timerBrush(Gdiplus::Color(255, 240, 240, 240));
        g.DrawString(timerText.c_str(), -1, &fTimer, rBot, &center, &timerBrush);

        EndPaint(hWnd, &ps);
        return 0;
    }case WM_DESTROY:
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static void EnsureLiveBadgeWindow()
{
    if (g_hLiveBadge) return;

    WNDCLASSW wc{};
    wc.lpfnWndProc = LiveBadge_WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"StuddyLiveBadge";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    // Size and position (top-right of primary monitor)
    const int w = 200;
    const int h = 72;
    int sx = GetSystemMetrics(SM_CXSCREEN);
    int sy = GetSystemMetrics(SM_CYSCREEN);
    int margin = 12;
    int x = sx - w - margin;
    int y = margin;

    DWORD ex = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
    DWORD st = WS_POPUP;

    g_hLiveBadge = CreateWindowExW(ex, wc.lpszClassName, L"",
        st, x, y, w, h,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (g_hLiveBadge) {
        SetLayeredWindowAttributes(g_hLiveBadge, 0, (BYTE)235, LWA_ALPHA); // overall alpha
        ShowWindow(g_hLiveBadge, SW_SHOWNOACTIVATE);
        SetWindowPos(g_hLiveBadge, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        UpdateWindow(g_hLiveBadge);
        // Initialize countdown phase and timer
        LiveBadge_RecomputeInterval();
        LiveBadge_ResetPhase();
        if (g_liveBadgeTimerId == 0) g_liveBadgeTimerId = SetTimer(g_hLiveBadge, 1, 33, nullptr);
    }
}


static void DestroyLiveBadgeWindow()
{
    if (g_hLiveBadge) {
        if (g_liveBadgeTimerId) { KillTimer(g_hLiveBadge, g_liveBadgeTimerId); g_liveBadgeTimerId = 0; }
        g_liveBadgePhaseStart = 0;
        DestroyWindow(g_hLiveBadge);
        g_hLiveBadge = nullptr;
    }
}

// Exported hotkey API: strictly on/off
extern "C" void Lobby_LiveBadge_Set(bool on)
{
    if (on) { EnsureLiveBadgeWindow(); }
    else { DestroyLiveBadgeWindow(); }
}


// Optional synchronization helpers — call from the live loop to guarantee exact phase lock.
// If not used, the countdown still runs based on the moment the badge was shown.
extern "C" void Lobby_LiveBadge_OnImpulse()
{
    if (g_hLiveBadge) {
        LiveBadge_RecomputeInterval(); // in case AFK/base changed
        LiveBadge_ResetPhase();
        InvalidateRect(g_hLiveBadge, nullptr, FALSE);
    }
}

// Rebind/refresh (e.g., when the live loop starts/stops or intervals change)
extern "C" void Lobby_LiveBadge_BindLoop(bool active)
{
    if (active) {
        EnsureLiveBadgeWindow();
        LiveBadge_RecomputeInterval();
        LiveBadge_ResetPhase();
    }
    else {
        DestroyLiveBadgeWindow();
    }
}
extern "C" void Lobby_LiveBadge_UpdateIntervals()
{
    LiveBadge_RecomputeInterval();
}
// Forward declaration for test preview renderer used inside DrawLobbyTab
static void DrawTestPreview(Graphics& g, const Gdiplus::Rect& rc);

// Externs
extern std::wstring iniPath;
extern void UpdateOverlayImage();
extern int currentTab;
Image* LoadPNGFromResource(PCWSTR name, PCWSTR type);
extern std::wstring GetKeyName(int vkey);
extern bool waitingForLobbyHK;
extern int lobbyKey;
extern void SaveSettings();
void Lobby_LoadSettings();


// ===== Right-side folding info kiosk (Lobby tab) =====
struct LobbyInfoSection {
    std::wstring title;
    std::vector<std::wstring> lines;
    Gdiplus::Rect headerRect{};
    Gdiplus::Rect bodyRect{};
    bool open = false;
};
static std::vector<LobbyInfoSection> g_lobbyInfo;
static bool g_lobbyInfoInit = false;
static int  g_lobbyInfoOpenIndex = -1; // -1 = none open
// Scroll state for the right-side Info Kiosk
static int g_lobbyInfoScrollY = 0;            // current vertical scroll in pixels
static int g_lobbyInfoContentH = 0;           // total content height inside the kiosk
static Gdiplus::Rect g_lobbyInfoBox;          // last drawn viewport box (for hit testing / wheel)
static RECT g_lobbyInfoScrollTrack{};         // scrollbar track rect (screen coords)
static RECT g_lobbyInfoScrollThumb{};         // scrollbar thumb rect (screen coords)
static bool g_lobbyInfoDragging = false;      // dragging the thumb
static int  g_lobbyInfoDragStartY = 0;        // mouse Y at drag start
static int  g_lobbyInfoScrollAtDragStart = 0; // scrollY at drag start

static inline int LobbyInfo_ViewH() { return g_lobbyInfoBox.Height; }
static inline int LobbyInfo_MaxScroll() { return (g_lobbyInfoContentH > LobbyInfo_ViewH()) ? (g_lobbyInfoContentH - LobbyInfo_ViewH()) : 0; }
static inline void LobbyInfo_ClampScroll() { int mx = LobbyInfo_MaxScroll(); if (g_lobbyInfoScrollY < 0) g_lobbyInfoScrollY = 0; if (g_lobbyInfoScrollY > mx) g_lobbyInfoScrollY = mx; }



static void EnsureLobbyInfoSections() {
    if (g_lobbyInfoInit) return;
    g_lobbyInfo.clear();

    // Condensed sections (shorter copy + merged topics)
    LobbyInfoSection sGeneral; sGeneral.title = L"General";
    sGeneral.lines = {
        L"Improves matchmaking by auto-posting clear lobby details so players know the status, and encourages patience when you’re AFK."
    };


    // Start with General expanded
    sGeneral.open = true;
    g_lobbyInfoOpenIndex = 0;
    LobbyInfoSection sGuide; sGuide.title = L"Guide";
    sGuide.lines = {
        L"Pastes your Lobby workspace file (Format tab) at your set interval, replacing wildcards with live values.",
        L"• Test = preview in app (always 1s interval)",
        L"Despite best efforts, icons and spacing can create some minor differences between the test display and paste output and might require adjustment to apear corectly in game.",
        L"• ForceAFK = simulate AFK-only view",
        L"• Hotkey = toggle while hosting"
    };

    LobbyInfoSection sIntervals; sIntervals.title = L"Intervals";
    sIntervals.lines = {
        L"• How often the message posts (seconds). Pick a pace that’s informative without spam.",
        L"• AFK Interval (optional): a second, faster cadence used only while AFK (e.g., 30 → 15) so newcomers quickly see you’re away and for how long."
    };

    LobbyInfoSection sAfkCombo; sAfkCombo.title = L"AFK & AFK Time";
    sAfkCombo.lines = {
        L"• How long of no input before you’re marked AFK. While AFK, the display switches to AFK content; any input clears AFK immediately.",
        L"• {afktime} shows how long you’ve been AFK (Xm Xs)."
    };

    LobbyInfoSection sLaunchCombo; sLaunchCombo.title = L"Launch (Start) & Countdown";
    sLaunchCombo.lines = {
        L"• {launch} = your planned start time (manual, e.g., “15:30”).",
        L"• {ltime} = live countdown to {launch} (Xm Xs) comparative to your system clock."
    };

    LobbyInfoSection sHostCombo; sHostCombo.title = L"Host & Session Time";
    sHostCombo.lines = {
        L"• {host} = when you opened the lobby (manual).",
        L"• {htime} = how long the lobby has been live since {host} (Xm Xs)."
    };

    LobbyInfoSection sAdvanced; sAdvanced.title = L"Advanced Brackets";
    sAdvanced.lines = {
        L"conditionally render text only when either active or AFK. :",
        L"• {afk[ ... ]afk} and {here[ ... ]here} great for showing a compact AFK status and trimming non-essential details to free space for AFK messages.",
        L"  Example: {afk[ The host is away—auto-updates running. ]afk}",
        L"• Here-only: {here[ ... ]here} — hides extra sections while AFK to leave room for AFK info.",
        L"  Example: {here[ Extra details while the host is active. ]here}"
    };

    LobbyInfoSection sTips; sTips.title = L"Tips";
    sTips.lines = {
        L"• You can nest wildcards inside afk / here.",
        L"• Child wildcards like {ltime} and {htime} only need their parent values set in Studdy to use the countdown/duration wildcards.",
        L"• Testing your Macro and Lobby functions in an empty private server before using them publicly is always good practice."
    };

    g_lobbyInfo = { sGeneral, sGuide, sIntervals, sAfkCombo, sLaunchCombo, sHostCombo, sAdvanced, sTips };
    g_lobbyInfoInit = true;
}


static void DrawLobbyInfo(Graphics& g, const Gdiplus::Rect& bottomPanel) {
    // Compute kiosk viewport box on the right half
    const int pad = 12;
    int boxX = bottomPanel.X + bottomPanel.Width / 2 + 10;
    int boxW = (bottomPanel.X + bottomPanel.Width) - pad - boxX;
    int boxY = bottomPanel.Y + pad;
    int boxH = bottomPanel.Height - 2 * pad;
    if (boxW < 120 || boxH < 60) return; // too small, skip

    g_lobbyInfoBox = Gdiplus::Rect(boxX, boxY, boxW, boxH);

    // Outline of the kiosk as before
    Pen outline(Color(100, 0, 120, 150));
    g.DrawRectangle(&outline, g_lobbyInfoBox);

    EnsureLobbyInfoSections();

    // Prepare text resources
    const int headerH = 18;
    Gdiplus::SolidBrush headerBrush(Color(255, 40, 60, 70));
    Gdiplus::SolidBrush headerBrushOpen(Color(255, 55, 95, 115));
    Gdiplus::SolidBrush textBrush(Color(255, 240, 240, 240));
    Gdiplus::Pen headLine(Color(120, 70, 110, 140), 1);

    Gdiplus::FontFamily ff(L"Segoe UI");
    Gdiplus::Font fH(&ff, 13, FontStyleBold, UnitPixel);
    Gdiplus::Font fB(&ff, 12, FontStyleRegular, UnitPixel);

    Gdiplus::StringFormat bodyFmt;
    bodyFmt.SetTrimming(StringTrimmingWord);
    bodyFmt.SetAlignment(StringAlignmentNear);
    bodyFmt.SetLineAlignment(StringAlignmentNear);
    bodyFmt.SetFormatFlags(StringFormatFlagsLineLimit);

    // Clip drawing to the kiosk box so nothing bleeds out
    Gdiplus::Region oldClip;
    g.GetClip(&oldClip);
    g.SetClip(g_lobbyInfoBox);

    // Start Y within the viewport, apply scroll offset
    int y = g_lobbyInfoBox.Y + 4 - g_lobbyInfoScrollY;
    const int innerLeft = g_lobbyInfoBox.X + 4;
    const int innerRight = g_lobbyInfoBox.X + g_lobbyInfoBox.Width - 4;
    const int innerW = innerRight - innerLeft;

    for (size_t i = 0; i < g_lobbyInfo.size(); ++i) {
        auto& sec = g_lobbyInfo[i];

        // header (screen coords already include scroll offset)
        Gdiplus::Rect hdr(innerLeft, y, innerW, headerH);
        sec.headerRect = hdr;
        g.FillRectangle(sec.open ? &headerBrushOpen : &headerBrush, hdr);
        g.DrawRectangle(&headLine, hdr);

        // chevron
        Gdiplus::PointF tri[3];
        int triX = hdr.X + 8; int triY = hdr.Y + headerH / 2 - 4;
        if (sec.open) {
            tri[0] = Gdiplus::PointF((Gdiplus::REAL)triX, (Gdiplus::REAL)(triY + 7));
            tri[1] = Gdiplus::PointF((Gdiplus::REAL)(triX + 7), (Gdiplus::REAL)(triY + 7));
            tri[2] = Gdiplus::PointF((Gdiplus::REAL)(triX + 4), (Gdiplus::REAL)triY);
        }
        else {
            tri[0] = Gdiplus::PointF((Gdiplus::REAL)triX, (Gdiplus::REAL)triY);
            tri[1] = Gdiplus::PointF((Gdiplus::REAL)triX, (Gdiplus::REAL)(triY + 7));
            tri[2] = Gdiplus::PointF((Gdiplus::REAL)(triX + 7), (Gdiplus::REAL)(triY + 3));
        }
        Gdiplus::SolidBrush chevy(Color(255, 220, 230, 225));
        g.FillPolygon(&chevy, tri, 3);

        // title
        Gdiplus::RectF rT((Gdiplus::REAL)hdr.X + 20, (Gdiplus::REAL)hdr.Y, (Gdiplus::REAL)hdr.Width - 24, (Gdiplus::REAL)hdr.Height);
        g.DrawString(sec.title.c_str(), -1, &fH, rT, nullptr, &textBrush);

        y += headerH;

        if (sec.open) {
            // MEASURE pass for content height
            int contentH = 0;
            int tmpY = y + 4;
            for (const auto& ln : sec.lines) {
                Gdiplus::RectF layout((Gdiplus::REAL)(innerLeft + 8),
                    (Gdiplus::REAL)tmpY,
                    (Gdiplus::REAL)(innerW - 16),
                    (Gdiplus::REAL)10000.0f);
                Gdiplus::RectF bounds;
                g.MeasureString(ln.c_str(), -1, &fB, layout, &bodyFmt, &bounds);
                int inc = (int)std::ceil(bounds.Height);
                if (inc < 15) inc = 15;
                tmpY += inc;
            }
            contentH = tmpY - y - 2;

            // BODY rect & draw
            Gdiplus::Rect body(innerLeft + 4, y + 4, innerW - 8, contentH + 2);
            sec.bodyRect = body;
            Gdiplus::Pen bodyLine(Color(60, 70, 110, 140), 1);
            Gdiplus::SolidBrush bodyBrush(Color(220, 20, 30, 40)); // solid dark background
            g.FillRectangle(&bodyBrush, body);
            g.DrawRectangle(&bodyLine, body);

            int lineY = y + 6;
            for (const auto& ln : sec.lines) {
                Gdiplus::RectF layout((Gdiplus::REAL)(innerLeft + 12),
                    (Gdiplus::REAL)lineY,
                    (Gdiplus::REAL)(innerW - 16),
                    (Gdiplus::REAL)10000.0f);
                Gdiplus::RectF bounds;
                g.MeasureString(ln.c_str(), -1, &fB, layout, &bodyFmt, &bounds);
                g.DrawString(ln.c_str(), -1, &fB, layout, &bodyFmt, &textBrush);
                int inc = (int)std::ceil(bounds.Height);
                if (inc < 15) inc = 15;
                lineY += inc;
            }

            y += contentH + 6;
        }
        else {
            y += 2;
        }
    }

    // Compute total content height relative to top of viewport (no scroll applied)
    g_lobbyInfoContentH = (y + g_lobbyInfoScrollY) - (g_lobbyInfoBox.Y + 4);
    LobbyInfo_ClampScroll();

    // Draw a themed vertical scrollbar if needed
    const int viewH = LobbyInfo_ViewH();
    const int maxScroll = LobbyInfo_MaxScroll();
    SetRectEmpty(&g_lobbyInfoScrollTrack);
    SetRectEmpty(&g_lobbyInfoScrollThumb);
    if (maxScroll > 0) {
        // Track hugging the right inner edge
        const int trackW = 10;
        int tx = g_lobbyInfoBox.X + g_lobbyInfoBox.Width - trackW - 2;
        int ty = g_lobbyInfoBox.Y + 2;
        int th = g_lobbyInfoBox.Height - 4;
        g_lobbyInfoScrollTrack = { tx, ty, tx + trackW, ty + th };

        // Thumb size proportional to visible fraction (min 22 px)
        int thumbH = (int)((double)th * (double)viewH / (double)g_lobbyInfoContentH);
        if (thumbH < 22) thumbH = 22;
        // Thumb top proportional to scroll position
        double frac = (double)g_lobbyInfoScrollY / (double)maxScroll;
        int thumbY = ty + (int)(((double)(th - thumbH) * frac) + 0.5);
        g_lobbyInfoScrollThumb = { tx + 1, thumbY, tx + trackW - 1, thumbY + thumbH };

        // Track
        Gdiplus::SolidBrush trackBrush(Color(100, 20, 40, 20)); // dark teal/blue
        Gdiplus::Pen trackBorder(Color(120, 70, 110, 140), 1);
        g.FillRectangle(&trackBrush, Gdiplus::Rect(g_lobbyInfoScrollTrack.left, g_lobbyInfoScrollTrack.top,
            g_lobbyInfoScrollTrack.right - g_lobbyInfoScrollTrack.left,
            g_lobbyInfoScrollTrack.bottom - g_lobbyInfoScrollTrack.top));
        g.DrawRectangle(&trackBorder, Gdiplus::Rect(g_lobbyInfoScrollTrack.left, g_lobbyInfoScrollTrack.top,
            g_lobbyInfoScrollTrack.right - g_lobbyInfoScrollTrack.left,
            g_lobbyInfoScrollTrack.bottom - g_lobbyInfoScrollTrack.top));

        // Thumb (amber/teal blend to match theme)
        Gdiplus::SolidBrush thumbBrush(Color(200, 215, 140, 40)); // amber when active
        Gdiplus::Pen thumbBorder(Color(160, 160, 160, 160), 1);
        g.FillRectangle(&thumbBrush, Gdiplus::Rect(g_lobbyInfoScrollThumb.left, g_lobbyInfoScrollThumb.top,
            g_lobbyInfoScrollThumb.right - g_lobbyInfoScrollThumb.left,
            g_lobbyInfoScrollThumb.bottom - g_lobbyInfoScrollThumb.top));
        g.DrawRectangle(&thumbBorder, Gdiplus::Rect(g_lobbyInfoScrollThumb.left, g_lobbyInfoScrollThumb.top,
            g_lobbyInfoScrollThumb.right - g_lobbyInfoScrollThumb.left,
            g_lobbyInfoScrollThumb.bottom - g_lobbyInfoScrollThumb.top));
    }

    // Restore previous clip
    g.SetClip(&oldClip, CombineModeReplace);
}


static bool HandleLobbyInfoClick(POINT pt) {
    if (currentTab != 2) return false;
    if (!g_lobbyInfoInit) return false;
    for (size_t i = 0; i < g_lobbyInfo.size(); ++i) {
        auto& sec = g_lobbyInfo[i];
        RECT hdr{ sec.headerRect.X, sec.headerRect.Y, sec.headerRect.X + sec.headerRect.Width, sec.headerRect.Y + sec.headerRect.Height };
        if (PtInRect(&hdr, pt)) {
            if (g_lobbyInfoOpenIndex == (int)i) {
                g_lobbyInfo[i].open = !g_lobbyInfo[i].open;
                if (!g_lobbyInfo[i].open) g_lobbyInfoOpenIndex = -1;
            }
            else {
                g_lobbyInfoOpenIndex = (int)i;
                for (size_t k = 0; k < g_lobbyInfo.size(); ++k) g_lobbyInfo[k].open = ((int)k == g_lobbyInfoOpenIndex);
            }
            UpdateOverlayImage();
            return true;
        }
    }
    return false;
}

// Panels
static const int kTopX = 40, kTopY = 70, kTopW = 720, kTopH = 200;
static const int kBotX = 40, kBotY = 280, kBotW = 720, kBotH = 180;

// Controls (bottom panel)
static const int kPadX = 20, kPadY = 18;
// Header layout constants (for right-aligned Test button + timer)
static const int kHdrMargin = 8;   // inner margin from panel border
static const int kHdrGap = 8;   // spacing between button and timer
static const int kHdrH = 14;  // uniform control height
static const int kHdrBtnW_Test = 58;  // fits "Test" with padding
static const int kHdrBtnW_Force = 96;  // fits "ForceAFK"
static const int kHdrTimerW = 92;
// Vertical strip geometry (white line above topPanel to top edge of PNG)
// If the white divider line ever moves, update kHdrLineY accordingly.
static const int kHdrLineY = kTopY - 18;      // Y of the thin white line above the image panel
static const int kHdrVMargin = 4;             static const int kHdrTopOffset = 1;  // keep boxes just below the white line
// equal top/bottom padding inside the strip
static const int kHdrMarginRight = 0;         // 0 = flush to the PNG's right edge
// fits 00:00:00

static const int kRowH = 26;
static const int kLabelW = 85;
static const int kLabelW_AFK = 60;
static const int kInputW = 70;
static const int kColGap = 14;


// Mini label and arrow sizing (lower section)
static const int kMiniGap = 6;     // small spacing between elements
static const int kArrowW = 14;    // width reserved for left arrow glyph
static const int kMiniLblW = 74;    // width for {ltime}/{htime}
static const int kMiniLblW_Long = 74; // width for {afktime} (slightly longer)
static const int kMiniShrink = 2;  // pixels to shrink mini labels in both axes
// Rect helpers
static inline RECT R(int x, int y, int w, int h) { RECT rc{ x,y,x + w,y + h }; return rc; }

// Input rects
static RECT rIntervalLabel, rIntervalInput;
static RECT rAfkLabel, rAfkInput;
static RECT rAfkTimeoutLabel, rAfkTimeoutInput;  // new third control on first row
static RECT rLaunchLabel, rLaunchInput;

static RECT rHostLabel, rHostInput;
// New mini label rects
static RECT rAfkOnlyLong, rHereOnlyLong;  // long stacked labels under {host}
static RECT rLTimeArrow, rLTimeLabel;
static RECT rHTimeArrow, rHTimeLabel;
static RECT rAfkTimeLabel;
static RECT rLobbyHK_Label, rLobbyHK_Key, rLobbyHK_Clear;

// Header "Test" toggle + timer rects (in the thin strip between the top line and image)
static RECT rForceBtn, rTestBtn, rTestTimer;

static void ComputeRects()
{
    // Bottom panel inputs
    int ox = kBotX + kPadX;
    int oy = kBotY + kPadY;


    // Compact first row: Int, AFK Int, AFK(timeout)
    const int labelW_Int = 46;
    const int labelW_AfkInt = 62;
    const int labelW_Afk = 44;
    const int inputW_Short = 48;
    const int gap1 = 10;

    rIntervalLabel = R(ox, oy, labelW_Int, kRowH);
    rIntervalInput = R(ox + labelW_Int + 6, oy, inputW_Short, kRowH);

    int afkX = rIntervalInput.right + gap1;
    rAfkLabel = R(afkX, oy, labelW_AfkInt, kRowH);
    rAfkInput = R(afkX + labelW_AfkInt + 6, oy, inputW_Short, kRowH);

    int afk2X = rAfkInput.right + gap1;
    rAfkTimeoutLabel = R(afk2X, oy, labelW_Afk, kRowH);
    rAfkTimeoutInput = R(afk2X + labelW_Afk + 6, oy, inputW_Short, kRowH);

    int row1y = oy + kRowH + 10;
    rLaunchLabel = R(ox, row1y, kLabelW, kRowH);
    rLaunchInput = R(ox + kLabelW + 6, row1y, kInputW + 10, kRowH);

    int row2y = row1y + kRowH + 8;
    rHostLabel = R(ox, row2y, kLabelW, kRowH);
    rHostInput = R(ox + kLabelW + 6, row2y, kInputW + 10, kRowH);


    // Right-side child info labels next to {launch} and {host}
    int infoX = rLaunchInput.right + kMiniGap;
    // {ltime} row (arrow then label), aligned to {launch}
    rLTimeArrow = R(infoX, row1y, kArrowW, kRowH);
    rLTimeLabel = R(infoX + kArrowW + kMiniGap, row1y, kMiniLblW, kRowH - 4);

    // {htime} row (arrow then label), aligned to {host}
    rHTimeArrow = R(infoX, row2y, kArrowW, kRowH);
    rHTimeLabel = R(infoX + kArrowW + kMiniGap, row2y, kMiniLblW, kRowH - 4);

    // {afktime} sits on its own row beneath, aligned with the mini labels and slightly longer
    int row3y = row2y + kRowH + 8;
    rAfkTimeLabel = R(infoX + kArrowW + kMiniGap, row3y, kMiniLblW_Long, kRowH - 4);


    // Lobby hotkey row under {afktime} in the right column
    int hkY = rAfkTimeLabel.bottom + 8;
    int hkH = kRowH - 4;
    int hkRight = rAfkTimeoutInput.right;             // target right edge (flush to AFK input)
    int hkX = rAfkTimeLabel.left - 12;         // bring label further left for more key space
    int hkLabelW = 44;                         // slightly narrower label
    int hkXBtnW = hkH;                         // square X button
    int clearLeft = hkRight - hkXBtnW;         // X flush to right edge
    int keyLeft = hkX + hkLabelW + kMiniGap;
    int hkKeyW = clearLeft - kMiniGap - keyLeft;
    if (hkKeyW < 44) hkKeyW = 44;              // guarantee 'NONE' fits
    rLobbyHK_Label = R(hkX, hkY, hkLabelW, hkH);
    rLobbyHK_Key = R(keyLeft, hkY, hkKeyW, hkH);
    rLobbyHK_Clear = R(clearLeft, hkY, hkXBtnW, hkH);
    // Long stacked labels under {host} spanning the label+input width
    int longX = ox;
    int longW = (kLabelW + 6) + (kInputW + 10);
    int longY1 = rAfkTimeLabel.top; // align with the top of the afktime row
    rAfkOnlyLong = R(longX, longY1, longW, kRowH - 4);
    int longY2 = longY1 + kRowH + 6; // small gap
    rHereOnlyLong = R(longX, longY2, longW, kRowH - 4);
    // Header toggle area: right side of header strip
            // Derive a perfectly centered Y between the white line and the PNG's top edge
    const int stripTop = kHdrLineY;
    const int stripBottom = kTopY;
    int available = (stripBottom - stripTop) - 2 * kHdrVMargin;
    if (available < kHdrH) available = kHdrH; // clamp to avoid overlap if theme shrinks

    const int controlTop = kHdrLineY;

    // Right-align as a unit so the timer's right edge is flush with the PNG
    const int totalW = kHdrBtnW_Force + kHdrGap + kHdrBtnW_Test + kHdrGap + kHdrTimerW;
    int tbx = kTopX + kTopW - (kHdrMarginRight + totalW);

    // Order: ForceAFK (left), Test (middle), Timer (right)
    rForceBtn = R(tbx, controlTop, kHdrBtnW_Force, kHdrH);
    rTestBtn = R(tbx + kHdrBtnW_Force + kHdrGap, controlTop, kHdrBtnW_Test, kHdrH);
    rTestTimer = R(tbx + kHdrBtnW_Force + kHdrGap + kHdrBtnW_Test + kHdrGap, controlTop, kHdrTimerW, kHdrH);
}

// State
static int g_focus = 0; // 0 none, 1 interval, 2 afk int, 3 launch, 4 host, 5 afk timeout
static bool g_selectAll = false;
static int g_interval = 30;
static int g_afk = 15;
static int g_afkTimeout = 120;

static std::wstring g_launch = L"00:00";
static std::wstring g_host = L"00:00";

// Free-edit buffers + caret
static std::wstring g_interval_str = L"30";
static std::wstring g_afk_str = L"";
static std::wstring g_afkTimeout_str = L"120";
static std::wstring g_launch_str = L"00:00";
static std::wstring g_host_str = L"00:00";

// Test/ForceAFK toggles + timer
static bool  g_testOn = false;

// Fixed horizontal stretch for the Test preview rendering.
// Set this to your desired scale (>1 = stretch wider, 1 = no change).
static double g_testPreviewStretchX = 1.22; // <-- adjust to taste
static bool  g_forceAfkOn = false;
static DWORD g_testStart = 0;

// Heartbeat timer for live updates of the Test stopwatch
static UINT_PTR g_testTimerId = 0;
static const UINT kTestTickMs = 200; // ~60Hz

static bool g_lobbySettingsLoaded = false;

// AFK tracking for test preview. When ForceAFK is toggled on, we capture the tick and
// compute {afktime} based on GetTickCount(). These variables are shared across the
// test preview and mouse handlers.
static DWORD g_afkStartTick = 0;
static bool g_afkStartTickInit = false;

// Last time (via GetTickCount) the test preview contents were updated. Used to honor
// the paste interval (g_interval or g_afk).
static DWORD g_lastTestUpdate = 0;


static VOID CALLBACK LobbyTestTickProc(HWND, UINT, UINT_PTR, DWORD) {
    if (g_testOn) {
        UpdateOverlayImage();
    }
    else if (g_testTimerId) {
        KillTimer(nullptr, g_testTimerId);
        g_testTimerId = 0;
    }
}
static void LobbyStartTick() {
    if (!g_testTimerId) g_testTimerId = SetTimer(nullptr, 0, kTestTickMs, LobbyTestTickProc);
}
static void LobbyStopTick() {
    if (g_testTimerId) { KillTimer(nullptr, g_testTimerId); g_testTimerId = 0; }
}


static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
bool Lobby_IsEditing() { return g_focus != 0; }

// Settings
void Lobby_SaveSettings()
{
    if (iniPath.empty()) return;
    int iv = clampi(g_interval, 1, 60);
    int av = clampi(g_afk, 1, 60);
    wchar_t buf[32];
    swprintf_s(buf, L"%d", iv); WritePrivateProfileStringW(L"Lobby", L"IntervalSeconds", buf, iniPath.c_str());
    if (g_afk_str.empty()) { WritePrivateProfileStringW(L"Lobby", L"AfkIntervalSeconds", L"", iniPath.c_str()); }
    else { swprintf_s(buf, L"%d", av); WritePrivateProfileStringW(L"Lobby", L"AfkIntervalSeconds", buf, iniPath.c_str()); }
    swprintf_s(buf, L"%d", clampi(g_afkTimeout, 1, 999)); WritePrivateProfileStringW(L"Lobby", L"AfkTimeoutSeconds", buf, iniPath.c_str());

    auto norm = [](const std::wstring& s_in)->std::wstring {
        // Keep digits and at most one ':'
        std::wstring s; s.reserve(s_in.size());
        bool seenColon = false;
        for (wchar_t c : s_in) {
            if (c >= L'0' && c <= L'9') { s.push_back(c); continue; }
            if (c == L':' && !seenColon) { s.push_back(c); seenColon = true; }
        }
        auto to2 = [](int v)->std::wstring { wchar_t b[8]; swprintf_s(b, 8, L"%02d", v); return b; };
        auto clamp = [](int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); };

        int hh = 0, mm = 0;
        if (!s.empty()) {
            // Count colon without std::count to avoid macro clashes
            int colons = 0; for (wchar_t c : s) if (c == L':') ++colons;
            if (colons == 1) {
                size_t pos = s.find(L':');
                std::wstring sh = s.substr(0, pos);
                std::wstring sm = (pos + 1 < s.size()) ? s.substr(pos + 1) : L"";
                if (!sh.empty()) { try { hh = std::stoi(sh); } catch (...) {} }
                if (!sm.empty()) { try { mm = std::stoi(sm); } catch (...) {} }
            }
            else {
                // No colon; interpret by length
                if (s.size() >= 4) { // HHMM
                    try { hh = std::stoi(s.substr(0, 2)); }
                    catch (...) {}
                    try { mm = std::stoi(s.substr(2, 2)); }
                    catch (...) {}
                }
                else if (s.size() == 3) { // HMM
                    try { hh = std::stoi(s.substr(0, 1)); }
                    catch (...) {}
                    try { mm = std::stoi(s.substr(1, 2)); }
                    catch (...) {}
                }
                else if (s.size() == 2) { // HH -> HH:00
                    try { hh = std::stoi(s); }
                    catch (...) {}
                    mm = 0;
                }
                else if (s.size() == 1) { // H -> 0H:00
                    try { hh = std::stoi(s); }
                    catch (...) {}
                    mm = 0;
                }
            }
        }
        // Clamp to 24h and 60m ranges
        hh = clamp(hh, 0, 23);
        mm = clamp(mm, 0, 59);
        return to2(hh) + L":" + to2(mm);
        };
    WritePrivateProfileStringW(L"Lobby", L"LaunchTime", norm(g_launch).c_str(), iniPath.c_str());
    WritePrivateProfileStringW(L"Lobby", L"HostTime", norm(g_host).c_str(), iniPath.c_str());
    swprintf_s(buf, L"%d", clampi(g_afkTimeout, 1, 999)); WritePrivateProfileStringW(L"Lobby", L"AfkTimeoutSeconds", buf, iniPath.c_str());
}


void Lobby_LoadSettings()
{
    ComputeRects();
    // Defaults when no ini path: use runtime defaults but do not write
    if (iniPath.empty()) {
        g_interval = 30;
        g_afk = 15;
        g_afkTimeout = 120;
        g_interval_str = L"30";
        g_afk_str = L"";          // blank by default
        g_afkTimeout_str = L"120";
        g_launch = g_launch_str = L"00:00";
        g_host = g_host_str = L"00:00";
        return;
    }

    // Helper to normalize time like "HH:MM"
    auto norm_time = [](const std::wstring& s_in)->std::wstring {
        std::wstring s; s.reserve(s_in.size());
        bool seenColon = false;
        for (wchar_t c : s_in) {
            if (c >= L'0' && c <= L'9') { s.push_back(c); continue; }
            if (c == L':' && !seenColon) { s.push_back(c); seenColon = true; }
        }
        auto to2 = [](int v)->std::wstring { wchar_t b[8]; swprintf_s(b, 8, L"%02d", v); return b; };
        auto clamp = [](int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); };
        int hh = 0, mm = 0;
        if (!s.empty()) {
            size_t pos = s.find(L':');
            if (pos != std::wstring::npos) {
                std::wstring sh = s.substr(0, pos);
                std::wstring sm = (pos + 1 < s.size()) ? s.substr(pos + 1) : L"";
                if (!sh.empty()) { try { hh = std::stoi(sh); } catch (...) {} }
                if (!sm.empty()) { try { mm = std::stoi(sm); } catch (...) {} }
            }
            else {
                if (s.size() >= 4) { try { hh = std::stoi(s.substr(0, 2)); } catch (...) {} try { mm = std::stoi(s.substr(2, 2)); } catch (...) {} }
                else if (s.size() == 3) { try { hh = std::stoi(s.substr(0, 1)); } catch (...) {} try { mm = std::stoi(s.substr(1, 2)); } catch (...) {} }
                else if (s.size() == 2) { try { hh = std::stoi(s); } catch (...) {} mm = 0; }
                else if (s.size() == 1) { try { hh = std::stoi(s); } catch (...) {} mm = 0; }
            }
        }
        hh = clamp(hh, 0, 23); mm = clamp(mm, 0, 59);
        return to2(hh) + L":" + to2(mm);
        };

    const wchar_t* MISSING = L"__MISSING__";

    // IntervalSeconds (numeric)
    wchar_t bInterval[64]; lstrcpyW(bInterval, L"");
    GetPrivateProfileStringW(L"Lobby", L"IntervalSeconds", MISSING, bInterval, 64, iniPath.c_str());
    bool missingInterval = (lstrcmpW(bInterval, MISSING) == 0);
    if (!missingInterval && bInterval[0] != 0) {
        try { g_interval = clampi(std::stoi(bInterval), 1, 60); }
        catch (...) { g_interval = 30; }
    }
    else {
        g_interval = 30;
    }
    g_interval_str = std::to_wstring(g_interval);

    // AfkIntervalSeconds (may be blank)
    wchar_t bAfkInt[64]; lstrcpyW(bAfkInt, L"");
    GetPrivateProfileStringW(L"Lobby", L"AfkIntervalSeconds", MISSING, bAfkInt, 64, iniPath.c_str());
    bool missingAfkInt = (lstrcmpW(bAfkInt, MISSING) == 0);
    if (!missingAfkInt) {
        if (bAfkInt[0] == 0) {
            // blank is valid
            g_afk_str = L"";
            // Keep numeric fallback around, do not display it when blank
            g_afk = 15;
        }
        else {
            try { g_afk = clampi(std::stoi(bAfkInt), 1, 60); }
            catch (...) { g_afk = 15; }
            g_afk_str = std::to_wstring(g_afk);
        }
    }
    else {
        // missing -> default blank
        g_afk = 15;
        g_afk_str = L"";
    }

    // AfkTimeoutSeconds (numeric 1..999)
    wchar_t bAfkTO[64]; lstrcpyW(bAfkTO, L"");
    GetPrivateProfileStringW(L"Lobby", L"AfkTimeoutSeconds", MISSING, bAfkTO, 64, iniPath.c_str());
    bool missingAfkTO = (lstrcmpW(bAfkTO, MISSING) == 0);
    if (!missingAfkTO && bAfkTO[0] != 0) {
        try { g_afkTimeout = clampi(std::stoi(bAfkTO), 1, 999); }
        catch (...) { g_afkTimeout = 120; }
    }
    else {
        g_afkTimeout = 120;
    }
    g_afkTimeout_str = std::to_wstring(g_afkTimeout);

    // LaunchTime / HostTime
    wchar_t bLaunch[64]; GetPrivateProfileStringW(L"Lobby", L"LaunchTime", MISSING, bLaunch, 64, iniPath.c_str());
    bool missingLaunch = (lstrcmpW(bLaunch, MISSING) == 0);
    g_launch = missingLaunch ? L"00:00" : norm_time(bLaunch);
    g_launch_str = g_launch;

    wchar_t bHost[64]; GetPrivateProfileStringW(L"Lobby", L"HostTime", MISSING, bHost, 64, iniPath.c_str());
    bool missingHost = (lstrcmpW(bHost, MISSING) == 0);
    g_host = missingHost ? L"00:00" : norm_time(bHost);
    g_host_str = g_host;

    // Write defaults once for missing keys
    wchar_t buf[32];
    if (missingInterval) { swprintf_s(buf, L"%d", 30); WritePrivateProfileStringW(L"Lobby", L"IntervalSeconds", buf, iniPath.c_str()); }
    if (missingAfkInt) { WritePrivateProfileStringW(L"Lobby", L"AfkIntervalSeconds", L"", iniPath.c_str()); }
    if (missingAfkTO) { swprintf_s(buf, L"%d", 120); WritePrivateProfileStringW(L"Lobby", L"AfkTimeoutSeconds", buf, iniPath.c_str()); }
    if (missingLaunch) { WritePrivateProfileStringW(L"Lobby", L"LaunchTime", L"00:00", iniPath.c_str()); }
    if (missingHost) { WritePrivateProfileStringW(L"Lobby", L"HostTime", L"00:00", iniPath.c_str()); }
}
// Focus/commit
static void FocusField(int which) {
    g_focus = which;
    g_selectAll = true;
    if (which == 1) g_interval_str = std::to_wstring(g_interval);
    else if (which == 2) {/* keep current buffer; blank allowed */ }
    else if (which == 3) g_launch_str = g_launch;
    else if (which == 4) g_host_str = g_host;
    else if (which == 5) g_afkTimeout_str = std::to_wstring(g_afkTimeout);

    UpdateOverlayImage();
}
static void CommitField(int which) {
    if (which == 1) { int v = 0; try { v = std::stoi(g_interval_str); } catch (...) { v = g_interval; } g_interval = clampi(v, 1, 60); }
    else if (which == 2) { if (g_afk_str.empty()) { /* blank means inherit Int; leave g_afk as-is */ } else { int v = 0; try { v = std::stoi(g_afk_str); } catch (...) { v = g_afk; } g_afk = clampi(v, 1, 60); } }

    else if (which == 5) { int v = 0; try { v = std::stoi(g_afkTimeout_str); } catch (...) { v = g_afkTimeout; } g_afkTimeout = clampi(v, 1, 999); }

    else if (which == 3 || which == 4) {
        auto norm = [](const std::wstring& s_in)->std::wstring {
            // Keep digits and at most one ':'
            std::wstring s; s.reserve(s_in.size());
            bool seenColon = false;
            for (wchar_t c : s_in) {
                if (c >= L'0' && c <= L'9') { s.push_back(c); continue; }
                if (c == L':' && !seenColon) { s.push_back(c); seenColon = true; }
            }
            auto to2 = [](int v)->std::wstring { wchar_t b[8]; swprintf_s(b, 8, L"%02d", v); return b; };
            auto clamp = [](int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); };

            int hh = 0, mm = 0;
            if (!s.empty()) {
                // Count colon without std::count to avoid macro clashes
                int colons = 0; for (wchar_t c : s) if (c == L':') ++colons;
                if (colons == 1) {
                    size_t pos = s.find(L':');
                    std::wstring sh = s.substr(0, pos);
                    std::wstring sm = (pos + 1 < s.size()) ? s.substr(pos + 1) : L"";
                    if (!sh.empty()) { try { hh = std::stoi(sh); } catch (...) {} }
                    if (!sm.empty()) { try { mm = std::stoi(sm); } catch (...) {} }
                }
                else {
                    // No colon; interpret by length
                    if (s.size() >= 4) { // HHMM
                        try { hh = std::stoi(s.substr(0, 2)); }
                        catch (...) {}
                        try { mm = std::stoi(s.substr(2, 2)); }
                        catch (...) {}
                    }
                    else if (s.size() == 3) { // HMM
                        try { hh = std::stoi(s.substr(0, 1)); }
                        catch (...) {}
                        try { mm = std::stoi(s.substr(1, 2)); }
                        catch (...) {}
                    }
                    else if (s.size() == 2) { // HH -> HH:00
                        try { hh = std::stoi(s); }
                        catch (...) {}
                        mm = 0;
                    }
                    else if (s.size() == 1) { // H -> 0H:00
                        try { hh = std::stoi(s); }
                        catch (...) {}
                        mm = 0;
                    }
                }
            }
            // Clamp to 24h and 60m ranges
            hh = clamp(hh, 0, 23);
            mm = clamp(mm, 0, 59);
            return to2(hh) + L":" + to2(mm);
            };
        if (which == 3) g_launch = norm(g_launch_str); else g_host = norm(g_host_str);
    }
    Lobby_SaveSettings();
    UpdateOverlayImage();
}

// Input

void LobbyTab_HandleChar(WPARAM wParam)
{
    // Replace-on-first-keystroke behavior when field was just focused
    if (g_selectAll) {
        if (wParam == 8) {
            if (g_focus == 1) { g_interval_str.clear(); }
            else if (g_focus == 2) { g_afk_str.clear(); }
            else if (g_focus == 3) { g_launch_str.clear(); }
            else if (g_focus == 4) { g_host_str.clear(); }
            else if (g_focus == 5) { g_afkTimeout_str.clear(); }
            UpdateOverlayImage();
        }
        else if (wParam >= 32) {
            wchar_t ch = (wchar_t)wParam;
            if (g_focus == 1) { if (ch >= L'0' && ch <= L'9') { g_interval_str.clear(); g_interval_str.push_back(ch); UpdateOverlayImage(); } }
            else if (g_focus == 2) { if (ch >= L'0' && ch <= L'9') { g_afk_str.clear(); g_afk_str.push_back(ch); UpdateOverlayImage(); } }
            else if (g_focus == 3) { if ((ch >= L'0' && ch <= L'9') || ch == L':') { g_launch_str.clear(); g_launch_str.push_back(ch); UpdateOverlayImage(); } }
            else if (g_focus == 4) { if ((ch >= L'0' && ch <= L'9') || ch == L':') { g_host_str.clear(); g_host_str.push_back(ch); UpdateOverlayImage(); } }
            else if (g_focus == 5) { if (ch >= L'0' && ch <= L'9') { g_afkTimeout_str.clear(); g_afkTimeout_str.push_back(ch); UpdateOverlayImage(); } }
        }
        g_selectAll = false;
        return;
    }
    wchar_t ch = (wchar_t)wParam;
    if (g_focus == 0) return;
    if (ch == L'\r') { CommitField(g_focus); g_focus = 0; return; }
    if (ch == L'\x1B') { g_focus = 0; UpdateOverlayImage(); return; }

    if (g_focus == 1) {
        if (ch == L'\b') { if (!g_interval_str.empty()) g_interval_str.pop_back(); UpdateOverlayImage(); return; }
        if (ch >= L'0' && ch <= L'9') { if (g_interval_str.size() < 2) g_interval_str.push_back(ch); UpdateOverlayImage(); } return;
    }
    if (g_focus == 2) {
        if (ch == L'\b') { if (!g_afk_str.empty()) g_afk_str.pop_back(); UpdateOverlayImage(); return; }
        if (ch >= L'0' && ch <= L'9') { if (g_afk_str.size() < 2) g_afk_str.push_back(ch); UpdateOverlayImage(); } return;
    }
    if (g_focus == 3) {
        if (ch == L'\b') { if (!g_launch_str.empty()) g_launch_str.pop_back(); UpdateOverlayImage(); return; }
        if ((ch >= L'0' && ch <= L'9') || ch == L':') { if (g_launch_str.size() < 5) g_launch_str.push_back(ch); UpdateOverlayImage(); } return;
    }
    if (g_focus == 4) {
        if (ch == L'\b') { if (!g_host_str.empty()) g_host_str.pop_back(); UpdateOverlayImage(); return; }
        if ((ch >= L'0' && ch <= L'9') || ch == L':') { if (g_host_str.size() < 5) g_host_str.push_back(ch); UpdateOverlayImage(); } return;
    }
    if (g_focus == 5) {
        if (ch == L'\b') { if (!g_afkTimeout_str.empty()) g_afkTimeout_str.pop_back(); UpdateOverlayImage(); return; }
        if (ch >= L'0' && ch <= L'9') { if (g_afkTimeout_str.size() < 3) g_afkTimeout_str.push_back(ch); UpdateOverlayImage(); } return;
    }
}
void LobbyTab_HandleKeyDown(WPARAM wParam)
{
    if (wParam == VK_RETURN && g_focus != 0) { CommitField(g_focus); g_focus = 0; g_selectAll = false; }
    else if (wParam == VK_ESCAPE && g_focus != 0) { g_focus = 0; g_selectAll = false; UpdateOverlayImage(); }
}


void LobbyTab_HandleMouse(UINT msg, WPARAM wParam, LPARAM lParam)
{
    POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
    // Mouse wheel scrolling for info kiosk
    if (msg == WM_MOUSEWHEEL) {
        // Extract wheel delta; WPARAM holds the delta in high word
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        if (delta != 0) {
            // Typical 120 units per notch
            int step = (delta > 0) ? -40 : 40; // scroll down positive visually; up negative
            g_lobbyInfoScrollY += step;
            LobbyInfo_ClampScroll();
            UpdateOverlayImage();
        }
        return;
    }

    // Thumb drag
    if (msg == WM_MOUSEMOVE) {
        if (g_lobbyInfoDragging) {
            if (LobbyInfo_MaxScroll() > 0) {
                int trackLen = g_lobbyInfoScrollTrack.bottom - g_lobbyInfoScrollTrack.top - (g_lobbyInfoScrollThumb.bottom - g_lobbyInfoScrollThumb.top);
                if (trackLen < 1) trackLen = 1;
                int dy = pt.y - g_lobbyInfoDragStartY;
                double frac = (double)dy / (double)trackLen;
                int deltaScroll = (int)std::round(frac * (double)LobbyInfo_MaxScroll());
                g_lobbyInfoScrollY = g_lobbyInfoScrollAtDragStart + deltaScroll;
                LobbyInfo_ClampScroll();
                UpdateOverlayImage();
            }
            return;
        }
    }
    if (msg == WM_LBUTTONUP) {
        if (g_lobbyInfoDragging) { g_lobbyInfoDragging = false; UpdateOverlayImage(); }
        return;
    }

    if (msg != WM_LBUTTONDOWN) return;

    ComputeRects();

    // If click within kiosk scrollbar: either start drag or page jump
    if (LobbyInfo_MaxScroll() > 0) {
        if (PtInRect(&g_lobbyInfoScrollThumb, pt)) {
            g_lobbyInfoDragging = true;
            g_lobbyInfoDragStartY = pt.y;
            g_lobbyInfoScrollAtDragStart = g_lobbyInfoScrollY;
            return;
        }
        if (PtInRect(&g_lobbyInfoScrollTrack, pt)) {
            // Page jump: center thumb on click
            int th = g_lobbyInfoScrollThumb.bottom - g_lobbyInfoScrollThumb.top;
            int clickY = pt.y - g_lobbyInfoScrollTrack.top - th / 2;
            int trackLen = (g_lobbyInfoScrollTrack.bottom - g_lobbyInfoScrollTrack.top) - th;
            if (trackLen < 1) trackLen = 1;
            int clampedClick = clampi(clickY, 0, trackLen);
            double frac = (double)clampedClick / (double)trackLen;
            g_lobbyInfoScrollY = (int)std::round(frac * (double)LobbyInfo_MaxScroll());
            LobbyInfo_ClampScroll();
            UpdateOverlayImage();
            return;
        }
    }

    // Adjust: header hit-testing already uses scrolled rects
    if (HandleLobbyInfoClick(pt)) { return; }

    // Toggle Test
    RECT _hitBtn = rTestBtn; InflateRect(&_hitBtn, 4, 4);
    if (PtInRect(&_hitBtn, pt)) {
        g_testOn = !g_testOn;
        if (g_testOn) {
            g_testStart = GetTickCount();
            g_lastTestUpdate = 0;
            LobbyStartTick();
        }
        else {
            LobbyStopTick();
        }
        UpdateOverlayImage();
        return;
    }

    // Toggle ForceAFK
    RECT _hitForce = rForceBtn; InflateRect(&_hitForce, 4, 4);
    if (PtInRect(&_hitForce, pt)) {
        bool previous = g_forceAfkOn;
        g_forceAfkOn = !g_forceAfkOn;
        if (!previous && g_forceAfkOn) {
            g_afkStartTick = GetTickCount();
            g_afkStartTickInit = true;
        }
        UpdateOverlayImage();
        return;
    }
    if (PtInRect(&rIntervalInput, pt)) { FocusField(1); return; }
    if (PtInRect(&rAfkInput, pt)) { FocusField(2); return; }
    if (PtInRect(&rLaunchInput, pt)) { FocusField(3); return; }
    if (PtInRect(&rHostInput, pt)) { FocusField(4); return; }
    if (PtInRect(&rAfkTimeoutInput, pt)) { FocusField(5); return; }
    if (PtInRect(&rAfkTimeoutInput, pt)) { FocusField(5); return; }

    // Lobby hotkey interactions
    RECT _hkKey = rLobbyHK_Key; InflateRect(&_hkKey, 2, 2);
    if (PtInRect(&_hkKey, pt)) { waitingForLobbyHK = true; UpdateOverlayImage(); return; }
    RECT _hkX = rLobbyHK_Clear; InflateRect(&_hkX, 2, 2);
    if (PtInRect(&_hkX, pt)) { lobbyKey = 0; waitingForLobbyHK = false; SaveSettings(); UpdateOverlayImage(); return; }

    if (g_focus != 0) { CommitField(g_focus); g_focus = 0; }
}


void LobbyTab_HandleFocus(UINT msg, WPARAM, LPARAM) {
    if (msg == WM_KILLFOCUS) {
        if (g_focus != 0) { CommitField(g_focus); g_focus = 0; }
    }
}

void CreateLobbyTabEditBox(HWND) {}
void CreateLobbyTabEditOverlay(HWND) {}
void SetLobbyTextboxOverlayVisible(bool) {}
void SetLobbyTextboxOverlayHotkeyVisible(bool) {}
void BringLobbyOverlayTextboxToFront() {}
void UpdateLobbyTextboxOverlayPosition(HWND) {}

// Drawing helpers
static void DrawLabelAndInput(Graphics& g, const wchar_t* label, const RECT& rLabel, const RECT& rInput,
    const std::wstring& value, bool focused)
{
    Pen borderPen(Color(140, 160, 160, 160));
    SolidBrush textBrush(Color(255, 220, 230, 225));
    SolidBrush labelBrush(Color(255, 40, 60, 80)); // slightly darker for non-input labels
    SolidBrush boxBrush(Color(100, 0, 0, 0));
    FontFamily ff(L"Trebuchet MS");
    Font f(&ff, 14, FontStyleBold, UnitPixel);

    Rect lbl(rLabel.left, rLabel.top, rLabel.right - rLabel.left, rLabel.bottom - rLabel.top);
    g.FillRectangle(&labelBrush, lbl);
    g.DrawRectangle(&borderPen, lbl);
    g.DrawString(label, -1, &f, PointF((REAL)lbl.X + 6, (REAL)lbl.Y + 4), &textBrush);

    Rect ib(rInput.left, rInput.top, rInput.right - rInput.left, rInput.bottom - rInput.top);
    g.FillRectangle(&boxBrush, ib);
    if (focused) { Pen thick(Color(200, 180, 220, 220), 2.f); g.DrawRectangle(&thick, ib); }
    else { g.DrawRectangle(&borderPen, ib); }
    g.DrawString(value.c_str(), -1, &f, PointF((REAL)ib.X + 6, (REAL)ib.Y + 4), &textBrush);

    if (focused) {
        RectF bbox; StringFormat sf;
        g.MeasureString(value.c_str(), -1, &f, PointF((REAL)ib.X + 6, (REAL)ib.Y + 4), &bbox);
        DWORD t = GetTickCount();
        if ((t / 500) % 2 == 0) {
            Pen caretPen(Color(230, 230, 240, 255), 1.0f);
            REAL cx = (REAL)ib.X + 6 + bbox.Width + 1;
            if (focused && g_selectAll) {
                g.DrawLine(&caretPen, (REAL)ib.X + 6, (REAL)ib.Y + 3, (REAL)ib.X + 6, (REAL)ib.Y + ib.Height - 3);
            }
            else {
                g.DrawLine(&caretPen, cx, (REAL)ib.Y + 3, cx, (REAL)ib.Y + ib.Height - 3);
            }
        }
    }
}

static void DrawMiniLabel(Graphics& g, const RECT& r, const wchar_t* text)
{
    Pen borderPen(Color(140, 160, 160, 160));
    SolidBrush textBrush(Color(255, 220, 230, 225));
    SolidBrush labelBrush(Color(255, 40, 60, 80)); // slightly darker for non-input labels // same hue as other labels for consistency
    FontFamily ff(L"Trebuchet MS");
    Font f(&ff, 12, FontStyleBold, UnitPixel);      // slightly smaller

    Rect rr(r.left, r.top, r.right - r.left, r.bottom - r.top);
    g.FillRectangle(&labelBrush, rr);
    g.DrawRectangle(&borderPen, rr);

    StringFormat sf; sf.SetAlignment(StringAlignmentCenter); sf.SetLineAlignment(StringAlignmentCenter);
    RectF rf((REAL)rr.X, (REAL)rr.Y, (REAL)rr.Width, (REAL)rr.Height);
    g.DrawString(text, -1, &f, rf, &sf, &textBrush);
}

// Small key display box used for hotkey rows
void DrawKeyBox(Graphics& g, const RECT& r, const std::wstring& text)
{
    Pen borderPen(Color(140, 160, 160, 160));
    SolidBrush boxBrush(Color(100, 0, 0, 0));
    SolidBrush textBrush(Color(255, 220, 230, 225));
    FontFamily ff(L"Trebuchet MS");
    Font f(&ff, 11, FontStyleBold, UnitPixel);
    Rect rr(r.left, r.top, r.right - r.left, r.bottom - r.top);
    g.FillRectangle(&boxBrush, rr);
    g.DrawRectangle(&borderPen, rr);
    StringFormat sf; sf.SetAlignment(StringAlignmentCenter); sf.SetLineAlignment(StringAlignmentCenter);
    RectF rf((REAL)rr.X, (REAL)rr.Y, (REAL)rr.Width, (REAL)rr.Height);
    g.DrawString(text.c_str(), -1, &f, rf, &sf, &textBrush);
}

// Small 'X' clear button
void DrawXSmall(Graphics& g, const RECT& r)
{
    Pen borderPen(Color(140, 160, 160, 160));
    SolidBrush boxBrush(Color(120, 10, 10, 12));
    SolidBrush textBrush(Color(255, 220, 230, 225));
    FontFamily ff(L"Trebuchet MS");
    Font f(&ff, 11, FontStyleBold, UnitPixel);
    Rect rr(r.left, r.top, r.right - r.left, r.bottom - r.top);
    g.FillRectangle(&boxBrush, rr);
    g.DrawRectangle(&borderPen, rr);
    StringFormat sf; sf.SetAlignment(StringAlignmentCenter); sf.SetLineAlignment(StringAlignmentCenter);
    RectF rf((REAL)rr.X, (REAL)rr.Y, (REAL)rr.Width, (REAL)rr.Height);
    g.DrawString(L"X", -1, &f, rf, &sf, &textBrush);
}


void DrawLongLabel(Graphics& g, const RECT& r, const wchar_t* text)
{
    Pen borderPen(Color(140, 160, 160, 160));
    SolidBrush textBrush(Color(255, 220, 230, 225));
    SolidBrush labelBrush(Color(255, 40, 60, 80)); // slightly darker for non-input labels
    FontFamily ff(L"Trebuchet MS");
    Font f(&ff, 11, FontStyleBold, UnitPixel);
    Rect rr(r.left, r.top, r.right - r.left, r.bottom - r.top);
    g.FillRectangle(&labelBrush, rr);
    g.DrawRectangle(&borderPen, rr);
    StringFormat sf; sf.SetAlignment(StringAlignmentCenter); sf.SetLineAlignment(StringAlignmentCenter);
    RectF rf((REAL)rr.X, (REAL)rr.Y, (REAL)rr.Width, (REAL)rr.Height);
    g.DrawString(text, -1, &f, rf, &sf, &textBrush);
}


static void DrawArrowLeft(Graphics& g, const RECT& r)
{
    // Use a crisp Unicode left arrow centered in the small slot
    SolidBrush textBrush(Color(255, 220, 230, 225));
    FontFamily ff(L"Trebuchet MS");
    Font f(&ff, 12, FontStyleBold, UnitPixel);
    StringFormat sf; sf.SetAlignment(StringAlignmentCenter); sf.SetLineAlignment(StringAlignmentCenter);
    RectF rf((REAL)r.left, (REAL)r.top, (REAL)(r.right - r.left), (REAL)(r.bottom - r.top));
    const wchar_t* arrow = L"\u2190"; // ←
    g.DrawString(arrow, -1, &f, rf, &sf, &textBrush);
}

static void DrawToggle(Graphics& g, const RECT& r, const wchar_t* text, bool on)
{
    Pen borderPen(Color(140, 160, 160, 160));
    SolidBrush offBrush(Color(160, 20, 40, 50));
    SolidBrush onBrush(Color(200, 20, 120, 80));
    SolidBrush textBrush(Color(255, 220, 230, 225));
    FontFamily ff(L"Trebuchet MS");
    Font f(&ff, 12, FontStyleBold, UnitPixel);

    Rect rr(r.left, r.top, r.right - r.left, r.bottom - r.top);
    g.FillRectangle(on ? &onBrush : &offBrush, rr);
    g.DrawRectangle(&borderPen, rr);
    StringFormat sfT; sfT.SetAlignment(StringAlignmentCenter); sfT.SetLineAlignment(StringAlignmentCenter);
    RectF rrf((REAL)rr.X, (REAL)rr.Y, (REAL)rr.Width, (REAL)rr.Height);
    g.DrawString(text, -1, &f, rrf, &sfT, &textBrush);
}

static void DrawToggleOrange(Graphics& g, const RECT& r, const wchar_t* text, bool on)
{
    Pen borderPen(Color(140, 160, 160, 160));
    // Stellaris-leaning amber/orange theme
    SolidBrush offBrush(Color(160, 70, 45, 15));   // dim burnt orange when off
    SolidBrush onBrush(Color(200, 215, 140, 40));  // brighter amber when on
    SolidBrush textBrush(Color(255, 220, 230, 225));
    FontFamily ff(L"Trebuchet MS");
    Font f(&ff, 12, FontStyleBold, UnitPixel);

    Rect rr(r.left, r.top, r.right - r.left, r.bottom - r.top);
    g.FillRectangle(on ? &onBrush : &offBrush, rr);
    g.DrawRectangle(&borderPen, rr);

    StringFormat sfT;
    sfT.SetAlignment(StringAlignmentCenter);
    sfT.SetLineAlignment(StringAlignmentCenter);
    RectF rrf((REAL)rr.X, (REAL)rr.Y, (REAL)rr.Width, (REAL)rr.Height);
    g.DrawString(text, -1, &f, rrf, &sfT, &textBrush);
}

// ===== Test preview implementation (Lobby Test mode) =====

// We parse the raw macro text (with Stellaris DC placeholders) into segments of colored text and icons
// and draw them in a clipped region. The implementation here mirrors the FormatTab
// color codes and icon database, but does not rely on RichEdit. Instead, we draw
// directly via GDI+. The goal is to give an accurate approximation of the lobby message
// with wildcards replaced and conditionals applied.

extern "C" bool Lobby_IsAfkCurrently();
extern "C" bool Lobby_IsAfkForLive();
extern "C" bool Lobby_IsAfkForTest();
namespace {

    // Segment representing either a span of text or an icon
    struct TestSegment {
        bool isIcon;
        std::wstring text;      // used when !isIcon
        std::wstring iconKey;   // used when isIcon
        Gdiplus::Color color;   // text color (ignored for icons)
    };

    // Globals for caching parsed lines and update timing
    static std::vector<std::vector<TestSegment>> g_testLines;

    // Icon cache: maps key -> file path, and key -> loaded Image
    static std::unordered_map<std::wstring, std::wstring> g_testIconPaths;
    static std::unordered_map<std::wstring, Gdiplus::Image*> g_testIcons;
    static bool g_testIconsLoaded = false;

    // Color map matching FormatTab's Stellaris palette
    static std::unordered_map<wchar_t, Gdiplus::Color> g_testColorMap;
    static bool g_testColorInit = false;

    // Load icon database from stassets/icon_database.json
    static void LoadTestIconDatabase() {
        if (g_testIconsLoaded) return;
        g_testIconsLoaded = true;

        // Determine executable directory
        wchar_t buf[MAX_PATH] = L"";
        GetModuleFileNameW(nullptr, buf, MAX_PATH);
        std::wstring exeDir(buf);
        size_t p = exeDir.find_last_of(L"\\/");
        if (p != std::wstring::npos) exeDir = exeDir.substr(0, p);

        // Path to icon database
        std::wstring dbPath = exeDir + L"\\stassets\\icon_database.json";
        std::wifstream f(dbPath);
        if (!f) return;
        std::wstringstream ss; ss << f.rdbuf();
        std::wstring s = ss.str();
        f.close();

        // Find icons_path
        std::wstring iconsPath;
        size_t ipos = s.find(L"\"icons_path\"");
        if (ipos != std::wstring::npos) {
            size_t colon = s.find(L':', ipos);
            size_t q1 = s.find(L'"', colon);
            size_t q2 = s.find(L'"', q1 + 1);
            if (colon != std::wstring::npos && q1 != std::wstring::npos && q2 != std::wstring::npos) {
                iconsPath = s.substr(q1 + 1, q2 - (q1 + 1));
                for (auto& ch : iconsPath) if (ch == L'/') ch = L'\\';
                // Prepend exeDir if not absolute
                if (iconsPath.find(L":\\") == std::wstring::npos) {
                    iconsPath = exeDir + L"\\" + iconsPath;
                }
            }
        }
        if (iconsPath.empty()) {
            iconsPath = exeDir + L"\\stassets\\icons";
        }

        // Parse items: locate all occurrences of "key" and "file"
        size_t pos = 0;
        while (true) {
            size_t keyPos = s.find(L"\"key\"", pos);
            if (keyPos == std::wstring::npos) break;
            size_t colonK = s.find(L':', keyPos);
            size_t q1 = s.find(L'"', colonK);
            size_t q2 = s.find(L'"', q1 + 1);
            if (colonK == std::wstring::npos || q1 == std::wstring::npos || q2 == std::wstring::npos) break;
            std::wstring key = s.substr(q1 + 1, q2 - (q1 + 1));
            size_t filePos = s.find(L"\"file\"", q2);
            if (filePos == std::wstring::npos) break;
            size_t colonF = s.find(L':', filePos);
            size_t f1 = s.find(L'"', colonF);
            size_t f2 = s.find(L'"', f1 + 1);
            if (colonF == std::wstring::npos || f1 == std::wstring::npos || f2 == std::wstring::npos) break;
            std::wstring file = s.substr(f1 + 1, f2 - (f1 + 1));
            for (auto& ch : file) if (ch == L'/') ch = L'\\';
            std::wstring full = iconsPath + L"\\" + file;
            g_testIconPaths[key] = full;
            pos = f2;
        }
    }

    // Convert placeholder characters ($ -> DC1, £ -> DC3)
    static std::wstring ConvertPlaceholders(const std::wstring& in) {
        std::wstring out; out.reserve(in.size());
        for (wchar_t ch : in) {
            if (ch == L'$') out.push_back(0x0011);
            else if (ch == L'£') out.push_back(0x0013);
            else out.push_back(ch);
        }
        return out;
    }

    // Ensure color map is initialized
    static void InitColorMap() {
        if (g_testColorInit) return;
        g_testColorInit = true;
        g_testColorMap.clear();
        // Colors correspond to FormatTab's palette (alpha set to 255)
        g_testColorMap[L'B'] = Gdiplus::Color(255, 51, 167, 255);
        g_testColorMap[L'E'] = Gdiplus::Color(255, 31, 224, 202);
        g_testColorMap[L'G'] = Gdiplus::Color(255, 41, 225, 38);
        g_testColorMap[L'H'] = Gdiplus::Color(255, 251, 170, 41);
        g_testColorMap[L'L'] = Gdiplus::Color(255, 195, 176, 145);
        g_testColorMap[L'M'] = Gdiplus::Color(255, 163, 53, 238);
        g_testColorMap[L'P'] = Gdiplus::Color(255, 225, 110, 110);
        g_testColorMap[L'R'] = Gdiplus::Color(255, 252, 86, 70);
        g_testColorMap[L'S'] = Gdiplus::Color(255, 228, 156, 42);
        g_testColorMap[L'T'] = Gdiplus::Color(255, 128, 128, 128);
        g_testColorMap[L'W'] = Gdiplus::Color(255, 255, 255, 255);
        g_testColorMap[L'Y'] = Gdiplus::Color(255, 247, 252, 52);
    }

    // Minimal function to get file path for lobby macro (similar to FormatTab's MT_GetTabFilePath)
    static std::wstring GetLobbyMacroFilePath() {
        // Determine exe dir
        wchar_t buf[MAX_PATH] = L"";
        GetModuleFileNameW(nullptr, buf, MAX_PATH);
        std::wstring exeDir(buf);
        size_t p = exeDir.find_last_of(L"\\/");
        if (p != std::wstring::npos) exeDir = exeDir.substr(0, p);
        // Compose settings.ini path
        std::wstring ini = exeDir + L"\\stassets\\settings.ini";
        // Default file names fallback
        const wchar_t* defaultFile = L"Default_Lobby.txt";
        wchar_t entry[256] = L"";
        GetPrivateProfileStringW(L"MacroTabs", L"Lobby", defaultFile, entry, 256, ini.c_str());
        std::wstring filename = entry;
        // Base directory for macros
        std::wstring base = exeDir + L"\\stassets\\save";
        // Join base and filename
        if (!filename.empty() && filename[0] != L'\\' && filename.find(L":\\") == std::wstring::npos) {
            if (base.back() != L'\\' && base.back() != L'/') base.push_back(L'\\');
            return base + filename;
        }
        else {
            return filename;
        }
    }

    // Read entire text file (UTF-8 or ANSI) into wide string. Returns empty string on failure.
    static std::wstring ReadTextFile(const std::wstring& path) {
        std::wstring content;
        FILE* f = nullptr;
        _wfopen_s(&f, path.c_str(), L"rb");
        if (!f) return content;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz <= 0) { fclose(f); return content; }
        std::string bytes;
        bytes.resize((size_t)sz);
        fread(bytes.data(), 1, (size_t)sz, f);
        fclose(f);
        // Detect BOM for UTF-8
        size_t start = 0;
        if (bytes.size() >= 3 && (unsigned char)bytes[0] == 0xEF && (unsigned char)bytes[1] == 0xBB && (unsigned char)bytes[2] == 0xBF) {
            start = 3;
        }
        int need = MultiByteToWideChar(CP_UTF8, 0, bytes.data() + start, (int)(bytes.size() - start), nullptr, 0);
        if (need <= 0) {
            // fallback to CP_ACP
            need = MultiByteToWideChar(CP_ACP, 0, bytes.data(), (int)bytes.size(), nullptr, 0);
            if (need <= 0) return content;
            content.resize(need);
            MultiByteToWideChar(CP_ACP, 0, bytes.data(), (int)bytes.size(), &content[0], need);
        }
        else {
            content.resize(need);
            MultiByteToWideChar(CP_UTF8, 0, bytes.data() + start, (int)(bytes.size() - start), &content[0], need);
        }
        return content;
    }

    // Process {afk[ ... ]afk} and {here[ ... ]here} blocks based on AFK state
    static std::wstring ApplyConditionals(const std::wstring& src, bool isAfk) {
        std::wstring out;
        size_t pos = 0;
        while (pos < src.size()) {
            size_t ia = src.find(L"{afk[", pos);
            size_t ih = src.find(L"{here[", pos);

            // Choose the next tag
            size_t i;
            bool isAfkTag;
            if (ia == std::wstring::npos && ih == std::wstring::npos) {
                out.append(src.substr(pos));
                break;
            }
            else if (ia == std::wstring::npos) {
                i = ih; isAfkTag = false;
            }
            else if (ih == std::wstring::npos) {
                i = ia; isAfkTag = true;
            }
            else if (ia < ih) {
                i = ia; isAfkTag = true;
            }
            else {
                i = ih; isAfkTag = false;
            }

            const size_t openLen = isAfkTag ? 5u : 6u;
            const wchar_t* closeMarker = isAfkTag ? L"]afk}" : L"]here}";
            size_t endTag = src.find(closeMarker, i + openLen);
            if (endTag == std::wstring::npos) {
                // Malformed; append remainder and stop
                out.append(src.substr(pos));
                break;
            }

            // Is the tag at start-of-line (ignoring spaces/tabs/CR)?
            size_t lineBegin = src.rfind(L'\n', i);
            lineBegin = (lineBegin == std::wstring::npos) ? 0 : (lineBegin + 1);
            bool onlyWsBefore = true;
            for (size_t k = lineBegin; k < i; ++k) {
                wchar_t c = src[k];
                if (!(c == L' ' || c == L'\t' || c == L'\r')) { onlyWsBefore = false; break; }
            }

            // Append prefix up to the line start (if line-scoped), else up to the tag
            if (onlyWsBefore) {
                out.append(src.substr(pos, lineBegin - pos));
            }
            else {
                out.append(src.substr(pos, i - pos));
            }

            // Inner and keep/skip decision
            size_t innerStart = i + openLen;
            size_t innerEnd = endTag;
            std::wstring inner = src.substr(innerStart, innerEnd - innerStart);
            bool keep = isAfkTag ? isAfk : !isAfk;

            // Advance after closing; conditionally swallow ONE following newline
            size_t after = endTag + (isAfkTag ? 5u : 6u);

            // Determine if the tag consumes the whole line (only ws before & after up to EOL)
            size_t lineEnd = src.find(L'\n', endTag);
            lineEnd = (lineEnd == std::wstring::npos) ? src.size() : lineEnd;
            bool onlyWsAfter = true;
            for (size_t k = after; k < lineEnd; ++k) {
                wchar_t c = src[k];
                if (!(c == L' ' || c == L'\t' || c == L'\r')) { onlyWsAfter = false; break; }
            }

            // swallow newline only when block is whole-line AND we are SKIPPING it
            if (onlyWsBefore && onlyWsAfter && !keep) {
                if (after + 1 < src.size() && src[after] == L'\r' && src[after + 1] == L'\n') {
                    after += 2;
                }
                else if (after < src.size() && src[after] == L'\n') {
                    after += 1;
                }
            }



            if (keep) {
                // If line-scoped, trim ONE inner leading + ONE inner trailing newline
                if (onlyWsBefore) {
                    if (!inner.empty()) {
                        if (inner.size() >= 2 && inner[0] == L'\r' && inner[1] == L'\n') inner.erase(0, 2);
                        else if (!inner.empty() && inner[0] == L'\n') inner.erase(0, 1);
                    }
                    if (!inner.empty()) {
                        size_t n = inner.size();
                        if (n >= 2 && inner[n - 2] == L'\r' && inner[n - 1] == L'\n') inner.erase(n - 2);
                        else if (n >= 1 && inner[n - 1] == L'\n') inner.pop_back();
                    }
                }
                out.append(inner);
            }
            // else: skip block entirely (+ boundary newline already swallowed if line-scoped)

            pos = after;
        }
        return out;
    }

    // Replace wildcards (case-sensitive) with computed values or user-provided fields
    static std::wstring ReplaceTokens(const std::wstring& src, const std::wstring& launch, const std::wstring& host,
        const std::wstring& ltime, const std::wstring& htime, const std::wstring& afktime) {
        std::wstring out;
        out.reserve(src.size());
        for (size_t i = 0; i < src.size();) {
            if (src[i] == L'{') {
                // check each token; note tokens include braces
                if (i + 8 <= src.size() && src.compare(i, 8, L"{launch}") == 0) {
                    out += launch;
                    i += 8;
                    continue;
                }
                if (i + 6 <= src.size() && src.compare(i, 6, L"{host}") == 0) {
                    out += host;
                    i += 6;
                    continue;
                }
                if (i + 7 <= src.size() && src.compare(i, 7, L"{ltime}") == 0) {
                    out += ltime;
                    i += 7;
                    continue;
                }
                if (i + 7 <= src.size() && src.compare(i, 7, L"{htime}") == 0) {
                    out += htime;
                    i += 7;
                    continue;
                }
                if (i + 9 <= src.size() && src.compare(i, 9, L"{afktime}") == 0) {
                    out += afktime;
                    i += 9;
                    continue;
                }
            }
            out.push_back(src[i]);
            i++;
        }
        return out;
    }

    // Parse a DC-coded string into lines of segments with color and icons
    static std::vector<std::vector<TestSegment>> ParseDCString(const std::wstring& s) {
        InitColorMap();
        std::vector<std::vector<TestSegment>> lines;
        std::vector<TestSegment> curr;
        Gdiplus::Color currentColor = g_testColorMap.count(L'W') ? g_testColorMap[L'W'] : Gdiplus::Color(255, 255, 255, 255);
        std::vector<Gdiplus::Color> stack;
        size_t i = 0;
        while (i < s.size()) {
            wchar_t ch = s[i];
            if (ch == 0x0011) { // DC1: color control
                if (i + 1 < s.size()) {
                    wchar_t nxt = s[i + 1];
                    if (nxt == L'!') {
                        // pop color
                        if (!stack.empty()) {
                            currentColor = stack.back();
                            stack.pop_back();
                        }
                        else {
                            currentColor = g_testColorMap[L'W'];
                        }
                        i += 2;
                        continue;
                    }
                    auto it = g_testColorMap.find(nxt);
                    if (it != g_testColorMap.end()) {
                        stack.push_back(currentColor);
                        currentColor = it->second;
                        i += 2;
                        continue;
                    }
                }
                // unknown DC1, treat as plain
                i++;
                continue;
            }
            else if (ch == 0x0013) { // DC3: icon start
                size_t end = s.find(0x0013, i + 1);
                if (end != std::wstring::npos) {
                    std::wstring key = s.substr(i + 1, end - (i + 1));
                    TestSegment seg{};
                    seg.isIcon = true;
                    seg.iconKey = key;
                    seg.color = currentColor;
                    curr.push_back(seg);
                    i = end + 1;
                    continue;
                }
                i++;
                continue;
            }
            else if (ch == L'\n') {
                lines.push_back(curr);
                curr.clear();
                i++;
                continue;
            }
            else {
                // accumulate characters until next control or newline
                size_t j = i;
                std::wstring acc;
                while (j < s.size()) {
                    wchar_t c2 = s[j];
                    if (c2 == 0x0011 || c2 == 0x0013 || c2 == L'\n') break;
                    acc.push_back(c2);
                    j++;
                }
                if (!acc.empty()) {
                    TestSegment seg{};
                    seg.isIcon = false;
                    seg.text = acc;
                    seg.color = currentColor;
                    curr.push_back(seg);
                }
                i = j;
                continue;
            }
        }
        lines.push_back(curr);
        return lines;
    }

    // Compute derived time strings given user fields
    static void ComputeDerivedTimes(std::wstring& outLTime, std::wstring& outHTime, std::wstring& outAfkTime) {
        // parse launch and host times (HH:MM)
        auto parseHM = [](const std::wstring& t) -> int {
            int hh = 0, mm = 0;
            size_t colon = t.find(L':');
            try {
                if (colon != std::wstring::npos) {
                    if (colon > 0) hh = std::stoi(t.substr(0, colon));
                    if (colon + 1 < t.size()) mm = std::stoi(t.substr(colon + 1));
                }
                else if (t.size() >= 2) {
                    hh = std::stoi(t.substr(0, 2));
                    if (t.size() >= 4) mm = std::stoi(t.substr(2, 2));
                }
            }
            catch (...) {
                hh = 0; mm = 0;
            }
            return hh * 60 + mm;
            };
        int launchMin = parseHM(g_launch);
        int hostMin = parseHM(g_host);
        // current time (minutes, seconds)
        SYSTEMTIME st; GetLocalTime(&st);
        int nowMin = st.wHour * 60 + st.wMinute;
        int nowSecTotal = nowMin * 60 + st.wSecond;
        // derived: ltime = max(0, launch - now)
        int launchSecTotal = launchMin * 60;
        int diffL = launchSecTotal - nowSecTotal;
        if (diffL < 0) diffL = 0;
        int lMin = diffL / 60;
        int lSec = diffL % 60;
        // htime = now - host
        int hostSecTotal = hostMin * 60;
        int diffH = nowSecTotal - hostSecTotal;
        if (diffH < 0) diffH = 0;
        int hMin = diffH / 60;
        int hSec = diffH % 60;
        // afktime: time since g_afkStartTick (if AFK is active - manual or auto)
        int aMin = 0, aSec = 0;
        if (Lobby_IsAfkCurrently()) {
            if (!g_afkStartTickInit) {
                g_afkStartTickInit = true;
                g_afkStartTick = GetTickCount();
            }
            DWORD now = GetTickCount();
            DWORD diff = (now >= g_afkStartTick) ? (now - g_afkStartTick) : 0;
            DWORD secs = diff / 1000;
            aMin = (int)(secs / 60);
            aSec = (int)(secs % 60);
        }
        else {
            g_afkStartTickInit = false;
        }
        auto fmt = [](int m, int s) -> std::wstring {
            std::wstring res;
            res += std::to_wstring(m);
            res += L"m ";
            res += std::to_wstring(s);
            res += L"s";
            return res;
            };
        outLTime = fmt(lMin, lSec);
        outHTime = fmt(hMin, hSec);
        outAfkTime = fmt(aMin, aSec);
    }

    // Update the parsed lines if enough time has elapsed
    static void UpdateTestPreview() {
        // Test mode: always refresh at a hard 1s cadence (do not mirror the Live interval).
        // This keeps the Live interval free for hosting without needing to adjust it for testing.
        int intervalSec = 1;
        // (AFK interval is intentionally ignored in Test mode.)
        if (intervalSec < 1) intervalSec = 1;

        DWORD now = GetTickCount();
        DWORD elapsed = now - g_lastTestUpdate;
        DWORD intervalMs = (DWORD)intervalSec * 1000;
        if (elapsed < intervalMs) {
            return;
        }
        g_lastTestUpdate = now;

        // Read the assigned lobby macro file
        std::wstring filePath = GetLobbyMacroFilePath();
        std::wstring raw = ReadTextFile(filePath);
        if (raw.empty()) {
            g_testLines.clear();
            return;
        }
        // Compute derived values
        std::wstring ltime, htime, afktime;
        ComputeDerivedTimes(ltime, htime, afktime);
        bool isAfk = g_forceAfkOn;

        // Apply AFK/Here conditionals
        std::wstring cond = ApplyConditionals(raw, isAfk);
        // Replace tokens
        std::wstring replaced = ReplaceTokens(cond, g_launch, g_host, ltime, htime, afktime);
        // Convert placeholders ($, £) to DC codes
        std::wstring dc = ConvertPlaceholders(ExpandTabsForExport(replaced, 12));
        // Parse into segments
        g_testLines = ParseDCString(dc);
    }

    // Get (load if needed) icon image by key
    static Gdiplus::Image* GetIcon(const std::wstring& key) {
        if (key.empty()) return nullptr;
        // Load mapping if not loaded
        if (!g_testIconsLoaded) {
            LoadTestIconDatabase();
        }
        // Check cache
        auto itIcon = g_testIcons.find(key);
        if (itIcon != g_testIcons.end()) return itIcon->second;
        // Find path
        auto itPath = g_testIconPaths.find(key);
        if (itPath == g_testIconPaths.end()) return nullptr;
        const std::wstring& path = itPath->second;
        Gdiplus::Image* img = new Gdiplus::Image(path.c_str());
        if (!img || img->GetLastStatus() != Gdiplus::Ok) {
            if (img) delete img;
            img = nullptr;
        }
        g_testIcons[key] = img;
        return img;
    }

} // end unnamed namespace

// Draw the test preview at the specified rectangle. Called only when g_testOn is true.

static void DrawTestPreview(Graphics& g, const Gdiplus::Rect& rc) {
    // Update parsed lines if needed (keeps parity with existing pipeline)
    UpdateTestPreview();

    // Ensure D2D/DWrite objects
    if (FAILED(EnsureD2D())) {
        // Fallback: do nothing if D2D init failed (keeps app alive)
        return;
    }

    // Bind to the underlying HDC for this GDI+ Graphics object
    HDC hdc = g.GetHDC();
    RECT r{ rc.X, rc.Y, rc.X + rc.Width, rc.Y + rc.Height };
    if (g_dcTarget) {
        g_dcTarget->BindDC(hdc, &r);
        g_dcTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        g_dcTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);

        // Force GDI classic rendering metrics
        IDWriteRenderingParams* rp = nullptr;
        IDWriteRenderingParams* rpClassic = nullptr;
        if (SUCCEEDED(g_dwFactory->CreateRenderingParams(&rp))) {
            g_dwFactory->CreateCustomRenderingParams(
                rp->GetGamma(), rp->GetEnhancedContrast(), rp->GetClearTypeLevel(),
                rp->GetPixelGeometry(), DWRITE_RENDERING_MODE_GDI_CLASSIC, &rpClassic);
        }
        if (rpClassic) g_dcTarget->SetTextRenderingParams(rpClassic);
        if (rp) rp->Release();
        if (rpClassic) rpClassic->Release();

        g_dcTarget->BeginDraw();
        g_dcTarget->SetTransform(D2D1::Matrix3x2F::Identity());

        // Precompute baseline line height
        const float lineHeight = DW_LineHeight();
        const float yMax = (float)(rc.Y + rc.Height);
        const float xStart = (float)rc.X;
        const float xMax = (float)(rc.X + rc.Width);

        // We'll draw icons AFTER text with GDI+, so record them here.
        struct IconDraw { Gdiplus::Image* img; float x, y, w, h; };
        std::vector<IconDraw> iconQueue;
        iconQueue.reserve(64);

        // Loop lines
        float y = (float)rc.Y;
        for (size_t li = 0; li < g_testLines.size(); ++li) {
            if (y + lineHeight > yMax) break;
            float x = xStart;

            const auto& line = g_testLines[li];
            for (size_t si = 0; si < line.size(); ++si) {
                const TestSegment& seg = line[si];
                if (seg.isIcon) {
                    Gdiplus::Image* img = GetIcon(seg.iconKey);
                    if (img) {
                        float ih = (float)img->GetHeight();
                        float iw = (float)img->GetWidth();
                        float scale = lineHeight / (ih > 0 ? ih : 1.0f);
                        float dw = iw * scale;

                        // wrap
                        if (x + dw > xMax) {
                            y += (lineHeight + 2.0f);
                            if (y + lineHeight > yMax) goto EndDraw;
                            x = xStart;
                        }

                        // record to draw later (post-ReleaseHDC)
                        iconQueue.push_back({ img, floorf(x + 0.5f), floorf(y + 0.5f), floorf(dw + 0.5f), floorf(lineHeight + 0.5f) });
                        x = floorf(x + dw + 0.5f); // integer advance
                    }
                    else {
                        // Fallback to text "[key]"
                        std::wstring fb = L"[" + seg.iconKey + L"]";
                        IDWriteTextLayout* tl = nullptr;
                        CreateGdiClassicLayout(fb.c_str(), (UINT32)fb.size(), &tl);
                        if (!tl) continue;
                        D2D1_COLOR_F c = D2D1::ColorF(seg.color.GetR() / 255.0f, seg.color.GetG() / 255.0f, seg.color.GetB() / 255.0f, seg.color.GetA() / 255.0f);
                        ID2D1SolidColorBrush* br = nullptr; g_dcTarget->CreateSolidColorBrush(c, &br);

                        DWRITE_TEXT_METRICS m{}; tl->GetMetrics(&m);
                        float w = m.widthIncludingTrailingWhitespace;
                        if (x + w > xMax) {
                            y += (lineHeight + 2.0f);
                            if (y + lineHeight > yMax) { tl->Release(); if (br) br->Release(); goto EndDraw; }
                            x = xStart;
                        }
                        g_dcTarget->DrawTextW(fb.c_str(), (UINT32)fb.size(), g_dwFormat,
                            D2D1::RectF(floorf(x + 0.5f), floorf(y + 0.5f), xMax, floorf(y + lineHeight + 0.5f)),
                            br, D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_GDI_CLASSIC);
                        x = floorf(x + w + 0.5f);
                        if (br) br->Release();
                        tl->Release();
                    }
                }
                else {
                    const std::wstring& txt = seg.text;
                    if (txt.empty()) continue;

                    IDWriteTextLayout* tl = nullptr;
                    CreateGdiClassicLayout(txt.c_str(), (UINT32)txt.size(), &tl);
                    if (!tl) continue;
                    DWRITE_TEXT_METRICS m{}; tl->GetMetrics(&m);
                    float w = m.widthIncludingTrailingWhitespace;

                    // wrap
                    if (x + w > xMax) {
                        y += (lineHeight + 2.0f);
                        if (y + lineHeight > yMax) { tl->Release(); goto EndDraw; }
                        x = xStart;
                    }

                    D2D1_COLOR_F c = D2D1::ColorF(seg.color.GetR() / 255.0f, seg.color.GetG() / 255.0f, seg.color.GetB() / 255.0f, seg.color.GetA() / 255.0f);
                    ID2D1SolidColorBrush* br = nullptr; g_dcTarget->CreateSolidColorBrush(c, &br);

                    g_dcTarget->DrawTextW(txt.c_str(), (UINT32)txt.size(), g_dwFormat,
                        D2D1::RectF(floorf(x + 0.5f), floorf(y + 0.5f), xMax, floorf(y + lineHeight + 0.5f)),
                        br, D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_GDI_CLASSIC);

                    x = floorf(x + w + 0.5f);
                    if (br) br->Release();
                    tl->Release();
                }
            }
            y += (lineHeight + 2.0f);
        }

    EndDraw:
        g_dcTarget->EndDraw();
    }
    // Release HDC so we can use GDI+ again for icons
    g.ReleaseHDC(hdc);

    // Draw queued icons with GDI+ over the same surface
    // (text was already drawn; icons overlay neatly)
    struct IconDraw { Gdiplus::Image* img; float x, y, w, h; };
    // We stashed iconQueue in the above scope; to preserve it across ReleaseHDC,
    // we recompute here by walking the same data, but only collecting icons.
    // To avoid duplication, we recompute positions in a lightweight pass.
    // (keeps the function self-contained)
    {
        const float lineHeight = DW_LineHeight();
        const float yMax = (float)(rc.Y + rc.Height);
        const float xStart = (float)rc.X;
        const float xMax = (float)(rc.X + rc.Width);
        float y = (float)rc.Y;
        for (size_t li = 0; li < g_testLines.size(); ++li) {
            if (y + lineHeight > yMax) break;
            float x = xStart;
            const auto& line = g_testLines[li];
            for (size_t si = 0; si < line.size(); ++si) {
                const TestSegment& seg = line[si];
                if (seg.isIcon) {
                    Gdiplus::Image* img = GetIcon(seg.iconKey);
                    if (img) {
                        float ih = (float)img->GetHeight();
                        float iw = (float)img->GetWidth();
                        float scale = lineHeight / (ih > 0 ? ih : 1.0f);
                        float dw = iw * scale;
                        if (x + dw > xMax) { y += (lineHeight + 2.0f); if (y + lineHeight > yMax) break; x = xStart; }
                        // draw
                        g.DrawImage(img, (Gdiplus::REAL)floorf(x + 0.5f), (Gdiplus::REAL)floorf(y + 0.5f),
                            (Gdiplus::REAL)floorf(dw + 0.5f), (Gdiplus::REAL)floorf(lineHeight + 0.5f));
                        x = floorf(x + dw + 0.5f);
                    }
                    else {
                        // Fallback "[key]" is already drawn by D2D path above, so just measure advance
                        // Use DWrite measure to keep parity
                        std::wstring fb = L"[" + seg.iconKey + L"]";
                        IDWriteTextLayout* tl = nullptr;
                        CreateGdiClassicLayout(fb.c_str(), (UINT32)fb.size(), &tl);
                        if (tl) {
                            DWRITE_TEXT_METRICS m{}; tl->GetMetrics(&m);
                            x = floorf(x + m.widthIncludingTrailingWhitespace + 0.5f);
                            tl->Release();
                        }
                    }
                }
                else {
                    // advance by measured width (to land icons correctly)
                    const std::wstring& txt = seg.text;
                    if (txt.empty()) continue;
                    IDWriteTextLayout* tl = nullptr;
                    CreateGdiClassicLayout(txt.c_str(), (UINT32)txt.size(), &tl);
                    if (tl) {
                        DWRITE_TEXT_METRICS m{}; tl->GetMetrics(&m);
                        float w = m.widthIncludingTrailingWhitespace;
                        if (x + w > xMax) { y += (lineHeight + 2.0f); if (y + lineHeight > yMax) break; x = xStart; }
                        x = floorf(x + w + 0.5f);
                        tl->Release();
                    }
                }
            }
            y += (lineHeight + 2.0f);
        }
    }
}



// Render
void DrawLobbyTab(Graphics& g)
{
    static bool s_hotkeyMirrorInit = false;

    if (!g_lobbySettingsLoaded) { Lobby_LoadSettings(); g_lobbySettingsLoaded = true; }

    SolidBrush panel1(Color(255, 10, 18, 24));
    SolidBrush panel2(Color(200, 5, 25, 30));
    Pen panelOutline(Color(100, 0, 120, 150));

    Rect topPanel(kTopX, kTopY, kTopW, kTopH);
    Rect bottomPanel(kBotX, kBotY, kBotW, kBotH);

    g.FillRectangle(&panel1, topPanel);
    g.FillRectangle(&panel2, bottomPanel);

    if (Image* lobbyBg = LoadPNGFromResource(L"LOBBY_BG", L"PNG")) { g.DrawImage(lobbyBg, topPanel); delete lobbyBg; }

    g.DrawRectangle(&panelOutline, topPanel);
    g.DrawRectangle(&panelOutline, bottomPanel);

    ComputeRects();

    // Test/ForceAFK toggles + timer
    DrawToggleOrange(g, rForceBtn, L"ForceAFK", g_forceAfkOn);
    DrawToggle(g, rTestBtn, L"Test", g_testOn);
    DWORD ms = 0; if (g_testOn) { DWORD now = GetTickCount(); ms = (now >= g_testStart) ? (now - g_testStart) : 0; }
    unsigned cs = (ms / 10) % 100, s = (ms / 1000) % 60, m = (ms / 60000) % 60;
    wchar_t tbuf[32]; swprintf_s(tbuf, L"%02u:%02u:%02u", m, s, cs);
    // Timer box
    Pen borderPen(Color(140, 160, 160, 160));
    SolidBrush boxBrush(Color(100, 0, 0, 0));
    SolidBrush textBrush(Color(255, 220, 230, 225));
    FontFamily ff(L"Trebuchet MS"); Font f(&ff, 11, FontStyleBold, UnitPixel);
    Rect tr(rTestTimer.left, rTestTimer.top, rTestTimer.right - rTestTimer.left, rTestTimer.bottom - rTestTimer.top);
    g.FillRectangle(&boxBrush, tr); g.DrawRectangle(&borderPen, tr);
    StringFormat sfTi; sfTi.SetAlignment(StringAlignmentCenter); sfTi.SetLineAlignment(StringAlignmentCenter);
    RectF trf((REAL)tr.X, (REAL)tr.Y, (REAL)tr.Width, (REAL)tr.Height);
    g.DrawString(tbuf, -1, &f, trf, &sfTi, &textBrush);


    // Inputs
    std::wstring sInterval = (g_focus == 1) ? g_interval_str : std::to_wstring(clampi(g_interval, 1, 60));
    std::wstring sAfk = (g_focus == 2) ? g_afk_str : (g_afk_str.empty() ? std::wstring(L"") : std::to_wstring(clampi(g_afk, 1, 60)));
    std::wstring sAfkTO = (g_focus == 5) ? g_afkTimeout_str : std::to_wstring(clampi(g_afkTimeout, 1, 999));
    std::wstring sLaunch = (g_focus == 3) ? g_launch_str : (g_launch.empty() ? L"00:00" : g_launch);
    std::wstring sHost = (g_focus == 4) ? g_host_str : (g_host.empty() ? L"00:00" : g_host);

    DrawLabelAndInput(g, L"Int", rIntervalLabel, rIntervalInput, sInterval, g_focus == 1);
    DrawLabelAndInput(g, L"AFK Int", rAfkLabel, rAfkInput, sAfk, g_focus == 2);
    DrawLabelAndInput(g, L"AFK", rAfkTimeoutLabel, rAfkTimeoutInput, sAfkTO, g_focus == 5);
    DrawLabelAndInput(g, L"{launch}", rLaunchLabel, rLaunchInput, sLaunch, g_focus == 3);
    DrawLabelAndInput(g, L"{host}", rHostLabel, rHostInput, sHost, g_focus == 4);
    // Info-only mini labels      // Create centered-shrunk versions of the mini-label rects
    RECT _lt = rLTimeLabel, _ht = rHTimeLabel, _at = rAfkTimeLabel;
    InflateRect(&_lt, -kMiniShrink, -kMiniShrink);
    InflateRect(&_ht, -kMiniShrink, -kMiniShrink);
    InflateRect(&_at, -kMiniShrink, -kMiniShrink);

    DrawArrowLeft(g, rLTimeArrow);
    DrawMiniLabel(g, _lt, L"{ltime}");

    DrawArrowLeft(g, rHTimeArrow);
    DrawMiniLabel(g, _ht, L"{htime}");

    DrawMiniLabel(g, _at, L"{afktime}");

    // Long stacked labels under {host}
    DrawLongLabel(g, rAfkOnlyLong, L"{afk[ only when afk ]afk}");
    DrawLongLabel(g, rHereOnlyLong, L"{here[ only when here ]here}");

    // Lobby hotkey assignment row (right column)
    DrawMiniLabel(g, rLobbyHK_Label, L"Lobby");
    {
        std::wstring disp = waitingForLobbyHK ? L"Press key" : (lobbyKey ? GetKeyName(lobbyKey) : L"NONE");
        DrawKeyBox(g, rLobbyHK_Key, disp);
        DrawXSmall(g, rLobbyHK_Clear);
    }


    // Right-side info kiosk drawer
    DrawLobbyInfo(g, bottomPanel);

    // Draw test preview inside top panel when Test is active
    if (g_testOn) {
        // Compute a safe inner rectangle within the top panel for preview rendering.
        // We leave a small margin so text does not overlap the panel borders or header strip.
        const int marginX = 8;
        const int marginYTop = 6;
        const int marginYBottom = 8;
        int px = kTopX + marginX;
        int py = kTopY + marginYTop;
        int pw = kTopW - marginX * 2;
        int ph = kTopH - marginYTop - marginYBottom + 26; // +one extra line for preview (no layout shift)
        Rect previewRect(px, py, pw, ph);
        {
            // Render the preview once into an offscreen bitmap using its *original* dimensions,
            // then draw that bitmap stretched horizontally by a fixed factor from the same left edge.
            const int offW = previewRect.Width;
            const int offH = previewRect.Height;
            Gdiplus::Bitmap offbmp(offW, offH, PixelFormat32bppARGB);
            Gdiplus::Graphics gOff(&offbmp);
            // Draw with origin at (0,0) in the offscreen buffer
            Gdiplus::Rect offRC(0, 0, offW, offH);
            DrawTestPreview(gOff, offRC);
            // Destination rect stretched horizontally, pinned to the same left edge (previewRect.X)
            int stretchedW = (int)(offW * g_testPreviewStretchX);
            if (stretchedW < 1) stretchedW = 1;
            Gdiplus::Rect dest(previewRect.X, previewRect.Y, stretchedW, previewRect.Height);
            // Clip to the top panel area to avoid bleeding over the right border
            Gdiplus::Region prevClip;
            g.GetClip(&prevClip);
            g.SetClip(topPanel);
            g.DrawImage(&offbmp, dest, 0, 0, offW, offH, Gdiplus::UnitPixel);
            g.SetClip(&prevClip, Gdiplus::CombineModeReplace);
        }
    }
}




// ======= Live Lobby paste API (for Studdy.cpp) =======
extern "C" bool Studdy_IsAutoAfkActive();
extern "C" DWORD Studdy_GetAutoAfkStartTick();
// Return the base (non-AFK) paste interval, in seconds (>=1).
extern "C" int Lobby_GetIntervalSeconds()
{
    int v = g_interval;
    if (v < 1) v = 1;
    return v;
}

// Return the AFK-specific paste interval if specified, otherwise 0 to mean "inherit base interval".
extern "C" int Lobby_GetAfkIntervalSeconds()
{
    if (g_afk_str.empty()) return 0;
    try {
        int v = std::stoi(g_afk_str);
        return (v < 1) ? 1 : v;
    }
    catch (...) {
        return 0;
    }
}

extern "C" int Lobby_GetAfkTimeoutSeconds()
{
    int v = g_afkTimeout;
    if (v < 1) v = 1;
    return v;
}


// Whether the Lobby is currently in forced AFK mode.
extern "C" bool Lobby_IsAfkCurrently()
{
    return g_forceAfkOn || Studdy_IsAutoAfkActive();
}

// Build one parsed DC string using the exact same pipeline as the Test preview.
// Applies {launch}/{host}/{ltime}/{htime}/{afktime} and [$]/[£] conversions.
// Returns true on success and fills outDC; false if no file/empty.
extern "C" bool Lobby_GetParsedOnce(std::wstring& outDC)
{
    outDC.clear();

    // Read assigned lobby macro file
    std::wstring filePath = GetLobbyMacroFilePath();
    std::wstring raw = ReadTextFile(filePath);
    if (raw.empty()) {
        return false;
    }

    // Compute derived values
    std::wstring ltime, htime, afktime;
    ComputeDerivedTimes(ltime, htime, afktime);

    // Apply AFK/Here conditionals using current AFK state
    const bool isAfk = Lobby_IsAfkForLive();
    std::wstring cond = ApplyConditionals(raw, isAfk);

    // Replace tokens
    std::wstring replaced = ReplaceTokens(cond, g_launch, g_host, ltime, htime, afktime);

    // Convert $/£ placeholders to DC control codes
    outDC = ConvertPlaceholders(replaced);
    return true;
}


extern "C" bool Lobby_IsAfkForTest() { return g_forceAfkOn; }
extern "C" bool Lobby_IsAfkForLive() { return Studdy_IsAutoAfkActive(); }