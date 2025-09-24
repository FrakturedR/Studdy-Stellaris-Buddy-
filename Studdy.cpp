// Studdy.cpp — Windows OCR (clean STA, fully qualified namespaces, text-only clipboard)
//
// - Uses Windows.Media.Ocr via C++/WinRT (no Tesseract).
// - Snip → OCR → puts CF_UNICODETEXT on clipboard if non-empty; otherwise leaves clipboard unchanged.
// - OCR runs on a dedicated STA thread using RoInitialize/Uninitialize to avoid apartment asserts.
//
// Build requirements:
//   * C++/WinRT headers (VS 2019/2022 w/ Windows 10+ SDK)
//   * Link: WindowsApp.lib and runtimeobject.lib (pragmas below)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
extern HWND g_hwnd;
#define _RICHEDIT_VER 0x0500
#include <Richedit.h>
#ifndef EM_SETBKGNDCOLOR
#define EM_SETBKGNDCOLOR 0x0435
#endif

#include <gdiplus.h>
#include <shlwapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#ifndef _countof
#define _countof(arr) (sizeof(arr)/sizeof(arr[0]))
#endif
#include <string>
#include <vector>
#include <unordered_map>
#include <filesystem>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>

// WinRT / Windows OCR
#ifndef NDEBUG
#define NDEBUG
#endif
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Storage.Streams.h>
#include <roapi.h>  // RoInitialize / RoUninitialize

#include "resource.h"
#include "FormatTab.h"
#include "LobbyTab.h"
#include "unzip.h"

#ifndef WM_APP_SMART_FORMAT
#define WM_APP_SMART_FORMAT (WM_APP + 42)
#endif
static void Smart_ResetState();


#ifndef DC3_CTRL
#define DC3_CTRL ((wchar_t)0x0013)
#endif
#ifndef TEAR_SENTINEL
#define TEAR_SENTINEL ((wchar_t)0x29EA) /* ⧪ */
#endif

extern int currentTab;
void UpdateOverlayImage();

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "WindowsApp.lib")
#pragma comment(lib, "runtimeobject.lib")



// -----------------------------------------------------------------------------
// Boot-time clipboard seeding
// If the clipboard lacks plain text (CF_UNICODETEXT), set a friendly message.
// -----------------------------------------------------------------------------
static void Studdy_SeedClipboardIfNoText() {
	// If there is already plain text, do nothing.
	if (IsClipboardFormatAvailable(CF_UNICODETEXT)) return;

	// Put our message on the clipboard as Unicode text.
	const wchar_t* kMsg = L"Thankyou for downloading Studdy <3";
	for (int attempt = 0; attempt < 50; ++attempt) {
		if (OpenClipboard(nullptr)) {
			EmptyClipboard();
			const size_t bytes = (wcslen(kMsg) + 1) * sizeof(wchar_t);
			if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
				if (void* p = GlobalLock(h)) {
					memcpy(p, kMsg, bytes);
					GlobalUnlock(h);
					SetClipboardData(CF_UNICODETEXT, h);
					CloseClipboard();
					break; // success
				}
				GlobalFree(h);
			}
			CloseClipboard();
			break; // couldn't allocate; bail gracefully
		}
		Sleep(2); // clipboard busy; retry briefly
	}
}

using namespace Gdiplus;
using namespace std;
using winrt::com_ptr;

// Namespace aliases to avoid "Windows" ambiguity with roapi.h
namespace wgl = winrt::Windows::Globalization;
namespace woc = winrt::Windows::Media::Ocr;
namespace wgi = winrt::Windows::Graphics::Imaging;
namespace wfs = winrt::Windows::Storage::Streams;

// ---- Forward decls that exist elsewhere in the project ----
void FormatTab_HandleChar(WPARAM wParam);
void FormatTab_HandleKeyDown(WPARAM wParam);
void FormatTab_HandleMouse(UINT msg, WPARAM wParam, LPARAM lParam);
void FormatTab_HandleFocus(UINT msg, WPARAM wParam, LPARAM lParam);
void CreateFormatTabEditBox(HWND parent);
void CreateFormatTabEditOverlay(HWND parent);
void SetTextboxOverlayVisible(bool visible);
void SetTextboxOverlayHotkeyVisible(bool visible);
void BringOverlayTextboxToFront();
void UpdateTextboxOverlayPosition(HWND parent);
void DrawFormatTab(Graphics& g);

void LobbyTab_HandleChar(WPARAM wParam);
void LobbyTab_HandleKeyDown(WPARAM wParam);
void LobbyTab_HandleMouse(UINT msg, WPARAM wParam, LPARAM lParam);
void LobbyTab_HandleFocus(UINT msg, WPARAM wParam, LPARAM lParam);

void CreateLobbyTabEditBox(HWND parent);
void CreateLobbyTabEditOverlay(HWND parent);
void SetLobbyTextboxOverlayVisible(bool visible);
void SetLobbyTextboxOverlayHotkeyVisible(bool visible);
void BringLobbyOverlayTextboxToFront();
void UpdateLobbyTextboxOverlayPosition(HWND parent);
void DrawLobbyTab(Graphics& g);
void Lobby_LoadSettings();

// Initialize Start button state (moved to WinMain)
void Lobby_SaveSettings();
bool Lobby_IsEditing();


// ===== Right-side folding info kiosk (Main tab) =====
struct MainInfoSection {
	std::wstring title;
	std::vector<std::wstring> lines;
	Gdiplus::Rect headerRect{};
	Gdiplus::Rect bodyRect{};
	bool open = false;
};
static std::vector<MainInfoSection> g_mainInfo;
static bool g_mainInfoInit = false;
static int  g_mainInfoOpenIndex = 0; // only one open at a time

// ---- Scroll state for Main tab Info Kiosk ----
static int g_mainInfoScrollY = 0;
static int g_mainInfoContentH = 0;
static Gdiplus::Rect g_mainInfoBoxRect{};
static RECT g_mainInfoBoxRECT{};
static RECT g_mainInfoScrollTrack = { 0,0,0,0 };
static RECT g_mainInfoScrollThumb = { 0,0,0,0 };
static bool g_mainInfoDragging = false;
static int  g_mainInfoDragStartY = 0;
static int  g_mainInfoScrollAtDragStart = 0;
static inline int MainInfo_ViewH() { return g_mainInfoBoxRect.Height; }
static inline int MainInfo_MaxScroll() { int mx = g_mainInfoContentH - MainInfo_ViewH(); return mx > 0 ? mx : 0; }
static inline void MainInfo_ClampScroll() { if (g_mainInfoScrollY < 0) g_mainInfoScrollY = 0; int mx = MainInfo_MaxScroll(); if (g_mainInfoScrollY > mx) g_mainInfoScrollY = mx; }

static void EnsureMainInfoSections() {
	if (g_mainInfoInit) return;
	g_mainInfo.clear();

	MainInfoSection intro; intro.title = L"Welcome";
	intro.lines = {
		L"• Studdy is a quality-of-life overlay for Stellaris.",
		L"• Minimizing specific inconveniences relating to multiplayer and the UI while remaining non invasive.     (not a Mod).",
		L"• Easy Text manipulation.  (Color and Icon use).",
		L"• Enables Copying of in game chat and text.               (Easy Link Copy).",
		L"• Macro support to help with hosting games.",
		L"• Hotjoin Disable feature.",
		L"The intention is to provide a slightly cleaner experience in a subtle but useful way when playing online."
	};


	MainInfoSection sStart; sStart.title = L"Start Game";
	sStart.lines = {
		L"• Launch Stellaris from here — with or without the launcher.",
		L"• If not auto‑found, click the magnifier next to Start to pick Stellaris.exe.",
		L"• Toggle [L] to use the Paradox launcher; off skips it."
	};
	MainInfoSection sMod; sMod.title = L"Modifier";
	sMod.lines = {
		L"• Sets an optional modifier key that must be held for hotkeys.",
		L"• Set to NONE to allow hotkeys without any modifier.",
		L"Tip: Pick something you never press in Stellaris by accident."
	};

	MainInfoSection sShow; sShow.title = L"Show / Hide";
	sShow.lines = {
		L"• Toggle Studdy's overlay window visibility.",
		L"• Studdy will always remain on top when shown."
	};

	MainInfoSection sCopy; sCopy.title = L"Copy";
	sCopy.lines = {
		L"• Visual capture and read extraction. Drag a box, Studdy reads text,",
		L"and places it in your clipboard as plain Unicode.",
		L"• Results become unstable with smaller text, (Recommended UI Scale 1.4 or Higher)",
		L"• Works anywhere on your desktop — not just the app."
	};


	MainInfoSection sSmart; sSmart.title = L"Smart Input";
	sSmart.lines = {
		L"• A floating text input widget with on‑board Color and Icon buttons for convenience.",
		L"• Targets output to whatever active window was currently focused when shown.",
		L"      (enter/delete text in advance to ensure focus)",
		L"• Extend via Shift+Enter to write multi‑line messages when needed.",
		L"• Macros and the Lobby live‑paste bypass Smart Input and paste straight to the game,",
		L"so you can keep typing while hotkeys run."
	};

	MainInfoSection sAuto; sAuto.title = L"Auto Reject";
	sAuto.lines = {
		L"• Passively watches for Stellaris' Hotjoin Request popup and closes it immediately.",
		L"• Press \"C\" to enter Calibration mode to position the guide.",
		L"(required before first use)."
	};
	g_mainInfo = { intro, sStart, sMod, sShow, sCopy, sSmart, sAuto };
	g_mainInfoOpenIndex = 0;
	for (size_t i = 0; i < g_mainInfo.size(); ++i) g_mainInfo[i].open = ((int)i == g_mainInfoOpenIndex);
	g_mainInfoInit = true;
}


static void DrawMainInfo(Graphics& g, const Gdiplus::Rect& bottomPanel) {
	const int pad = 12;
	int boxX = bottomPanel.X + bottomPanel.Width / 2 + 10;
	int boxW = (bottomPanel.X + bottomPanel.Width) - pad - boxX;
	int boxY = bottomPanel.Y + pad;
	int boxH = bottomPanel.Height - 2 * pad;

	Gdiplus::Rect box(boxX, boxY, boxW, boxH);
	Pen outline(Color(100, 0, 120, 150));
	g.DrawRectangle(&outline, box);

	// Save viewport
	g_mainInfoBoxRect = box;
	g_mainInfoBoxRECT = { box.X, box.Y, box.X + box.Width, box.Y + box.Height };

	EnsureMainInfoSections();

	const int headerH = 20;
	// Apply scroll offset
	int y = box.Y + 6 - g_mainInfoScrollY;
	Gdiplus::SolidBrush headerBrush(Color(255, 40, 60, 70));
	Gdiplus::SolidBrush headerBrushOpen(Color(255, 55, 95, 115));
	Gdiplus::SolidBrush textBrush(Color(255, 240, 240, 240));
	Gdiplus::Pen headLine(Color(120, 70, 110, 140), 1);

	Gdiplus::FontFamily ff(L"Segoe UI");
	Gdiplus::Font fH(&ff, 13, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
	Gdiplus::Font fB(&ff, 12, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
	Gdiplus::StringFormat bodyFmt; bodyFmt.SetTrimming(Gdiplus::StringTrimmingEllipsisWord);

	// Clip to the viewport
	Region prevClip;
	g.GetClip(&prevClip);
	Region view(box);
	g.SetClip(&view, CombineModeReplace);

	int yStart = y;
	int yEnd = y;

	for (size_t i = 0; i < g_mainInfo.size(); ++i) {
		auto& sec = g_mainInfo[i];
		Gdiplus::Rect hdr(box.X + 1, y, box.Width - 2, headerH);
		sec.headerRect = hdr;
		g.FillRectangle(sec.open ? &headerBrushOpen : &headerBrush, hdr);
		g.DrawRectangle(&headLine, hdr);

		// chevron
		Gdiplus::PointF tri[3];
		int triX = hdr.X + 8; int triY = hdr.Y + headerH / 2 - 4;
		if (sec.open) {
			tri[0] = Gdiplus::PointF((Gdiplus::REAL)triX, (Gdiplus::REAL)(triY + 8));
			tri[1] = Gdiplus::PointF((Gdiplus::REAL)(triX + 8), (Gdiplus::REAL)(triY + 8));
			tri[2] = Gdiplus::PointF((Gdiplus::REAL)(triX + 4), (Gdiplus::REAL)triY);
		}
		else {
			tri[0] = Gdiplus::PointF((Gdiplus::REAL)triX, (Gdiplus::REAL)triY);
			tri[1] = Gdiplus::PointF((Gdiplus::REAL)triX, (Gdiplus::REAL)(triY + 8));
			tri[2] = Gdiplus::PointF((Gdiplus::REAL)(triX + 8), (Gdiplus::REAL)(triY + 4));
		}
		Gdiplus::SolidBrush triBrush(Color(255, 240, 240, 240));
		g.FillPolygon(&triBrush, tri, 3);

		// title
		Gdiplus::RectF rT((Gdiplus::REAL)hdr.X + 20, (Gdiplus::REAL)hdr.Y, (Gdiplus::REAL)hdr.Width - 24, (Gdiplus::REAL)hdr.Height);
		g.DrawString(sec.title.c_str(), -1, &fH, rT, nullptr, &textBrush);

		y += headerH;

		if (sec.open) {
			const int innerW = box.Width - 16;

			// 1) Measure
			int contentH = 0;
			int tmpY = y + 4;
			for (const auto& ln : sec.lines) {
				Gdiplus::RectF layout((Gdiplus::REAL)(box.X + 8),
					(Gdiplus::REAL)tmpY,
					(Gdiplus::REAL)(innerW - 16),
					(Gdiplus::REAL)10000.0f);
				Gdiplus::RectF bounds;
				g.MeasureString(ln.c_str(), -1, &fB, layout, &bodyFmt, &bounds);
				int inc = (int)std::ceil(bounds.Height);
				if (inc < 16) inc = 16;
				tmpY += inc;
				contentH += inc;
			}

			const int bodyH = 4 + contentH + 4;
			Gdiplus::Rect body(box.X + 1, y, box.Width - 2, bodyH);
			sec.bodyRect = body;

			Gdiplus::SolidBrush bodyBrush(Color(255, 20, 30, 35));
			g.FillRectangle(&bodyBrush, body);
			g.DrawRectangle(&headLine, body);

			// 3) Text
			int lineY = y + 4;
			for (const auto& ln : sec.lines) {
				Gdiplus::RectF layout((Gdiplus::REAL)(box.X + 8),
					(Gdiplus::REAL)lineY,
					(Gdiplus::REAL)(innerW - 16),
					(Gdiplus::REAL)10000.0f);
				Gdiplus::RectF bounds;
				g.MeasureString(ln.c_str(), -1, &fB, layout, &bodyFmt, &bounds);
				g.DrawString(ln.c_str(), -1, &fB, layout, &bodyFmt, &textBrush);
				int inc = (int)std::ceil(bounds.Height);
				if (inc < 16) inc = 16;
				lineY += inc;
			}

			y += bodyH + 4;
		}
		else {
			y += 4;
		}

		yEnd = y;
	}

	// Restore clip
	g.SetClip(&prevClip, CombineModeReplace);

	// Compute content height (unscrolled)
	g_mainInfoContentH = (yEnd - yStart);
	if (g_mainInfoContentH < 0) g_mainInfoContentH = 0;
	MainInfo_ClampScroll();

	// Draw scrollbar
	int trackW = 10; // match Lobby width
	RECT track{ box.X + box.Width - trackW - 2, box.Y + 2, box.X + box.Width - 2, box.Y + box.Height - 2 };
	g_mainInfoScrollTrack = track;
	g_mainInfoScrollThumb = { 0,0,0,0 };
	int maxScroll = MainInfo_MaxScroll();
	if (maxScroll > 0) {
		int trackH = track.bottom - track.top;
		double frac = (double)box.Height / (double)g_mainInfoContentH;
		if (frac < 0.12) frac = 0.12;
		int thumbH = (int)std::round(frac * trackH);
		if (thumbH < 22) thumbH = 22; // match Lobby min thumb size
		int movable = trackH - thumbH; if (movable < 1) movable = 1;
		int thumbY = track.top + (int)std::round((double)g_mainInfoScrollY / (double)maxScroll * (double)movable);
		g_mainInfoScrollThumb = { track.left, thumbY, track.right, thumbY + thumbH };

		// visuals
		Gdiplus::SolidBrush tr(Color(100, 20, 40, 20)); // match Lobby: dark teal/blue track
		Gdiplus::SolidBrush th(Color(200, 215, 140, 40)); // match Lobby: amber-ish thumb
		g.FillRectangle(&tr, Gdiplus::Rect(track.left, track.top, track.right - track.left, track.bottom - track.top));
		Gdiplus::Pen trackBorder(Color(120, 70, 110, 140), 1);
		g.DrawRectangle(&trackBorder, Gdiplus::Rect(track.left, track.top, track.right - track.left, track.bottom - track.top));
		g.FillRectangle(&th, Gdiplus::Rect(g_mainInfoScrollThumb.left, g_mainInfoScrollThumb.top, g_mainInfoScrollThumb.right - g_mainInfoScrollThumb.left, g_mainInfoScrollThumb.bottom - g_mainInfoScrollThumb.top));
		Gdiplus::Pen thumbBorder(Color(160, 160, 160, 160), 1);
		g.DrawRectangle(&thumbBorder, Gdiplus::Rect(g_mainInfoScrollThumb.left, g_mainInfoScrollThumb.top, g_mainInfoScrollThumb.right - g_mainInfoScrollThumb.left, g_mainInfoScrollThumb.bottom - g_mainInfoScrollThumb.top));
	}
}


// Click handling for kiosk headers

// Mouse handling for Main Info Kiosk (headers + scrollbar + wheel)
static bool HandleMainInfoMouse(UINT msg, WPARAM wParam, LPARAM lParam) {
	if (currentTab != 0 || !g_mainInfoInit) return false;

	// Wheel uses screen coords in lParam; convert to client before PtInRect
	if (msg == WM_MOUSEWHEEL) {
		POINT spt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		ScreenToClient(g_hwnd, &spt);
		if (PtInRect(&g_mainInfoBoxRECT, spt)) {
			int delta = GET_WHEEL_DELTA_WPARAM(wParam);
			if (delta) {
				g_mainInfoScrollY += (delta > 0) ? -40 : 40;
				MainInfo_ClampScroll();
				UpdateOverlayImage();
				return true;
			}
		}
		return false;
	}

	POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };

	if (msg == WM_MOUSEMOVE) {
		if (g_mainInfoDragging) {
			int trackH = g_mainInfoScrollTrack.bottom - g_mainInfoScrollTrack.top;
			int thumbH = g_mainInfoScrollThumb.bottom - g_mainInfoScrollThumb.top;
			int movable = trackH - thumbH; if (movable < 1) movable = 1;
			int dy = pt.y - g_mainInfoDragStartY;
			int deltaScroll = (int)std::round((double)dy / (double)movable * (double)MainInfo_MaxScroll());
			g_mainInfoScrollY = g_mainInfoScrollAtDragStart + deltaScroll;
			MainInfo_ClampScroll();
			UpdateOverlayImage();
			return true;
		}
		return false;
	}

	if (msg == WM_LBUTTONUP) {
		if (g_mainInfoDragging) { g_mainInfoDragging = false; UpdateOverlayImage(); return true; }
		return false;
	}

	if (msg != WM_LBUTTONDOWN) return false;

	RECT thumb = g_mainInfoScrollThumb;
	if (thumb.bottom > thumb.top && PtInRect(&thumb, pt)) {
		g_mainInfoDragging = true;
		g_mainInfoDragStartY = pt.y;
		g_mainInfoScrollAtDragStart = g_mainInfoScrollY;
		return true;
	}
	if (PtInRect(&g_mainInfoScrollTrack, pt)) {
		int trackH = g_mainInfoScrollTrack.bottom - g_mainInfoScrollTrack.top;
		int thumbH = g_mainInfoScrollThumb.bottom - g_mainInfoScrollThumb.top;
		int clickY = pt.y - g_mainInfoScrollTrack.top - thumbH / 2;
		if (clickY < 0) clickY = 0;
		int movable = trackH - thumbH; if (movable < 1) movable = 1;
		if (clickY > movable) clickY = movable;
		double frac = (double)clickY / (double)movable;
		g_mainInfoScrollY = (int)std::round(frac * (double)MainInfo_MaxScroll());
		MainInfo_ClampScroll();
		UpdateOverlayImage();
		return true;
	}

	// Box not hit? bail
	if (!PtInRect(&g_mainInfoBoxRECT, pt)) return false;

	// Header toggles (headerRect already accounts for scroll)
	for (size_t i = 0; i < g_mainInfo.size(); ++i) {
		const auto& sec = g_mainInfo[i];
		RECT r = { sec.headerRect.X, sec.headerRect.Y, sec.headerRect.X + sec.headerRect.Width, sec.headerRect.Y + sec.headerRect.Height };
		if (PtInRect(&r, pt)) {
			if ((int)i != g_mainInfoOpenIndex) {
				g_mainInfoOpenIndex = (int)i;
				for (size_t k = 0; k < g_mainInfo.size(); ++k) g_mainInfo[k].open = ((int)k == g_mainInfoOpenIndex);
			}
			else {
				g_mainInfo[i].open = !g_mainInfo[i].open;
			}
			// Recompute scroll bounds
			UpdateOverlayImage();
			return true;
		}
	}
	return false;
}

// ---------------------- App state ----------------------
HINSTANCE hInst;
const wchar_t CLASS_NAME[] = L"StuddyOverlay";
int currentTab = 0;


static bool g_isBootPreloading = false;
static void PreloadAllTabs();
RECT tabRects[3] = { {20,10,90,35}, {100,10,180,35}, {190,10,270,35} };
RECT closeButton = { 754, 10, 784, 35 };
RECT hotkeyButton = { 200, 325, 280, 349 };
RECT disableKeyButton = { 295, 325, 321, 349 };

RECT copyKeyButton = { 200, 355, 280, 379 };
RECT disableCopyButton = { 295, 355, 321, 379 };
RECT smartKeyButton = { 200, 385, 280, 409 }; // Smart Input
RECT disableSmartButton = { 295, 385, 321, 409 };

RECT autoRejectKeyButton = { 200, 415, 280, 439 }; // Auto Reject hotkey
RECT disableAutoRejectButton = { 295, 415, 321, 439 };


RECT customAutoRejectButton = { 325, 415, 351, 439 }; // Auto Reject: new "C" button (clickable placeholder)
RECT imgScanKeyButton = { 200, 415, 280, 439 }; // Image Scan hotkey
RECT disableImgScanButton = { 295, 415, 321, 439 };

RECT modifierButton = { 200, 295, 280, 319 };
RECT disableModifierButton = { 295, 295, 321, 319 };

std::wstring iniPath;
bool waitingForKey = false;
int toggleKey = VK_RCONTROL;

bool waitingForCopy = false;
int copyKey = 0;
bool waitingForSmart = false;
int smartKey = 0;
bool waitingForAutoReject = false;
int autoRejectKey = 0;
bool waitingForImageScan = false; // capture mode for Image Scan
int imageScanKey = 0;

int modifierKey = 0;
bool waitingForModifier = false;
int macro1Key = 0, macro2Key = 0, macro3Key = 0;
bool waitingForMacro1 = false, waitingForMacro2 = false, waitingForMacro3 = false;


int lobbyKey = 0;


// Epoch to guard against stale WM_TIMER after start/stop or restarts
static volatile LONG g_lobbyLoopEpoch = 0;
static LONG g_lobbyActiveEpoch = 0;
bool waitingForLobbyHK = false;
HHOOK hMouseHook;
static HWND g_snipWnd = nullptr;
static bool g_snipActive = false;
// --- Hotjoin Template Overlay (movable/resizable green guide) ---
static HWND  g_tplWnd = nullptr;
static bool  g_hotjoinTplActive = false;
// Exact geometry constants derived from Hotjoin_Popup_click_guide2.png
static const int kTplPen = 4; // outline thickness matches PNG
static const double TL_XPCT = 0.107595;
static const double TL_YPCT = 0.077586;
static const double TL_WPCT = 0.107595;
static const double TL_HPCT = 0.071121;
static const double BC_XPCT = 0.259494;
static const double BC_YPCT = 0.868534;
static const double BC_WPCT = 0.487342;
static const double BC_HPCT = 0.112069;

static RECT  g_hotjoinTplRect = { 0,0,0,0 };

// ----- Auto Reject (Hotjoin) loop globals -----
// Tracks whether the auto reject loop is active. When active, a timer periodically scans
// the calibrated region for the Stellaris hotjoin popup. On a positive match, it clicks
// the two required buttons and then waits a short debounce period before scanning again.
static bool g_hotjoinRejectActive = false;
// Epoch counters to invalidate stale WM_TIMER messages when the loop is restarted.
static volatile LONG g_hotjoinRejectLoopEpoch = 0;
static LONG g_hotjoinRejectActiveEpoch = 0;
// Timer handle for the reject loop. Created on start and killed on stop.
static UINT_PTR g_hotjoinRejectTimer = 0;
// Next timestamp (GetTickCount) at which a click is allowed. Used for debouncing.
static DWORD g_hotjoinRejectNextAllowedTick = 0;
// Debounce duration in milliseconds. After a click sequence completes, the next scan
// will not trigger for at least this many milliseconds.
static DWORD g_hotjoinCooldownMs = 900;
// Handle to the small top‑right badge window that indicates the feature is enabled.
static HWND g_hHotjoinBadge = nullptr;
// Reference bitmap of the Stellaris hotjoin request popup. Loaded on demand.
static Gdiplus::Bitmap* g_hotjoinRefBmp = nullptr;
static int   g_tplDragMode = 0; // 0=none,1=move,2=TL,3=TR,4=BR,5=BL
static POINT g_tplDragStart = { 0,0 };
static RECT  g_tplStartRect = { 0,0,0,0 };

static POINT g_snipStart = { 0,0 };
static POINT g_snipEnd = { 0,0 };
static RECT g_prevRect = { 0,0,0,0 };

static Image* g_logo = nullptr;
static HDC g_hLayeredDC = nullptr;
static HBITMAP g_hLayeredBitmap = nullptr;
static int g_layerWidth = 0;
static int g_layerHeight = 0;

HHOOK hKeyHook;
HWND g_hwnd = nullptr;
NOTIFYICONDATA nid = {};
// ====== Start Game bar (globals) ======
enum class StartBtnState { Scanning, Ready, NotFound };
static StartBtnState g_startState = StartBtnState::Scanning;

static RECT g_startBtnRect{ 0,0,0,0 };
static RECT g_browseRect{ 0,0,0,0 };
static RECT g_launcherRect{ 0,0,0,0 };

static std::wstring g_rootDir;
static bool g_useLauncher = true;
static bool g_locatedOnce = false;

// forward decls
static void DrawStartBar(Gdiplus::Graphics& g, const Gdiplus::Rect& topPanel);
static bool HandleStartBarClick(POINT pt);
static bool AutoDetectStellaris(std::wstring& outRootDir);
static bool ValidateDirectExe(const std::wstring& root);
static bool FindLauncherExe(const std::wstring& root, std::wstring& outPath);
static bool LaunchStellaris(const std::wstring& root, bool viaLauncher);
static bool PickStellarisExe(std::wstring& outRootDir);
static void LoadStellarisSettings();
static void SaveStellarisSettings();
static void InitializeStellarisDetection();


// Hide/disable any child controls when not on Format tab (prevents phantom I-beam/hover)
static void SyncChildWindowsVisibility() {
	// Format tab children visible only when on tab 1
	SetTextboxOverlayVisible(currentTab == 1);
	SetTextboxOverlayHotkeyVisible(currentTab == 1);

	// Lobby tab children visible only when on tab 2
	SetLobbyTextboxOverlayVisible(currentTab == 2);
	SetLobbyTextboxOverlayHotkeyVisible(currentTab == 2);
}

// ------------------ Helpers / forward decls ------------------
void SendKeyScancode(WORD vk, bool down);
// === Modifier neutralization helpers (to avoid Alt/Shift colliding with Ctrl+V/Enter) ===
static bool IsKeyDownVK(int vk) {
	SHORT s = GetAsyncKeyState(vk);
	return (s & 0x8000) != 0;
}

// Map mouse VK to SendInput flags
static DWORD MouseDownFlagForVK(int vk) {
	switch (vk) {
	case VK_LBUTTON: return MOUSEEVENTF_LEFTDOWN;
	case VK_RBUTTON: return MOUSEEVENTF_RIGHTDOWN;
	case VK_MBUTTON: return MOUSEEVENTF_MIDDLEDOWN;
	case VK_XBUTTON1: return MOUSEEVENTF_XDOWN;
	case VK_XBUTTON2: return MOUSEEVENTF_XDOWN;
	default: return 0;
	}
}
static DWORD MouseUpFlagForVK(int vk) {
	switch (vk) {
	case VK_LBUTTON: return MOUSEEVENTF_LEFTUP;
	case VK_RBUTTON: return MOUSEEVENTF_RIGHTUP;
	case VK_MBUTTON: return MOUSEEVENTF_MIDDLEUP;
	case VK_XBUTTON1: return MOUSEEVENTF_XUP;
	case VK_XBUTTON2: return MOUSEEVENTF_XUP;
	default: return 0;
	}
}

// Returns true if we temporarily lifted a modifier
static bool ModifierNeutralize_Begin(int vk) {
	// Nothing to do for NONE or Ctrl variants (Ctrl is compatible with Ctrl+V)
	if (vk == 0 || vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL) return false;

	// Only act if the configured modifier is actually held
	if (!IsKeyDownVK(vk)) return false;

	// Keyboard modifiers
	if (vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
		vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
		vk == VK_LWIN || vk == VK_RWIN) {
		SendKeyScancode((WORD)vk, /*down=*/false);
		Sleep(1);
		return true;
	}

	// Mouse buttons as modifiers
	DWORD upFlag = MouseUpFlagForVK(vk);
	if (upFlag) {
		INPUT in{};
		in.type = INPUT_MOUSE;
		in.mi.dwFlags = upFlag;
		if (vk == VK_XBUTTON1) in.mi.mouseData = XBUTTON1;
		else if (vk == VK_XBUTTON2) in.mi.mouseData = XBUTTON2;
		SendInput(1, &in, sizeof(in));
		Sleep(1);
		return true;
	}
	return false;
}

static void ModifierNeutralize_End(int vk, bool wasLifted) {
	if (!wasLifted) return;
	// Restore only non-Ctrl modifiers we lifted
	if (vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
		vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
		vk == VK_LWIN || vk == VK_RWIN) {
		SendKeyScancode((WORD)vk, /*down=*/true);
		return;
	}
	DWORD downFlag = MouseDownFlagForVK(vk);
	if (downFlag) {
		INPUT in{};
		in.type = INPUT_MOUSE;
		in.mi.dwFlags = downFlag;
		if (vk == VK_XBUTTON1) in.mi.mouseData = XBUTTON1;
		else if (vk == VK_XBUTTON2) in.mi.mouseData = XBUTTON2;
		SendInput(1, &in, sizeof(in));
	}
}


// ===== Lobby live paste integration =====
extern "C" bool Lobby_GetParsedOnce(std::wstring& outDC);
extern "C" int  Lobby_GetIntervalSeconds();
extern "C" int  Lobby_GetAfkIntervalSeconds();
extern "C" bool Lobby_IsAfkCurrently();
extern "C" int  Lobby_GetAfkTimeoutSeconds();
extern bool Lobby_IsEditing();

extern "C" void Lobby_LiveBadge_BindLoop(bool active);
extern "C" void Lobby_LiveBadge_OnImpulse();
static bool      g_lobbyLiveActive = false;
static bool      g_autoAfkActive = false;
static DWORD     g_lastPhysicalInputTick = 0;
static DWORD     g_autoAfkStartTick = 0;
static UINT_PTR  g_lobbyTimer = 0;
static DWORD     g_lobbyNextTick = 0; // GetTickCount() when to paste next
extern "C" bool Studdy_IsAutoAfkActive() { return g_autoAfkActive; }
extern "C" DWORD Studdy_GetAutoAfkStartTick() { return g_autoAfkStartTick; }

// RAII: snapshot and restore clipboard contents to keep user's clipboard unchanged.
struct ClipboardSnapshot {
	struct Item { UINT format; std::vector<BYTE> data; };
	std::vector<Item> items;
	bool captured = false;

	bool Capture(HWND owner = nullptr) {
		items.clear();
		if (!OpenClipboard(owner)) return false;
		UINT fmt = 0;
		while ((fmt = EnumClipboardFormats(fmt)) != 0) {
			HANDLE h = GetClipboardData(fmt);
			if (!h) continue;
			SIZE_T sz = GlobalSize(h);
			if (sz > 0) {
				void* p = GlobalLock(h);
				if (p) {
					Item it; it.format = fmt; it.data.resize((size_t)sz);
					memcpy(it.data.data(), p, (size_t)sz);
					items.push_back(std::move(it));
					GlobalUnlock(h);
				}
			}
		}
		CloseClipboard();
		captured = true;
		return true;
	}

	void Restore(HWND owner = nullptr) {
		if (!captured) return;
		if (!OpenClipboard(owner)) return;
		EmptyClipboard();
		for (auto& it : items) {
			if (it.data.empty()) continue;
			HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, it.data.size());
			if (!h) continue;
			void* p = GlobalLock(h);
			if (p) { memcpy(p, it.data.data(), it.data.size()); GlobalUnlock(h); }
			SetClipboardData(it.format, h);
		}
		CloseClipboard();
	}
};


static void SendUnicodeStringToForeground(const std::wstring& s) {
	// Put Unicode text on clipboard with retries, then paste via scan-code SendInput
	bool setOk = false;
	for (int attempt = 0; attempt < 50 && !setOk; ++attempt) {
		if (OpenClipboard(nullptr)) {
			EmptyClipboard();
			size_t bytes = (s.size() + 1) * sizeof(wchar_t);
			HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
			if (h) {
				void* p = GlobalLock(h);
				memcpy(p, s.c_str(), bytes);
				GlobalUnlock(h);
				SetClipboardData(CF_UNICODETEXT, h);
				setOk = true;
			}
			CloseClipboard();
		}
		else {
			Sleep(2); // clipboard busy; try again shortly
		}
	}
	// Tiny settle so targets that just released clipboard are ready
	if (setOk) { Sleep(8); } // SI settle

	// Ctrl+V with scan codes, mirroring macro timing
	SendKeyScancode(VK_CONTROL, true);  Sleep(6);
	SendKeyScancode('V', true);         Sleep(6);
	SendKeyScancode('V', false);        Sleep(6);
	SendKeyScancode(VK_CONTROL, false); Sleep(6);
	// Press Enter to submit (many games/chat boxes require it)
	SendKeyScancode(VK_RETURN, true);   Sleep(6);
	SendKeyScancode(VK_RETURN, false);  Sleep(6);

}

static void PasteToTargetOrForeground(const std::wstring&);

// Remove ⧪ only inside DC3…DC3 tokens and drop any stray U+FFFC object chars.
// No spaces are inserted anywhere.
static std::wstring Smart_PrepareRawForPaste(const std::wstring& in) {
	std::wstring out; out.reserve(in.size());
	bool inIcon = false;
	for (size_t k = 0; k < in.size(); ++k) {
		wchar_t c = in[k];
		if (c == DC3_CTRL) {
			inIcon = !inIcon;
			out.push_back(DC3_CTRL);
			continue;
		}
		if (inIcon && c == TEAR_SENTINEL) {
			continue; // strip the ticket-tear only inside tokens
		}
		if (c == 0xFFFC) {
			continue; // drop inline object marker to avoid blank output
		}
		out.push_back(c);
	}
	return out;
}

static bool FireLobbyLivePasteOnce() {
	if (Lobby_IsEditing()) return false;
	std::wstring dc;
	if (!Lobby_GetParsedOnce(dc) || dc.empty()) return false;
	// Route through passthrough helper so first tick with Smart open targets the same child,
	// and Smart regains focus immediately afterward.
	PasteToTargetOrForeground(dc);
	return true;

}

static DWORD ComputeLobbyNextDelayMs() {
	int base = Lobby_GetIntervalSeconds();
	int afk = Lobby_GetAfkIntervalSeconds();
	bool isAfk = Lobby_IsAfkCurrently();
	int seconds = isAfk ? (afk > 0 ? afk : base) : base;
	if (seconds < 1) seconds = 1;
	return (DWORD)seconds * 1000u;
}

static void EvaluateAutoAfk() {
	int timeout = Lobby_GetAfkTimeoutSeconds();
	if (timeout < 1) { g_autoAfkActive = false; return; }
	DWORD now = GetTickCount();
	DWORD elapsed = (g_lastPhysicalInputTick == 0) ? 0 : (now - g_lastPhysicalInputTick);
	bool wantAfk = (elapsed >= (DWORD)timeout * 1000u);
	if (wantAfk && !g_autoAfkActive) { g_autoAfkActive = true; g_autoAfkStartTick = now; }
	else if (!wantAfk && g_autoAfkActive) { g_autoAfkActive = false; }
}

static VOID CALLBACK LobbyLive_TickProc(HWND, UINT, UINT_PTR, DWORD) {
	// EPOCH CHECK: ignore stale timer messages from previous sessions
	LONG epochNow = g_lobbyLoopEpoch; (void)epochNow; /*EPOCH_CHECK*/
	if (!g_lobbyLiveActive) {
		if (g_lobbyTimer) { KillTimer(nullptr, g_lobbyTimer); g_lobbyTimer = 0; }
		return;
	}
	// Bail if epoch changed (timer from previous loop)
	if (g_lobbyActiveEpoch != g_lobbyLoopEpoch) return;
	EvaluateAutoAfk();
	DWORD now = GetTickCount();
	if (now >= g_lobbyNextTick) {
		FireLobbyLivePasteOnce();
		g_lobbyNextTick = now + ComputeLobbyNextDelayMs();
	}
}

static void LobbyLive_Start() {
	if (g_lobbyLiveActive) return;
	// New epoch for this run, and remember it as the active epoch
	InterlockedIncrement(&g_lobbyLoopEpoch);
	g_lobbyActiveEpoch = g_lobbyLoopEpoch;

	g_lobbyLiveActive = true;
	g_lobbyNextTick = GetTickCount() + 30; // small settle to avoid initial focus race
	g_lastPhysicalInputTick = GetTickCount();

	// Show/sync the badge with the loop immediately
	Lobby_LiveBadge_BindLoop(true);
	// Immediate first impulse paste (modifier-safe)
	FireLobbyLivePasteOnce();
	g_lobbyNextTick = GetTickCount() + ComputeLobbyNextDelayMs();
	Lobby_LiveBadge_OnImpulse();

	if (!g_lobbyTimer) g_lobbyTimer = SetTimer(nullptr, 0, 50, LobbyLive_TickProc);
}

static void LobbyLive_Stop() {
	g_lobbyLiveActive = false;
	// Mismatch any queued WM_TIMER from prior run
	InterlockedIncrement(&g_lobbyLoopEpoch);

	if (g_lobbyTimer) { KillTimer(nullptr, g_lobbyTimer); g_lobbyTimer = 0; }

	// Hide the badge immediately
	Lobby_LiveBadge_BindLoop(false);
}

static void LobbyLive_Toggle() {
	if (g_lobbyLiveActive) LobbyLive_Stop(); else LobbyLive_Start();
}

static ATOM RegisterToastClass(HINSTANCE h);
static void ShowCopyToast(const std::wstring& fullText);
static void CopyModeBadge_Show(bool show);


LRESULT CALLBACK WindowProc(HWND, UINT, WPARAM, LPARAM);
void DrawOverlay(HWND, HDC, Image*);
wstring GetKeyName(int vkey);
static int ResolveVKeyFromLL(const KBDLLHOOKSTRUCT* p);
static bool ModifierHeld();
static wstring ConvertPlaceholdersToDC(const wstring& in);
static bool ReadUnicodeFile(const wstring& path, wstring& out);
static void FireMacroPaste(int macroIndex);
void LoadSettings();
void SaveSettings();
Image* LoadPNGFromResource(PCWSTR name, PCWSTR type);
void UpdateOverlayImage();
void StartCopySnip();
void Smart_Toggle();
void Smart_Show(bool show);
void EnsureSmartWindow();
// Smart Send forward declarations
void Smart_SendActiveText();
bool Smart_IsReasonableTarget(HWND w);
extern HWND g_prevForegroundBeforeSmart;

HWND Smart_ResolveNextAppTarget();
void Smart_RestoreTopAndFocus();


extern "C" void Smart_SavePosition();
extern HWND g_hSmartEdit;

#ifndef EM_GETSCROLLPOS
#define EM_GETSCROLLPOS (WM_USER + 221)
#endif
#ifndef EM_SETSCROLLPOS
#define EM_SETSCROLLPOS (WM_USER + 222)
#endif
static void Smart_SnapEditToTop() {
	if (!g_hSmartEdit) return;
	POINT pt{ 0,0 };
	SendMessageW(g_hSmartEdit, EM_SETSCROLLPOS, 0, (LPARAM)&pt);
}
extern HWND g_hSmartWnd;

// Forward decls required by dual-path smart editor
static std::wstring Smart_CurrentRaw();
static void RE_SelectRange(HWND, LONG, LONG);
#ifndef DC3_CTRL
#define DC3_CTRL ((wchar_t)0x0013) // DC3
#endif
#ifndef TEAR_SENTINEL
#define TEAR_SENTINEL ((wchar_t)0x29EA) // ⧪

// Forward decls to satisfy dual-path references
static std::wstring Smart_CurrentRaw();
static void RE_SelectRange(HWND, LONG, LONG);
#endif

// Set RichEdit word-wrap width to current edit client width (in twips) without touching content
static void Smart_ApplyWordWrapWidth() {
	if (!g_hSmartEdit) return;
	RECT rc{}; GetClientRect(g_hSmartEdit, &rc);
	int px = (rc.right - rc.left) - 2;
	if (px < 10) px = 10;
	HDC hdc = GetDC(g_hSmartEdit);
	int dpiX = GetDeviceCaps(hdc, LOGPIXELSX);
	ReleaseDC(g_hSmartEdit, hdc);
	LONG twips = (LONG)(px * 1440 / max(1, dpiX));
	// Passing NULL HDC + nonzero width tells RichEdit to wrap to this width
	SendMessageW(g_hSmartEdit, EM_SETTARGETDEVICE, (WPARAM)NULL, (LPARAM)twips);
}

static void /*wrap_lite*/ Smart_RewrapToWidth();
static void Smart_UpdateLayout(int lines);
LRESULT CALLBACK SnipWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
static HBITMAP CaptureScreenRect(const RECT& r);
// Hotjoin Template overlay forward decls
static void HotjoinTpl_Show();
LRESULT CALLBACK TplWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
static void HotjoinTpl_RecomputeAndRedraw(HWND hwnd);
static void HotjoinTpl_SaveRect();

// ===== Auto Reject / Hotjoin feature forward declarations =====
// Start the auto reject loop. Displays the badge and begins scanning.
static void HotjoinReject_Start();
// Stop the auto reject loop. Hides the badge and cancels the timer.
static void HotjoinReject_Stop();
// Toggle the auto reject loop on/off.
static void HotjoinReject_Toggle();
// Timer callback for the auto reject loop. Performs scanning and clicking.
static VOID CALLBACK HotjoinReject_TickProc(HWND, UINT, UINT_PTR, DWORD);
// Perform a single scan of the calibrated region. Returns true if a match was
// detected and a click sequence executed.
static bool HotjoinReject_DoScan();

// Fuzzy OCR helper forward decl (defined after OcrBitmapToClipboard)
static bool LooksLikeConfirm(const std::wstring& text);
// Load the reference bitmap from resources. Called on first use.
static bool HotjoinReject_LoadReference();
// Create the badge window if it does not already exist. Called before showing.
static void EnsureHotjoinBadgeWindow();
// Show or hide the badge window.
static void HotjoinBadge_Show(bool show);

// OCR: new
static bool OcrBitmapToClipboard(HBITMAP hbmp, std::wstring* outText = nullptr);
// Text-only OCR (no clipboard write)
static bool OcrBitmapToText(HBITMAP hbmp, std::wstring* outText);


// ----------- IMemoryBufferByteAccess for SoftwareBitmap copy -----------
struct __declspec(uuid("5B0D3235-4DBA-4D44-865E-8F1D0E4FD04D")) IMemoryBufferByteAccess : ::IUnknown {
	virtual HRESULT __stdcall GetBuffer(uint8_t** value, UINT32* capacity) = 0;

};

// ------------------ Hotjoin Template Overlay ------------------
static void HotjoinTpl_DefaultRect(RECT& out) {
	// Use PNG aspect ratio 324x472, centered, scaled to ~60% of screen height
	const double AR = 324.0 / 472.0; // width / height
	int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
	int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
	int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
	int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
	int h = (int)(vh * 0.60);
	int w = (int)(h * AR);
	if (w > (int)(vw * 0.60)) { w = (int)(vw * 0.60); h = (int)(w / AR); }
	out.left = vx + (vw - w) / 2;
	out.top = vy + (vh - h) / 2;
	out.right = out.left + w;
	out.bottom = out.top + h;
}

static void HotjoinTpl_RecomputeAndRedraw(HWND hwnd) { if (hwnd) RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ERASENOW | RDW_UPDATENOW); }

static void HotjoinTpl_SaveRect() {
	wchar_t buf[128];
	swprintf_s(buf, L"%d,%d,%d,%d", g_hotjoinTplRect.left, g_hotjoinTplRect.top, g_hotjoinTplRect.right, g_hotjoinTplRect.bottom);
	WritePrivateProfileStringW(L"Hotjoin", L"TplRect", buf, iniPath.c_str());
}

static bool HotjoinTpl_LoadRect(RECT& r) {
	wchar_t buf[128] = L"";
	GetPrivateProfileStringW(L"Hotjoin", L"TplRect", L"", buf, _countof(buf), iniPath.c_str());
	if (!buf[0]) return false;
	int l = 0, t = 0, rt = 0, bt = 0;
	if (swscanf_s(buf, L"%d,%d,%d,%d", &l, &t, &rt, &bt) == 4) {
		r.left = l; r.top = t; r.right = rt; r.bottom = bt; return true;
	}
	return false;
}

static void HotjoinTpl_ClampToDesktop(RECT& r) {
	int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
	int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
	int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
	int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
	int minW = 120, minH = 90;
	if (r.right - r.left < minW) r.right = r.left + minW;
	if (r.bottom - r.top < minH) r.bottom = r.top + minH;
	if (r.left < vx) { int d = vx - r.left; r.left += d; r.right += d; }
	if (r.top < vy) { int d = vy - r.top; r.top += d; r.bottom += d; }
	if (r.right > vx + vw) { int d = r.right - (vx + vw); r.left -= d; r.right -= d; }
	if (r.bottom > vy + vh) { int d = r.bottom - (vy + vh); r.top -= d; r.bottom -= d; }
}

static int HotjoinTpl_HitTest(POINT pt) {
	const int grip = 10;
	RECT r = g_hotjoinTplRect;
	RECT tl = { r.left, r.top, r.left + grip, r.top + grip };
	RECT tr = { r.right - grip, r.top, r.right, r.top + grip };
	RECT br = { r.right - grip, r.bottom - grip, r.right, r.bottom };
	RECT bl = { r.left, r.bottom - grip, r.left + grip, r.bottom };
	if (PtInRect(&tl, pt)) return 2;
	if (PtInRect(&tr, pt)) return 3;
	if (PtInRect(&br, pt)) return 4;
	if (PtInRect(&bl, pt)) return 5;
	if (PtInRect(&g_hotjoinTplRect, pt)) return 1;
	return 0;
}

static ATOM s_tplAtom = 0;
static void HotjoinTpl_Show() {
	if (g_hotjoinTplActive) return;
	if (!s_tplAtom) {
		WNDCLASSW wc{}; wc.lpfnWndProc = TplWndProc; wc.hInstance = hInst;
		wc.lpszClassName = L"StuddyTplOverlay"; wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
		s_tplAtom = RegisterClassW(&wc);
	}
	int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
	int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
	int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
	int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
	g_tplWnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
		L"StuddyTplOverlay", L"", WS_POPUP,
		vx, vy, vw, vh, nullptr, nullptr, hInst, nullptr);
	if (!g_tplWnd) return;
	SetLayeredWindowAttributes(g_tplWnd, 0, (BYTE)160, LWA_ALPHA); // darker than copy snip
	// Load last rect or default
	if (!HotjoinTpl_LoadRect(g_hotjoinTplRect)) HotjoinTpl_DefaultRect(g_hotjoinTplRect);
	g_hotjoinTplActive = true;
	ShowWindow(g_tplWnd, SW_SHOW);
	UpdateWindow(g_tplWnd);
}

LRESULT CALLBACK TplWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	switch (msg) {
	case WM_ERASEBKGND: return 0;
	case WM_LBUTTONDOWN: {
		SetCapture(hwnd);
		POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		g_tplDragMode = HotjoinTpl_HitTest(pt);
		g_tplDragStart = pt;
		g_tplStartRect = g_hotjoinTplRect;
		return 0;
	}
	case WM_MOUSEMOVE: {
		if (GetCapture() == hwnd && (wParam & MK_LBUTTON) && g_tplDragMode) {
			POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
			int dx = pt.x - g_tplDragStart.x;
			int dy = pt.y - g_tplDragStart.y;
			RECT r = g_tplStartRect;
			if (g_tplDragMode == 1) { OffsetRect(&r, dx, dy); }
			else if (g_tplDragMode == 2) { r.left += dx; r.top += dy; }
			else if (g_tplDragMode == 3) { r.right += dx; r.top += dy; }
			else if (g_tplDragMode == 4) { r.right += dx; r.bottom += dy; }
			else if (g_tplDragMode == 5) { r.left += dx; r.bottom += dy; }
			g_hotjoinTplRect = r;
			HotjoinTpl_ClampToDesktop(g_hotjoinTplRect);
			HotjoinTpl_RecomputeAndRedraw(hwnd);
		}
		return 0;
	}
	case WM_LBUTTONUP:
		if (GetCapture() == hwnd) ReleaseCapture();
		g_tplDragMode = 0;
		return 0;
	case WM_SETCURSOR: {
		POINT pt; GetCursorPos(&pt); ScreenToClient(hwnd, &pt);
		int ht = HotjoinTpl_HitTest(pt);
		if (ht == 2 || ht == 4) { SetCursor(LoadCursor(nullptr, IDC_SIZENWSE)); return TRUE; }
		if (ht == 3 || ht == 5) { SetCursor(LoadCursor(nullptr, IDC_SIZENESW)); return TRUE; }
		if (ht == 1) { SetCursor(LoadCursor(nullptr, IDC_SIZEALL)); return TRUE; }
		SetCursor(LoadCursor(nullptr, IDC_ARROW)); return TRUE;
	}
	case WM_KEYDOWN:
		if (wParam == VK_ESCAPE) {
			g_hotjoinTplActive = false; DestroyWindow(hwnd); return 0;
		}
		if (wParam == VK_RETURN) {
			HotjoinTpl_SaveRect();
			g_hotjoinTplActive = false; DestroyWindow(hwnd); return 0;
		}
		break;
	case WM_PAINT: {
		PAINTSTRUCT ps; HDC hdc = BeginPaint(hwnd, &ps);
		RECT rc; GetClientRect(hwnd, &rc);

		// ---- Double-buffer with DIB section for reliability ----
		BITMAPINFO bi{};
		bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		bi.bmiHeader.biWidth = rc.right - rc.left;
		bi.bmiHeader.biHeight = -(rc.bottom - rc.top); // top-down
		bi.bmiHeader.biPlanes = 1;
		bi.bmiHeader.biBitCount = 32;
		bi.bmiHeader.biCompression = BI_RGB;
		void* bits = nullptr;
		HDC memDC = CreateCompatibleDC(hdc);
		HBITMAP memBMP = CreateDIBSection(memDC, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
		HGDIOBJ oldBMP = SelectObject(memDC, memBMP);

		// Clear to black (the layered alpha of the window provides the dim effect)
		HBRUSH bk = CreateSolidBrush(RGB(0, 0, 0));
		FillRect(memDC, &rc, bk);
		DeleteObject(bk);

		// Helper: draw a precise frame INSIDE a rect with thickness kTplPen
		auto DrawFrameInside = [&](HDC dc, RECT r, int t, COLORREF col) {
			HBRUSH br = CreateSolidBrush(col);
			RECT top{ r.left, r.top, r.right, r.top + t };
			RECT bot{ r.left, r.bottom - t, r.right, r.bottom };
			RECT left{ r.left, r.top, r.left + t, r.bottom };
			RECT right{ r.right - t, r.top, r.right, r.bottom };
			FillRect(dc, &top, br); FillRect(dc, &bot, br);
			FillRect(dc, &left, br); FillRect(dc, &right, br);
			DeleteObject(br);
			};
		COLORREF GREEN = RGB(0, 200, 0);

		// Outer frame (exact thickness INSIDE g_hotjoinTplRect)
		DrawFrameInside(memDC, g_hotjoinTplRect, kTplPen, GREEN);

		// Inner working rect = outer deflated by frame thickness
		RECT inner = g_hotjoinTplRect;
		InflateRect(&inner, -kTplPen, -kTplPen);
		LONG _w = (inner.right - inner.left); if (_w < 1) _w = 1; int iW = (int)_w;
		LONG _h = (inner.bottom - inner.top); if (_h < 1) _h = 1; int iH = (int)_h;

		auto PctRect = [&](double xp, double yp, double wp, double hp)->RECT {
			int x = inner.left + (int)llround((double)iW * xp);
			int y = inner.top + (int)llround((double)iH * yp);
			int w = (int)llround((double)iW * wp);
			int h = (int)llround((double)iH * hp);
			return RECT{ x, y, x + w, y + h };
			};

		// Inner boxes using exact PNG ratios
		RECT rTL = PctRect(TL_XPCT, TL_YPCT, TL_WPCT, TL_HPCT);
		RECT rB = PctRect(BC_XPCT, BC_YPCT, BC_WPCT, BC_HPCT);
		DrawFrameInside(memDC, rTL, kTplPen, GREEN);
		DrawFrameInside(memDC, rB, kTplPen, GREEN);

		// Instruction text (centered in inner rect)
		const wchar_t* msg = L"Place this guide over Stellaris' Hotjoin Request (default spot), then press Enter to save.";
		SetBkMode(memDC, TRANSPARENT);
		SetTextColor(memDC, RGB(230, 240, 255));
		HFONT f = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
		HGDIOBJ oldF = SelectObject(memDC, f);
		RECT trect = inner; InflateRect(&trect, -12, -12);
		DrawTextW(memDC, msg, -1, &trect, DT_CENTER | DT_VCENTER | DT_WORDBREAK);
		SelectObject(memDC, oldF);

		// Blit and teardown
		BitBlt(hdc, 0, 0, rc.right - rc.left, rc.bottom - rc.top, memDC, 0, 0, SRCCOPY);
		SelectObject(memDC, oldBMP);
		DeleteObject(memBMP);
		DeleteDC(memDC);

		EndPaint(hwnd, &ps);
		return 0;
	}
	case WM_DESTROY:
		g_tplWnd = nullptr;
		return 0;
	}
	return DefWindowProc(hwnd, msg, wParam, lParam);
}


// ------------------ Keyboard hook ------------------
LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
	if (nCode == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
		const KBDLLHOOKSTRUCT* p = (const KBDLLHOOKSTRUCT*)lParam;
		int resolved = ResolveVKeyFromLL(p);
		if (!(p->flags & LLKHF_INJECTED) && !(p->flags & 0x0002)) { g_lastPhysicalInputTick = GetTickCount(); if (g_autoAfkActive) g_autoAfkActive = false; }
		// Disable hotkey assignment capture outside Main tab, except Lobby hotkey capture on Lobby tab
		if (currentTab != 0) {
			bool capturingMain = (waitingForModifier || waitingForCopy || waitingForKey || waitingForMacro1 || waitingForMacro2 || waitingForMacro3 || waitingForImageScan);
			if (capturingMain && !(currentTab == 2 && waitingForLobbyHK) && !(currentTab == 1 && (waitingForMacro1 || waitingForMacro2 || waitingForMacro3))) {
				return CallNextHookEx(NULL, nCode, wParam, lParam);
			}
		}

		if (waitingForModifier) {
			if (resolved == VK_MENU || resolved == VK_LMENU || resolved == VK_RMENU) modifierKey = 0;
			else modifierKey = resolved;
			SaveSettings(); waitingForModifier = false; UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); return 1;
		}
		if (waitingForCopy) { copyKey = resolved; SaveSettings(); waitingForCopy = false; UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); return 1; }
		if (waitingForSmart) { smartKey = resolved; SaveSettings(); waitingForSmart = false; UpdateOverlayImage(); return 1; }

		if (waitingForAutoReject) { autoRejectKey = resolved; SaveSettings(); waitingForAutoReject = false; UpdateOverlayImage(); return 1; }
		if (waitingForImageScan) { imageScanKey = resolved; SaveSettings(); waitingForImageScan = false; UpdateOverlayImage(); return 1; }
		if (waitingForKey) { toggleKey = resolved; SaveSettings(); waitingForKey = false; UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); return 1; }
		if (waitingForMacro1) { macro1Key = resolved; SaveSettings(); waitingForMacro1 = false; UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); return 1; }
		if (waitingForMacro2) { macro2Key = resolved; SaveSettings(); waitingForMacro2 = false; UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); return 1; }
		if (waitingForMacro3) { macro3Key = resolved; SaveSettings(); waitingForMacro3 = false; UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); return 1; }


		if (waitingForLobbyHK) { lobbyKey = resolved; SaveSettings(); waitingForLobbyHK = false; UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); return 1; }
		if (resolved == toggleKey && ModifierHeld()) {
			if (IsWindowVisible(g_hwnd)) { SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_HIDEWINDOW); SetTextboxOverlayHotkeyVisible(false); }
			else {
				SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
				if (currentTab == 1) { SetTextboxOverlayHotkeyVisible(true); BringOverlayTextboxToFront(); }
				else if (currentTab == 2) { SetLobbyTextboxOverlayHotkeyVisible(true); BringLobbyOverlayTextboxToFront(); }
				else { SetTextboxOverlayHotkeyVisible(false); SetLobbyTextboxOverlayHotkeyVisible(false); }
				SyncChildWindowsVisibility(); UpdateOverlayImage();
			}
			return 1;
		}
		if (resolved == copyKey && ModifierHeld()) { StartCopySnip(); return 1; }
		if (resolved == smartKey && ModifierHeld()) { Smart_Toggle(); return 1; }
		if (resolved == macro1Key && ModifierHeld()) { FireMacroPaste(1); return 1; }
		if (resolved == macro2Key && ModifierHeld()) { FireMacroPaste(2); return 1; }
		if (resolved == macro3Key && ModifierHeld()) { FireMacroPaste(3); return 1; }
		// Auto reject hotkey: toggle the hotjoin reject loop when pressed with the modifier.
		if (resolved == autoRejectKey && ModifierHeld()) { HotjoinReject_Toggle(); return 1; }
		if (resolved == lobbyKey && ModifierHeld()) { LobbyLive_Toggle(); return 1; }
	}
	return CallNextHookEx(NULL, nCode, wParam, lParam);
}

// ------------------ Mouse hook ------------------
LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
	if (nCode == HC_ACTION) { const MSLLHOOKSTRUCT* pm = (const MSLLHOOKSTRUCT*)lParam; if (!(pm->flags & LLMHF_INJECTED)) { g_lastPhysicalInputTick = GetTickCount(); if (g_autoAfkActive) g_autoAfkActive = false; } }
	// Disable mouse-based assignment capture outside Main tab, except Lobby hotkey capture on Lobby tab
	if (currentTab != 0) {
		bool capturingMain = (waitingForModifier || waitingForCopy || waitingForKey || waitingForMacro1 || waitingForMacro2 || waitingForMacro3 || waitingForImageScan);
		if (capturingMain && !(currentTab == 2 && waitingForLobbyHK)) {
			return CallNextHookEx(NULL, nCode, wParam, lParam);
		}
	}
	if (nCode == HC_ACTION) {
		const MSLLHOOKSTRUCT* m = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
		int vkey = 0;
		if (wParam == WM_RBUTTONDOWN) vkey = VK_RBUTTON;
		else if (wParam == WM_MBUTTONDOWN) vkey = VK_MBUTTON;
		else if (wParam == WM_XBUTTONDOWN) {
			WORD btn = HIWORD(m->mouseData);
			vkey = (btn == XBUTTON1) ? VK_XBUTTON1 : (btn == XBUTTON2 ? VK_XBUTTON2 : 0);
		}
		else if (wParam == WM_LBUTTONDOWN) vkey = VK_LBUTTON;

		if (vkey) {
			if (waitingForModifier) { if (vkey != VK_LBUTTON) { if (vkey == VK_MENU || vkey == VK_LMENU || vkey == VK_RMENU) modifierKey = 0; else modifierKey = vkey; SaveSettings(); waitingForModifier = false; UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); } return 1; }
			if (waitingForCopy) { copyKey = vkey; SaveSettings(); waitingForCopy = false; UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); return 1; }
			if (waitingForSmart) { if (vkey != VK_LBUTTON) { smartKey = vkey; SaveSettings(); waitingForSmart = false; UpdateOverlayImage(); } return 1; }
			if (waitingForImageScan) { if (vkey != VK_LBUTTON) { imageScanKey = vkey; SaveSettings(); waitingForImageScan = false; UpdateOverlayImage(); } return 1; }
			if (waitingForKey) { if (vkey != VK_LBUTTON) { toggleKey = vkey; SaveSettings(); waitingForKey = false; UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); } return 1; }
			if (waitingForMacro1) { if (vkey != VK_LBUTTON) { macro1Key = vkey; SaveSettings(); waitingForMacro1 = false; UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); } return 1; }
			if (waitingForMacro2) { if (vkey != VK_LBUTTON) { macro2Key = vkey; SaveSettings(); waitingForMacro2 = false; UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); } return 1; }
			if (waitingForMacro3) {
				if (vkey != VK_LBUTTON) { macro3Key = vkey; SaveSettings(); waitingForMacro3 = false; UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); }
				if (waitingForLobbyHK) { lobbyKey = vkey; SaveSettings(); waitingForLobbyHK = false; UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); return 1; }
				return 1;
			}

			if (vkey != VK_LBUTTON && vkey == toggleKey && ModifierHeld()) {
				if (IsWindowVisible(g_hwnd)) { SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_HIDEWINDOW); SetTextboxOverlayHotkeyVisible(false); }
				else { SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW); if (currentTab == 1) { SetTextboxOverlayHotkeyVisible(true); BringOverlayTextboxToFront(); } else SetTextboxOverlayHotkeyVisible(false); SyncChildWindowsVisibility(); UpdateOverlayImage(); }
				return 1;
			}
			if (vkey != VK_LBUTTON && vkey == copyKey && ModifierHeld()) { StartCopySnip(); return 1; }
			if (vkey != VK_LBUTTON && vkey == smartKey && ModifierHeld()) { Smart_Toggle(); return 1; }
			if (vkey != VK_LBUTTON && vkey == macro1Key && ModifierHeld()) { FireMacroPaste(1); return 1; }
			if (vkey != VK_LBUTTON && vkey == macro2Key && ModifierHeld()) { FireMacroPaste(2); return 1; }
			if (vkey != VK_LBUTTON && vkey == macro3Key && ModifierHeld()) { FireMacroPaste(3); return 1; }
		}
	}
	return CallNextHookEx(NULL, nCode, wParam, lParam);
}

// ------------------ stassets extraction ------------------
static bool ExtractStassetsFromResource(HINSTANCE hInst)
{
	wchar_t exePath[MAX_PATH]; GetModuleFileNameW(NULL, exePath, MAX_PATH);
	if (wchar_t* slash = wcsrchr(exePath, L'\\')) *slash = 0;
	std::wstring destDir = std::wstring(exePath) + L"\\stassets";
	std::filesystem::create_directories(destDir);

	HRSRC hrsrc = FindResourceW(hInst, MAKEINTRESOURCEW(IDR_STASSETS), RT_RCDATA);
	if (!hrsrc) return false;
	HGLOBAL hglob = LoadResource(hInst, hrsrc);
	if (!hglob) return false;
	void* zipBuf = LockResource(hglob);
	DWORD zipLen = SizeofResource(hInst, hrsrc);
	if (!zipBuf || zipLen == 0) return false;

	HZIP hz = OpenZip(zipBuf, zipLen, 0);
	if (!hz) return false;

	ZIPENTRY ze;
	if (GetZipItem(hz, -1, &ze) != ZR_OK) { CloseZip(hz); return false; }
	int numItems = ze.index;

	for (int i = 0; i < numItems; ++i) {
		if (GetZipItem(hz, i, &ze) != ZR_OK) { CloseZip(hz); return false; }
		std::wstring entryName = ze.name;
		std::replace(entryName.begin(), entryName.end(), L'/', L'\\');
		std::wstring outPath = destDir + L"\\" + entryName;
		if (!entryName.empty() && (entryName.back() == L'\\' || entryName.back() == L'/')) {
			std::error_code ec; std::filesystem::create_directories(outPath, ec); continue;
		}
		{ std::error_code ec; std::filesystem::create_directories(std::filesystem::path(outPath).parent_path(), ec); }
		{ std::error_code ec; if (std::filesystem::exists(outPath, ec)) continue; }
		if (UnzipItem(hz, i, outPath.c_str()) != ZR_OK) { CloseZip(hz); return false; }
	}
	CloseZip(hz);
	return true;
}


// ------------------ Preload (hidden) ------------------
static void PreloadAllTabs() {
	g_isBootPreloading = true;
	int savedTab = currentTab;
	// Ensure child windows reflect tab visibility during warm-up
	auto WarmTab = []() {
		SyncChildWindowsVisibility();
		UpdateOverlayImage();
		// Let any lazy-initialized child windows process messages
		MSG _msg;
		while (PeekMessage(&_msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&_msg); DispatchMessage(&_msg); }
		};
	for (int i = 0; i < 3; ++i) {
		currentTab = i;
		// Nudge overlays into existence/position without showing
		if (i == 1) { UpdateTextboxOverlayPosition(g_hwnd); }
		if (i == 2) { UpdateLobbyTextboxOverlayPosition(g_hwnd); }
		WarmTab();
	}
	// Return to default tab (Main)
	currentTab = 0;
	SyncChildWindowsVisibility();
	UpdateOverlayImage();
	g_isBootPreloading = false;
}

// ===== Copy Mode Badge + Copy Toast =====
static HWND g_hCopyBadge = nullptr;
static HWND g_hCopyToast = nullptr;

static ATOM RegisterToastClass(HINSTANCE h)
{
	WNDCLASSW wc{};
	wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) -> LRESULT
		{
			switch (msg)
			{
			case WM_ERASEBKGND: return 0;
			case WM_PAINT:
			{
				PAINTSTRUCT ps;
				HDC hdc = BeginPaint(hwnd, &ps);
				RECT rc; GetClientRect(hwnd, &rc);

				// Background
				HBRUSH bg = CreateSolidBrush(RGB(32, 32, 36));
				HBRUSH oldB = (HBRUSH)SelectObject(hdc, bg);
				HPEN pen = CreatePen(PS_SOLID, 1, RGB(90, 180, 255));
				HPEN oldP = (HPEN)SelectObject(hdc, pen);
				RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, 12, 12);
				SelectObject(hdc, oldP);
				DeleteObject(pen);
				SelectObject(hdc, oldB);
				DeleteObject(bg);

				// Text (stored in GWLP_USERDATA as pointer to std::wstring)
				const std::wstring* text = reinterpret_cast<const std::wstring*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
				if (text)
				{
					HFONT hf = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
					HFONT oldF = (HFONT)SelectObject(hdc, hf);
					SetBkMode(hdc, TRANSPARENT);
					SetTextColor(hdc, RGB(230, 240, 255));
					RECT trc = rc; InflateRect(&trc, -10, -6);
					DrawTextW(hdc, text->c_str(), (int)text->size(), &trc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
					SelectObject(hdc, oldF);
				}

				EndPaint(hwnd, &ps);
				return 0;
			}
			case WM_TIMER:
				DestroyWindow(hwnd);
				return 0;
			case WM_LBUTTONDOWN:
			case WM_RBUTTONDOWN:
			case WM_MBUTTONDOWN:
				DestroyWindow(hwnd);
				return 0;
			case WM_NCDESTROY:
			{
				// free text if we allocated one
				std::wstring* text = reinterpret_cast<std::wstring*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
				if (text) delete text;
				return 0;
			}
			}
			return DefWindowProc(hwnd, msg, wParam, lParam);
		};
	wc.hInstance = h;
	wc.lpszClassName = L"StuddyCopyToast";
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	return RegisterClassW(&wc);
}

static void EnsureCopyBadgeWindow()
{
	if (g_hCopyBadge) return;
	WNDCLASSW wc{};
	wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) -> LRESULT
		{
			switch (msg)
			{
			case WM_ERASEBKGND: return 0;
			case WM_PAINT: {
				PAINTSTRUCT ps; HDC hdc = BeginPaint(hwnd, &ps);
				RECT rc; GetClientRect(hwnd, &rc);

				// ---- Double-buffer with DIB section for reliability ----
				BITMAPINFO bi{};
				bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
				bi.bmiHeader.biWidth = rc.right - rc.left;
				bi.bmiHeader.biHeight = -(rc.bottom - rc.top); // top-down
				bi.bmiHeader.biPlanes = 1;
				bi.bmiHeader.biBitCount = 32;
				bi.bmiHeader.biCompression = BI_RGB;
				void* bits = nullptr;
				HDC memDC = CreateCompatibleDC(hdc);
				HBITMAP memBMP = CreateDIBSection(memDC, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
				HGDIOBJ oldBMP = SelectObject(memDC, memBMP);

				// Clear to black (dimmer)
				HBRUSH bk = CreateSolidBrush(RGB(0, 0, 0));
				FillRect(memDC, &rc, bk);
				DeleteObject(bk);

				// Helper: draw an exact frame of thickness kTplPen fully INSIDE rect
				auto DrawFrameInside = [&](HDC dc, RECT r, int t, COLORREF col) {
					HBRUSH br = CreateSolidBrush(col);
					RECT top{ r.left, r.top, r.right, r.top + t };
					RECT bot{ r.left, r.bottom - t, r.right, r.bottom };
					RECT left{ r.left, r.top, r.left + t, r.bottom };
					RECT right{ r.right - t, r.top, r.right, r.bottom };
					FillRect(dc, &top, br); FillRect(dc, &bot, br);
					FillRect(dc, &left, br); FillRect(dc, &right, br);
					DeleteObject(br);
					};

				COLORREF GREEN = RGB(0, 200, 0);

				// Outer frame (exact thickness inside g_hotjoinTplRect)
				DrawFrameInside(memDC, g_hotjoinTplRect, kTplPen, GREEN);

				// Inner working rect = outer deflated by the frame thickness
				RECT inner = g_hotjoinTplRect;
				InflateRect(&inner, -kTplPen, -kTplPen);
				LONG _w = (inner.right - inner.left); if (_w < 1) _w = 1; int iW = (int)_w;
				LONG _h = (inner.bottom - inner.top); if (_h < 1) _h = 1; int iH = (int)_h;

				auto pctRect = [&](double xp, double yp, double wp, double hp)->RECT {
					int x = inner.left + (int)llround((double)iW * xp);
					int y = inner.top + (int)llround((double)iH * yp);
					int w = (int)llround((double)iW * wp);
					int h = (int)llround((double)iH * hp);
					return RECT{ x, y, x + w, y + h };
					};

				// Top-left square & bottom-center bar using exact ratios
				RECT rTL = pctRect(TL_XPCT, TL_YPCT, TL_WPCT, TL_HPCT);
				RECT rB = pctRect(BC_XPCT, BC_YPCT, BC_WPCT, BC_HPCT);
				DrawFrameInside(memDC, rTL, kTplPen, GREEN);
				DrawFrameInside(memDC, rB, kTplPen, GREEN);

				// Instruction text centered
				const wchar_t* msg = L"Place this guide over Stellaris' Hotjoin Request (default spot), then press Enter to save.";
				SetBkMode(memDC, TRANSPARENT);
				SetTextColor(memDC, RGB(230, 240, 255));
				HFONT f = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
				HGDIOBJ oldF = SelectObject(memDC, f);
				RECT trect = inner; InflateRect(&trect, -12, -12);
				DrawTextW(memDC, msg, -1, &trect, DT_CENTER | DT_VCENTER | DT_WORDBREAK);
				SelectObject(memDC, oldF);

				// Blit and cleanup
				BitBlt(hdc, 0, 0, rc.right - rc.left, rc.bottom - rc.top, memDC, 0, 0, SRCCOPY);
				SelectObject(memDC, oldBMP);
				DeleteObject(memBMP);
				DeleteDC(memDC);

				EndPaint(hwnd, &ps);
				return 0;
			}
			}
			return DefWindowProc(hwnd, msg, wParam, lParam);
		};
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"StuddyCopyBadge";
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	RegisterClassW(&wc);

	// Size/pos top-right
	const int w = 160, h = 36;
	int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
	int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
	int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
	int margin = 12;
	int x = vx + vw - w - margin;
	int y = vy + margin + 40;
	DWORD ex = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
	DWORD st = WS_POPUP;
	g_hCopyBadge = CreateWindowExW(ex, wc.lpszClassName, L"", st, x, y, w, h, nullptr, nullptr, wc.hInstance, nullptr);
	if (g_hCopyBadge) {
		SetLayeredWindowAttributes(g_hCopyBadge, 0, (BYTE)235, LWA_ALPHA);
	}
}

static void CopyModeBadge_Show(bool show)
{
	if (show)
	{
		EnsureCopyBadgeWindow();
		if (g_hCopyBadge) ShowWindow(g_hCopyBadge, SW_SHOWNOACTIVATE);
	}
	else
	{
		if (g_hCopyBadge) { ShowWindow(g_hCopyBadge, SW_HIDE); }
	}
}


static void ShowCopyToast(const std::wstring& fullText)
{
	HINSTANCE h = GetModuleHandleW(nullptr);
	static ATOM s_toastAtom = 0;
	if (!s_toastAtom) s_toastAtom = RegisterToastClass(h);

	// Build display text: "{text}" and separate "Copied"
	std::wstring base = fullText;
	if (base.size() > 80) { base.erase(77); base += L"..."; }

	std::wstring mainText = base;
	std::wstring copiedWord = L" Copied";

	// Measure text size for both parts
	SIZE szMain{ 0,0 }, szCopy{ 0,0 };
	HDC hdc = GetDC(nullptr);
	HFONT hf = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
	HFONT old = (HFONT)SelectObject(hdc, hf);
	GetTextExtentPoint32W(hdc, mainText.c_str(), (int)mainText.size(), &szMain);
	GetTextExtentPoint32W(hdc, copiedWord.c_str(), (int)copiedWord.size(), &szCopy);
	SelectObject(hdc, old);
	ReleaseDC(nullptr, hdc);

	int padX = 40, padY = 24; // more padding for bigger popup
	int w = szMain.cx + szCopy.cx + padX;
	int hgt = max(szMain.cy, szCopy.cy) + padY;

	// Center on primary screen
	int sx = GetSystemMetrics(SM_CXSCREEN);
	int sy = GetSystemMetrics(SM_CYSCREEN);
	int x = (sx - w) / 2;
	int y = (sy - hgt) / 2;

	DWORD ex = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE;
	DWORD st = WS_POPUP;

	HWND hwnd = CreateWindowExW(ex, L"StuddyCopyToast", L"", st, x, y, w, hgt, nullptr, nullptr, h, nullptr);
	if (!hwnd) return;
	SetLayeredWindowAttributes(hwnd, 0, (BYTE)240, LWA_ALPHA);

	// Store the two parts in window properties
	auto* store = new std::pair<std::wstring, std::wstring>(mainText, copiedWord);
	SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)store);

	// Custom wndproc override drawing both parts
	SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)
		+[](HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)->LRESULT {
			if (msg == WM_PAINT) {
				PAINTSTRUCT ps; HDC hdc = BeginPaint(hWnd, &ps);
				RECT rc; GetClientRect(hWnd, &rc);
				HBRUSH bg = CreateSolidBrush(RGB(32, 32, 36));
				HBRUSH oldB = (HBRUSH)SelectObject(hdc, bg);
				HPEN pen = CreatePen(PS_SOLID, 1, RGB(90, 180, 255));
				HPEN oldP = (HPEN)SelectObject(hdc, pen);
				RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, 14, 14);
				SelectObject(hdc, oldP); DeleteObject(pen);
				SelectObject(hdc, oldB); DeleteObject(bg);

				auto* store = (std::pair<std::wstring, std::wstring>*)GetWindowLongPtrW(hWnd, GWLP_USERDATA);
				if (store) {
					SetBkMode(hdc, TRANSPARENT);
					HFONT fNorm = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
					HFONT fBold;
					LOGFONT lf{};
					GetObject(fNorm, sizeof(lf), &lf);
					lf.lfWeight = FW_BOLD;
					fBold = CreateFontIndirect(&lf);

					// Draw mainText in light blue-white
					SelectObject(hdc, fNorm);
					SetTextColor(hdc, RGB(230, 240, 255));
					TextOutW(hdc, 20, (rc.bottom - rc.top) / 2 - 8, store->first.c_str(), (int)store->first.size());

					// Measure offset for second part
					SIZE szM{}; GetTextExtentPoint32W(hdc, store->first.c_str(), (int)store->first.size(), &szM);
					int x2 = 20 + szM.cx + 4;

					// Draw "Copied" in bold green
					SelectObject(hdc, fBold);
					SetTextColor(hdc, RGB(120, 220, 120));
					TextOutW(hdc, x2, (rc.bottom - rc.top) / 2 - 8, store->second.c_str(), (int)store->second.size());

					DeleteObject(fBold);
				}
				EndPaint(hWnd, &ps);
				return 0;
			}
			if (msg == WM_TIMER) { DestroyWindow(hWnd); return 0; }
			if (msg == WM_NCDESTROY) {
				auto* store = (std::pair<std::wstring, std::wstring>*)GetWindowLongPtrW(hWnd, GWLP_USERDATA);
				if (store) delete store;
				return 0;
			}
			return DefWindowProc(hWnd, msg, wParam, lParam);
		}
	);

	ShowWindow(hwnd, SW_SHOWNOACTIVATE);
	UpdateWindow(hwnd);
	SetTimer(hwnd, 1, 2000, nullptr);
}


// ------------------ Entry ------------------
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int) {
	// Ensure STA on the UI thread (C++/WinRT likes STA)
	CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

	ExtractStassetsFromResource(hInstance);

	GdiplusStartupInput gdiInput; ULONG_PTR gdiToken; GdiplusStartup(&gdiToken, &gdiInput, nullptr);
	hInst = hInstance;
	LoadLibrary(L"Msftedit.dll");
	Studdy_SeedClipboardIfNoText();



	{ wchar_t exePath[MAX_PATH]; GetModuleFileNameW(nullptr, exePath, MAX_PATH); if (wchar_t* s = wcsrchr(exePath, L'\\')) *s = 0; iniPath = std::wstring(exePath) + L"\\stassets\\settings.ini"; }
	LoadSettings();
	InitializeStellarisDetection();

	WNDCLASS wc = {}; wc.lpfnWndProc = WindowProc; wc.hInstance = hInstance; wc.lpszClassName = CLASS_NAME;
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	wc.hIcon = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_STUDDY));
	RegisterClass(&wc);

	g_hwnd = CreateWindowEx(WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_APPWINDOW, CLASS_NAME, L"Studdy", WS_POPUP, 300, 200, 800, 500, nullptr, nullptr, hInstance, nullptr);
	CreateFormatTabEditBox(g_hwnd);
	CreateFormatTabEditOverlay(g_hwnd);
	SetTextboxOverlayVisible(false);
	SyncChildWindowsVisibility();

	CreateLobbyTabEditBox(g_hwnd);
	CreateLobbyTabEditOverlay(g_hwnd);
	SetLobbyTextboxOverlayVisible(false);

	// Preload all tabs offscreen while hidden
	PreloadAllTabs();
	// Now show for the first time
	ShowWindow(g_hwnd, SW_SHOWNORMAL);
	UpdateOverlayImage();
	// Ensure the correct overlay is on top after first show
	if (currentTab == 1) { BringOverlayTextboxToFront(); }
	else if (currentTab == 2) { BringLobbyOverlayTextboxToFront(); }
	BringOverlayTextboxToFront();

	nid.cbSize = sizeof(NOTIFYICONDATA); nid.hWnd = g_hwnd; nid.uID = 1; nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE; nid.uCallbackMessage = WM_APP + 1; nid.hIcon = LoadIcon(hInst, MAKEINTRESOURCE(IDI_STUDDY)); wcscpy_s(nid.szTip, L"Studdy - Running in background"); Shell_NotifyIcon(NIM_ADD, &nid);

	MSG msg = {};
	hKeyHook = SetWindowsHookEx(WH_KEYBOARD_LL, LowLevelKeyboardProc, nullptr, 0);
	hMouseHook = SetWindowsHookEx(WH_MOUSE_LL, LowLevelMouseProc, nullptr, 0);
	while (GetMessage(&msg, nullptr, 0, 0)) { TranslateMessage(&msg); DispatchMessage(&msg); }

	UnhookWindowsHookEx(hKeyHook);
	UnhookWindowsHookEx(hMouseHook);
	Shell_NotifyIcon(NIM_DELETE, &nid);
	GdiplusShutdown(gdiToken);
	CoUninitialize();
	return 0;
}

// ------------------ Drawing ------------------
void DrawOverlay(HWND g_hwnd, HDC hdc, Image* logo) {
	Graphics g(hdc);
	g.SetSmoothingMode(SmoothingModeAntiAlias);
	g.Clear(Color(0, 0, 0, 0));

	LinearGradientBrush bgBrush(Gdiplus::Rect(0, 0, 800, 500), Color(255, 10, 20, 25), Color(255, 5, 30, 35), LinearGradientModeForwardDiagonal);
	g.FillRectangle(&bgBrush, 0, 0, 800, 500);

	for (int i = 0; i < 4; ++i) { Pen glow(Color(60 + i * 10, 40, 120 + i * 20, 255)); g.DrawRectangle(&glow, 5 + i, 5 + i, 790 - 2 * i, 490 - 2 * i); }

	SolidBrush panel1(Color(255, 10, 18, 24));
	SolidBrush panel2(Color(200, 5, 25, 30));
	Pen panelOutline(Color(100, 0, 120, 150));
	Gdiplus::Rect topPanel(40, 70, 720, 200), bottomPanel(40, 280, 720, 180);
	if (currentTab == 0) {
		g.FillRectangle(&panel1, topPanel); g.DrawRectangle(&panelOutline, topPanel);
		g.FillRectangle(&panel2, bottomPanel); g.DrawRectangle(&panelOutline, bottomPanel);
		DrawStartBar(g, topPanel);
		DrawMainInfo(g, bottomPanel);
	}

	Pen borderPen(Color(140, 160, 160, 160));
	SolidBrush activeTabBrush(Color(200, 70, 120, 100));
	SolidBrush whiteBrush(Color(255, 255, 255, 255));
	SolidBrush textBrush(Color(255, 220, 230, 225));
	SolidBrush shadowBrush(Color(100, 0, 0, 0));
	SolidBrush labelBrush(Color(255, 60, 80, 100));
	FontFamily fontFamily(L"Trebuchet MS");
	Font font(&fontFamily, 14, FontStyleBold, UnitPixel);
	const wchar_t* labels[3] = { L"Main", L"Format", L"Lobby" };
	for (int i = 0; i < 3; ++i) {
		RectF tab((REAL)tabRects[i].left, (REAL)tabRects[i].top + 3,
			(REAL)(tabRects[i].right - tabRects[i].left),
			(REAL)(tabRects[i].bottom - tabRects[i].top));
		GraphicsPath path;
		path.AddArc(tab.X, tab.Y, 10.f, 10.f, 180.f, 90.f);
		path.AddArc(tab.X + tab.Width - 10.f, tab.Y, 10.f, 10.f, 270.f, 90.f);
		path.AddArc(tab.X + tab.Width - 10.f, tab.Y + tab.Height - 10.f, 10.f, 10.f, 0.f, 90.f);
		path.AddArc(tab.X, tab.Y + tab.Height - 10.f, 10.f, 10.f, 90.f, 90.f);
		path.CloseFigure();
		if (currentTab == i) g.FillPath(&activeTabBrush, &path);
		g.DrawPath(&borderPen, &path);
		g.DrawString(labels[i], -1, &font, PointF(tab.X + 10, tab.Y + 4), &textBrush);
	}
	g.DrawLine(&borderPen, 15, 48, 785, 48);

	Gdiplus::Rect xBtn(closeButton.left, closeButton.top + 3, closeButton.right - closeButton.left, closeButton.bottom - closeButton.top);
	g.FillRectangle(&shadowBrush, xBtn); g.DrawRectangle(&borderPen, xBtn);
	g.DrawString(L"X", -1, &font, PointF((REAL)closeButton.left + 5, (REAL)closeButton.top + 7), &whiteBrush);

	if (currentTab == 1) DrawFormatTab(g);
	if (currentTab == 2) DrawLobbyTab(g);

	if (currentTab == 0 && logo) {
		int logoW = 760, logoH = 300; int x = 20, y = 20; g.DrawImage(logo, x, y, logoW, logoH);

		auto makeRect = [](const RECT& r) { return Gdiplus::Rect(r.left, r.top, r.right - r.left, r.bottom - r.top); };
		int rowH = (modifierButton.bottom - modifierButton.top);
		// Modifier row
		{
			Gdiplus::Rect modLabel(60, modifierButton.top, 120, rowH);
			Gdiplus::Rect modKey = makeRect(modifierButton);
			Gdiplus::Rect modDisable = makeRect(disableModifierButton); g.FillRectangle(&labelBrush, modLabel); g.DrawRectangle(&borderPen, modLabel);
			g.DrawString(L"Modifier", -1, &font, PointF((REAL)modLabel.X + 6, (REAL)modLabel.Y + 4), &whiteBrush);
			g.FillRectangle(&shadowBrush, modKey); g.DrawRectangle(&borderPen, modKey);
			std::wstring mkLabel = waitingForModifier ? L"Press key" : (modifierKey == 0 ? L"NONE" : GetKeyName(modifierKey));
			g.DrawString(mkLabel.c_str(), -1, &font, PointF((REAL)modKey.X + 8, (REAL)modKey.Y + 4), &whiteBrush);
			g.FillRectangle(&shadowBrush, modDisable); g.DrawRectangle(&borderPen, modDisable);
			g.DrawString(L"X", -1, &font, PointF((REAL)modDisable.X + 6, (REAL)modDisable.Y + 3), &whiteBrush);
		}
		// Show/Hide row
		{
			int rowH2 = (hotkeyButton.bottom - hotkeyButton.top);
			Gdiplus::Rect lbl(60, hotkeyButton.top, 120, rowH2);
			Gdiplus::Rect hk = makeRect(hotkeyButton);
			Gdiplus::Rect dis = makeRect(disableKeyButton); g.FillRectangle(&labelBrush, lbl); g.DrawRectangle(&borderPen, lbl);
			g.DrawString(L"Show/Hide", -1, &font, PointF((REAL)lbl.X + 6, (REAL)lbl.Y + 4), &whiteBrush);
			g.FillRectangle(&shadowBrush, hk); g.DrawRectangle(&borderPen, hk);
			std::wstring hkLabel = waitingForKey ? L"Press key" : (toggleKey == 0 ? L"NONE" : GetKeyName(toggleKey));
			g.DrawString(hkLabel.c_str(), -1, &font, PointF((REAL)hk.X + 8, (REAL)hk.Y + 4), &whiteBrush);
			g.FillRectangle(&shadowBrush, dis); g.DrawRectangle(&borderPen, dis);
			g.DrawString(L"X", -1, &font, PointF((REAL)dis.X + 6, (REAL)dis.Y + 3), &whiteBrush);
		}
		// Copy row (left, under Show/Hide)
		{
			int crowH = (copyKeyButton.bottom - copyKeyButton.top);
			Gdiplus::Rect lbl2(60, copyKeyButton.top, 120, crowH);
			Gdiplus::Rect hk2 = makeRect(copyKeyButton);
			Gdiplus::Rect dis2 = makeRect(disableCopyButton); g.FillRectangle(&labelBrush, lbl2); g.DrawRectangle(&borderPen, lbl2);
			g.DrawString(L"Copy", -1, &font, PointF((REAL)lbl2.X + 6, (REAL)lbl2.Y + 4), &whiteBrush);
			g.FillRectangle(&shadowBrush, hk2); g.DrawRectangle(&borderPen, hk2);
			std::wstring ckLabel = waitingForCopy ? L"Press key" : (copyKey == 0 ? L"NONE" : GetKeyName(copyKey));
			g.DrawString(ckLabel.c_str(), -1, &font, PointF((REAL)hk2.X + 8, (REAL)hk2.Y + 4), &whiteBrush);
			g.FillRectangle(&shadowBrush, dis2); g.DrawRectangle(&borderPen, dis2);
			g.DrawString(L"X", -1, &font, PointF((REAL)dis2.X + 6, (REAL)dis2.Y + 3), &whiteBrush);
		}

		// Smart Input row (under Copy)
		{
			int srowH = (smartKeyButton.bottom - smartKeyButton.top);
			Gdiplus::Rect lbl(60, smartKeyButton.top, 120, srowH);
			Gdiplus::Rect hk = Gdiplus::Rect(smartKeyButton.left, smartKeyButton.top, smartKeyButton.right - smartKeyButton.left, smartKeyButton.bottom - smartKeyButton.top);
			Gdiplus::Rect dis = Gdiplus::Rect(disableSmartButton.left, disableSmartButton.top, disableSmartButton.right - disableSmartButton.left, disableSmartButton.bottom - disableSmartButton.top);
			g.FillRectangle(&labelBrush, lbl); g.DrawRectangle(&borderPen, lbl);
			g.DrawString(L"Smart Input", -1, &font, PointF((REAL)lbl.X + 6, (REAL)lbl.Y + 4), &whiteBrush);
			g.FillRectangle(&shadowBrush, hk); g.DrawRectangle(&borderPen, hk);
			std::wstring skLabel = waitingForSmart ? L"Press key" : (smartKey == 0 ? L"NONE" : GetKeyName(smartKey));
			g.DrawString(skLabel.c_str(), -1, &font, PointF((REAL)hk.X + 8, (REAL)hk.Y + 4), &whiteBrush);
			g.FillRectangle(&shadowBrush, dis); g.DrawRectangle(&borderPen, dis);
			g.DrawString(L"X", -1, &font, PointF((REAL)dis.X + 6, (REAL)dis.Y + 3), &whiteBrush);
		}

		// Auto Reject row (under Smart Input)
		{
			int arowH = (autoRejectKeyButton.bottom - autoRejectKeyButton.top);
			Gdiplus::Rect lbl(60, autoRejectKeyButton.top, 120, arowH);
			Gdiplus::Rect hk(autoRejectKeyButton.left, autoRejectKeyButton.top,
				autoRejectKeyButton.right - autoRejectKeyButton.left,
				autoRejectKeyButton.bottom - autoRejectKeyButton.top);
			Gdiplus::Rect dis(disableAutoRejectButton.left, disableAutoRejectButton.top,
				disableAutoRejectButton.right - disableAutoRejectButton.left,
				disableAutoRejectButton.bottom - disableAutoRejectButton.top);
			g.FillRectangle(&labelBrush, lbl); g.DrawRectangle(&borderPen, lbl);
			g.DrawString(L"Auto Reject", -1, &font, PointF((REAL)lbl.X + 6, (REAL)lbl.Y + 4), &whiteBrush);
			g.FillRectangle(&shadowBrush, hk); g.DrawRectangle(&borderPen, hk);
			std::wstring arLabel = waitingForAutoReject ? L"Press key" : (autoRejectKey == 0 ? L"NONE" : GetKeyName(autoRejectKey));
			g.DrawString(arLabel.c_str(), -1, &font, PointF((REAL)hk.X + 8, (REAL)hk.Y + 4), &whiteBrush);
			g.FillRectangle(&shadowBrush, dis); g.DrawRectangle(&borderPen, dis);
			g.DrawString(L"X", -1, &font, PointF((REAL)dis.X + 6, (REAL)dis.Y + 3), &whiteBrush);

			Gdiplus::Rect cus(customAutoRejectButton.left, customAutoRejectButton.top,
				customAutoRejectButton.right - customAutoRejectButton.left,
				customAutoRejectButton.bottom - customAutoRejectButton.top);
			g.FillRectangle(&shadowBrush, cus); g.DrawRectangle(&borderPen, cus);
			g.DrawString(L"C", -1, &font, PointF((REAL)cus.X + 6, (REAL)cus.Y + 3), &whiteBrush);
		}


	}

	// --- Permanent bottom-left credit text ---
	{
		Gdiplus::FontFamily _creditFF(L"Segoe UI");
		Gdiplus::Font _creditFont(&_creditFF, 10, Gdiplus::FontStyleItalic, Gdiplus::UnitPixel);
		Gdiplus::SolidBrush _creditBrush(Gdiplus::Color(200, 220, 220, 220));
		const int innerLeft = 680; // same as inner panel X
		const int yInset = 500 - 30; // keep just above bottom frame
		g.DrawString(L"Created by: Fraktured", -1, &_creditFont,
			Gdiplus::PointF((Gdiplus::REAL)innerLeft, (Gdiplus::REAL)yInset),
			&_creditBrush);
	}
}

wstring GetKeyName(int vkey) {
	switch (vkey) {
	case VK_LSHIFT:   return L"LShift";
	case VK_RSHIFT:   return L"RShift";
	case VK_LCONTROL: return L"LCtrl";
	case VK_RCONTROL: return L"RCtrl";
	case VK_LMENU:    return L"LAlt";
	case VK_RMENU:    return L"RAlt";
	case VK_LBUTTON:  return L"Mouse1";
	case VK_RBUTTON:  return L"Mouse2";
	case VK_MBUTTON:  return L"Mouse3";
	case VK_XBUTTON1: return L"Mouse4";
	case VK_XBUTTON2: return L"Mouse5";
	}
	UINT scan = MapVirtualKey(vkey, MAPVK_VK_TO_VSC) << 16;
	if (vkey == VK_RCONTROL || vkey == VK_RMENU) scan |= (1u << 24);
	wchar_t name[128] = {};
	if (GetKeyNameTextW((LONG)scan, name, 128) && name[0] != L'\0') return name;
	wchar_t buf[16]; swprintf_s(buf, L"0x%02X", vkey); return buf;
}
static int ResolveVKeyFromLL(const KBDLLHOOKSTRUCT* p) {
	int vk = p->vkCode;
	if (vk == VK_SHIFT)   vk = (p->scanCode == MapVirtualKey(VK_RSHIFT, MAPVK_VK_TO_VSC)) ? VK_RSHIFT : VK_LSHIFT;
	else if (vk == VK_CONTROL) vk = (p->flags & LLKHF_EXTENDED) ? VK_RCONTROL : VK_LCONTROL;
	else if (vk == VK_MENU)    vk = (p->flags & LLKHF_EXTENDED) ? VK_RMENU : VK_LMENU;
	return vk;
}
static bool ModifierHeld() {
	if (modifierKey == 0) return true;
	SHORT state = GetAsyncKeyState(modifierKey);
	return (state & 0x8000) != 0;
}
static wstring ConvertPlaceholdersToDC(const wstring& in) {
	wstring out; out.reserve(in.size());
	for (wchar_t ch : in) {
		if (ch == L'$') out.push_back(0x0011);
		else if (ch == L'£') out.push_back(0x0013);
		else out.push_back(ch);
	}
	return out;
}
static bool ReadUnicodeFile(const wstring& path, wstring& out) {
	HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE) return false;
	DWORD size = GetFileSize(h, NULL);
	if (size == INVALID_FILE_SIZE || size == 0) { CloseHandle(h); return false; }
	std::vector<char> buffer(size);
	DWORD read = 0; if (!ReadFile(h, buffer.data(), size, &read, NULL) || read != size) { CloseHandle(h); return false; }
	CloseHandle(h);
	if (size >= 2 && (unsigned char)buffer[0] == 0xFF && (unsigned char)buffer[1] == 0xFE) { size_t count = (size - 2) / 2; out.assign((wchar_t*)(buffer.data() + 2), count); return true; }
	int offset = 0;
	if (size >= 3 && (unsigned char)buffer[0] == 0xEF && (unsigned char)buffer[1] == 0xBB && (unsigned char)buffer[2] == 0xBF) offset = 3;
	int wlen = MultiByteToWideChar(CP_UTF8, 0, buffer.data() + offset, (int)(size - offset), NULL, 0);
	out.resize(wlen);
	MultiByteToWideChar(CP_UTF8, 0, buffer.data() + offset, (int)(size - offset), &out[0], wlen);
	return true;
}
static void SendKeyScancode(WORD vk, bool down) {
	INPUT in{}; in.type = INPUT_KEYBOARD;
	in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
	in.ki.wScan = (WORD)MapVirtualKey(vk, MAPVK_VK_TO_VSC);
	if (vk == VK_RMENU || vk == VK_RCONTROL || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN)
		in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
	SendInput(1, &in, sizeof(INPUT));
}
static wstring GetMacroFilePath(int index) {
	const wchar_t* keys[3] = { L"Macro1", L"Macro2", L"Macro3" };
	const wchar_t* defaults[3] = { L"Default_1.txt", L"Default_2.txt", L"Default_3.txt" };
	wchar_t buf[512] = L"";
	GetPrivateProfileStringW(L"MacroTabs", keys[index - 1], defaults[index - 1], buf, 512, iniPath.c_str());
	wstring filename = buf;
	wchar_t exePath[MAX_PATH]; GetModuleFileNameW(nullptr, exePath, MAX_PATH);
	if (wchar_t* slash = wcsrchr(exePath, L'\\')) *slash = 0;
	wstring base = wstring(exePath) + L"\\stassets\\save";
	if (!filename.empty() && (filename[0] == L'\\' || filename[1] == L':')) return filename;
	return base + L"\\" + filename;
}
static void FireMacroPaste(int macroIndex) {
	// Load the assigned macro file and convert placeholders to DC codes.
	wstring path = GetMacroFilePath(macroIndex);
	wstring contents;
	if (!ReadUnicodeFile(path, contents)) return;
	wstring converted = ConvertPlaceholdersToDC(contents);
	// Send the converted string to either the current foreground window or the
	// Smart Input target (if Smart is visible). Clipboard state will be preserved
	// by the helper, and focus will restore to Smart when applicable.
	PasteToTargetOrForeground(converted);
	// Small delay to mimic the original macro timing.
	Sleep(50);

}
void LoadSettings() {
	toggleKey = GetPrivateProfileIntW(L"Settings", L"ToggleKey", VK_RCONTROL, iniPath.c_str());
	modifierKey = GetPrivateProfileIntW(L"Settings", L"ModifierKey", 0, iniPath.c_str());
	macro1Key = GetPrivateProfileIntW(L"Settings", L"M1", 0, iniPath.c_str());
	macro2Key = GetPrivateProfileIntW(L"Settings", L"M2", 0, iniPath.c_str());
	macro3Key = GetPrivateProfileIntW(L"Settings", L"M3", 0, iniPath.c_str());
	copyKey = GetPrivateProfileIntW(L"Settings", L"CopyKey", 0, iniPath.c_str());
	smartKey = GetPrivateProfileIntW(L"Settings", L"SmartKey", 0, iniPath.c_str());
	autoRejectKey = GetPrivateProfileIntW(L"Settings", L"AutoRejectKey", 0, iniPath.c_str());
	lobbyKey = GetPrivateProfileIntW(L"Settings", L"LobbyKey", 0, iniPath.c_str());
	imageScanKey = GetPrivateProfileIntW(L"Settings", L"ImageScanKey", 0, iniPath.c_str());
	{
		RECT tmp{};
		if (HotjoinTpl_LoadRect(tmp)) { g_hotjoinTplRect = tmp; }
		else { HotjoinTpl_DefaultRect(g_hotjoinTplRect); }
	}

	lobbyKey = GetPrivateProfileIntW(L"Settings", L"LobbyKey", 0, iniPath.c_str());

	// Stellaris launcher settings
	{
		wchar_t buf[1024] = L"";
		GetPrivateProfileStringW(L"Stellaris", L"RootDir", L"", buf, 1024, iniPath.c_str());
		g_rootDir = buf;
		g_useLauncher = GetPrivateProfileIntW(L"Stellaris", L"UseLauncher", 1, iniPath.c_str()) != 0;
		g_locatedOnce = GetPrivateProfileIntW(L"Stellaris", L"LocatedOnce", 0, iniPath.c_str()) != 0;
	}
}
void SaveSettings() {
	wchar_t keyStr[16] = {};
	swprintf_s(keyStr, L"%d", toggleKey);   WritePrivateProfileStringW(L"Settings", L"ToggleKey", keyStr, iniPath.c_str());
	swprintf_s(keyStr, L"%d", modifierKey); WritePrivateProfileStringW(L"Settings", L"ModifierKey", keyStr, iniPath.c_str());
	swprintf_s(keyStr, L"%d", macro1Key);   WritePrivateProfileStringW(L"Settings", L"M1", keyStr, iniPath.c_str());
	swprintf_s(keyStr, L"%d", macro2Key);   WritePrivateProfileStringW(L"Settings", L"M2", keyStr, iniPath.c_str());
	swprintf_s(keyStr, L"%d", macro3Key);   WritePrivateProfileStringW(L"Settings", L"M3", keyStr, iniPath.c_str());
	swprintf_s(keyStr, L"%d", copyKey);     WritePrivateProfileStringW(L"Settings", L"CopyKey", keyStr, iniPath.c_str());
	swprintf_s(keyStr, L"%d", smartKey);    WritePrivateProfileStringW(L"Settings", L"SmartKey", keyStr, iniPath.c_str());
	swprintf_s(keyStr, L"%d", autoRejectKey);   WritePrivateProfileStringW(L"Settings", L"AutoRejectKey", keyStr, iniPath.c_str());
	swprintf_s(keyStr, L"%d", lobbyKey);   WritePrivateProfileStringW(L"Settings", L"LobbyKey", keyStr, iniPath.c_str());
	swprintf_s(keyStr, L"%d", imageScanKey);   WritePrivateProfileStringW(L"Settings", L"ImageScanKey", keyStr, iniPath.c_str());
	// Persist Hotjoin template rectangle as "TplRect"
	{
		wchar_t tpl[128];
		swprintf_s(tpl, L"%d,%d,%d,%d", g_hotjoinTplRect.left, g_hotjoinTplRect.top, g_hotjoinTplRect.right, g_hotjoinTplRect.bottom);
		WritePrivateProfileStringW(L"Hotjoin", L"TplRect", tpl, iniPath.c_str());
	}


	// Stellaris launcher settings
	{
		WritePrivateProfileStringW(L"Stellaris", L"RootDir", g_rootDir.c_str(), iniPath.c_str());
		WritePrivateProfileStringW(L"Stellaris", L"UseLauncher", g_useLauncher ? L"1" : L"0", iniPath.c_str());
		WritePrivateProfileStringW(L"Stellaris", L"LocatedOnce", g_locatedOnce ? L"1" : L"0", iniPath.c_str());
	}
}
Image* LoadPNGFromResource(PCWSTR name, PCWSTR type) {
	HRSRC res = FindResource(nullptr, name, type);
	if (!res) return nullptr;
	DWORD size = SizeofResource(nullptr, res);
	HGLOBAL hResData = LoadResource(nullptr, res);
	if (!hResData) return nullptr;
	void* pData = LockResource(hResData);
	if (!pData) return nullptr;

	HGLOBAL hBuffer = GlobalAlloc(GMEM_MOVEABLE, size);
	if (!hBuffer) return nullptr;
	void* pBuffer = GlobalLock(hBuffer);
	memcpy(pBuffer, pData, size);
	GlobalUnlock(hBuffer);

	IStream* stream = nullptr;
	CreateStreamOnHGlobal(hBuffer, TRUE, &stream);
	return stream ? Image::FromStream(stream) : nullptr;
}
void UpdateOverlayImage() {
	if (!g_logo) g_logo = LoadPNGFromResource(L"StuddyLogoPNG", RT_RCDATA);
	HDC hScreen = GetDC(NULL);
	if (!g_hLayeredDC) g_hLayeredDC = CreateCompatibleDC(hScreen);
	RECT rc; GetClientRect(g_hwnd, &rc); int width = rc.right - rc.left, height = rc.bottom - rc.top;
	if (!g_hLayeredBitmap || width != g_layerWidth || height != g_layerHeight) {
		if (g_hLayeredBitmap) { DeleteObject(g_hLayeredBitmap); g_hLayeredBitmap = nullptr; }
		BITMAPINFO bmi{}; bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		bmi.bmiHeader.biWidth = width; bmi.bmiHeader.biHeight = -height;
		bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32; bmi.bmiHeader.biCompression = BI_RGB;
		void* pvBits = nullptr;
		g_hLayeredBitmap = CreateDIBSection(hScreen, &bmi, DIB_RGB_COLORS, &pvBits, NULL, 0);
		SelectObject(g_hLayeredDC, g_hLayeredBitmap);
		g_layerWidth = width; g_layerHeight = height;
	}
	DrawOverlay(g_hwnd, g_hLayeredDC, g_logo);
	POINT ptSrc = { 0,0 }; SIZE sizeWnd = { width, height };
	RECT wnd; GetWindowRect(g_hwnd, &wnd);
	POINT ptDst = { wnd.left, wnd.top };
	BLENDFUNCTION blend{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
	UpdateLayeredWindow(g_hwnd, hScreen, &ptDst, &sizeWnd, g_hLayeredDC, &ptSrc, 0, &blend, ULW_ALPHA);
	ReleaseDC(NULL, hScreen);
}
LRESULT CALLBACK WindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
	POINT pt{};

	switch (uMsg) {
	case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(hwnd, &ps); EndPaint(hwnd, &ps); UpdateOverlayImage(); if (currentTab == 1) BringOverlayTextboxToFront(); return 0; }
	case WM_ERASEBKGND: return 0;

	case WM_LBUTTONDOWN: {
		GetCursorPos(&pt); ScreenToClient(hwnd, &pt);
		bool hitUI = false;
		// Main Info Kiosk scrollbar takes precedence on Main tab
		if (currentTab == 0) {
			if (HandleMainInfoMouse(WM_LBUTTONDOWN, wParam, lParam)) { hitUI = true; return 0; }
		}

		// Lobby panel hit-test to allow editing inputs
		if (currentTab == 2) {
			RECT _lobbyPanel = { 40, 280, 40 + 720, 280 + 180 };
			if (PtInRect(&_lobbyPanel, pt)) {
				hitUI = true;
				LobbyTab_HandleMouse(WM_LBUTTONDOWN, wParam, lParam);
				BringLobbyOverlayTextboxToFront();
			}
		}

		// Also allow clicks in the header strip where the Lobby "Test" button + timer live
		// Header band = from the thin white line (y=52) down to top panel (y=70), across the Lobby width.
		RECT _lobbyHeader = { 40, 52, 40 + 720, 70 };
		if (currentTab == 2 && PtInRect(&_lobbyHeader, pt)) {
			hitUI = true;
			LobbyTab_HandleMouse(WM_LBUTTONDOWN, wParam, lParam);
			BringLobbyOverlayTextboxToFront();
		}
		// Handle kiosk clicks before window-drag logic
		if (HandleMainInfoMouse(WM_LBUTTONDOWN, wParam, lParam)) return 0;
		for (int i = 0; i < 3; ++i) if (PtInRect(&tabRects[i], pt)) hitUI = true;
		if (PtInRect(&closeButton, pt)) hitUI = true;
		if (currentTab == 0 && (PtInRect(&modifierButton, pt) || PtInRect(&disableModifierButton, pt))) hitUI = true;
		if (currentTab == 0 && (PtInRect(&hotkeyButton, pt) || PtInRect(&disableKeyButton, pt))) hitUI = true;
		if (currentTab == 0 && (PtInRect(&copyKeyButton, pt) || PtInRect(&disableCopyButton, pt))) hitUI = true;
		if (currentTab == 0 && (PtInRect(&smartKeyButton, pt) || PtInRect(&disableSmartButton, pt))) hitUI = true;
		if (currentTab == 0 && (PtInRect(&autoRejectKeyButton, pt) || PtInRect(&disableAutoRejectButton, pt))) hitUI = true;
		if (currentTab == 0 && PtInRect(&customAutoRejectButton, pt)) hitUI = true;

		// Start Game bar hit-test (Main tab)
		if (currentTab == 0) {
			if (PtInRect(&g_startBtnRect, pt) || PtInRect(&g_browseRect, pt) || PtInRect(&g_launcherRect, pt)) hitUI = true;
		}

		if (!hitUI) {
			if (currentTab == 1) { FormatTab_HandleMouse(WM_LBUTTONDOWN, wParam, lParam); BringOverlayTextboxToFront(); }
			ReleaseCapture(); SendMessage(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0); return 0;
		}
		for (int i = 0; i < 3; ++i) if (PtInRect(&tabRects[i], pt)) {
			currentTab = i;
			// Cancel any pending hotkey assignment when leaving Main
			waitingForModifier = waitingForCopy = waitingForKey = waitingForMacro1 = waitingForMacro2 = waitingForMacro3 = false;
			UpdateOverlayImage();

			if (currentTab == 1) {
				SetTextboxOverlayVisible(true);
				SetTextboxOverlayHotkeyVisible(true);
				BringOverlayTextboxToFront();
				SetLobbyTextboxOverlayVisible(false);
				SetLobbyTextboxOverlayHotkeyVisible(false);
			}
			else if (currentTab == 2) {
				SetLobbyTextboxOverlayVisible(true);
				SetLobbyTextboxOverlayHotkeyVisible(true);
				BringLobbyOverlayTextboxToFront();
				SetTextboxOverlayVisible(false);
				SetTextboxOverlayHotkeyVisible(false);
			}
			else {
				// Main tab
				SetTextboxOverlayVisible(false);
				SetTextboxOverlayHotkeyVisible(false);
				SetLobbyTextboxOverlayVisible(false);
				SetLobbyTextboxOverlayHotkeyVisible(false);
			}

			SyncChildWindowsVisibility();
			return 0;
		}		if (PtInRect(&closeButton, pt)) { PostQuitMessage(0); return 0; }
		if (currentTab == 0 && PtInRect(&modifierButton, pt)) { waitingForModifier = true; waitingForKey = waitingForMacro1 = waitingForMacro2 = waitingForMacro3 = false; UpdateOverlayImage(); return 0; }
		if (currentTab == 0 && PtInRect(&disableModifierButton, pt)) { modifierKey = 0; SaveSettings(); UpdateOverlayImage(); return 0; }if (currentTab == 0 && PtInRect(&hotkeyButton, pt)) { waitingForKey = true; waitingForModifier = waitingForMacro1 = waitingForMacro2 = waitingForMacro3 = false; UpdateOverlayImage(); return 0; }
		if (currentTab == 0 && PtInRect(&disableKeyButton, pt)) { toggleKey = 0; SaveSettings(); UpdateOverlayImage(); return 0; }RECT _copyInflated = copyKeyButton; InflateRect(&_copyInflated, 6, 6);
		if (currentTab == 0 && PtInRect(&_copyInflated, pt)) { waitingForCopy = true; waitingForKey = false; waitingForModifier = false; waitingForMacro1 = waitingForMacro2 = waitingForMacro3 = false; UpdateOverlayImage(); return 0; }
		if (currentTab == 0 && PtInRect(&disableCopyButton, pt)) { copyKey = 0; SaveSettings(); UpdateOverlayImage(); return 0; }
		RECT _smartInflated = smartKeyButton; InflateRect(&_smartInflated, 6, 6);
		if (currentTab == 0 && PtInRect(&_smartInflated, pt)) { waitingForSmart = true; waitingForKey = waitingForCopy = waitingForModifier = waitingForMacro1 = waitingForMacro2 = waitingForMacro3 = false; UpdateOverlayImage(); return 0; }
		if (currentTab == 0 && PtInRect(&disableSmartButton, pt)) { smartKey = 0; SaveSettings(); UpdateOverlayImage(); return 0; }
		RECT _arInflated = autoRejectKeyButton; InflateRect(&_arInflated, 6, 6);
		if (currentTab == 0 && PtInRect(&_arInflated, pt)) { waitingForAutoReject = true; waitingForModifier = waitingForCopy = waitingForKey = waitingForMacro1 = waitingForMacro2 = waitingForMacro3 = waitingForSmart = false; UpdateOverlayImage(); return 0; }
		if (currentTab == 0 && PtInRect(&disableAutoRejectButton, pt)) { autoRejectKey = 0; SaveSettings(); UpdateOverlayImage(); return 0; }if (HandleMainInfoMouse(WM_LBUTTONDOWN, wParam, lParam)) return 0;

		// Custom Auto Reject "C" button (no-op for now)
		if (currentTab == 0 && PtInRect(&customAutoRejectButton, pt)) { HotjoinTpl_Show(); return 0; }

		// Handle Start Game bar clicks
		if (currentTab == 0) {
			if (PtInRect(&g_browseRect, pt)) {
				std::wstring out;
				if (PickStellarisExe(out)) { g_rootDir = out; g_locatedOnce = true; g_startState = StartBtnState::Ready; SaveStellarisSettings(); UpdateOverlayImage(); }
				return 0;
			}
			if (PtInRect(&g_launcherRect, pt)) {
				g_useLauncher = !g_useLauncher; SaveStellarisSettings(); UpdateOverlayImage(); return 0;
			}
			if (PtInRect(&g_startBtnRect, pt)) {
				if (g_startState == StartBtnState::Scanning) return 0;
				if (g_startState == StartBtnState::NotFound) {
					std::wstring out;
					if (PickStellarisExe(out)) { g_rootDir = out; g_locatedOnce = true; g_startState = StartBtnState::Ready; SaveStellarisSettings(); UpdateOverlayImage(); }
					return 0;
				}
				if (g_startState == StartBtnState::Ready) {
					LaunchStellaris(g_rootDir, g_useLauncher);
					return 0;
				}
			}
		}
		return 0;
	}
	case WM_CHAR:
		if (currentTab == 1) { FormatTab_HandleChar(wParam); UpdateOverlayImage(); BringOverlayTextboxToFront(); return 0; }
		if (currentTab == 2) { LobbyTab_HandleChar(wParam);  UpdateOverlayImage(); BringLobbyOverlayTextboxToFront(); return 0; }
		break;

	case WM_KEYDOWN:
		if (currentTab == 1) { FormatTab_HandleKeyDown(wParam); UpdateOverlayImage(); BringOverlayTextboxToFront(); return 0; }
		if (currentTab == 2) { LobbyTab_HandleKeyDown(wParam);  UpdateOverlayImage(); BringLobbyOverlayTextboxToFront(); return 0; }
		break;

	case WM_KEYUP:
		if (currentTab == 1) { FormatTab_HandleKeyDown(wParam); return 0; }
		if (currentTab == 2) { LobbyTab_HandleKeyDown(wParam);  return 0; }
		break;

	case WM_MOUSEMOVE:
	case WM_LBUTTONUP:
		if (currentTab == 0) { if (HandleMainInfoMouse(uMsg, wParam, lParam)) return 0; }
		if (currentTab == 1) { FormatTab_HandleMouse(WM_LBUTTONUP, wParam, lParam); BringOverlayTextboxToFront(); return 0; }
		if (currentTab == 2) { LobbyTab_HandleMouse(WM_LBUTTONUP, wParam, lParam);  BringLobbyOverlayTextboxToFront(); return 0; }
		break;

	case WM_MOUSEWHEEL:
		if (currentTab == 0) { if (HandleMainInfoMouse(uMsg, wParam, lParam)) return 0; }
		if (currentTab == 1) { FormatTab_HandleMouse(uMsg, wParam, lParam); BringOverlayTextboxToFront(); return 0; }
		if (currentTab == 2) { LobbyTab_HandleMouse(uMsg, wParam, lParam);  BringLobbyOverlayTextboxToFront(); return 0; }
		break;

	case WM_SETFOCUS:
	case WM_KILLFOCUS:
		if (currentTab == 1) { FormatTab_HandleFocus(uMsg, wParam, lParam); return 0; }
		if (currentTab == 2) { LobbyTab_HandleFocus(uMsg, wParam, lParam); return 0; }
		break;

	case WM_MOVE:
	case WM_MOVING:
		UpdateTextboxOverlayPosition(hwnd);
		UpdateLobbyTextboxOverlayPosition(hwnd);   // NEW
		break;
	case WM_DESTROY:
		if (g_logo) { delete g_logo; g_logo = nullptr; }
		if (g_hLayeredBitmap) { DeleteObject(g_hLayeredBitmap); g_hLayeredBitmap = nullptr; }
		if (g_hLayeredDC) { DeleteDC(g_hLayeredDC); g_hLayeredDC = nullptr; }
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProc(hwnd, uMsg, wParam, lParam);
}

// ------------------ Copy Snip (Windows OCR) ------------------
void StartCopySnip() {
	if (g_snipActive) return;
	static ATOM s_atom = 0;
	if (!s_atom) {
		WNDCLASSW wc{}; wc.lpfnWndProc = SnipWndProc; wc.hInstance = hInst;
		wc.lpszClassName = L"StuddySnipOverlay"; wc.hCursor = LoadCursor(nullptr, IDC_CROSS);
		s_atom = RegisterClassW(&wc);
	}
	HMONITOR mon = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST);
	MONITORINFO mi{ sizeof(mi) }; GetMonitorInfo(mon, &mi);
	int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
	int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
	int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
	int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);

	g_snipWnd = CreateWindowExW(
		WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
		L"StuddySnipOverlay", L"", WS_POPUP,
		vx, vy, vw, vh,
		nullptr, nullptr, hInst, nullptr);
	if (!g_snipWnd) return;
	SetLayeredWindowAttributes(g_snipWnd, 0, 64, LWA_ALPHA);
	g_snipActive = true;
	g_prevRect = { 0,0,0,0 }; g_snipStart = { 0,0 }; g_snipEnd = { 0,0 }; ShowWindow(g_snipWnd, SW_SHOW);
	UpdateWindow(g_snipWnd);
	CopyModeBadge_Show(true);
}

LRESULT CALLBACK SnipWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	switch (msg) {
	case WM_ERASEBKGND: return 0;
	case WM_SHOWWINDOW: /*wrap_lite*/ Smart_RewrapToWidth(); Smart_UpdateLayout(1); return 0;
	case WM_LBUTTONDOWN: {
		SetCapture(hwnd);
		POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		g_prevRect = { 0,0,0,0 };
		g_snipStart = g_snipEnd = pt;
		return 0;
	}
	case WM_MOUSEMOVE: {
		if (wParam & MK_LBUTTON) {
			POINT cur{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
			RECT now{ min(g_snipStart.x, cur.x), min(g_snipStart.y, cur.y),
					  max(g_snipStart.x, cur.x), max(g_snipStart.y, cur.y) };
			HDC hdc = GetDC(hwnd);
			int old = SetROP2(hdc, R2_NOTXORPEN);
			HPEN pen = CreatePen(PS_SOLID, 2, RGB(0, 120, 215));
			HPEN oldPen = (HPEN)SelectObject(hdc, pen);
			HBRUSH oldBr = (HBRUSH)SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
			if (!IsRectEmpty(&g_prevRect)) {
				Rectangle(hdc, g_prevRect.left, g_prevRect.top, g_prevRect.right, g_prevRect.bottom);
			}
			Rectangle(hdc, now.left, now.top, now.right, now.bottom);
			SelectObject(hdc, oldBr);
			SelectObject(hdc, oldPen);
			DeleteObject(pen);
			SetROP2(hdc, old);
			ReleaseDC(hwnd, hdc);
			g_prevRect = now;
			g_snipEnd = cur;
		}
		return 0;
	}
	case WM_LBUTTONUP: {
		ReleaseCapture();

		// NEW: convert overlay-client points → screen coords
		POINT s = g_snipStart, e = g_snipEnd;
		ClientToScreen(hwnd, &s);
		ClientToScreen(hwnd, &e);

		RECT r{ min(s.x, e.x), min(s.y, e.y), max(s.x, e.x), max(s.y, e.y) };
		ShowWindow(hwnd, SW_HIDE);
		Sleep(50);
		CopyModeBadge_Show(false);
		if ((r.right - r.left) > 2 && (r.bottom - r.top) > 2) {
			if (HBITMAP hbmp = CaptureScreenRect(r)) {
				std::wstring __copied;
				bool __ok = OcrBitmapToClipboard(hbmp, &__copied);
				DeleteObject(hbmp);
				if (__ok && !__copied.empty()) ShowCopyToast(__copied);
			}
		}
		g_snipActive = false;
		DestroyWindow(hwnd);
		return 0;
	}

	case WM_KEYDOWN:
		if (wParam == VK_ESCAPE) { g_snipActive = false; CopyModeBadge_Show(false); DestroyWindow(hwnd); return 0; }
		break;
	case WM_PAINT: {
		PAINTSTRUCT ps; HDC hdc = BeginPaint(hwnd, &ps);
		RECT rc; GetClientRect(hwnd, &rc);
		// Single thin orange outline around popup (no fill)
		HBRUSH b = CreateSolidBrush(RGB(255, 140, 0));
		FrameRect(hdc, &rc, b);
		DeleteObject(b);
		EndPaint(hwnd, &ps);
		return 0;
	}
	case WM_DESTROY:
		if (GetCapture() == hwnd) ReleaseCapture();
		return 0;
	}
	return DefWindowProc(hwnd, msg, wParam, lParam);
}

static HBITMAP CaptureScreenRect(const RECT& r) {
	HDC hdcScreen = GetDC(NULL);
	HDC hdcMem = CreateCompatibleDC(hdcScreen);
	int w = r.right - r.left;
	int h = r.bottom - r.top;
	HBITMAP hbmp = CreateCompatibleBitmap(hdcScreen, w, h);
	HGDIOBJ old = SelectObject(hdcMem, hbmp);
	BitBlt(hdcMem, 0, 0, w, h, hdcScreen, r.left, r.top, SRCCOPY);
	SelectObject(hdcMem, old);
	DeleteDC(hdcMem);
	ReleaseDC(NULL, hdcScreen);
	return hbmp;
}

// ================== Auto Reject / Hotjoin loop implementation ==================
// Load the reference image for the Stellaris Hotjoin popup. Returns true on success.
static bool HotjoinReject_LoadReference() {
	if (g_hotjoinRefBmp) return true;
	Image* img = LoadPNGFromResource(MAKEINTRESOURCE(IDB_HOTJOIN_POPUP), RT_RCDATA);
	if (!img) return false;
	UINT w = (UINT)img->GetWidth();
	UINT h = (UINT)img->GetHeight();
	g_hotjoinRefBmp = new Gdiplus::Bitmap(w, h, PixelFormat32bppARGB);
	{
		Graphics g(g_hotjoinRefBmp);
		g.DrawImage(img, 0, 0, (INT)w, (INT)h);
	}
	delete img;
	return true;
}

// Create the always-on badge window that shows "Hotjoin Disabled" in the top-right corner.
static void EnsureHotjoinBadgeWindow() {
	if (g_hHotjoinBadge) return;
	WNDCLASSW wc{};
	wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)->LRESULT {
		switch (msg) {
		case WM_ERASEBKGND: return 0;
		case WM_PAINT: {
			PAINTSTRUCT ps;
			HDC hdc = BeginPaint(hwnd, &ps);
			RECT rc;
			GetClientRect(hwnd, &rc);
			BITMAPINFO bi{};
			bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
			bi.bmiHeader.biWidth = rc.right - rc.left;
			bi.bmiHeader.biHeight = -(rc.bottom - rc.top);
			bi.bmiHeader.biPlanes = 1;
			bi.bmiHeader.biBitCount = 32;
			bi.bmiHeader.biCompression = BI_RGB;
			void* bits = nullptr;
			HDC memDC = CreateCompatibleDC(hdc);
			HBITMAP memBMP = CreateDIBSection(memDC, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
			HGDIOBJ oldBMP = SelectObject(memDC, memBMP);
			HBRUSH bk = CreateSolidBrush(RGB(0, 0, 0));
			FillRect(memDC, &rc, bk);
			DeleteObject(bk);
			HPEN pen = CreatePen(PS_SOLID, 2, RGB(0, 200, 0));
			HGDIOBJ oldP = SelectObject(memDC, pen);
			HGDIOBJ oldB = SelectObject(memDC, GetStockObject(NULL_BRUSH));
			Rectangle(memDC, 0, 0, rc.right, rc.bottom);
			SelectObject(memDC, oldB);
			SelectObject(memDC, oldP);
			DeleteObject(pen);
			SetBkMode(memDC, TRANSPARENT);
			SetTextColor(memDC, RGB(0, 200, 0));
			HFONT hf = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
			HFONT oldF = (HFONT)SelectObject(memDC, hf);
			const wchar_t* msgTxt = L"Hotjoin Disabled";
			DrawTextW(memDC, msgTxt, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
			SelectObject(memDC, oldF);
			BitBlt(hdc, 0, 0, rc.right - rc.left, rc.bottom - rc.top, memDC, 0, 0, SRCCOPY);
			SelectObject(memDC, oldBMP);
			DeleteObject(memBMP);
			DeleteDC(memDC);
			EndPaint(hwnd, &ps);
			return 0;
		}
		case WM_DESTROY:
			return 0;
		}
		return DefWindowProc(hwnd, msg, wParam, lParam);
		};
	wc.hInstance = hInst;
	wc.lpszClassName = L"StuddyHotjoinBadge";
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	RegisterClassW(&wc);
	const int wBadge = 180;
	const int hBadge = 32;
	int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
	int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
	int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
	int margin = 12;
	int x = vx + vw - wBadge - margin;
	int y = vy + margin + 40;
	DWORD ex = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
	DWORD st = WS_POPUP;
	g_hHotjoinBadge = CreateWindowExW(ex, wc.lpszClassName, L"", st, x, y, wBadge, hBadge, nullptr, nullptr, wc.hInstance, nullptr);
	if (g_hHotjoinBadge) {
		SetLayeredWindowAttributes(g_hHotjoinBadge, 0, (BYTE)235, LWA_ALPHA);
	}
}

static void HotjoinBadge_Show(bool show) {
	if (show) {
		EnsureHotjoinBadgeWindow();
		if (g_hHotjoinBadge) ShowWindow(g_hHotjoinBadge, SW_SHOWNOACTIVATE);
	}
	else {
		if (g_hHotjoinBadge) ShowWindow(g_hHotjoinBadge, SW_HIDE);
	}
}

static bool HotjoinReject_DoScan() {
	if (g_hotjoinTplActive || g_snipActive) return false;
	int wR = g_hotjoinTplRect.right - g_hotjoinTplRect.left;
	int hR = g_hotjoinTplRect.bottom - g_hotjoinTplRect.top;
	if (wR <= 2 || hR <= 2) return false;
	if (!HotjoinReject_LoadReference()) return false;
	HBITMAP hbmp2 = CaptureScreenRect(g_hotjoinTplRect);
	if (!hbmp2) return false;
	Gdiplus::Bitmap regionBmp(hbmp2, NULL);
	DeleteObject(hbmp2);
	const int S = 48;
	Gdiplus::Bitmap smallRegion(S, S, PixelFormat32bppARGB);
	Gdiplus::Bitmap smallRef(S, S, PixelFormat32bppARGB);
	{
		Gdiplus::Graphics gr(&smallRegion);
		gr.SetInterpolationMode(InterpolationModeHighQualityBilinear);
		gr.DrawImage(&regionBmp, 0, 0, S, S);
	}
	{
		Gdiplus::Graphics gr(&smallRef);
		gr.SetInterpolationMode(InterpolationModeHighQualityBilinear);
		gr.DrawImage(g_hotjoinRefBmp, 0, 0, S, S);
	}
	Gdiplus::Rect lockRect(0, 0, S, S);
	Gdiplus::BitmapData dataReg{};
	Gdiplus::BitmapData dataRef{};
	smallRegion.LockBits(&lockRect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &dataReg);
	smallRef.LockBits(&lockRect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &dataRef);
	double sum = 0.0;
	for (int y = 0; y < S; ++y) {
		const BYTE* rowReg = (const BYTE*)dataReg.Scan0 + y * dataReg.Stride;
		const BYTE* rowRef = (const BYTE*)dataRef.Scan0 + y * dataRef.Stride;
		for (int x = 0; x < S; ++x) {
			const BYTE* pxReg = rowReg + x * 4;
			const BYTE* pxRef = rowRef + x * 4;
			int bdiff = (int)pxReg[0] - (int)pxRef[0];
			int gdiff = (int)pxReg[1] - (int)pxRef[1];
			int rdiff = (int)pxReg[2] - (int)pxRef[2];
			sum += (double)(bdiff * bdiff + gdiff * gdiff + rdiff * rdiff);
		}
	}
	smallRegion.UnlockBits(&dataReg);
	smallRef.UnlockBits(&dataRef);
	double denom = (double)S * S * 3.0 * 255.0 * 255.0;
	double mse = sum / denom;
	// --- tightened matcher + stability ---
	static int s_consecutive = 0;
	const double MATCH_THRESHOLD = 0.035; // was 0.08 (color MSE)
	if (mse > MATCH_THRESHOLD) { s_consecutive = 0; return false; }

	// Luma-only cross-check to reject color coincidences
	Gdiplus::Rect lockRect2(0, 0, S, S);
	Gdiplus::BitmapData dr2{}, df2{};
	smallRegion.LockBits(&lockRect2, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &dr2);
	smallRef.LockBits(&lockRect2, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &df2);

	double sumY = 0.0;
	for (int y = 0; y < S; ++y) {
		const BYTE* rr = (const BYTE*)dr2.Scan0 + y * dr2.Stride;
		const BYTE* rf = (const BYTE*)df2.Scan0 + y * df2.Stride;
		for (int x = 0; x < S; ++x) {
			const BYTE* pr = rr + x * 4; // BGRA
			const BYTE* pf = rf + x * 4;
			double Yr = 0.2126 * pr[2] + 0.7152 * pr[1] + 0.0722 * pr[0];
			double Yf = 0.2126 * pf[2] + 0.7152 * pf[1] + 0.0722 * pf[0];
			double d = Yr - Yf; sumY += d * d;
		}
	}
	smallRegion.UnlockBits(&dr2);
	smallRef.UnlockBits(&df2);

	double mseY = sumY / (double)(S * S * 255.0 * 255.0);
	const double LUMA_THRESHOLD = 0.020;
	if (mseY > LUMA_THRESHOLD) { s_consecutive = 0; return false; }


	// ===== SECONDARY GATE: OCR must see "Confirm" in the larger inner box =====
	{
		RECT inner = g_hotjoinTplRect;
		InflateRect(&inner, -kTplPen, -kTplPen);
		LONG iW = inner.right - inner.left; if (iW < 1) iW = 1;
		LONG iH = inner.bottom - inner.top; if (iH < 1) iH = 1;
		auto PctRect = [&](double xp, double yp, double wp, double hp)->RECT {
			int x0 = inner.left + (int)llround((double)iW * xp);
			int y0 = inner.top + (int)llround((double)iH * yp);
			int w0 = (int)llround((double)iW * wp);
			int h0 = (int)llround((double)iH * hp);
			return RECT{ x0, y0, x0 + w0, y0 + h0 };
			};
		RECT rTL = PctRect(TL_XPCT, TL_YPCT, TL_WPCT, TL_HPCT);
		RECT rB = PctRect(BC_XPCT, BC_YPCT, BC_WPCT, BC_HPCT);
		RECT rOCR = ((rB.right - rB.left) * (rB.bottom - rB.top) >= (rTL.right - rTL.left) * (rTL.bottom - rTL.top)) ? rB : rTL;
		InflateRect(&rOCR, -max(2, kTplPen), -max(2, kTplPen));
		HBITMAP hb = CaptureScreenRect(rOCR);
		if (!hb) { s_consecutive = 0; return false; }
		std::wstring otext;
		if (!OcrBitmapToText(hb, &otext)) { DeleteObject(hb); s_consecutive = 0; return false; }
		DeleteObject(hb);
		if (otext.empty() || !LooksLikeConfirm(otext)) { s_consecutive = 0; return false; }
	}
	// ===== BOTH GATES PASSED: require 2 consecutive frames =====
	if (++s_consecutive < 2) { return false; }
	s_consecutive = 0; // confirmed; proceed

	POINT saved{};

	GetCursorPos(&saved);
	RECT inner = g_hotjoinTplRect;
	InflateRect(&inner, -kTplPen, -kTplPen);
	LONG iW = inner.right - inner.left; if (iW < 1) iW = 1;
	LONG iH = inner.bottom - inner.top; if (iH < 1) iH = 1;
	auto PctRect = [&](double xp, double yp, double wp, double hp)->RECT {
		int x0 = inner.left + (int)llround((double)iW * xp);
		int y0 = inner.top + (int)llround((double)iH * yp);
		int w0 = (int)llround((double)iW * wp);
		int h0 = (int)llround((double)iH * hp);
		return RECT{ x0, y0, x0 + w0, y0 + h0 };
		};
	RECT rTL = PctRect(TL_XPCT, TL_YPCT, TL_WPCT, TL_HPCT);
	RECT rB = PctRect(BC_XPCT, BC_YPCT, BC_WPCT, BC_HPCT);
	POINT pt1{ rTL.left + (rTL.right - rTL.left) / 2, rTL.top + (rTL.bottom - rTL.top) / 2 };
	POINT pt2{ rB.left + (rB.right - rB.left) / 2, rB.top + (rB.bottom - rB.top) / 2 };
	SetCursorPos(pt1.x, pt1.y);
	{
		INPUT in[2]{};
		in[0].type = INPUT_MOUSE;
		in[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
		in[1].type = INPUT_MOUSE;
		in[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
		SendInput(2, in, sizeof(INPUT));
	}
	Sleep(10);
	SetCursorPos(pt2.x, pt2.y);
	{
		INPUT in[2]{};
		in[0].type = INPUT_MOUSE;
		in[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
		in[1].type = INPUT_MOUSE;
		in[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
		SendInput(2, in, sizeof(INPUT));
	}
	Sleep(10);
	SetCursorPos(saved.x, saved.y);
	return true;
}

static VOID CALLBACK HotjoinReject_TickProc(HWND, UINT, UINT_PTR, DWORD) {
	LONG nowEpoch = g_hotjoinRejectLoopEpoch;
	(void)nowEpoch;
	if (!g_hotjoinRejectActive) {
		if (g_hotjoinRejectTimer) { KillTimer(nullptr, g_hotjoinRejectTimer); g_hotjoinRejectTimer = 0; }
		return;
	}
	if (g_hotjoinRejectActiveEpoch != g_hotjoinRejectLoopEpoch) return;
	DWORD now = GetTickCount();
	if (now < g_hotjoinRejectNextAllowedTick) return;
	if (HotjoinReject_DoScan()) {
		g_hotjoinRejectNextAllowedTick = now + g_hotjoinCooldownMs;
	}
}

static void HotjoinReject_Start() {
	if (g_hotjoinRejectActive) return;
	InterlockedIncrement(&g_hotjoinRejectLoopEpoch);
	g_hotjoinRejectActiveEpoch = g_hotjoinRejectLoopEpoch;
	g_hotjoinRejectActive = true;
	g_hotjoinRejectNextAllowedTick = GetTickCount();
	HotjoinBadge_Show(true);
	if (!g_hotjoinRejectTimer) {
		g_hotjoinRejectTimer = SetTimer(nullptr, 0, 50, HotjoinReject_TickProc);
	}
}

static void HotjoinReject_Stop() {
	g_hotjoinRejectActive = false;
	InterlockedIncrement(&g_hotjoinRejectLoopEpoch);
	if (g_hotjoinRejectTimer) {
		KillTimer(nullptr, g_hotjoinRejectTimer);
		g_hotjoinRejectTimer = 0;
	}
	HotjoinBadge_Show(false);
}

static void HotjoinReject_Toggle() {
	if (g_hotjoinRejectActive) HotjoinReject_Stop();
	else HotjoinReject_Start();
}

// Convert an HBITMAP (32bpp) to SoftwareBitmap and run Windows OCR on a dedicated STA thread.
// On success with non-empty text, writes CF_UNICODETEXT to clipboard and returns true.
static bool OcrBitmapToClipboard(HBITMAP hbmp, std::wstring* outText) {
	BITMAP bm{};
	if (!GetObject(hbmp, sizeof(bm), &bm)) return false;
	int w = bm.bmWidth;
	int h = bm.bmHeight;

	// Pull pixels as top-down 32bpp BGRA
	BITMAPINFO bi{};
	bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bi.bmiHeader.biWidth = w;
	bi.bmiHeader.biHeight = -h; // top-down
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	bi.bmiHeader.biCompression = BI_RGB;

	std::vector<uint8_t> bgra((size_t)w * h * 4);
	HDC hdc = GetDC(NULL);
	int got = GetDIBits(hdc, hbmp, 0, h, bgra.data(), &bi, DIB_RGB_COLORS);
	ReleaseDC(NULL, hdc);
	if (got != h) return false;

	// Run OCR on a fresh STA thread to satisfy WinRT's STA requirement reliably.
	std::wstring text;
	HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);

	struct ThreadArgs { std::vector<uint8_t>* bgra; int w; int h; std::wstring* out; HANDLE done; };

	// --- Adaptive upscale for OCR (nearest-neighbor, max-accuracy preset) ---
	std::vector<uint8_t> bgra_scaled;
	int ow = w, oh = h;

	// Helper to apply integer NN scale (2x/3x/4x)
	auto nn_scale = [&](int sx) {
		int dw = ow * sx, dh = oh * sx;
		std::vector<uint8_t> tmp(size_t(dw) * dh * 4);
		for (int y = 0; y < dh; ++y) {
			int sy = y / sx;
			const uint8_t* src_row = (ow == w && oh == h ? bgra.data()
				: bgra_scaled.data()) + size_t(sy) * ow * 4;
			uint8_t* dst_row = tmp.data() + size_t(y) * dw * 4;
			for (int x = 0; x < dw; ++x) {
				int sxp = x / sx;
				const uint8_t* sp = src_row + size_t(sxp) * 4;
				uint8_t* dp = dst_row + size_t(x) * 4;
				dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 0xFF;
			}
		}
		bgra_scaled.swap(tmp);
		ow = dw; oh = dh;
		};

	// Target short side ≈ 512 px; cap at 4×.
	// (If you prefer a lighter preset, use 3×/<128, 2×/<192 instead.)
	int minDim = (w < h) ? w : h;
	if (minDim < 96)       nn_scale(4);
	else if (minDim < 144) nn_scale(3);
	else if (minDim < 256) nn_scale(2);

	// -------------------------------------------------------------------
	ThreadArgs args{ (ow == w && oh == h) ? &bgra : &bgra_scaled, ow, oh, &text, done };

	auto threadFunc = [](LPVOID lp) -> DWORD {
		ThreadArgs* a = reinterpret_cast<ThreadArgs*>(lp);
		CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
		winrt::init_apartment(winrt::apartment_type::single_threaded);
		RoInitialize(RO_INIT_SINGLETHREADED);

		try {
			wgi::SoftwareBitmap sbmp(wgi::BitmapPixelFormat::Bgra8, a->w, a->h, wgi::BitmapAlphaMode::Ignore);
			{
				wgi::BitmapBuffer buffer = sbmp.LockBuffer(wgi::BitmapBufferAccessMode::Write);
				auto reference = buffer.CreateReference();
				com_ptr<IMemoryBufferByteAccess> mba = reference.as<IMemoryBufferByteAccess>();
				uint8_t* data = nullptr;
				UINT32 capacity = 0;
				if (FAILED(mba->GetBuffer(&data, &capacity))) throw winrt::hresult_error(E_FAIL);
				auto desc = buffer.GetPlaneDescription(0);
				const uint8_t* src = a->bgra->data();
				for (int y = 0; y < (int)desc.Height; ++y) {
					memcpy(data + desc.StartIndex + y * desc.Stride, src + y * (a->w * 4), (size_t)a->w * 4);
				}
			}

			woc::OcrEngine engine = woc::OcrEngine::TryCreateFromUserProfileLanguages();
			if (!engine) {
				auto langs = woc::OcrEngine::AvailableRecognizerLanguages();
				for (uint32_t i = 0; i < langs.Size(); ++i) {
					wgl::Language lang = langs.GetAt(i);
					auto tag = lang.LanguageTag();
					if (tag == L"en-US" || tag == L"en") {
						engine = woc::OcrEngine::TryCreateFromLanguage(lang);
						if (engine) break;
					}
				}
			}
			if (engine) {
				woc::OcrResult result = engine.RecognizeAsync(sbmp).get();
				std::wstring t = result.Text().c_str();
				auto is_ws = [](wchar_t c) { return c <= L' ' || c == 0x200B || c == 0xFEFF; };
				t.erase(t.begin(), std::find_if(t.begin(), t.end(), [&](wchar_t c) { return !is_ws(c); }));
				while (!t.empty() && is_ws(t.back())) t.pop_back();
				*a->out = std::move(t);
			}
			else {
				*a->out = L"";
			}
		}
		catch (...) {
			*a->out = L"";
		}

		RoUninitialize();
		winrt::uninit_apartment();
		CoUninitialize();
		SetEvent(a->done);
		return 0;
		};

	HANDLE hThread = CreateThread(nullptr, 0, threadFunc, &args, 0, nullptr);
	if (!hThread) { CloseHandle(done); return false; }
	WaitForSingleObject(done, INFINITE);
	CloseHandle(hThread);
	CloseHandle(done);

	if (text.empty()) return false;

	if (outText) { *outText = text; }
	if (OpenClipboard(NULL)) {
		EmptyClipboard();
		size_t bytes = (text.size() + 1) * sizeof(wchar_t);
		HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
		if (hMem) {
			void* p = GlobalLock(hMem);
			memcpy(p, text.c_str(), bytes);
			GlobalUnlock(hMem);
			SetClipboardData(CF_UNICODETEXT, hMem);
			CloseClipboard();
			if (outText) *outText = text;
			return true;
		}
		// fallthrough if OpenClipboard failed
		if (outText) *outText = text;
		return true;
	}
	return false;
}

static bool OcrBitmapToText(HBITMAP hbmp, std::wstring* outText) {
	BITMAP bm{};
	if (!GetObject(hbmp, sizeof(bm), &bm)) return false;
	int w = bm.bmWidth;
	int h = bm.bmHeight;

	// Pull pixels as top-down 32bpp BGRA
	BITMAPINFO bi{};
	bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bi.bmiHeader.biWidth = w;
	bi.bmiHeader.biHeight = -h; // top-down
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	bi.bmiHeader.biCompression = BI_RGB;

	std::vector<uint8_t> bgra((size_t)w * h * 4);
	HDC hdc = GetDC(NULL);
	int got = GetDIBits(hdc, hbmp, 0, h, bgra.data(), &bi, DIB_RGB_COLORS);
	ReleaseDC(NULL, hdc);
	if (got != h) return false;

	// Run OCR on a fresh STA thread to satisfy WinRT's STA requirement reliably.
	std::wstring text;
	HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);

	struct ThreadArgs { std::vector<uint8_t>* bgra; int w; int h; std::wstring* out; HANDLE done; };

	// --- Adaptive upscale for OCR (nearest-neighbor, max-accuracy preset) ---
	std::vector<uint8_t> bgra_scaled;
	int ow = w, oh = h;

	// Helper to apply integer NN scale (2x/3x/4x)
	auto nn_scale = [&](int sx) {
		int dw = ow * sx, dh = oh * sx;
		std::vector<uint8_t> tmp(size_t(dw) * dh * 4);
		for (int y = 0; y < dh; ++y) {
			int sy = y / sx;
			const uint8_t* src_row = (ow == w && oh == h ? bgra.data()
				: bgra_scaled.data()) + size_t(sy) * ow * 4;
			uint8_t* dst_row = tmp.data() + size_t(y) * dw * 4;
			for (int x = 0; x < dw; ++x) {
				int sxp = x / sx;
				const uint8_t* sp = src_row + size_t(sxp) * 4;
				uint8_t* dp = dst_row + size_t(x) * 4;
				dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 0xFF;
			}
		}
		bgra_scaled.swap(tmp);
		ow = dw; oh = dh;
		};

	// Target short side ≈ 512 px; cap at 4×.
	// (If you prefer a lighter preset, use 3×/<128, 2×/<192 instead.)
	int minDim = (w < h) ? w : h;
	if (minDim < 96)       nn_scale(4);
	else if (minDim < 144) nn_scale(3);
	else if (minDim < 256) nn_scale(2);

	// -------------------------------------------------------------------
	ThreadArgs args{ (ow == w && oh == h) ? &bgra : &bgra_scaled, ow, oh, &text, done };

	auto threadFunc = [](LPVOID lp) -> DWORD {
		ThreadArgs* a = reinterpret_cast<ThreadArgs*>(lp);
		CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
		winrt::init_apartment(winrt::apartment_type::single_threaded);
		RoInitialize(RO_INIT_SINGLETHREADED);

		try {
			wgi::SoftwareBitmap sbmp(wgi::BitmapPixelFormat::Bgra8, a->w, a->h, wgi::BitmapAlphaMode::Ignore);
			{
				wgi::BitmapBuffer buffer = sbmp.LockBuffer(wgi::BitmapBufferAccessMode::Write);
				auto reference = buffer.CreateReference();
				com_ptr<IMemoryBufferByteAccess> mba = reference.as<IMemoryBufferByteAccess>();
				uint8_t* data = nullptr;
				UINT32 capacity = 0;
				if (FAILED(mba->GetBuffer(&data, &capacity))) throw winrt::hresult_error(E_FAIL);
				auto desc = buffer.GetPlaneDescription(0);
				const uint8_t* src = a->bgra->data();
				for (int y = 0; y < (int)desc.Height; ++y) {
					memcpy(data + desc.StartIndex + y * desc.Stride, src + y * (a->w * 4), (size_t)a->w * 4);
				}
			}

			woc::OcrEngine engine = woc::OcrEngine::TryCreateFromUserProfileLanguages();
			if (!engine) {
				auto langs = woc::OcrEngine::AvailableRecognizerLanguages();
				for (uint32_t i = 0; i < langs.Size(); ++i) {
					wgl::Language lang = langs.GetAt(i);
					auto tag = lang.LanguageTag();
					if (tag == L"en-US" || tag == L"en") {
						engine = woc::OcrEngine::TryCreateFromLanguage(lang);
						if (engine) break;
					}
				}
			}
			if (engine) {
				woc::OcrResult result = engine.RecognizeAsync(sbmp).get();
				std::wstring t = result.Text().c_str();
				auto is_ws = [](wchar_t c) { return c <= L' ' || c == 0x200B || c == 0xFEFF; };
				t.erase(t.begin(), std::find_if(t.begin(), t.end(), [&](wchar_t c) { return !is_ws(c); }));
				while (!t.empty() && is_ws(t.back())) t.pop_back();
				*a->out = std::move(t);
			}
			else {
				*a->out = L"";
			}
		}
		catch (...) {
			*a->out = L"";
		}

		RoUninitialize();
		winrt::uninit_apartment();
		CoUninitialize();
		SetEvent(a->done);
		return 0;
		};

	HANDLE hThread = CreateThread(nullptr, 0, threadFunc, &args, 0, nullptr);
	if (!hThread) { CloseHandle(done); return false; }
	WaitForSingleObject(done, INFINITE);
	CloseHandle(hThread);
	CloseHandle(done);

	if (text.empty()) return false;

	if (outText) { *outText = text; }
	return true;
}

// --- Fuzzy match for "Confirm" from OCR ---
static int LevDistance(const std::wstring& a, const std::wstring& b) {
	int n = (int)a.size(), m = (int)b.size(); if (!n) return m; if (!m) return n;
	std::vector<int> dp((n + 1) * (m + 1));
	auto I = [&](int i, int j) {return i * (m + 1) + j; };
	for (int i = 0; i <= n; ++i) dp[I(i, 0)] = i;
	for (int j = 0; j <= m; ++j) dp[I(0, j)] = j;
	for (int i = 1; i <= n; ++i) {
		for (int j = 1; j <= m; ++j) {
			int c = (a[i - 1] == b[j - 1] ? 0 : 1);
			int v1 = dp[I(i - 1, j)] + 1, v2 = dp[I(i, j - 1)] + 1, v3 = dp[I(i - 1, j - 1)] + c;
			dp[I(i, j)] = (v1 < v2 ? (v1 < v3 ? v1 : v3) : (v2 < v3 ? v2 : v3));
		}
	}
	return dp[I(n, m)];
}
static std::wstring NormalizeLetters(const std::wstring& s) {
	std::wstring t; t.reserve(s.size());
	for (wchar_t c : s) {
		if (c >= L'A' && c <= L'Z') t.push_back(c + 32);
		else if ((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L' ') t.push_back(c);
	}
	return t;
}
static bool LooksLikeConfirm(const std::wstring& text) {
	std::wstring t = NormalizeLetters(text);
	// direct hit
	if (t.find(L"confirm") != std::wstring::npos) return true;
	// remove spaces
	std::wstring ns; for (wchar_t c : t) if (c != L' ') ns.push_back(c);
	if (ns.find(L"confirm") != std::wstring::npos) return true;
	// small fuzzy tolerance
	if (ns.size() >= 4 && ns.size() <= 16) if (LevDistance(ns, L"confirm") <= 2) return true;
	return false;
}


// ==================== Start Game bar implementation ====================
static void DrawCenteredText(Graphics& g, const Rect& r, const wchar_t* text, const Font& font, SolidBrush& brush) {
	StringFormat fmt; fmt.SetAlignment(StringAlignmentCenter); fmt.SetLineAlignment(StringAlignmentCenter);
	g.DrawString(text, -1, &font, RectF((REAL)r.X, (REAL)r.Y, (REAL)r.Width, (REAL)r.Height), &fmt, &brush);
}

static Rect ToRect(const RECT& r) { return Rect(r.left, r.top, r.right - r.left, r.bottom - r.top); }

static void DrawStartBar(Graphics& g, const Rect& topPanel) {
	// Layout
	const int barH = 22;
	const int barW = 320;
	const int sq = 22;
	const int gutter = 6;
	int barX = topPanel.X + (topPanel.Width - barW) / 2;
	int barY = topPanel.Y + topPanel.Height - barH - 12;

	g_startBtnRect = { barX, barY, barX + barW, barY + barH };
	g_browseRect = { barX - (sq + gutter), barY, barX - gutter, barY + sq };
	g_launcherRect = { barX + barW + gutter, barY, barX + barW + gutter + sq, barY + sq };

	// Visual brushes/pens
	Pen border(Color(160, 180, 180, 180), 1);
	SolidBrush darkSq(Color(200, 5, 25, 30));
	SolidBrush white(Color(255, 255, 255, 255));
	FontFamily ff(L"Trebuchet MS");
	Font fLabel(&ff, 18, FontStyleBold, UnitPixel);

	// Start bar state colors
	Color fillGray(255, 70, 75, 80);
	Color fillGreen(255, 30, 160, 95);
	Color fillRed(255, 160, 40, 40);

	Rect rStart = ToRect(g_startBtnRect);
	Rect rBrowse = ToRect(g_browseRect);
	Rect rLaunch = ToRect(g_launcherRect);

	// Squares
	g.FillRectangle(&darkSq, rBrowse); g.DrawRectangle(&border, rBrowse);
	g.FillRectangle(&darkSq, rLaunch); g.DrawRectangle(&border, rLaunch);

	// Draw icons: 🔍 and L (vector-ish)
	// 🔍
	{
		Pen p(Color(255, 240, 240, 240), 2);
		int cx = rBrowse.X + rBrowse.Width / 2 - 4;
		int cy = rBrowse.Y + rBrowse.Height / 2 - 4;
		g.DrawEllipse(&p, Rect(cx - 3, cy - 3, 11, 11));
		g.DrawLine(&p, cx + 5, cy + 5, cx + 12, cy + 12);
	}
	// L toggle
	{
		SolidBrush lBrush(g_useLauncher ? Color(255, 200, 120, 40) : Color(200, 5, 25, 30));
		g.FillRectangle(&lBrush, rLaunch);
		g.DrawRectangle(&border, rLaunch);
		Font fL(&ff, 18, FontStyleBold, UnitPixel);
		DrawCenteredText(g, rLaunch, L"L", fL, white);
	}

	// Start bar
	SolidBrush fill((g_startState == StartBtnState::Scanning) ? fillGray :
		(g_startState == StartBtnState::Ready) ? fillGreen : fillRed);
	g.FillRectangle(&fill, rStart);
	g.DrawRectangle(&border, rStart);

	const wchar_t* label = (g_startState == StartBtnState::Scanning) ? L"Scanning..." :
		(g_startState == StartBtnState::Ready) ? L"Start Game" :
		L"Not Found";
	DrawCenteredText(g, rStart, label, fLabel, white);
}

static bool ValidateDirectExe(const std::wstring& root) {
	std::wstring exe = root + L"\\stellaris.exe";
	return PathFileExistsW(exe.c_str());
}
static bool FindLauncherExe(const std::wstring& root, std::wstring& outPath) {
	const wchar_t* cands[] = {
		L"\\dowser.exe",
		L"\\launcher\\launcher.exe",
		L"\\launcher.exe"
	};
	for (auto c : cands) {
		std::wstring p = root + c;
		if (PathFileExistsW(p.c_str())) { outPath = p; return true; }
	}
	return false;
}

static bool LaunchStellaris(const std::wstring& root, bool viaLauncher) {
	std::wstring target;
	if (viaLauncher) {
		if (!FindLauncherExe(root, target)) {
			std::wstring direct = root + L"\\stellaris.exe";
			if (!PathFileExistsW(direct.c_str())) return false;
			target = direct;
		}
	}
	else {
		std::wstring direct = root + L"\\stellaris.exe";
		if (!PathFileExistsW(direct.c_str())) return false;
		target = direct;
	}
	STARTUPINFOW si{}; si.cb = sizeof(si);
	PROCESS_INFORMATION pi{};
	std::wstring cmd = L"\"" + target + L"\"";
	BOOL ok = CreateProcessW(target.c_str(), cmd.data(), NULL, NULL, FALSE, 0, NULL, root.c_str(), &si, &pi);
	if (ok) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
	return ok != FALSE;
}

static bool AutoDetectStellaris(std::wstring& outRootDir) {
	const wchar_t* fixed[] = {
		L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\Stellaris\\stellaris.exe",
		L"C:\\Program Files\\Steam\\steamapps\\common\\Stellaris\\stellaris.exe",
		L"C:\\Program Files (x86)\\GOG Galaxy\\Games\\Stellaris\\stellaris.exe",
		L"C:\\GOG Games\\Stellaris\\stellaris.exe",
		L"C:\\Program Files\\Epic Games\\Stellaris\\stellaris.exe",
		L"C:\\Program Files (x86)\\Paradox Interactive\\Stellaris\\stellaris.exe"
	};
	for (auto exe : fixed) {
		if (PathFileExistsW(exe)) { std::wstring root = exe; size_t p = root.rfind(L'\\'); if (p != std::wstring::npos) root.resize(p); outRootDir = root; return true; }
	}
	// Probe SteamLibrary common on other drives (D..Z)
	for (wchar_t drive = L'D'; drive <= L'Z'; ++drive) {
		wchar_t path[MAX_PATH];
		swprintf_s(path, _countof(path), L"%c:\\SteamLibrary\\steamapps\\common\\Stellaris\\stellaris.exe", drive);
		if (PathFileExistsW(path)) { std::wstring root = path; size_t p = root.rfind(L'\\'); if (p != std::wstring::npos) root.resize(p); outRootDir = root; return true; }
	}
	// WindowsApps (MS Store) — launcher only, but capture root where dowser/launcher lives if readable
	const std::wstring wa = L"C:\\Program Files\\WindowsApps";
	if (PathFileExistsW(wa.c_str())) {
		// We can't enumerate without permissions; skip heavy work. User can use 🔍.
	}
	return false;
}

static bool PickStellarisExe(std::wstring& outRootDir) {
	IFileDialog* pfd = nullptr;
	if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pfd)))) return false;
	DWORD opts = 0; pfd->GetOptions(&opts); pfd->SetOptions(opts | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM);
	COMDLG_FILTERSPEC spec[] = { { L"Stellaris Executable (stellaris.exe)", L"stellaris.exe" }, { L"Executables", L"*.exe" } };
	pfd->SetFileTypes(2, spec);
	if (FAILED(pfd->Show(g_hwnd))) { pfd->Release(); return false; }
	IShellItem* it = nullptr; if (FAILED(pfd->GetResult(&it))) { pfd->Release(); return false; }
	PWSTR psz = nullptr; it->GetDisplayName(SIGDN_FILESYSPATH, &psz);
	std::wstring sel = psz ? psz : L"";
	if (psz) CoTaskMemFree(psz);
	it->Release(); pfd->Release();
	if (sel.empty()) return false;
	const wchar_t* name = PathFindFileNameW(sel.c_str());
	if (_wcsicmp(name, L"stellaris.exe") != 0) return false;
	wchar_t dir[MAX_PATH]; wcscpy_s(dir, sel.c_str()); PathRemoveFileSpecW(dir);
	outRootDir = dir;
	return true;
}

static void LoadStellarisSettings() {
	// Already loaded within LoadSettings(); ensure button state follows
	if (!g_rootDir.empty() && ValidateDirectExe(g_rootDir)) g_startState = StartBtnState::Ready;
	else g_startState = StartBtnState::Scanning;
}
static void SaveStellarisSettings() { SaveSettings(); }

static void InitializeStellarisDetection() {
	LoadStellarisSettings();
	if (g_startState == StartBtnState::Ready) return;
	// If we were told we've located once, try a quick re-scan (exe might have moved)
	if (!g_locatedOnce) {
		std::wstring root;
		if (AutoDetectStellaris(root)) {
			g_rootDir = root; g_locatedOnce = true; g_startState = StartBtnState::Ready; SaveStellarisSettings();
		}
		else {
			g_startState = StartBtnState::NotFound;
		}
	}
	else {
		// We had a rootDir but it's invalid; try defaults once
		std::wstring root;
		if (AutoDetectStellaris(root)) {
			g_rootDir = root; g_startState = StartBtnState::Ready; SaveStellarisSettings();
		}
		else {
			g_startState = StartBtnState::NotFound;
		}
	}
}



// ================= Smart Input implementation ==================
static HWND g_hSmartWnd = nullptr;
static HWND g_hSmartEdit = nullptr;
static HWND g_hSmartSend = nullptr;
static WNDPROC g_SmartOrigEditProc = nullptr;
static const int g_smartSendW = 80;
static bool g_smartVisible = false;
static bool g_smartInChange = false;
static int  g_smartX = 500, g_smartY = 160, g_smartW = 900;
static int  g_smartLineH = 29;     // computed after font set
static int  g_smartTopStrip = 16;  static RECT g_smartDragRect = { 0,0,0,0 };
// draggable area above edit
static int  g_smartPad = 6;        // padding
static int  g_smartMaxLines = 11;   // clamp

// --- Smart Input: Color row + single-row Icon tray (state & helpers) ---

// --- Smart Send helpers (focus choreography + raw paste) ---
HWND g_prevForegroundBeforeSmart = nullptr;
extern "C" volatile bool g_sendingNow = false;  // guard: suppress overlay focus while sending
static HWND g_lastSmartChildTarget = nullptr;


static void PasteToTargetOrForeground(const std::wstring& txt) {
	ClipboardSnapshot snap; snap.Capture(nullptr);
	bool usedSmart = false;

	if (g_hSmartWnd && IsWindowVisible(g_hSmartWnd)) {
		HWND target = Smart_ResolveNextAppTarget();
		if (target && IsWindow(target) && IsWindowVisible(target)) {
			usedSmart = true;
			DWORD tgtTid = 0; GetWindowThreadProcessId(target, &tgtTid);
			DWORD curTid = GetCurrentThreadId();
			BOOL attached = FALSE;
			if (tgtTid && tgtTid != curTid) { AttachThreadInput(curTid, tgtTid, TRUE); attached = TRUE; }
			SetWindowPos(g_hSmartWnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
			SetWindowPos(g_hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
			ShowWindow(target, SW_SHOWNORMAL);
			SetForegroundWindow(target);
			if (g_lastSmartChildTarget && IsWindow(g_lastSmartChildTarget) && IsWindowVisible(g_lastSmartChildTarget) && IsChild(target, g_lastSmartChildTarget)) {
				SetFocus(g_lastSmartChildTarget);
			}
			if (attached) AttachThreadInput(curTid, tgtTid, FALSE);
			// Wait up to ~48 ms for the target to truly own the foreground
			for (int i = 0; i < 6; ++i) { if (GetForegroundWindow() == target) break; Sleep(8); }
			// Small settle after it latches
			Sleep(8);
		}
	}

	// When Smart is hidden, neutralize held modifier so paste isn't polluted
	int _vkMod = modifierKey;
	bool _lifted = false;
	if (!usedSmart) {
		_lifted = ModifierNeutralize_Begin(_vkMod);
	}
	SendUnicodeStringToForeground(txt);
	if (!usedSmart) {
		ModifierNeutralize_End(_vkMod, _lifted);
	}

	if (usedSmart) {
		Smart_RestoreTopAndFocus();
		Sleep(2);
	}
	snap.Restore(nullptr);
}



bool Smart_IsReasonableTarget(HWND w) {
	if (!w) return false;
	if (!IsWindow(w) || !IsWindowVisible(w)) return false;
	if (w == g_hwnd || w == g_hSmartWnd) return false;
	LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
	if (ex & WS_EX_TOOLWINDOW) return false;
	wchar_t cls[64] = L"";
	GetClassNameW(w, cls, 64);
	if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) return false;
	return true;
}

static HWND Smart_ResolveNextAppTarget() {
	if (Smart_IsReasonableTarget(g_prevForegroundBeforeSmart)) return g_prevForegroundBeforeSmart;
	for (HWND w = GetWindow(g_hSmartWnd ? g_hSmartWnd : g_hwnd, GW_HWNDPREV); w; w = GetWindow(w, GW_HWNDPREV)) {
		if (Smart_IsReasonableTarget(w)) return w;
	}
	for (HWND w = GetWindow(g_hwnd, GW_HWNDPREV); w; w = GetWindow(w, GW_HWNDPREV)) {
		if (Smart_IsReasonableTarget(w)) return w;
	}
	return nullptr;
}

static void Smart_RestoreTopAndFocus() {
	SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
	if (g_hSmartWnd) {
		SetWindowPos(g_hSmartWnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
		SetForegroundWindow(g_hSmartWnd);
		SetActiveWindow(g_hSmartWnd);
		BringWindowToTop(g_hSmartWnd);
	}
	if (g_hSmartEdit) SetFocus(g_hSmartEdit);
	// Ensure clean state when showing (no carry-over tokens)
	Smart_ResetState();
}


static std::wstring Smart_GetRawText()
{
	return Smart_CurrentRaw();
}


static void Smart_ResetState();
static void Smart_ClearAndCollapse() {
	if (g_hSmartEdit) SendMessageW(g_hSmartEdit, WM_SETTEXT, 0, (LPARAM)L"");
	// Reset formatting state and typing color so next message starts clean
	Smart_UpdateLayout(1);
}
void Smart_SendActiveText() {
	std::wstring txt = Smart_GetRawText();
	txt = Smart_PrepareRawForPaste(txt);
	ClipboardSnapshot snap; snap.Capture(nullptr);

	HWND target = Smart_ResolveNextAppTarget();
	if (target) {
		DWORD tgtTid = 0; GetWindowThreadProcessId(target, &tgtTid);
		DWORD curTid = GetCurrentThreadId();
		BOOL attached = FALSE;
		if (tgtTid && tgtTid != curTid) { AttachThreadInput(curTid, tgtTid, TRUE); attached = TRUE; }
		SetWindowPos(g_hSmartWnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		SetWindowPos(g_hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		ShowWindow(target, SW_SHOWNORMAL);
		SetForegroundWindow(target);
		if (attached) AttachThreadInput(curTid, tgtTid, FALSE);
		Sleep(2);
	}

	SendUnicodeStringToForeground(txt);
	Smart_RestoreTopAndFocus();
	Smart_ClearAndCollapse();
	Sleep(2);
	snap.Restore(nullptr);
}

static RECT g_smartColorRect = { 0,0,0,0 };
static RECT g_smartTrayRect = { 0,0,0,0 };

// sizing tuned to match Format tab visuals
static const int kSmartInnerPad = 0;
static const int kSmartColorRowH = 22;   // same orb size row
static const int kSmartIconRowH = 52;   // increased to fill gap; tray now flush with edit above/below   // single icon row height
static const int kSmartIconPad = 0;

// press-flash highlights
static DWORD g_smartColorPressedUntil = 0;
static int   g_smartColorPressedIndex = -1;
static DWORD g_smartIconPressedUntil = 0;
static int   g_smartPressedGroup = -1;
static int   g_smartPressedIndex = -1;

// tray scrolling
static int   g_smartTrayScrollX = 0;

// ---- Color palette + code letters (match FormatTab) ----
static const Gdiplus::Color g_smartColorButtonColors[] = {
	Gdiplus::Color(255,  51, 167, 255), // B blue
	Gdiplus::Color(255,  31, 224, 202), // E teal (cyan)
	Gdiplus::Color(255,  41, 225,  38), // G green
	Gdiplus::Color(255, 251, 170,  41), // H orange
	Gdiplus::Color(255, 195, 176, 145), // L brown (lore)
	Gdiplus::Color(255, 163,  53, 238), // M purple (magenta)
	Gdiplus::Color(255, 225, 110, 110), // P lightred (pink)
	Gdiplus::Color(255, 252,  86,  70), // R red
	Gdiplus::Color(255, 228, 156,  42), // S darkorange (subtitle)
	Gdiplus::Color(255, 128, 128, 128), // T grey
	Gdiplus::Color(255, 255, 255, 255), // W white
	Gdiplus::Color(255, 247, 252,  52)  // Y yellow
};
static const wchar_t g_smartColorLetters[] = L"BEGHLMPRSTWY";
static const size_t  g_smartNumColorButtons = sizeof(g_smartColorButtonColors) / sizeof(g_smartColorButtonColors[0]);

// ===== Dual-path Smart Input state (display-only formatting + synthesized raw) =====
static void Smart_InsertIconObjectAt(HWND h, LONG pos, const std::wstring& key);
static bool g_smartDualPath = true; // enable new pipeline

struct SmartColorSpan {
	LONG dispStart = 0;   // inclusive
	LONG dispEnd = 0;   // exclusive
	wchar_t letter = L'\0';
	bool closed = false; // true if an explicit close '!' was issued at dispEnd
	bool suppressOpenOnce = false; // one-shot: skip emitting opener on next RAW build
	bool suppressCloseOnce = false; // one-shot: skip emitting closer on next RAW build
};
static std::vector<SmartColorSpan> g_smartColorSpans;
static bool    g_colorModeActive = false;
static wchar_t g_colorModeLetter = L'\0';
static int     g_colorModeSpanIndex = -1; // index in g_smartColorSpans if active


static std::unordered_map<int, std::vector<int>> g_colorOpenStackByLine; // per-line stack (top = previous on this line)

static std::vector<int>& Smart_GetColorStackForLine(int line) {
	return g_colorOpenStackByLine[line]; // creates if missing
}
static void Smart_ClearColorStacks() { g_colorOpenStackByLine.clear(); }
static int Smart_GetCaretLine(HWND h) {
	CHARRANGE cr{}; SendMessageW(h, EM_EXGETSEL, 0, (LPARAM)&cr);
	LONG cp = cr.cpMax;
	return (int)SendMessageW(h, EM_LINEFROMCHAR, (WPARAM)cp, 0);
}


struct SmartIconRun {
	LONG dispPos = 0;           // position of U+FFFC in display text
	std::wstring key;           // token key between DC3...DC3
};
static std::vector<SmartIconRun> g_smartIcons;

// Helpers to query caret/selection
static inline CHARRANGE Smart_GetSel(HWND h) { CHARRANGE cr{}; SendMessageW(h, EM_EXGETSEL, 0, (LPARAM)&cr); return cr; }
static inline LONG Smart_GetCaret(HWND h) { CHARRANGE cr = Smart_GetSel(h); return cr.cpMax; }

// Map color letter to display COLORREF using the existing button palettes
static COLORREF Smart_ColorFromLetter(wchar_t letter) {
	for (size_t i = 0; i < g_smartNumColorButtons; ++i) {
		if (g_smartColorLetters[i] == letter) {
			auto c = g_smartColorButtonColors[i];
			return RGB(c.GetR(), c.GetG(), c.GetB());
		}
	}
	// default fallback (white)
	return RGB(240, 240, 240);
}

// Apply typing color at caret (affects future input)
static void Smart_SetTypingColor(HWND h, COLORREF rgb) {
	CHARRANGE cr = Smart_GetSel(h);
	// Apply to empty selection -> future typing attr
	CHARFORMAT2W cf{}; cf.cbSize = sizeof(cf); cf.dwMask = CFM_COLOR; cf.crTextColor = rgb;
	SendMessageW(h, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
	// Leave selection collapsed
	SendMessageW(h, EM_EXSETSEL, 0, (LPARAM)&cr);
}

// -- Reset Smart Input formatting state (color spans, icons, typing color)
static void Smart_ResetState() {
	g_smartColorSpans.clear();
	g_smartIcons.clear();
	Smart_ClearColorStacks();
	g_colorModeActive = false;
	g_colorModeSpanIndex = -1;
	g_colorModeLetter = L'\0';
	if (g_hSmartEdit) {
		Smart_SetTypingColor(g_hSmartEdit, RGB(240, 240, 240));
	}
}

// Paint a selection with a solid color (no DC control chars in display)
static void Smart_PaintSelection(HWND h, LONG a, LONG b, COLORREF rgb) {
	if (b <= a) return;
	CHARRANGE prev = Smart_GetSel(h);
	CHARRANGE sel{ a, b };
	SendMessageW(h, EM_EXSETSEL, 0, (LPARAM)&sel);
	CHARFORMAT2W cf{}; cf.cbSize = sizeof(cf); cf.dwMask = CFM_COLOR; cf.crTextColor = rgb;
	SendMessageW(h, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
	SendMessageW(h, EM_EXSETSEL, 0, (LPARAM)&prev);
}

// Keep spans ordered by disp positions
static void Smart_NormalizeSpans() {
	std::sort(g_smartColorSpans.begin(), g_smartColorSpans.end(), [](const SmartColorSpan& a, const SmartColorSpan& b) {
		if (a.dispStart != b.dispStart) return a.dispStart < b.dispStart;
		return a.dispEnd < b.dispEnd;
		});
	std::sort(g_smartIcons.begin(), g_smartIcons.end(), [](const SmartIconRun& a, const SmartIconRun& b) { return a.dispPos < b.dispPos; });
}

// Build RAW from current display text + our metadata (icons & color spans)
static std::wstring Smart_BuildRawFromDisplay() {
	if (!g_hSmartEdit) return L"";
	// 1) read display text (no control bytes here)
	GETTEXTLENGTHEX tl = { GTL_NUMCHARS | GTL_USECRLF, 1200 };
	LRESULT len = SendMessageW(g_hSmartEdit, EM_GETTEXTLENGTHEX, (WPARAM)&tl, 0);
	std::wstring disp; disp.resize((size_t)len + 1);
	GETTEXTEX gt{ (DWORD)((len + 1) * sizeof(wchar_t)), GT_USECRLF, 1200, 0, 0 };
	SendMessageW(g_hSmartEdit, EM_GETTEXTEX, (WPARAM)&gt, (LPARAM)disp.data());
	if (!disp.empty() && disp.back() == L'\0') disp.pop_back(); // (safety; EM_GETTEXTEX writes NUL)
	while (!disp.empty() && disp.back() == L'\0') disp.pop_back();
	// --- Build caret->CRLF index mapping for this 'disp' ---
	std::vector<LONG> __caretToCrLf;
	__caretToCrLf.reserve(disp.size() + 1);
	__caretToCrLf.push_back(0);
	{
		LONG i = 0;
		while (i < (LONG)disp.size()) {
			if (disp[i] == L'\r' && (i + 1) < (LONG)disp.size() && disp[i + 1] == L'\n') {
				i += 2; // treat CRLF as one caret step
				__caretToCrLf.push_back(i);
			}
			else {
				++i;
				__caretToCrLf.push_back(i);
			}
		}
	}
	auto __ToCrLf = [&__caretToCrLf](LONG caretPos) -> LONG {
		if (caretPos < 0) caretPos = 0;
		LONG maxCaret = (LONG)__caretToCrLf.size() - 1;
		if (caretPos > maxCaret) caretPos = maxCaret;
		return __caretToCrLf[(size_t)caretPos];
		};


	// 2) Prepare insertion ops (pos in display space; string to insert)
	struct Op { LONG pos; std::wstring text; int order; }; // order to keep opens before icons before closes at same pos
	std::vector<Op> ops;

	// Color spans
	for (const auto& sp : g_smartColorSpans) {
		if (sp.letter) {
			if (!sp.suppressOpenOnce) {
				std::wstring open; open.push_back((wchar_t)0x0011); open.push_back(sp.letter);
				ops.push_back(Op{ __ToCrLf(sp.dispStart), open, 0 });
			}
			if (sp.closed && !sp.suppressCloseOnce) {
				std::wstring close; close.push_back((wchar_t)0x0011); close.push_back(L'!');
				ops.push_back(Op{ __ToCrLf(sp.dispEnd), close, 2 });
			}
		}
	}
	// Icons
	for (const auto& ic : g_smartIcons) {
		std::wstring tok; tok.push_back((wchar_t)0x0013); tok += ic.key; tok.push_back((wchar_t)0x0013);
		ops.push_back(Op{ __ToCrLf(ic.dispPos), tok, 1 });
	}

	std::sort(ops.begin(), ops.end(), [](const Op& a, const Op& b) {
		if (a.pos != b.pos) return a.pos < b.pos;
		return a.order < b.order;
		});


	// 3) Merge insertions into display string to produce raw
	// Disable inline-object compensation; it shifts SOL tokens left on this RichEdit build.
	std::sort(ops.begin(), ops.end(), [](const Op& a, const Op& b) {
		if (a.pos != b.pos) return a.pos < b.pos;
		return a.order < b.order;
		});



	// Snap any op that lands on or around a CR/LF pair so we never put tokens on the gap-line.
	for (auto& op : ops) {
		if (op.pos <= 0 || op.pos > (LONG)disp.size()) continue;

		// Case A: exactly on the '\r' (end of previous line)
		if (op.pos < (LONG)disp.size() && disp[op.pos] == L'\r') {
			bool isClose = (!op.text.empty()
				&& op.text[0] == (wchar_t)0x0011
				&& op.text.size() >= 2
				&& op.text[1] == L'!');
			if (!isClose) {
				// open/icon → jump to the first char *after* the whole CR/LF run
				LONG j = op.pos;
				while (j < (LONG)disp.size() && (disp[j] == L'\r' || disp[j] == L'\n')) ++j;
				op.pos = j;
			}
			continue;
		}

		// Case B: exactly between CR and LF (at the '\n' code unit)
		if (op.pos > 0 && op.pos < (LONG)disp.size() && disp[op.pos - 1] == L'\r' && disp[op.pos] == L'\n') {
			bool isClose = (!op.text.empty()
				&& op.text[0] == (wchar_t)0x0011
				&& op.text.size() >= 2
				&& op.text[1] == L'!');
			op.pos += +1; // close → before CR; open/icon → after LF
		}
	}
	// 3) Merge insertions into display string to produce raw
	std::wstring raw; raw.reserve(disp.size() + ops.size() * 4);
	LONG dpos = 0;
	for (const auto& op : ops) {
		LONG upto = std::min<LONG>(op.pos, (LONG)disp.size());
		if (upto > dpos) { raw.append(disp.data() + dpos, disp.data() + upto); dpos = upto; }
		raw += op.text;
	}
	if (dpos < (LONG)disp.size()) raw.append(disp.data() + dpos, disp.data() + disp.size());
	// Clear one-shot suppression flags after applying
	for (auto& sp_mut : g_smartColorSpans) { sp_mut.suppressOpenOnce = false; sp_mut.suppressCloseOnce = false; }
	return raw;

}

// Current raw accessor (synthesized)
static std::wstring Smart_CurrentRaw() {
	return Smart_BuildRawFromDisplay();
}

// Update spans/icons after a display insert/delete at position deltaCount (+/-)


static void Smart_ShiftAfterDisp(LONG pos, LONG delta) {
	if (delta == 0) return;
	// Adjust color spans relative to an insertion/deletion at display index 'pos'.
	for (auto& sp : g_smartColorSpans) {
		if (delta > 0) {
			// Insertion: open edge anchored; extend end if inside;
			// If the span is CLOSED, do NOT extend when typing exactly at its end.
			if (pos < sp.dispStart) { sp.dispStart += delta; sp.dispEnd += delta; }
			else if (pos < sp.dispEnd || (!sp.closed && pos == sp.dispEnd)) { sp.dispEnd += delta; }

		}
		else {
			// Deletion (negative delta): shrink if inside; shift if strictly before
			if (pos < sp.dispStart) { sp.dispStart += delta; sp.dispEnd += delta; }
			else if (pos < sp.dispEnd) { sp.dispEnd += delta; if (sp.dispEnd < sp.dispStart) sp.dispEnd = sp.dispStart; }
		}
	}
	// Shift icons positioned at/after the mutation point
	for (auto& ic : g_smartIcons) { if (ic.dispPos >= pos) ic.dispPos += delta; }
}

// Handle a plain character typed at caret, extending active color span if needed
static void Smart_OnCharTyped(wchar_t ch) {
	if (!g_hSmartEdit) return;
	CHARRANGE cr = Smart_GetSel(g_hSmartEdit);
	LONG caret = cr.cpMax;
	// Let RichEdit insert; Enter yields CRLF (2 code units) under GT_USECRLF.
	int delta = (ch == L'\r' || ch == L'\n') ? 2 : 1;

	if (g_colorModeActive && g_colorModeSpanIndex >= 0 && g_colorModeSpanIndex < (int)g_smartColorSpans.size()) {
		auto& sp = g_smartColorSpans[g_colorModeSpanIndex];
		if (sp.dispEnd < caret + delta) sp.dispEnd = caret + delta;
	}
	Smart_ShiftAfterDisp(caret, +delta);

}

// Handle backspace/delete around icons and shrink spans
static bool Smart_OnBackspace() {
	if (!g_hSmartEdit) return false;
	CHARRANGE cr = Smart_GetSel(g_hSmartEdit);
	if (cr.cpMin != cr.cpMax) return false; // let default handle selection deletes
	LONG caret = cr.cpMax;
	if (caret <= 0) return false;
	// Peek char before caret
	wchar_t buf[2] = { 0 };
	TEXTRANGEW tr{}; tr.chrg.cpMin = caret - 1; tr.chrg.cpMax = caret; tr.lpstrText = buf;
	SendMessageW(g_hSmartEdit, EM_GETTEXTRANGE, 0, (LPARAM)&tr);
	// __shrink_immediate: if deleting a hard line break at end-of-text, handle synchronously
	int __preLines = (int)SendMessageW(g_hSmartEdit, EM_GETLINECOUNT, 0, 0);
	if ((buf[0] == L'\n' || buf[0] == L'\r') && __preLines > 1) {
		RE_SelectRange(g_hSmartEdit, caret - 1, caret);
		SendMessageW(g_hSmartEdit, EM_REPLACESEL, TRUE, (LPARAM)L"");
		Smart_RewrapToWidth();
		Smart_SnapEditToTop();
		return true;
	}
	if (buf[0] == 0xFFFC) {
		// Delete icon in display
		RE_SelectRange(g_hSmartEdit, caret - 1, caret);
		SendMessageW(g_hSmartEdit, EM_REPLACESEL, TRUE, (LPARAM)L"");
		// Remove icon run at dispPos=caret-1
		for (size_t i = 0; i < g_smartIcons.size(); ++i) if (g_smartIcons[i].dispPos == caret - 1) { g_smartIcons.erase(g_smartIcons.begin() + i); break; }
		// Shift everything after by -1
		Smart_ShiftAfterDisp(caret - 1, -1);
		return true; // handled
	}
	// Edge-aware delete: set one-shot RAW suppression flags
	for (auto& sp : g_smartColorSpans) {
		// Leading-edge delete (backspace deletes the first visible char of the span)
		if (caret > sp.dispStart && caret - 1 == sp.dispStart) {
			sp.suppressOpenOnce = true;
		}
		// Trailing-edge delete (backspace deletes the last visible char of a closed span)
		if (sp.closed && caret == sp.dispEnd) {
			sp.suppressCloseOnce = true;
		}
	}
	// Not an icon: shrink any covering color span
	for (auto& sp : g_smartColorSpans) {
		if (caret > sp.dispStart && caret <= sp.dispEnd) {
			// will remove one char from inside/end; update end
			if (sp.dispEnd > sp.dispStart) sp.dispEnd -= 1;
		}
	}
	Smart_ShiftAfterDisp(caret - 1, -1);
	// If any span becomes empty at a close edge and it was closed, reopen color mode
	for (auto& sp : g_smartColorSpans) {
		if (sp.dispEnd == sp.dispStart && sp.closed) {
			// emulate "nuke close marker" and re-open typing color
			g_colorModeActive = true;
			g_colorModeLetter = sp.letter;
			g_colorModeSpanIndex = (int)(&sp - &g_smartColorSpans[0]);
			sp.closed = false;
			Smart_SetTypingColor(g_hSmartEdit, Smart_ColorFromLetter(sp.letter));
			break;
		}
	}
	return false; // not fully handled; let default delete the char
}

// Insert an icon at caret in display + track run

static void Smart_InsertIconAtCaret(const std::wstring& key) {
	if (!g_hSmartEdit) return;
	SetFocus(g_hSmartEdit);
	int __lines_before = (int)SendMessageW(g_hSmartEdit, EM_GETLINECOUNT, 0, 0);
	if (__lines_before >= g_smartMaxLines) { MessageBeep(MB_OK); Smart_SnapEditToTop(); return; }
	LONG caret = Smart_GetCaret(g_hSmartEdit);
	RE_SelectRange(g_hSmartEdit, caret, caret);
	Smart_InsertIconObjectAt(g_hSmartEdit, caret, key);
	int __lines_after = (int)SendMessageW(g_hSmartEdit, EM_GETLINECOUNT, 0, 0);
	if (__lines_after > g_smartMaxLines) { SendMessageW(g_hSmartEdit, EM_UNDO, 0, 0); Smart_SnapEditToTop(); return; }
	SmartIconRun ir; ir.dispPos = caret; ir.key = key; g_smartIcons.push_back(std::move(ir));
	Smart_NormalizeSpans();
	RE_SelectRange(g_hSmartEdit, caret + 1, caret + 1);
	PostMessageW(g_hSmartWnd, WM_APP_SMART_FORMAT, 0, 0);
	Smart_SnapEditToTop();

}


// Handle color button click

static void Smart_OnColorButton(int colIndex) {
	if (!g_hSmartEdit) return;
	CHARRANGE sel = Smart_GetSel(g_hSmartEdit);
	bool isReset = (colIndex == (int)g_smartNumColorButtons);

	// Selection recolor => closed span immediately
	if (sel.cpMin != sel.cpMax) {
		wchar_t letter = isReset ? L'\0' : g_smartColorLetters[colIndex];
		COLORREF c = isReset ? RGB(240, 240, 240) : Smart_ColorFromLetter(letter);
		Smart_PaintSelection(g_hSmartEdit, sel.cpMin, sel.cpMax, c);
		if (!isReset && letter) {
			SmartColorSpan sp; sp.dispStart = sel.cpMin; sp.dispEnd = sel.cpMax; sp.letter = letter; sp.closed = true;
			g_smartColorSpans.push_back(sp);
			Smart_NormalizeSpans();
		}
		return;
	}

	// Mode behavior (caret)
	LONG caret = Smart_GetCaret(g_hSmartEdit);

	if (isReset) {
		// Close current open span (if any), then pop previous color only for THIS LINE
		LONG caret = Smart_GetCaret(g_hSmartEdit);
		if (g_colorModeActive && g_colorModeSpanIndex >= 0 && g_colorModeSpanIndex < (int)g_smartColorSpans.size()) {
			auto& cur = g_smartColorSpans[g_colorModeSpanIndex];
			cur.dispEnd = caret; cur.closed = true;
		}
		int __line = Smart_GetCaretLine(g_hSmartEdit);
		auto& __st = Smart_GetColorStackForLine(__line);
		if (!__st.empty()) {
			g_colorModeSpanIndex = __st.back(); __st.pop_back();
			g_colorModeActive = true;
			g_colorModeLetter = g_smartColorSpans[g_colorModeSpanIndex].letter;
			Smart_SetTypingColor(g_hSmartEdit, Smart_ColorFromLetter(g_colorModeLetter));
		}
		else {
			g_colorModeActive = false;
			g_colorModeSpanIndex = -1; g_colorModeLetter = L'\0';
			Smart_SetTypingColor(g_hSmartEdit, RGB(240, 240, 240)); // default white
		}
		return;
	}

	else {
		// Start or nest a new open span
		wchar_t letter = g_smartColorLetters[colIndex];
		COLORREF c = Smart_ColorFromLetter(letter);
		if (g_colorModeActive && g_colorModeSpanIndex >= 0 && g_colorModeSpanIndex < (int)g_smartColorSpans.size()) {
			int __curLine = Smart_GetCaretLine(g_hSmartEdit);
			int __openLine = -1;
			if (g_colorModeSpanIndex >= 0 && g_colorModeSpanIndex < (int)g_smartColorSpans.size()) {
				__openLine = (int)SendMessageW(g_hSmartEdit, EM_LINEFROMCHAR,
					(WPARAM)g_smartColorSpans[g_colorModeSpanIndex].dispStart, 0);
			}
			if (__openLine == __curLine) {
				Smart_GetColorStackForLine(__curLine).push_back(g_colorModeSpanIndex);
			}
			else {
				// Cross-line: don't carry previous line's color into this line's stack
				g_colorModeActive = false; g_colorModeSpanIndex = -1; g_colorModeLetter = L'\0';
				Smart_SetTypingColor(g_hSmartEdit, RGB(240, 240, 240));
			} // remember previous open for nesting
		}
		SmartColorSpan sp; sp.dispStart = caret; sp.dispEnd = caret; sp.letter = letter; sp.closed = false;
		g_smartColorSpans.push_back(sp);
		g_colorModeSpanIndex = (int)g_smartColorSpans.size() - 1;
		g_colorModeActive = true; g_colorModeLetter = letter;
		Smart_SetTypingColor(g_hSmartEdit, c);
		return;
	}
}



// Smart paste: interpret DC1/DC3 and render; tokens will be reconstituted on send
static bool Smart_OnPaste() {
	if (!g_hSmartEdit) return false;
	if (!OpenClipboard(g_hSmartWnd)) return false;
	HANDLE h = GetClipboardData(CF_UNICODETEXT);
	if (!h) { CloseClipboard(); return false; }
	const wchar_t* p = (const wchar_t*)GlobalLock(h);
	if (!p) { CloseClipboard(); return false; }
	std::wstring s(p ? p : L"");
	GlobalUnlock(h);
	CloseClipboard();
	if (s.empty()) return false;

	// Iterate and render with a local color stack so nested tokens paste correctly.
	std::vector<int> stack; // indices into g_smartColorSpans for opens created during this paste
	LONG caret = Smart_GetCaret(g_hSmartEdit);
	for (size_t i = 0; i < s.size();) {
		wchar_t ch = s[i];
		if (ch == (wchar_t)0x0011) { // DC1
			if (i + 1 < s.size()) {
				wchar_t p1 = s[i + 1];
				if (p1 == L'!') {
					// Close current open span (if any)
					if (!stack.empty()) {
						int idx = stack.back(); stack.pop_back();
						if (idx >= 0 && idx < (int)g_smartColorSpans.size()) {
							g_smartColorSpans[idx].dispEnd = caret;
							g_smartColorSpans[idx].closed = true;
						}
					}
					// Set typing color to previous (or default)
					if (!stack.empty()) {
						int prev = stack.back();
						wchar_t letter = (prev >= 0 && prev < (int)g_smartColorSpans.size()) ? g_smartColorSpans[prev].letter : L'\0';
						Smart_SetTypingColor(g_hSmartEdit, letter ? Smart_ColorFromLetter(letter) : RGB(240, 240, 240));
					}
					else {
						Smart_SetTypingColor(g_hSmartEdit, RGB(240, 240, 240));
					}
					i += 2; continue;
				}
				else {
					// Start new open span at caret and push current active
					wchar_t letter = p1;
					Smart_SetTypingColor(g_hSmartEdit, Smart_ColorFromLetter(letter));
					SmartColorSpan sp; sp.dispStart = caret; sp.dispEnd = caret; sp.letter = letter; sp.closed = false;
					g_smartColorSpans.push_back(sp);
					stack.push_back((int)g_smartColorSpans.size() - 1);
					i += 2; continue;
				}
			}
		}
		else if (ch == (wchar_t)0x0013) { // DC3 icon
			size_t j = i + 1;
			while (j < s.size() && s[j] != (wchar_t)0x0013) ++j;
			std::wstring key = s.substr(i + 1, j - (i + 1));
			Smart_InsertIconAtCaret(key);
			// Advance caret by 1 (object)
			caret = Smart_GetCaret(g_hSmartEdit) + 1;
			RE_SelectRange(g_hSmartEdit, caret, caret);
			i = (j < s.size()) ? j + 1 : s.size();
			continue;
		}
		// Plain text chunk
		size_t j = i;
		while (j < s.size() && s[j] != (wchar_t)0x0011 && s[j] != (wchar_t)0x0013) ++j;
		std::wstring chunk = s.substr(i, j - i);
		// Insert, then measure the *actual* caret advance RichEdit performed.
		SendMessageW(g_hSmartEdit, EM_REPLACESEL, TRUE, (LPARAM)chunk.c_str());
		CHARRANGE __afterSel = Smart_GetSel(g_hSmartEdit);
		LONG delta = __afterSel.cpMax - caret;
		if (delta < 0) delta = 0; // safety

		Smart_ShiftAfterDisp(caret, delta);

		// Extend the currently open span if any by the actual inserted length
		if (!stack.empty()) {
			int idx = stack.back();
			if (idx >= 0 && idx < (int)g_smartColorSpans.size()) {
				g_smartColorSpans[idx].dispEnd += delta;
			}
		}
		caret += delta;
		RE_SelectRange(g_hSmartEdit, caret, caret);

		i = j;
	}
	Smart_NormalizeSpans();
	// __post_paste_clamp: enforce max lines after paste
	int __after = (int)SendMessageW(g_hSmartEdit, EM_GETLINECOUNT, 0, 0);
	if (__after > g_smartMaxLines) { SendMessageW(g_hSmartEdit, EM_UNDO, 0, 0); Smart_SnapEditToTop(); }
	return true;
}







// ---- Minimal icon DB (duplicated from FormatTab for isolation) ----
struct SmartIconItem { std::wstring key; std::wstring file; Gdiplus::Image* img = nullptr; };
struct SmartIconGroup { std::wstring label; std::vector<SmartIconItem> items; };
static std::vector<SmartIconGroup> g_smartGroups;
static std::wstring g_smartIconsPath = L"stassets\\icons";
static bool g_smartIconsLoaded = false;

// path helper
static std::wstring Smart_GetExeDir() {
	wchar_t buf[MAX_PATH] = { 0 };
	DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
	std::wstring path(buf, n ? n : 0);
	size_t p = path.find_last_of(L"\\/");
	return (p != std::wstring::npos) ? path.substr(0, p) : L".";
}

// tiny JSON helpers (same logic as in FormatTab)
static bool Smart_JsonFindString(const std::wstring& s, const std::wstring& name, std::wstring& out) {
	std::wstring needle = L"\"" + name + L"\"";
	size_t p = s.find(needle); if (p == std::wstring::npos) return false;
	p = s.find(L':', p); p = s.find(L'"', p); size_t q = s.find(L'"', p + 1);
	if (p == std::wstring::npos || q == std::wstring::npos) return false;
	out = s.substr(p + 1, q - (p + 1)); 	// __post_paste_clamp: enforce max lines after paste
	int __after = (int)SendMessageW(g_hSmartEdit, EM_GETLINECOUNT, 0, 0);
	if (__after > g_smartMaxLines) { SendMessageW(g_hSmartEdit, EM_UNDO, 0, 0); Smart_SnapEditToTop(); }
	return true;
}
static bool Smart_JsonNextGroup(const std::wstring& s, size_t& pos, std::wstring& label, std::wstring& itemsArr) {
	size_t l = s.find(L"\"label\"", pos); if (l == std::wstring::npos) return false;
	size_t c = s.find(L':', l); size_t q1 = s.find(L'"', c); size_t q2 = s.find(L'"', q1 + 1);
	label = s.substr(q1 + 1, q2 - (q1 + 1));
	size_t ip = s.find(L"\"items\"", q2); size_t b = s.find(L'[', ip);
	int depth = 0; size_t i = b; for (; i < s.size(); ++i) { if (s[i] == '[') ++depth; else if (s[i] == ']' && --depth == 0) { ++i; break; } }
	itemsArr = s.substr(b, i - b); pos = i; 	// __post_paste_clamp: enforce max lines after paste
	int __after = (int)SendMessageW(g_hSmartEdit, EM_GETLINECOUNT, 0, 0);
	if (__after > g_smartMaxLines) { SendMessageW(g_hSmartEdit, EM_UNDO, 0, 0); Smart_SnapEditToTop(); }
	return true;
}
static std::vector<std::pair<std::wstring, std::wstring>> Smart_JsonExtractItems(const std::wstring& arr) {
	std::vector<std::pair<std::wstring, std::wstring>> v; size_t p = 0;
	while (true) {
		size_t k = arr.find(L"\"key\"", p); if (k == std::wstring::npos) break;
		size_t kc = arr.find(L':', k), kq1 = arr.find(L'\"', kc), kq2 = arr.find(L'\"', kq1 + 1);
		std::wstring key = arr.substr(kq1 + 1, kq2 - (kq1 + 1));
		size_t f = arr.find(L"\"file\"", kq2); size_t fc = arr.find(L':', f), fq1 = arr.find(L'\"', fc), fq2 = arr.find(L'\"', fq1 + 1);
		std::wstring file = arr.substr(fq1 + 1, fq2 - (fq1 + 1));
		v.emplace_back(std::move(key), std::move(file));
		p = fq2;
	}
	return v;
}


static void Smart_EnsureIconDatabaseLoaded() {
	if (g_smartIconsLoaded) return;
	// read JSON
	std::wstring db = Smart_GetExeDir() + L"\\stassets\\icon_database.json";
	std::wifstream f(db);
	if (!f) { g_smartIconsLoaded = true; return; }
	std::wstringstream ss; ss << f.rdbuf();
	std::wstring s = ss.str();
	std::wstring ip;
	if (Smart_JsonFindString(s, L"icons_path", ip)) {
		for (auto& ch : ip) if (ch == L'/') ch = L'\\';
		g_smartIconsPath = ip;
	}
	if (g_smartIconsPath.find(L":\\") == std::wstring::npos)
		g_smartIconsPath = Smart_GetExeDir() + L"\\" + g_smartIconsPath;

	g_smartGroups.clear();
	size_t pos = 0;
	while (true) {
		std::wstring label, arr;
		if (!Smart_JsonNextGroup(s, pos, label, arr)) break;
		SmartIconGroup G; G.label = label;
		for (auto& pr : Smart_JsonExtractItems(arr)) {
			SmartIconItem it; it.key = pr.first; it.file = pr.second;
			std::wstring full = g_smartIconsPath + L"\\" + it.file;
			it.img = new Gdiplus::Image(full.c_str());
			if (it.img && it.img->GetLastStatus() != Gdiplus::Ok) { delete it.img; it.img = nullptr; }
			G.items.push_back(std::move(it));
		}
		g_smartGroups.push_back(std::move(G));
	}
	g_smartIconsLoaded = true;
}


// Compute total width for single-row view given row height
static int Smart_TotalTrayWidthForRowH(int rowH) {
	const int leftPad = 40;
	int total = 0;
	for (const auto& grp : g_smartGroups) {
		int width = leftPad + (int)grp.items.size() * (rowH + kSmartIconPad);
		total += width;
	}
	return total;

	Smart_ApplyWordWrapWidth();
}


extern "C" void Smart_SavePosition() {
	wchar_t buf[16];
	swprintf_s(buf, L"%d", g_smartX); WritePrivateProfileStringW(L"SmartInput", L"X", buf, iniPath.c_str());
	swprintf_s(buf, L"%d", g_smartY); WritePrivateProfileStringW(L"SmartInput", L"Y", buf, iniPath.c_str());
	swprintf_s(buf, L"%d", g_smartW); WritePrivateProfileStringW(L"SmartInput", L"Width", buf, iniPath.c_str());
}

static void Smart_UpdateLayout(int lines)
{
	// Recompute header height to include Color row + Icon tray
	int headerBase = 2; // slight top margin so orange frame peeks above color row
	g_smartTopStrip = headerBase + kSmartInnerPad + kSmartColorRowH + kSmartInnerPad + kSmartIconRowH + kSmartInnerPad;

	// Lay out color row and tray rectangles in client space
	g_smartColorRect = { g_smartPad,
		headerBase + kSmartInnerPad,
		g_smartPad + (g_smartW - 2 * g_smartPad),
		headerBase + kSmartInnerPad + kSmartColorRowH };
	g_smartTrayRect = { g_smartPad,
		headerBase + kSmartInnerPad + kSmartColorRowH + kSmartInnerPad,
		g_smartPad + (g_smartW - 2 * g_smartPad),
		headerBase + kSmartInnerPad + kSmartColorRowH + kSmartInnerPad + kSmartIconRowH };
	// Define draggable band above the color row + icon tray
	int _dragLeft = g_smartPad;
	int _dragRight = g_smartPad + (g_smartW - 2 * g_smartPad);
	int _dragTop = 0;
	int _dragBottom = max(8, (int)(/*headerBase*/2 + kSmartInnerPad));
	g_smartDragRect = { _dragLeft, _dragTop, _dragRight, _dragBottom };


	if (!g_hSmartWnd || !g_hSmartEdit) return;
	if (lines < 1) lines = 1; if (lines > g_smartMaxLines) lines = g_smartMaxLines;
	int editW = g_smartW - 2 * g_smartPad - (g_smartPad + g_smartSendW);
	int editH = lines * g_smartLineH;
	int btnH = max(28, g_smartLineH);
	int wndH = g_smartTopStrip + editH + g_smartPad;
	MoveWindow(g_hSmartWnd, g_smartX, g_smartY, g_smartW - g_smartPad, wndH, TRUE);
	// Edit first
	MoveWindow(g_hSmartEdit, g_smartPad, g_smartTopStrip, editW, editH, TRUE);
	// Button to the RIGHT of the edit, aligned to client right edge
	RECT rcClient; GetClientRect(g_hSmartWnd, &rcClient);
	int btnX = g_smartW; // flush-right at client width minus pad
	int btnY = g_smartTopStrip + g_smartPad;
	SetWindowPos(g_hSmartSend, HWND_TOP, g_smartPad + editW + g_smartPad, btnY, g_smartSendW, editH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
	Smart_SavePosition();

	Smart_SnapEditToTop();
}


static void Smart_RewrapToWidth()
{
	if (!g_hSmartEdit) return;
	if (g_smartInChange) return;
	g_smartInChange = true;

	// Keep RichEdit wrapping synced with actual edit width
	Smart_ApplyWordWrapWidth();

	// Measure current font line height for layout
	HFONT hFont = (HFONT)SendMessageW(g_hSmartEdit, WM_GETFONT, 0, 0);
	HDC hdc = GetDC(g_hSmartEdit);
	HGDIOBJ old = SelectObject(hdc, hFont);
	TEXTMETRIC tm{}; GetTextMetrics(hdc, &tm);
	g_smartLineH = max(g_smartLineH, (int)tm.tmHeight + 4);
	SelectObject(hdc, old);
	ReleaseDC(g_hSmartEdit, hdc);

	// Ask RichEdit how many wrapped lines we have (no content rewrite)
	LRESULT linesLR = SendMessageW(g_hSmartEdit, EM_GETLINECOUNT, 0, 0);
	int lines = (int)max<LRESULT>(1, linesLR);
	if (lines > g_smartMaxLines) lines = g_smartMaxLines;

	Smart_UpdateLayout(lines);
	g_smartInChange = false;
}




// ======== Smart Input: Live formatting (colors + icons) ========

// Coalesced / perf tracking
static int g_smartLastLineCount = -1;
static bool g_smartLastHadTokens = false;

static bool g_smartFormatting = false;

// Coalesced formatter state: we queue a single pass per burst of edits
static bool g_smartFormatQueued = false;
#ifndef WM_APP_SMART_FORMAT
#define WM_APP_SMART_FORMAT (WM_APP + 42)
#endif


// Basic color map matching FormatTab (RGB)
static COLORREF Smart_ColorForLetter(wchar_t L) {
	switch (L) {
	case L'B': return RGB(51, 167, 255);
	case L'E': return RGB(31, 224, 202);
	case L'G': return RGB(41, 225, 38);
	case L'H': return RGB(251, 170, 41);
	case L'L': return RGB(195, 176, 145);
	case L'M': return RGB(163, 53, 238);
	case L'P': return RGB(225, 110, 110);
	case L'R': return RGB(252, 86, 70);
	case L'S': return RGB(228, 156, 42);
	case L'T': return RGB(128, 128, 128);
	case L'W': return RGB(255, 255, 255);
	case L'Y': return RGB(247, 252, 52);
	default:   return RGB(255, 255, 255);
	}
}

// RichEdit helpers
static void RE_SelectRange(HWND h, LONG a, LONG b) {
	CHARRANGE cr{ a, b }; SendMessageW(h, EM_EXSETSEL, 0, (LPARAM)&cr);
}
static void RE_SetHiddenRange(HWND h, LONG a, LONG b, bool hidden) {
	CHARRANGE prev{}; SendMessageW(h, EM_EXGETSEL, 0, (LPARAM)&prev);
	RE_SelectRange(h, a, b);
	CHARFORMAT2W cf{}; cf.cbSize = sizeof(cf);
	cf.dwMask = CFM_HIDDEN;
	cf.dwEffects = hidden ? CFE_HIDDEN : 0;
	SendMessageW(h, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
	// restore
	SendMessageW(h, EM_EXSETSEL, 0, (LPARAM)&prev);
}
static void RE_SetColorRange(HWND h, LONG a, LONG b, COLORREF rgb) {
	if (b <= a) return;
	CHARRANGE prev{}; SendMessageW(h, EM_EXGETSEL, 0, (LPARAM)&prev);
	RE_SelectRange(h, a, b);
	CHARFORMAT2W cf{}; cf.cbSize = sizeof(cf);
	cf.dwMask = CFM_COLOR;
	cf.crTextColor = rgb;
	SendMessageW(h, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
	SendMessageW(h, EM_EXSETSEL, 0, (LPARAM)&prev);
}
static LONG RE_GetLen(HWND h) {
	TEXTRANGEW tr{};
	return (LONG)SendMessageW(h, WM_GETTEXTLENGTH, 0, 0);
}
static std::wstring RE_GetTextAll(HWND h) {
	int len = (int)SendMessageW(h, WM_GETTEXTLENGTH, 0, 0);
	std::wstring t; t.resize(len + 1);
	GETTEXTEX gt{}; gt.cb = (DWORD)((len + 1) * sizeof(wchar_t));
	gt.flags = GTL_NUMCHARS | GTL_USECRLF; // keep CRLFs; include object chars (U+FFFC)
	gt.codepage = 1200; // Unicode
	LRESULT copied = SendMessageW(h, EM_GETTEXTEX, (WPARAM)&gt, (LPARAM)t.data());
	if (copied < 0) copied = 0;
	t.resize((size_t)copied);
	return t;
}

// Quick, local hide to prevent brief token flicker while the coalesced formatter runs.
// We only hide control bytes DC1/DC3 around the caret; no color application or icon insertion here.
static void Smart_QuickHideTokensAroundCaret(HWND h)
{
	// Look at a small window around the caret
	CHARRANGE sel{}; SendMessageW(h, EM_EXGETSEL, 0, (LPARAM)&sel);
	LONG caret = sel.cpMax;
	if (caret < 0) caret = 0;
	LONG len = (LONG)SendMessageW(h, WM_GETTEXTLENGTH, 0, 0);
	LONG a = caret - 16; if (a < 0) a = 0;
	LONG b = caret + 16; if (b > len) b = len;

	// Pull the small slice
	LONG sliceLen = b - a;
	if (sliceLen <= 0) return;
	std::wstring buf; buf.resize(sliceLen + 1);
	TEXTRANGEW tr{}; tr.chrg.cpMin = a; tr.chrg.cpMax = b; tr.lpstrText = buf.data();
	SendMessageW(h, EM_GETTEXTRANGE, 0, (LPARAM)&tr);
	buf.resize(sliceLen);

	const wchar_t DC1 = 0x0011, DC3 = 0x0013;

	for (LONG i = 0; i < sliceLen; ++i) {
		wchar_t ch = buf[i];
		if (ch == DC1) {
			// Hide DC1 + its parameter (if present)
			LONG ia = a + i;
			RE_SetHiddenRange(h, ia, min(ia + 2, b), true);
			++i; // skip parameter if present in our local buffer
			continue;
		}
		if (ch == DC3_CTRL) {
			// Hide just the DC3 for now; the full pass will handle paired tokens and object insertion
			LONG ia = a + i;
			RE_SetHiddenRange(h, ia, ia + 1, true);
			continue;
		}
	}
}

// --- RTF picture injection (copied compactly from FormatTab) ---
struct SmartRtfCtx { const char* data; size_t pos; size_t len; };
static DWORD CALLBACK Smart_RtfInCb(DWORD_PTR cookie, LPBYTE pbBuff, LONG cb, LONG* pcb) {
	SmartRtfCtx* ctx = reinterpret_cast<SmartRtfCtx*>(cookie);
	size_t remaining = (ctx->pos < ctx->len) ? (ctx->len - ctx->pos) : 0;
	LONG toCopy = (LONG)((remaining < (size_t)cb) ? remaining : (size_t)cb);
	if (toCopy > 0) { memcpy(pbBuff, ctx->data + ctx->pos, toCopy); ctx->pos += (size_t)toCopy; }
	*pcb = toCopy; return 0;
}
static bool Smart_ReadFile(const std::wstring& path, std::string& bytes) {
	FILE* f = nullptr; _wfopen_s(&f, path.c_str(), L"rb"); if (!f) return false;
	fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
	if (sz <= 0) { fclose(f); return false; }
	bytes.resize((size_t)sz); fread(bytes.data(), 1, (size_t)sz, f); fclose(f); return true;
}
static void Smart_RtfHex(std::string& rtf, const std::string& bytes) {
	static const char* hex = "0123456789ABCDEF"; int col = 0;
	for (unsigned char c : bytes) { rtf.push_back(hex[(c >> 4) & 0xF]); rtf.push_back(hex[c & 0xF]); if (++col >= 64) { rtf.push_back('\n'); col = 0; } }
}
static int Smart_RE_DefaultCharTwips(HWND h) {
	CHARFORMAT2W cf{}; cf.cbSize = sizeof(cf);
	if (!SendMessageW(h, EM_GETCHARFORMAT, SCF_DEFAULT, (LPARAM)&cf)) return 240;
	return (cf.yHeight > 0) ? cf.yHeight : 240;
}
// Build an inline \\pict from a PNG file at approximately 1.6x font height
static void Smart_RtfAppendPng(std::string& rtf, const std::wstring& pngPath, int targetTwip) {
	std::string bytes; if (!Smart_ReadFile(pngPath, bytes)) return;
	int pichgoal = (int)(targetTwip * 0.96);
	int picwgoal = pichgoal;
	rtf += "{\\pict\\pngblip";
	rtf += "\\picwgoal"; rtf += std::to_string(picwgoal);
	rtf += "\\pichgoal"; rtf += std::to_string(pichgoal);
	rtf += "\n"; Smart_RtfHex(rtf, bytes); rtf += "}";
}
// Insert small RTF snippet at current selection
static void Smart_RichEdit_InsertRTF(HWND h, const std::string& rtf) {
	EDITSTREAM es{}; SmartRtfCtx ctx{ rtf.data(), 0, rtf.size() };
	es.dwCookie = (DWORD_PTR)&ctx; es.pfnCallback = Smart_RtfInCb;
	SendMessageW(h, EM_STREAMIN, SF_RTF | SFF_SELECTION, (LPARAM)&es);
}

// Map icon key -> PNG path using Smart DB
static bool Smart_GetIconPathByKey(const std::wstring& key, std::wstring& outPath) {
	Smart_EnsureIconDatabaseLoaded();
	for (const auto& grp : g_smartGroups) {
		for (const auto& it : grp.items) {
			if (it.key == key) { outPath = g_smartIconsPath + L"\\" + it.file; return true; }
		}
	}
	return false;
}

static void Smart_InsertIconObjectAt(HWND h, LONG pos, const std::wstring& key) {
	std::wstring path;
	if (!Smart_GetIconPathByKey(key, path)) return;
	// place caret
	RE_SelectRange(h, pos, pos);
	// clean any existing object (U+FFFC) at pos
	wchar_t buf[2] = { 0 };
	TEXTRANGEW tr{}; tr.chrg.cpMin = pos; tr.chrg.cpMax = pos + 1; tr.lpstrText = buf;
	SendMessageW(h, EM_GETTEXTRANGE, 0, (LPARAM)&tr);
	if (buf[0] == 0xFFFC) {
		RE_SelectRange(h, pos, pos + 1);
		SendMessageW(h, EM_REPLACESEL, TRUE, (LPARAM)L"");
	}
	// build & insert pict rtf
	std::string r = "{\\rtf1\\ansi ";
	Smart_RtfAppendPng(r, path, Smart_RE_DefaultCharTwips(h));
	r += "}";
	Smart_RichEdit_InsertRTF(h, r);
}

// Hide DC codes + colorize text + emit icons. Idempotent enough for EN_CHANGE calls.
// Hide DC codes + colorize text + emit icons. Idempotent under EN_CHANGE.
// Strategy: (1) clear any existing objects (U+FFFC) first, (2) hide/format DC tokens,
// (3) insert icons exactly once per token at its closing DC3 position.

static void Smart_ReformatLive()
{
	if (g_smartDualPath) return;
	if (!g_hSmartEdit || g_smartFormatting) return;
	g_smartFormatting = true;


	// Prevent flicker: disable redraw + mute events during transformation
	SendMessageW(g_hSmartEdit, WM_SETREDRAW, FALSE, 0);
	DWORD __oldMask = (DWORD)SendMessageW(g_hSmartEdit, EM_GETEVENTMASK, 0, 0);
	SendMessageW(g_hSmartEdit, EM_SETEVENTMASK, 0, 0);
	// Snapshot selection
	CHARRANGE saved{}; SendMessageW(g_hSmartEdit, EM_EXGETSEL, 0, (LPARAM)&saved);

	// 1) Reset base formatting (unhide + default color)
	SendMessageW(g_hSmartEdit, EM_SETSEL, 0, -1);
	CHARFORMAT2W base{}; base.cbSize = sizeof(base);
	base.dwMask = CFM_COLOR | CFM_HIDDEN;
	base.crTextColor = RGB(240, 240, 240);
	base.dwEffects = 0;
	SendMessageW(g_hSmartEdit, EM_SETCHARFORMAT, SCF_ALL, (LPARAM)&base);

	// 2) Walk current text once. If we see DC3...DC3, we CONSUME it:
	//    replace the token text with one inline object at that position.
	//    If an object is already present, skip.
	std::wstring t = RE_GetTextAll(g_hSmartEdit);


	// Local token constants to avoid undeclared identifier issues
	const wchar_t kDC1 = (wchar_t)0x0011;
	const wchar_t kDC3 = (wchar_t)0x0013;
	bool hasTokens = (t.find(kDC1) != std::wstring::npos) || (t.find(kDC3) != std::wstring::npos);
	const wchar_t DC1 = 0x0011, DC3 = 0x0013;

	struct Range { LONG a, b; COLORREF c; };
	std::vector<Range> ranges;
	std::vector<COLORREF> stack;
	COLORREF cur = RGB(255, 255, 255);
	LONG runStart = 0;

	for (LONG i = 0; i < (LONG)t.size();) {
		wchar_t ch = t[i];
		// Handle color open/close (DC1)

		// Reset color/stack at physical line breaks so styles never bleed across lines
		if (ch == L'\r' || ch == L'\n') {
			if (i > runStart) ranges.push_back({ runStart, i, cur });
			// consume CRLF as a unit if present
			if (ch == L'\r' && (i + 1) < (LONG)t.size() && t[i + 1] == L'\n') i += 2; else ++i;
			runStart = i;
			stack.clear();
			cur = RGB(255, 255, 255);
			continue;
		}
		if (ch == DC1 && i + 1 < (LONG)t.size()) {
			if (i > runStart) ranges.push_back({ runStart, i, cur });
			wchar_t nxt = t[i + 1];
			RE_SetHiddenRange(g_hSmartEdit, i, i + 2, true);
			if (nxt == L'!') {
				if (!stack.empty()) { cur = stack.back(); stack.pop_back(); }
				else cur = RGB(255, 255, 255);
			}
			else {
				switch (nxt) {
				case L'B': case L'E': case L'G': case L'H': case L'L': case L'M':
				case L'P': case L'R': case L'S': case L'T': case L'W': case L'Y':
					stack.push_back(cur); cur = Smart_ColorForLetter(nxt); break;
				default: break;
				}
			}
			i += 2; runStart = i; continue;
		}
		// Handle icon tokens (DC3 ... DC3)
		// Handle icon tokens (DC3 ... DC3)
		if (ch == DC3_CTRL) {
			LONG j = i + 1;
			while (j < (LONG)t.size() && t[j] != DC3_CTRL && t[j] != L'\r' && t[j] != L'\n') ++j;
			if (j < (LONG)t.size() && t[j] == DC3_CTRL) {
				if (i > runStart) ranges.push_back({ runStart, i, cur });

				// Extract key; tolerate an existing tear sentinel just before closing DC3
				std::wstring key = t.substr(i + 1, j - (i + 1));
				bool torn = false;
				if (!key.empty() && key.back() == TEAR_SENTINEL) { key.pop_back(); torn = true; }

				// Recognize against icon DB first; if not recognized, do nothing
				std::wstring iconPath;
				if (Smart_GetIconPathByKey(key, iconPath)) {
					// If not torn yet, tear ticket (insert ⧪ immediately before closing DC3)
					if (!torn) {
						RE_SelectRange(g_hSmartEdit, j, j);
						const wchar_t tearBuf[2] = { TEAR_SENTINEL, 0 };
						SendMessageW(g_hSmartEdit, EM_REPLACESEL, TRUE, (LPARAM)tearBuf);
						++j; // closing DC3 moved right
						torn = true;
					}

					// Hide the full token [i .. j] inclusive
					RE_SetHiddenRange(g_hSmartEdit, i, j + 1, true);

					// Ensure exactly one icon AFTER the token; check a tiny window to avoid duplicates
					bool hasObj = false;
					for (LONG probePos = j + 1; probePos <= j + 3; ++probePos) {
						wchar_t cbuf[2] = { 0 };
						TEXTRANGEW tr{}; tr.chrg.cpMin = probePos; tr.chrg.cpMax = probePos + 1; tr.lpstrText = cbuf;
						SendMessageW(g_hSmartEdit, EM_GETTEXTRANGE, 0, (LPARAM)&tr);
						if (cbuf[0] == 0xFFFC) { hasObj = true; break; }
					}
					if (!hasObj) {
						Smart_InsertIconObjectAt(g_hSmartEdit, j + 1, key);
					}

					// Advance past the token
					i = j + 1;
					runStart = i;
					continue;
				}
				else {
					// Not recognized: leave untouched, just skip over the closing DC3
					i = j + 1;
					runStart = i;
					continue;
				}
			}
		}
		++i;
	}
	if ((LONG)t.size() > runStart) ranges.push_back({ runStart, (LONG)t.size(), cur });

	// 3) Apply color formatting
	for (const auto& r : ranges) { RE_SetColorRange(g_hSmartEdit, r.a, r.b, r.c); }

	// 4) Restore selection
	SendMessageW(g_hSmartEdit, EM_EXSETSEL, 0, (LPARAM)&saved);

	// Restore event mask and redraw; force repaint once with final content
	SendMessageW(g_hSmartEdit, EM_SETEVENTMASK, 0, __oldMask);
	SendMessageW(g_hSmartEdit, WM_SETREDRAW, TRUE, 0);
	InvalidateRect(g_hSmartEdit, NULL, FALSE);
	g_smartLastHadTokens = hasTokens;
	UpdateWindow(g_hSmartEdit);
	g_smartFormatting = false;

	Smart_SnapEditToTop();
}




static LRESULT CALLBACK SmartEdit_WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	POINT pt{};

	switch (msg) {
	case WM_CHAR:
		if (wParam >= 0x20 || wParam == L'\t') { Smart_OnCharTyped((wchar_t)wParam); }
		break;
	case WM_KEYDOWN:
		if (wParam == VK_BACK) {
			if (Smart_OnBackspace()) return 0; // handled icon or bookkeeping
		}

		if (wParam == VK_RETURN) {
			// Shift+Enter: insert newline and expand UI
			if (GetKeyState(VK_SHIFT) & 0x8000) {
				int __lines = (int)SendMessageW(hwnd, EM_GETLINECOUNT, 0, 0);
				if (__lines >= g_smartMaxLines) { MessageBeep(MB_OK); Smart_SnapEditToTop(); return 0; }
				SendMessageW(hwnd, EM_REPLACESEL, TRUE, (LPARAM)L"\r\n");
				Smart_RewrapToWidth();
				Smart_SnapEditToTop();
				return 0;
			}
			// Ctrl+Enter: pass to default RichEdit
			if (GetKeyState(VK_CONTROL) & 0x8000) return CallWindowProc(g_SmartOrigEditProc, hwnd, msg, wParam, lParam);
			// Plain Enter: Send (raw, unprocessed)
			Smart_SendActiveText();
			return 0;
		}
		if (wParam == VK_ESCAPE) { Smart_Show(false); return 0; }
		break;
	case WM_PASTE:
		if (Smart_OnPaste()) return 0; // eat default paste
		break;
	case WM_GETDLGCODE: return DLGC_WANTALLKEYS;
	}
	return CallWindowProc(g_SmartOrigEditProc, hwnd, msg, wParam, lParam);
}

// ---- Scoped redraw helpers to avoid full-window repaints on Smart window ----
static void Smart_InvalidatePressedIcon(HWND hwnd) {
	if (g_smartPressedGroup < 0 || g_smartPressedIndex < 0) return;
	Smart_EnsureIconDatabaseLoaded();
	int vx = g_smartTrayRect.left;
	int vy = g_smartTrayRect.top;
	int vw = (g_smartTrayRect.right - g_smartTrayRect.left);
	int vh = (g_smartTrayRect.bottom - g_smartTrayRect.top);
	int rowH = std::max(20, vh);
	int step = rowH + kSmartIconPad;
	int gx = vx + g_smartTrayScrollX;

	for (size_t gi = 0; gi < g_smartGroups.size(); ++gi) {
		int contentX = gx + 36;
		int n = (int)g_smartGroups[gi].items.size();
		int groupW = 40 + n * step + kSmartIconPad;
		if ((int)gi == g_smartPressedGroup) {
			int yTop = vy + (vh - rowH) / 2;
			int x = contentX + g_smartPressedIndex * step;
			RECT r = { x, yTop, x + rowH, yTop + rowH };
			InvalidateRect(hwnd, &r, FALSE);
			return;
		}
		gx += groupW;
	}
}

static void Smart_InvalidateColorOrb(HWND hwnd) {
	if (g_smartColorPressedIndex < 0) return;
	int totalButtons = (int)g_smartNumColorButtons + 1;
	int W = g_smartColorRect.right - g_smartColorRect.left;
	int H = g_smartColorRect.bottom - g_smartColorRect.top;
	int minGap = 1;
	int btn = std::max(4, std::min(H - 2, (W - minGap * (totalButtons + 1)) / totalButtons));
	int gap = minGap;
	int needed = btn * totalButtons + (totalButtons + 1) * gap;
	int xStart = g_smartColorRect.left + (W - needed) + gap;
	int yBtn = g_smartColorRect.top + (H - btn) / 2;
	int bx = xStart + g_smartColorPressedIndex * (btn + gap);
	RECT r = { bx, yBtn, bx + btn, yBtn + btn };
	InvalidateRect(hwnd, &r, FALSE);
}

LRESULT CALLBACK Smart_WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	POINT pt{};

	switch (msg) {

	case WM_APP_SMART_FORMAT:
		if (g_smartDualPath) { break; }
		if (!g_smartFormatting) {
			g_smartFormatQueued = false;
			Smart_ReformatLive();

			// Always rewrap to keep expansion/shrink in sync
			int linesLR = (int)SendMessageW(g_hSmartEdit, EM_GETLINECOUNT, 0, 0);
			int lines = (int)max<LRESULT>(1, linesLR);
			g_smartLastLineCount = lines;
			Smart_RewrapToWidth();
			Smart_SnapEditToTop();
		}
		return 0;

	case WM_SETCURSOR: {
		// I-beam only when hovering the RichEdit child; arrow elsewhere
		GetCursorPos(&pt); ScreenToClient(hwnd, &pt);
		HWND hChild = ChildWindowFromPoint(hwnd, pt);
		if (hChild && hChild == g_hSmartEdit) {
			return FALSE; // let the edit control set IDC_IBEAM
		}
		if (PtInRect(&g_smartDragRect, pt)) { SetCursor(LoadCursor(NULL, IDC_SIZEALL)); return TRUE; }
		SetCursor(LoadCursor(NULL, IDC_ARROW));
		return TRUE;
	}
	case WM_MOUSEACTIVATE: return MA_ACTIVATE;
	case WM_CTLCOLOREDIT: {
		HDC hdc = (HDC)wParam;
		HWND hCtl = (HWND)lParam;
		if (hCtl == g_hSmartEdit) {
			SetTextColor(hdc, RGB(240, 240, 240));           // Stellaris white text
			SetBkColor(hdc, RGB(28, 44, 46));                // Stellaris greenish background
			static HBRUSH s_brSmartBG = nullptr;
			if (!s_brSmartBG) s_brSmartBG = CreateSolidBrush(RGB(28, 44, 46));
			return (LRESULT)s_brSmartBG;                   // Brush to paint bg
		}
		break;
	}
	case WM_ERASEBKGND: return 0;
	case WM_CREATE: {
		// RichEdit child
		g_hSmartEdit = CreateWindowExW(0, L"RICHEDIT50W", L"", WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_AUTOVSCROLL | ES_AUTOHSCROLL | ES_LEFT,
			g_smartPad, g_smartTopStrip + g_smartPad, g_smartW - 2 * g_smartPad, g_smartLineH,
			hwnd, (HMENU)1001, hInst, nullptr);
		// Ensure we get EN_UPDATE/EN_CHANGE/SEL notifications
		DWORD __evt = (DWORD)SendMessageW(g_hSmartEdit, EM_GETEVENTMASK, 0, 0);
		SendMessageW(g_hSmartEdit, EM_SETEVENTMASK, 0, (LPARAM)(__evt | ENM_UPDATE | ENM_CHANGE | ENM_SELCHANGE | ENM_SCROLL));

		// Ensure wrapping is enabled (remove ES_AUTOHSCROLL) and set wrap width to edit client
		LONG_PTR st = GetWindowLongPtrW(g_hSmartEdit, GWL_STYLE);
		SetWindowLongPtrW(g_hSmartEdit, GWL_STYLE, st & ~ES_AUTOHSCROLL);
		Smart_ApplyWordWrapWidth();

		// Request change/update/sel notifications from RichEdit
		DWORD evtMask = (DWORD)SendMessageW(g_hSmartEdit, EM_GETEVENTMASK, 0, 0);
		SendMessageW(g_hSmartEdit, EM_SETEVENTMASK, 0, (LPARAM)(evtMask | ENM_CHANGE | ENM_UPDATE | ENM_SELCHANGE | ENM_SCROLL));
		SendMessageW(g_hSmartEdit, EM_SETLIMITTEXT, (WPARAM)65535, 0);

		// Create right-docked "Send" button (owner-draw)
		g_hSmartSend = CreateWindowExW(0, L"BUTTON", L"Send",
			WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
			0, 0, g_smartSendW, g_smartLineH,
			hwnd, (HMENU)2001, hInst, nullptr);
		// Place send immediately at creation to avoid any pre-layout paint
		SetWindowPos(g_hSmartSend, HWND_TOP,
			g_smartPad + (g_smartW - 2 * g_smartPad - (g_smartPad + g_smartSendW)) + g_smartPad,
			g_smartTopStrip + g_smartPad,
			g_smartSendW,
			g_smartLineH,
			SWP_NOACTIVATE);
		// Stellaris RichEdit workspace colors
		SendMessageW(g_hSmartEdit, EM_SETBKGNDCOLOR, (WPARAM)FALSE, (LPARAM)RGB(28, 44, 46));
		CHARFORMAT2W cf{}; cf.cbSize = sizeof(cf); cf.dwMask = CFM_COLOR; cf.crTextColor = RGB(240, 240, 240);
		SendMessageW(g_hSmartEdit, EM_SETCHARFORMAT, SCF_ALL, (LPARAM)&cf);
		ShowScrollBar(g_hSmartEdit, SB_VERT, FALSE);
		ShowScrollBar(g_hSmartEdit, SB_HORZ, FALSE);
		// Font
		HFONT hFont = CreateFontW(22, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Bahnschrift SemiBold");
		if (!hFont) hFont = CreateFontW(22, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI Semibold");
		if (!hFont) hFont = CreateFontW(24, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
			OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Trebuchet MS");
		SendMessageW(g_hSmartEdit, WM_SETFONT, (WPARAM)hFont, TRUE);
		if (g_hSmartSend) SendMessageW(g_hSmartSend, WM_SETFONT, (WPARAM)hFont, TRUE);
		// Enforce white text + larger size to utilize line height
		{
			CHARFORMAT2W cf{}; ZeroMemory(&cf, sizeof(cf));
			cf.cbSize = sizeof(cf);
			cf.dwMask = CFM_COLOR | CFM_SIZE;
			cf.crTextColor = RGB(240, 240, 240);
			cf.yHeight = 360; // ~22pt (20 * pt), matches ~29px line at 96 DPI
			// Apply to entire buffer and default
			SendMessageW(g_hSmartEdit, EM_SETSEL, 0, -1);
			SendMessageW(g_hSmartEdit, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
			SendMessageW(g_hSmartEdit, EM_SETSEL, -1, -1);
			SendMessageW(g_hSmartEdit, EM_SETCHARFORMAT, SCF_ALL, (LPARAM)&cf);

			// Initial layout so the Send button is aligned before first paint
			/*wrap_lite*/ Smart_RewrapToWidth();
			Smart_UpdateLayout(1);

			ShowWindow(g_hSmartSend, SW_SHOW);
		}
		// Initialize control positions on create (button aligned with edit)
		/*wrap_lite*/ Smart_RewrapToWidth();
		Smart_UpdateLayout(1);


		// Ensure button aligns with edit immediately
		Smart_UpdateLayout(1);
		// Scale up font height so text uses more vertical space
		{
			HFONT hFont = (HFONT)SendMessageW(g_hSmartEdit, WM_GETFONT, 0, 0);
			if (hFont) {
				LOGFONT lf{};
				if (GetObject(hFont, sizeof(lf), &lf)) {
					lf.lfHeight = -20; // increase absolute size (was smaller before)
					HFONT hBig = CreateFontIndirect(&lf);
					SendMessageW(g_hSmartEdit, WM_SETFONT, (WPARAM)hBig, TRUE);
				}
			}
		}
		// Force existing and future text to white
		{
			CHARFORMAT2W cfW{}; ZeroMemory(&cfW, sizeof(cfW));
			cfW.cbSize = sizeof(cfW); cfW.dwMask = CFM_COLOR | CFM_SIZE; cfW.crTextColor = RGB(240, 240, 240); cfW.yHeight = 360;
			// Affect entire buffer
			SendMessageW(g_hSmartEdit, EM_SETSEL, 0, -1);
			SendMessageW(g_hSmartEdit, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cfW);
			SendMessageW(g_hSmartEdit, EM_SETSEL, -1, -1);
			// Default for new typing
			SendMessageW(g_hSmartEdit, EM_SETCHARFORMAT, SCF_ALL, (LPARAM)&cfW);
		}
		// set default text color
		g_SmartOrigEditProc = (WNDPROC)SetWindowLongPtrW(g_hSmartEdit, GWLP_WNDPROC, (LONG_PTR)SmartEdit_WndProc);
		Smart_UpdateLayout(1);
		SetFocus(g_hSmartEdit);
		Smart_UpdateLayout(1);
		return 0;
	}

	case WM_NCHITTEST: {
		// Dynamic hit-test for Smart window drag strip: return HTCAPTION when the pointer
		// is in the header band to the left of the first color orb and above the icon tray.
		POINT cpt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		ScreenToClient(hwnd, &cpt);

		// Derive geometry from current layout (mirrors paint/layout math)
		int colorW = g_smartColorRect.right - g_smartColorRect.left;
		int colorH = g_smartColorRect.bottom - g_smartColorRect.top;
		int totalButtons = (int)g_smartNumColorButtons + 1; // + reset
		int gap = 1;
		int btn = 0;
		if (totalButtons > 0) {
			int maxBtnFromH = colorH - 2;
			int maxBtnFromW = (colorW - gap * (totalButtons + 1)) / totalButtons;
			if (maxBtnFromW < 0) maxBtnFromW = 0;
			btn = std::max(4, std::min(maxBtnFromH, maxBtnFromW));
		}
		int needed = btn * totalButtons + (totalButtons + 1) * gap;
		if (totalButtons > 0 && needed > colorW) {
			btn = std::max(4, (colorW - (totalButtons + 1) * gap) / totalButtons);
			if (btn < 0) btn = 0;
			needed = btn * totalButtons + (totalButtons + 1) * gap;
		}
		int xStart = g_smartColorRect.left + (colorW - needed) + gap; // X of first orb (right-flush)
		int dragRight = xStart - 6;
		int dragBottom = g_smartTrayRect.top;

		// Clamp to safe values
		if (dragRight < g_smartPad) dragRight = g_smartPad;
		if (dragBottom < 0) dragBottom = 0;

		RECT dynDrag = { g_smartPad + 1, 1, dragRight, dragBottom > 1 ? dragBottom - 1 : dragBottom };
		if (dynDrag.right < dynDrag.left) dynDrag.right = dynDrag.left;
		if (dynDrag.bottom < dynDrag.top) dynDrag.bottom = dynDrag.top;

		if (PtInRect(&dynDrag, cpt)) return HTCAPTION;
		return HTCLIENT;
	}


	case WM_TIMER:
		if (wParam == 9001) {
			Smart_InvalidatePressedIcon(hwnd); Smart_InvalidateColorOrb(hwnd);
			g_smartColorPressedUntil = 0; g_smartColorPressedIndex = -1;
			g_smartIconPressedUntil = 0;  g_smartPressedGroup = -1; g_smartPressedIndex = -1;
			KillTimer(hwnd, 9001);
			return 0;
		}
		break;

	case WM_PAINT: {
		PAINTSTRUCT ps; HDC hdc = BeginPaint(hwnd, &ps);
		RECT rc; GetClientRect(hwnd, &rc);

		HBRUSH bg = CreateSolidBrush(RGB(20, 34, 35)); // dark
		FillRect(hdc, &rc, bg);
		DeleteObject(bg);


		// Single-pixel orange frame (no fill)
		RECT r1 = rc;
		HBRUSH b1 = CreateSolidBrush(RGB(255, 140, 0));
		FrameRect(hdc, &r1, b1);
		DeleteObject(b1);

		// === Drag Area: bounded to left of color row and down to top of icon tray ===
		{
			// compute where the color row actually starts (flush-right layout)
			Gdiplus::Rect colorRow(g_smartColorRect.left, g_smartColorRect.top, g_smartColorRect.right, g_smartColorRect.bottom);
			colorRow.Width -= colorRow.X;  // convert RECT (l,t,w,h)
			colorRow.Height -= colorRow.Y;
			const int totalButtons = (int)g_smartNumColorButtons + 1; // + reset
			const int minGap = 1;
			int maxBtnFromH = colorRow.Height - 2;
			int maxBtnFromW = (colorRow.Width - minGap * (totalButtons + 1)) / totalButtons;
			int btn = std::max(4, std::min(maxBtnFromH, maxBtnFromW));
			int gap = minGap;
			int needed = btn * totalButtons + (totalButtons + 1) * gap;
			if (needed > colorRow.Width && totalButtons > 0) {
				btn = std::max(4, (colorRow.Width - (totalButtons + 1) * gap) / totalButtons);
				needed = btn * totalButtons + (totalButtons + 1) * gap;
			}
			int xStart = colorRow.X + (colorRow.Width - needed) + gap; // first orb X (right-flush)

			LONG dragRight = xStart - 6; if (dragRight < 80) dragRight = 80;
			LONG dragBottom = g_smartTrayRect.top; if (dragBottom < 0) dragBottom = 0;
			RECT rStrip = { 0, 0, dragRight, dragBottom };
			// Inset to reveal 1px orange frame at top/left/bottom
			rStrip.left += 1;
			rStrip.top += 1;
			if (rStrip.bottom > rStrip.top) rStrip.bottom -= 1;
			g_smartDragRect = rStrip;

			// Visuals: base + yellow diagonal stripes
			HBRUSH base = CreateSolidBrush(RGB(20, 34, 35));
			FillRect(hdc, &rStrip, base);
			DeleteObject(base);

			HRGN clipRgn = CreateRectRgn(rStrip.left, rStrip.top, rStrip.right, rStrip.bottom);
			SelectClipRgn(hdc, clipRgn);

			HPEN pen = CreatePen(PS_SOLID, 0, RGB(247, 252, 52));
			HBRUSH stripe = CreateSolidBrush(RGB(247, 252, 52));
			HGDIOBJ oldPen = SelectObject(hdc, pen);
			HGDIOBJ oldBr = SelectObject(hdc, stripe);
			const int step = 16;
			int H = rStrip.bottom - rStrip.top; if (H < 1) H = 1;
			for (int x = -H; x < rStrip.right + H; x += step) {
				POINT poly[4] = { { x, 0 }, { x + step / 2, 0 }, { x - step / 2 + H, H }, { x - step + H, H } };
				Polygon(hdc, poly, 4);
			}
			SelectObject(hdc, oldBr); SelectObject(hdc, oldPen);
			DeleteObject(stripe); DeleteObject(pen);
			SelectClipRgn(hdc, NULL); DeleteObject(clipRgn);

			// Label
			// Label (outlined, larger for readability)
			SetBkMode(hdc, TRANSPARENT);
			// base text color drawn last
			COLORREF mainColor = RGB(240, 240, 240);
			COLORREF outlineColor = RGB(0, 0, 0);

			HFONT hF = CreateFontW(28, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
				DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
				ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
			HGDIOBJ oldF = SelectObject(hdc, hF);

			RECT rTxt = rStrip;
			// Small horizontal padding so bigger text doesn't feel cramped
			InflateRect(&rTxt, -4, 0);

			// Draw 4-way outline (N,S,E,W), then main text centered
			SetTextColor(hdc, outlineColor);
			RECT rO = rTxt;

			OffsetRect(&rO, -1, 0); DrawTextW(hdc, L"Drag Area", -1, &rO, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
			rO = rTxt; OffsetRect(&rO, +1, 0); DrawTextW(hdc, L"Drag Area", -1, &rO, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
			rO = rTxt; OffsetRect(&rO, 0, -1); DrawTextW(hdc, L"Drag Area", -1, &rO, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
			rO = rTxt; OffsetRect(&rO, 0, +1); DrawTextW(hdc, L"Drag Area", -1, &rO, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

			SetTextColor(hdc, mainColor);
			DrawTextW(hdc, L"Drag Area", -1, &rTxt, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

			SelectObject(hdc, oldF);
			DeleteObject(hF);
		}
		// ---- Color row (flush-right) + single-row icon tray ----
		{
			Gdiplus::Graphics gg(hdc);
			// COLOR ROW
			Gdiplus::Rect colorRow(g_smartColorRect.left, g_smartColorRect.top, g_smartColorRect.right, g_smartColorRect.bottom);
			// convert RECT (l,t,w,h)
			colorRow.Width -= colorRow.X;
			colorRow.Height -= colorRow.Y;
			const int totalButtons = (int)g_smartNumColorButtons + 1; // + reset
			const int minGap = 1;
			int maxBtnFromH = colorRow.Height - 2;
			int maxBtnFromW = (colorRow.Width - minGap * (totalButtons + 1)) / totalButtons;
			int btn = std::max(4, std::min(maxBtnFromH, maxBtnFromW));
			int gap = minGap;
			int needed = btn * totalButtons + (totalButtons + 1) * gap;
			if (needed > colorRow.Width && totalButtons > 0) {
				// squeeze buttons if needed
				btn = std::max(4, (colorRow.Width - (totalButtons + 1) * gap) / totalButtons);
				needed = btn * totalButtons + (totalButtons + 1) * gap;
			}
			int xStart = colorRow.X + (colorRow.Width - needed) + gap; // right-flush
			int yBtn = colorRow.Y;
			Gdiplus::SolidBrush slotBrush(Gdiplus::Color(255, 25, 45, 55));
			Gdiplus::Pen outline(Gdiplus::Color(100, 0, 120, 150), 1.0f);
			Gdiplus::Pen crossPen(Gdiplus::Color(255, 252, 86, 70), 2.0f);

			for (size_t i = 0; i < g_smartNumColorButtons; ++i) {
				int bx = xStart + int(i) * (btn + gap);
				Gdiplus::Rect r(bx, yBtn, btn, btn);
				gg.FillRectangle(&slotBrush, r);
				gg.DrawRectangle(&outline, r);
				int inset = 2;
				Gdiplus::Rect orb(bx + inset, yBtn + inset, btn - inset * 2, btn - inset * 2);
				Gdiplus::SolidBrush orbBrush(g_smartColorButtonColors[i]);
				gg.FillEllipse(&orbBrush, orb);

				DWORD now = GetTickCount();
				if ((int)i == g_smartColorPressedIndex && now < g_smartColorPressedUntil) {
					Gdiplus::Pen p(Gdiplus::Color(255, 247, 252, 52), 2.0f);
					gg.DrawRectangle(&p, r);
				}
			}
			// draw reset X at the end
			{
				int bx = xStart + int(g_smartNumColorButtons) * (btn + gap);
				Gdiplus::Rect r(bx, yBtn, btn, btn);
				gg.FillRectangle(&slotBrush, r);
				gg.DrawRectangle(&outline, r);
				gg.DrawLine(&crossPen, Gdiplus::Point(r.X + 3, r.Y + 3), Gdiplus::Point(r.X + r.Width - 4, r.Y + r.Height - 4));
				gg.DrawLine(&crossPen, Gdiplus::Point(r.X + r.Width - 4, r.Y + 3), Gdiplus::Point(r.X + 3, r.Y + r.Height - 4));
			}

			// ICON TRAY (single row with scroll)
			Smart_EnsureIconDatabaseLoaded();
			Gdiplus::Rect tray(g_smartTrayRect.left, g_smartTrayRect.top, g_smartTrayRect.right, g_smartTrayRect.bottom);
			tray.Width -= tray.X; tray.Height -= tray.Y;

			int vx = tray.X;
			int vy = tray.Y;
			int vw = tray.Width;
			int vh = tray.Height;

			int rowH = std::max(20, vh); // fill full height for flush top/bottom // single row fills height
			// clamp scrolling
			int totalW = Smart_TotalTrayWidthForRowH(rowH);
			int minScroll = std::min(0, vw - totalW);
			if (g_smartTrayScrollX < minScroll) g_smartTrayScrollX = minScroll;
			if (g_smartTrayScrollX > 0) g_smartTrayScrollX = 0;

			Gdiplus::Region oldClip; gg.GetClip(&oldClip);
			Gdiplus::Rect rClip(vx, vy, vw, vh);
			gg.SetClip(rClip, Gdiplus::CombineModeReplace);

			Gdiplus::Pen div(Gdiplus::Color(100, 80, 120, 140), 1);
			Gdiplus::FontFamily ff(L"Segoe UI");
			Gdiplus::Font lab(&ff, 11.0, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
			Gdiplus::SolidBrush white(Gdiplus::Color(255, 240, 240, 240));
			Gdiplus::SolidBrush textShadow(Gdiplus::Color(150, 0, 0, 0));

			int gx = vx + g_smartTrayScrollX;
			DWORD nowTick = GetTickCount();

			for (size_t gi = 0; gi < g_smartGroups.size(); ++gi) {
				const auto& grp = g_smartGroups[gi];
				// left divider and angled label area
				gg.DrawLine(&div, Gdiplus::Point(gx + 2, vy), Gdiplus::Point(gx + 2, vy + vh));
				// short label (removed for compact tray)
				// [kept left divider; titles suppressed]
				// icons (single row)
				int contentX = gx + 36;
				int step = rowH + kSmartIconPad;
				for (size_t i = 0; i < grp.items.size(); ++i) {
					int x = contentX + int(i) * step;
					Gdiplus::Rect dst(x, vy + (vh - rowH) / 2, rowH, rowH);
					if (grp.items[i].img) gg.DrawImage(grp.items[i].img, dst);
					else { Gdiplus::Pen p(Gdiplus::Color(200, 180, 80, 80)); gg.DrawRectangle(&p, dst); }
					if ((int)gi == g_smartPressedGroup && (int)i == g_smartPressedIndex && nowTick < g_smartIconPressedUntil) {
						Gdiplus::Pen ring(Gdiplus::Color(255, 247, 252, 52), 2.0f);
						Gdiplus::SolidBrush fl(Gdiplus::Color(60, 247, 252, 52));
						gg.FillRectangle(&fl, dst);
						gg.DrawRectangle(&ring, dst);
					}
				}

				// advance x by this group's width
				int groupW = 40 + (int)grp.items.size() * step;
				gx += groupW;
			}
			if (nowTick < g_smartIconPressedUntil || nowTick < g_smartColorPressedUntil) {
				Smart_InvalidatePressedIcon(hwnd);
				Smart_InvalidateColorOrb(hwnd);
			}gg.SetClip(&oldClip, Gdiplus::CombineModeReplace);
		}

		// Visible separator around RichEdit (2-line bevel, no fill)
		if (g_hSmartEdit) {
			RECT r; GetWindowRect(g_hSmartEdit, &r);
			MapWindowPoints(NULL, hwnd, (LPPOINT)&r, 2);
			HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
			HPEN p1 = CreatePen(PS_SOLID, 1, RGB(120, 180, 185)); // lighter edge
			HGDIOBJ oldPen = SelectObject(hdc, p1);
			Rectangle(hdc, r.left, r.top, r.right, r.bottom);
			SelectObject(hdc, oldPen); DeleteObject(p1);

			InflateRect(&r, -1, -1);
			HPEN p2 = CreatePen(PS_SOLID, 1, RGB(18, 28, 30));  // inner darker edge
			oldPen = SelectObject(hdc, p2);
			Rectangle(hdc, r.left, r.top, r.right, r.bottom);
			SelectObject(hdc, oldPen); DeleteObject(p2);
			SelectObject(hdc, oldBrush);
		}
		EndPaint(hwnd, &ps);
		return 0;
	}
	case WM_LBUTTONDOWN: {
		pt.x = GET_X_LPARAM(lParam); pt.y = GET_Y_LPARAM(lParam);
		// DRAG BAND HIT-TEST
		{
			// Compute dynamic drag band (same as WM_NCHITTEST) and start a move if inside.
			int colorW = g_smartColorRect.right - g_smartColorRect.left;
			int colorH = g_smartColorRect.bottom - g_smartColorRect.top;
			int totalButtons = (int)g_smartNumColorButtons + 1; // + reset
			int gap = 1;
			int btn = 0;
			if (totalButtons > 0) {
				int maxBtnFromH = colorH - 2;
				int maxBtnFromW = (colorW - gap * (totalButtons + 1)) / totalButtons;
				if (maxBtnFromW < 0) maxBtnFromW = 0;
				btn = std::max(4, std::min(maxBtnFromH, maxBtnFromW));
			}
			int needed = btn * totalButtons + (totalButtons + 1) * gap;
			if (totalButtons > 0 && needed > colorW) {
				btn = std::max(4, (colorW - (totalButtons + 1) * gap) / totalButtons);
				if (btn < 0) btn = 0;
				needed = btn * totalButtons + (totalButtons + 1) * gap;
			}
			int xStart = g_smartColorRect.left + (colorW - needed) + gap;
			int dragRight = xStart - 6;
			int dragBottom = g_smartTrayRect.top;
			if (dragRight < g_smartPad) dragRight = g_smartPad;
			if (dragBottom < 0) dragBottom = 0;
			RECT dynDrag = { g_smartPad + 1, 1, dragRight, dragBottom > 1 ? dragBottom - 1 : dragBottom };
			if (dynDrag.right < dynDrag.left) dynDrag.right = dynDrag.left;
			if (dynDrag.bottom < dynDrag.top) dynDrag.bottom = dynDrag.top;
			if (PtInRect(&dynDrag, pt)) { ReleaseCapture(); SendMessage(hwnd, WM_SYSCOMMAND, SC_MOVE | HTCAPTION, 0); return 0; }
		}
	}
					   // COLOR/TRAY HIT-TEST (split to prevent cross-trigger)
					   if (PtInRect(&g_smartColorRect, pt)) {
						   // --- COLOR ROW HIT-TEST (unchanged math) ---
						   int totalButtons = (int)g_smartNumColorButtons + 1;
						   int W = g_smartColorRect.right - g_smartColorRect.left;
						   int H = g_smartColorRect.bottom - g_smartColorRect.top;
						   int minGap = 1;
						   int btn = std::max(4, std::min(H - 2, (W - minGap * (totalButtons + 1)) / totalButtons));
						   int gap = minGap;
						   int needed = btn * totalButtons + (totalButtons + 1) * gap;
						   int xStart = g_smartColorRect.left + (W - needed) + gap;
						   int localX = pt.x - xStart;
						   int col = (localX >= 0) ? (localX / (btn + gap)) : -1;
						   if (col >= 0 && col < totalButtons) {
							   g_smartColorPressedIndex = col;
							   g_smartColorPressedUntil = GetTickCount() + 50;
							   RECT orb = { xStart + col * (btn + gap), g_smartColorRect.top + (H - btn) / 2, 0, 0 };
							   orb.right = orb.left + btn;
							   orb.bottom = orb.top + btn;
							   InvalidateRect(hwnd, &orb, FALSE);
							   SetTimer(hwnd, 9001, 60, NULL);
							   Smart_OnColorButton(col);
							   return 0;
						   }
					   }
					   else if (PtInRect(&g_smartTrayRect, pt)) {
						   // --- ICON TRAY HIT-TEST (existing logic preserved) ---
						   Smart_EnsureIconDatabaseLoaded();
						   int vx = g_smartTrayRect.left;
						   int vy = g_smartTrayRect.top;
						   int vw = (g_smartTrayRect.right - g_smartTrayRect.left);
						   int vh = (g_smartTrayRect.bottom - g_smartTrayRect.top);
						   int rowH = std::max(20, vh); // fill full height for flush top/bottom
						   int step = rowH + kSmartIconPad;
						   int gx = vx + g_smartTrayScrollX;
						   int x = pt.x; int y = pt.y;

						   // iterate groups
						   for (size_t gi = 0; gi < g_smartGroups.size(); ++gi) {
							   int contentX = gx + 36;
							   int n = (int)g_smartGroups[gi].items.size();
							   int groupW = 40 + n * step + kSmartIconPad;

							   // check inside content row (single row)
							   int yTop = vy + (vh - rowH) / 2;
							   if (x >= contentX && x < contentX + n * step && y >= yTop && y < yTop + rowH) {
								   int local = x - contentX;
								   int idx = local / step;
								   if (idx >= 0 && idx < n) {
									   g_smartPressedGroup = (int)gi; g_smartPressedIndex = idx;
									   g_smartIconPressedUntil = GetTickCount() + 50;
									   int yTop2 = vy + (vh - rowH) / 2;
									   int xIcon = contentX + idx * step;
									   RECT ir = { xIcon, yTop2, xIcon + rowH, yTop2 + rowH };
									   InvalidateRect(hwnd, &ir, FALSE);
									   SetTimer(hwnd, 9001, 60, NULL);
									   // insert icon visually + remember key
									   Smart_InsertIconAtCaret(g_smartGroups[gi].items[idx].key);
									   return 0;
								   }
							   }
							   gx += groupW;
						   }
						   return 0;
					   }
					   break;


	case WM_MOUSEWHEEL: {
		short delta = GET_WHEEL_DELTA_WPARAM(wParam);
		// Scroll only if cursor is over tray
		GetCursorPos(&pt); ScreenToClient(hwnd, &pt);
		if (PtInRect(&g_smartTrayRect, pt)) {
			int vw = (g_smartTrayRect.right - g_smartTrayRect.left);
			int vh = (g_smartTrayRect.bottom - g_smartTrayRect.top);
			int rowH = std::max(20, vh); // fill full height for flush top/bottom
			int totalW = Smart_TotalTrayWidthForRowH(rowH);
			int minScroll = std::min(0, vw - totalW);
			int step = rowH + kSmartIconPad; g_smartTrayScrollX += (delta > 0 ? step : -step);
			if (g_smartTrayScrollX < minScroll) g_smartTrayScrollX = minScroll;
			if (g_smartTrayScrollX > 0) g_smartTrayScrollX = 0;
			Smart_InvalidatePressedIcon(hwnd);
			Smart_InvalidateColorOrb(hwnd);
			RedrawWindow(hwnd, &g_smartTrayRect, NULL, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
			SetTimer(hwnd, 9001, 60, NULL);
			return 0;
		}
	} break;
	case WM_SIZE: /*wrap_lite*/ Smart_RewrapToWidth(); return 0;
	case WM_DRAWITEM: {
		const DRAWITEMSTRUCT* di = (const DRAWITEMSTRUCT*)lParam;
		if (di->CtlID == 2001) { // Send button
			HDC hdc = di->hDC;
			RECT r = di->rcItem;
			// background (dark teal like edit)
			HBRUSH bg = CreateSolidBrush(RGB(28, 44, 46)); FillRect(hdc, &r, bg); DeleteObject(bg);
			// outer orange thin frame
			HPEN pen = CreatePen(PS_SOLID, 1, RGB(255, 140, 0));
			HGDIOBJ oldPen = SelectObject(hdc, pen);
			HGDIOBJ oldBr = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
			Rectangle(hdc, r.left, r.top, r.right, r.bottom);
			SelectObject(hdc, oldBr); SelectObject(hdc, oldPen); DeleteObject(pen);
			// label
			SetBkMode(hdc, TRANSPARENT); SetTextColor(hdc, RGB(240, 240, 240));
			const wchar_t* txt = L"Send";
			DrawTextW(hdc, txt, -1, (RECT*)&r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
			return TRUE;
		}
		break;
	}

	case WM_COMMAND:
		if ((HWND)lParam == g_hSmartEdit && HIWORD(wParam) == EN_UPDATE) {
			if (g_smartDualPath) return 0;
			// Hide tokens immediately around caret to avoid visible control bytes
			Smart_QuickHideTokensAroundCaret(g_hSmartEdit);
			// Coalesce: post a single formatting pass; ignore floods while one is queued or running
			if (!g_smartFormatting && !g_smartFormatQueued) {
				g_smartFormatQueued = true;
				PostMessageW(hwnd, WM_APP_SMART_FORMAT, 0, 0);
			}
			return 0;
		}

		if (LOWORD(wParam) == 2001 && HIWORD(wParam) == BN_CLICKED) {
			Smart_SendActiveText();
			return 0;
		}
		break;
	case WM_MOVE:
	case WM_MOVING: {
		RECT r; GetWindowRect(hwnd, &r);
		g_smartX = r.left; g_smartY = r.top; Smart_SavePosition();
		return 0;
	}
	case WM_DESTROY:
		g_hSmartWnd = nullptr; g_hSmartEdit = nullptr; g_smartVisible = false; return 0;
	}
	return DefWindowProc(hwnd, msg, wParam, lParam);
}


void EnsureSmartWindow()
{
	if (g_hSmartWnd) return;
	WNDCLASSW wc{}; wc.lpfnWndProc = Smart_WndProc; wc.hInstance = hInst;
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.lpszClassName = L"StuddySmartInput";
	wc.hbrBackground = CreateSolidBrush(RGB(20, 34, 35)); RegisterClassW(&wc);
	g_hSmartWnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"StuddySmartInput", L"", WS_POPUP,
		g_smartX, g_smartY, g_smartW + g_smartSendW, g_smartTopStrip + g_smartPad + g_smartLineH + g_smartPad, nullptr, nullptr, hInst, nullptr);
	ShowWindow(g_hSmartWnd, SW_HIDE);
}

void Smart_Show(bool show)
{
	EnsureSmartWindow();
	g_smartVisible = show;
	if (show) {
		HWND __prev = GetForegroundWindow();
		g_prevForegroundBeforeSmart = Smart_IsReasonableTarget(__prev) ? __prev : nullptr;

		ShowWindow(g_hSmartWnd, SW_SHOW);
		/*wrap_lite*/ Smart_RewrapToWidth();
		Smart_UpdateLayout(1);
		SetWindowPos(g_hSmartWnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
		SetForegroundWindow(g_hSmartWnd);
		SetActiveWindow(g_hSmartWnd);
		BringWindowToTop(g_hSmartWnd);
		SetFocus(g_hSmartEdit);
	}
	else {
		ShowWindow(g_hSmartWnd, SW_HIDE);
	}
}

void Smart_Toggle()
{
	EnsureSmartWindow();
	Smart_Show(!g_smartVisible);
}