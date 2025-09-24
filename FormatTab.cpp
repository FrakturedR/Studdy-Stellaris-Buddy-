#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <gdiplus.h>
#include "FormatTab.h"
#include <string>
#include <Richedit.h>
#include <Richole.h>


#ifndef EM_BEGINUNDOACTION
// Older RichEdit headers may not define these undo-grouping messages.
// We guard their usage; when absent, replacement still works (just no grouped undo).
#endif
#ifndef EM_ENDUNDOACTION
#endif

#include <CommCtrl.h>
#include <commdlg.h>
#include <vector>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <utility>
#include <filesystem>
#include <dwmapi.h>
#include <uxtheme.h>
#pragma comment(lib, "UxTheme.lib")
#pragma comment(lib, "Dwmapi.lib")
#ifndef IDC_FORMAT_RICHEDIT
#define IDC_FORMAT_RICHEDIT 5001
#endif

// === Absolute overlay editor rectangle (anchored to client area) ===
// We deliberately position the RichEdit overlay by fixed offsets from the
// *client* top-left of the main window (severed from any side-panel math).
// These values match the requested red-highlight bounds in the provided mock.
// Left/top are client offsets; width keeps the original right edge aligned.
static const int kFormatEditLeft = 28;   // ← X from client origin
static const int kFormatEditTop = 81;    // ↑ Y from client origin
static const int kFormatEditRightEdge = 388 + 261; // keep old right boundary
static const int kFormatEditWidth = (kFormatEditRightEdge - kFormatEditLeft);
static const int kFormatEditHeight = 168;   // keep original height for now


// Hotkey state & helpers from Studdy.cpp
extern int toggleKey;
extern int modifierKey;
extern bool waitingForKey;
extern bool waitingForModifier;

extern int macro1Key, macro2Key, macro3Key;
extern bool waitingForMacro1, waitingForMacro2, waitingForMacro3;

void SaveSettings();
std::wstring GetKeyName(int);


// --- Extern declarations for hotkey configuration and helpers ---
// These variables and functions are defined in Studdy.cpp.  We declare
// them here so that FormatTab can draw macro hotkey assignments and
// initiate rebinds or settings updates when clicked.
extern int modifierKey;
extern bool waitingForModifier;
extern int macro1Key, macro2Key, macro3Key;
extern bool waitingForMacro1, waitingForMacro2, waitingForMacro3;
extern std::wstring GetKeyName(int vkey);
extern void SaveSettings();
extern void UpdateOverlayImage();
extern void BringOverlayTextboxToFront();

// ---- Macro Tab Content IO (minimal, no collisions) ----
#include <cstdio>

#include <unordered_map>

// Forward so BuildRTFFromRaw can call it
static bool GetIconPathByKey(const std::wstring& key, std::wstring& outPath);

// Forward/externs for icon DB
void EnsureIconDatabaseLoaded();        // function is defined later
extern std::wstring g_iconsPath;        // defined with your icon DB globals


// We only need these handles as externs for text replacement
extern HWND hOverlayRichEdit;
extern HWND hOverlayTextWnd;
// ===== Display/Edit Mode (Stellaris-style) =====


// ===== Autosave (Format Tab) =====
static bool g_formatAutosaveEnabled = false;  // default OFF
static RECT g_formatAutosaveRect = { 0,0,0,0 }; // hit-test area in right column
static DWORD g_autosaveLastTick = 0;
static std::wstring g_autosaveLastText;
// ===== Static (overwrite) mode =====
static bool g_formatStaticEnabled = false;   // default OFF
static RECT g_formatStaticRect = { 0,0,0,0 }; // hit-test area for the Static toggle (left of Autosave)
static bool g_staticDragMaybe = false;
static LONG g_staticDragLen = 0;

static bool g_isDisplayMode = false;              // false=Edit, true=Display
static std::wstring g_lastRawText;                // raw DC text snapshot

static std::wstring g_snapshotPlainText;   // exact user text at time of activation
static std::string  g_snapshotDisplayRTF;  // built RTF for display mode

struct ColorMapEntry { wchar_t letter; COLORREF rgb; int rtfIndex; };
static ColorMapEntry g_colorMap[] = {
	{L'B', RGB(51,167,255), 1}, // blue
	{L'E', RGB(31,224,202), 2}, // teal
	{L'G', RGB(41,225, 38), 3}, // green
	{L'H', RGB(251,170, 41), 4}, // orange
	{L'L', RGB(195,176,145), 5}, // brown
	{L'M', RGB(163, 53,238), 6}, // purple
	{L'P', RGB(225,110,110), 7}, // light red
	{L'R', RGB(252, 86, 70), 8}, // red
	{L'S', RGB(228,156, 42), 9}, // dark orange
	{L'T', RGB(128,128,128),10}, // grey
	{L'W', RGB(255,255,255),11}, // white
	{L'Y', RGB(247,252, 52),12}, // yellow
};
static int ColorLetterToRtfIndex(wchar_t L) {
	switch (L) {
	case L'B': case L'E': case L'G': case L'H': case L'L': case L'M':
	case L'P': case L'R': case L'S': case L'T': case L'W': case L'Y':
		for (auto& e : g_colorMap) if (e.letter == L) return e.rtfIndex;
		break;
	}
	return 11; // default white
}
static std::wstring ConvertPlaceholdersToDC(const std::wstring& in) {
	std::wstring out; out.reserve(in.size());
	for (wchar_t ch : in) {
		if (ch == L'$') out.push_back(0x0011);        // DC1
		else if (ch == L'£') out.push_back(0x0013);   // DC3
		else out.push_back(ch);
	}
	return out;
}

// ===== Tab expansion for Copy/Save (export only) =====
static int g_exportTabSize = 12;

static inline bool IsColorLetter(wchar_t c) {
	switch (c) {
	case L'B': case L'E': case L'G': case L'H': case L'L':
	case L'M': case L'P': case L'R': case L'S': case L'T':
	case L'W': case L'Y': case L'!':
		return true;
	default: return false;
	}
}

// Expand tabs to spaces using visual columns that match in‑game rendering.
// Rules: normal chars = width 1; DC1 color open/close = width 0; DC3 icon token = width 1.
static std::wstring ExpandTabsForExport(const std::wstring& in, int tabSize) {
	const wchar_t DC1 = 0x0011, DC3 = 0x0013;
	std::wstring out; out.reserve(in.size());
	int col = 0;
	for (size_t i = 0; i < in.size();) {
		wchar_t ch = in[i];
		// Newlines reset column
		if (ch == L'\r') { out.push_back(ch); col = 0; ++i; continue; }
		if (ch == L'\n') { out.push_back(ch); col = 0; ++i; continue; }

		// Tabs expand to spaces
		if (ch == L'\t') {
			int spaces = tabSize - (col % tabSize);
			if (spaces == 0) spaces = tabSize;
			out.append(spaces, L' ');
			col += spaces;
			++i; continue;
		}

		// Placeholder DC1 ('$X' or '$!') — zero width
		if (ch == L'$' && (i + 1 < in.size()) && IsColorLetter(in[i + 1])) {
			out.push_back(ch);
			out.push_back(in[i + 1]);
			i += 2; // no column advance
			continue;
		}
		// Real DC1 + letter/! — zero width
		if (ch == DC1 && (i + 1 < in.size()) && IsColorLetter(in[i + 1])) {
			out.push_back(ch);
			out.push_back(in[i + 1]);
			i += 2; // no column advance
			continue;
		}

		// Placeholder DC3 icon: '£name£' — counts as width 1
		if (ch == L'£') {
			size_t end = in.find(L'£', i + 1);
			if (end != std::wstring::npos) {
				out.append(in, i, end - i + 1);
				col += 1;
				i = end + 1;
				continue;
			}
		}
		// Real DC3 icon bracket
		if (ch == DC3) {
			size_t end = in.find(DC3, i + 1);
			if (end != std::wstring::npos) {
				out.append(in, i, end - i + 1);
				col += 1;
				i = end + 1;
				continue;
			}
		}

		// Normal character
		out.push_back(ch);
		col += 1;
		++i;
	}
	return out;
}
static void RtfAppendEscaped(std::string& rtf, const std::wstring& w) {
	for (wchar_t wc : w) {
		if (wc == L'\\' || wc == L'{' || wc == L'}') {
			rtf += '\\'; rtf.push_back((char)wc);
		}
		else if (wc == L'\n') {
			rtf += "\\line ";
		}
		else if (wc >= 0 && wc < 128) {
			rtf.push_back((char)wc);
		}
		else {
			short s = (short)wc;
			rtf += "\\u"; rtf += std::to_string((int)s); rtf += "?";
		}
	}
}

static bool ReadWholeFile(const std::wstring& path, std::string& bytes) {
	FILE* f = nullptr;
	_wfopen_s(&f, path.c_str(), L"rb");
	if (!f) return false;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz <= 0) { fclose(f); return false; }
	bytes.resize((size_t)sz);
	fread(bytes.data(), 1, (size_t)sz, f);
	fclose(f);
	return true;
}

// hex with line breaks for readability (not required, but keeps sizes manageable)
static void RtfAppendHex(std::string& rtf, const std::string& bytes) {
	static const char* hex = "0123456789ABCDEF";
	int col = 0;
	for (unsigned char c : bytes) {
		rtf.push_back(hex[(c >> 4) & 0xF]);
		rtf.push_back(hex[c & 0xF]);
		if (++col >= 64) { rtf.push_back('\n'); col = 0; }
	}
}

// twips: 1 inch = 1440 twips. At 96 DPI, 1 px ≈ 15 twips.
// We assume square icons; if some differ, we’ll add true sizing later.
static void RtfAppendPngAsPict(std::string& rtf, const std::wstring& pngPath, int targetTwip) {
	std::string bytes;
	if (!ReadWholeFile(pngPath, bytes)) return;

	// 1.2x font rightHeight for emphasis
	int picwgoal = (int)(targetTwip * 1.6);
	int pichgoal = (int)(targetTwip * 1.6);


	// No leading/trailing spaces – keeps icons snug against text
	rtf += "{\\pict\\pngblip";
	rtf += "\\picwgoal"; rtf += std::to_string(picwgoal);
	rtf += "\\pichgoal"; rtf += std::to_string(pichgoal);
	rtf += "\n";
	RtfAppendHex(rtf, bytes);
	rtf += "}";
}


static int RE_GetDefaultCharHeightTwips(HWND hRE) {
	CHARFORMAT2W cf{}; cf.cbSize = sizeof(cf);
	// Default (not just selection) so Display mode is consistent
	if (!SendMessageW(hRE, EM_GETCHARFORMAT, SCF_DEFAULT, (LPARAM)&cf)) return 240; // ~16px
	// cf.yHeight is in twips already (1/20 pt). Fallback if zero.
	return (cf.yHeight > 0) ? cf.yHeight : 240;
}


static std::string BuildRTFFromRaw(const std::wstring& rawDC) {

	int tw = RE_GetDefaultCharHeightTwips(hOverlayRichEdit);
	if (tw <= 0) tw = 240; // ~12pt default
	int fs = (tw + 5) / 10; // RTF half-points
	int sl = tw;            // exact line spacing in twips

	std::string rtf = "{\\rtf1\\ansi\\deff0"
		"{\\fonttbl{\\f0 Century Gothic;}}"
		"{\\colortbl;"
		"\\red51\\green167\\blue255;"
		"\\red31\\green224\\blue202;"
		"\\red41\\green225\\blue38;"
		"\\red251\\green170\\blue41;"
		"\\red195\\green176\\blue145;"
		"\\red163\\green53\\blue238;"
		"\\red225\\green110\\blue110;"
		"\\red252\\green86\\blue70;"
		"\\red228\\green156\\blue42;"
		"\\red128\\green128\\blue128;"
		"\\red255\\green255\\blue255;"
		"\\red247\\green252\\blue52;"
		"}";
	// defaults: font 0, size, exact line spacing, white, bold
	rtf += "\\f0\\fs" + std::to_string(fs) + "\\sl" + std::to_string(sl) + "\\slmult0\\cf11\\b ";
	const wchar_t DC1 = 0x0011, DC3 = 0x0013;
	size_t i = 0; int currentColor = 11; std::vector<int> stack;
	auto flushColor = [&](int idx) { rtf += "\\cf"; rtf += std::to_string(idx); rtf += " "; };
	while (i < rawDC.size()) {
		size_t lineStart = i;
		size_t lineEnd = rawDC.find(L'\n', i);
		if (lineEnd == std::wstring::npos) lineEnd = rawDC.size();
		stack.clear();
		if (currentColor != 11) { currentColor = 11; flushColor(currentColor); }
		size_t j = lineStart;
		while (j < lineEnd) {
			wchar_t ch = rawDC[j];
			if (ch == DC1) {
				if (j + 1 < lineEnd) {
					wchar_t nxt = rawDC[j + 1];

					// NEW: explicit close on DC1!
					if (nxt == L'!') {
						if (!stack.empty()) {
							currentColor = stack.back();
							stack.pop_back();
							flushColor(currentColor);
						}
						else if (currentColor != 11) {
							currentColor = 11; // reset to white
							flushColor(currentColor);
						}
						j += 2; // consume DC1 + '!'
						continue;
					}

					// Color open: DC1 + [B,E,G,H,L,M,P,R,S,T,W,Y]
					bool valid =
						(nxt == L'B' || nxt == L'E' || nxt == L'G' || nxt == L'H' || nxt == L'L' ||
							nxt == L'M' || nxt == L'P' || nxt == L'R' || nxt == L'S' || nxt == L'T' ||
							nxt == L'W' || nxt == L'Y');
					if (valid) {
						int idx = ColorLetterToRtfIndex(nxt);
						stack.push_back(currentColor);
						currentColor = idx;
						flushColor(currentColor);
						j += 2; // consume DC1 + color letter
						continue;
					}
				}

				// If we get here, bare DC1 has **no function**; emit literally.
				RtfAppendEscaped(rtf, std::wstring(1, ch));
				j += 1;
				continue;
			}
			else if (ch == DC3) {
				size_t nameStart = j + 1;
				size_t nameEnd = rawDC.find(DC3, nameStart);
				if (nameEnd != std::wstring::npos && nameEnd <= lineEnd) {
					std::wstring key = rawDC.substr(nameStart, nameEnd - nameStart);

					std::wstring path;
					if (GetIconPathByKey(key, path)) {
						// Size to current font rightHeight
						int twipH = RE_GetDefaultCharHeightTwips(hOverlayRichEdit);
						RtfAppendPngAsPict(rtf, path, twipH);
						// NOTE: intentionally no spaces before/after -> tight adjacency
					}
					else {
						std::wstring fallback = L"[" + key + L"]";
						RtfAppendEscaped(rtf, fallback);
					}

					j = nameEnd + 1;
					continue;
				}
				else {
					RtfAppendEscaped(rtf, std::wstring(1, ch));
					j += 1;
					continue;
				}
			}


			else {
				RtfAppendEscaped(rtf, std::wstring(1, ch));
				j += 1;
			}
		}
		if (lineEnd < rawDC.size()) { rtf += "\\line "; i = lineEnd + 1; }
		else { i = lineEnd; }
	}
	rtf += "}";
	return rtf;
}

// ===== RichEdit helpers for full replace (RTF/plain) =====
struct RtfStreamCtx { const char* data; size_t pos; size_t len; };

static DWORD CALLBACK RtfEditStreamInCb(DWORD_PTR cookie, LPBYTE pbBuff, LONG cb, LONG* pcb) {
	RtfStreamCtx* ctx = reinterpret_cast<RtfStreamCtx*>(cookie);
	size_t remaining = (ctx->pos < ctx->len) ? (ctx->len - ctx->pos) : 0;
	LONG toCopy = (LONG)((remaining < (size_t)cb) ? remaining : (size_t)cb);
	if (toCopy > 0) {
		memcpy(pbBuff, ctx->data + ctx->pos, toCopy);
		ctx->pos += (size_t)toCopy;
	}
	*pcb = toCopy;
	return 0;
}

// Forward declarations so ApplyDisplayMode can call them
static void RichEdit_SetRTF(HWND hRE, const std::string& rtf);
static void RichEdit_SetPlain(HWND hRE, const std::wstring& text);


static void ApplyDisplayMode(bool on) {
	if (!hOverlayRichEdit) { g_isDisplayMode = false; return; }

	if (on) {
		// Snapshot the exact user-visible plain text
		int len = GetWindowTextLengthW(hOverlayRichEdit);
		std::wstring t(len, L'\0');
		GetWindowTextW(hOverlayRichEdit, &t[0], len + 1);
		g_snapshotPlainText = t;

		// Build once: RTF from DC-converted text
		std::wstring _expanded = ExpandTabsForExport(g_snapshotPlainText, g_exportTabSize);
		const std::wstring dc = ConvertPlaceholdersToDC(_expanded);
		g_snapshotDisplayRTF = BuildRTFFromRaw(dc);

		// Clear & replace with formatted RTF
		RichEdit_SetRTF(hOverlayRichEdit, g_snapshotDisplayRTF);

		// Lock editing in display mode
		SendMessage(hOverlayRichEdit, EM_SETREADONLY, TRUE, 0);
	}
	else {
		// Restore the exact snapshot we took at activation time
		RichEdit_SetPlain(hOverlayRichEdit, g_snapshotPlainText);

		// Set default editor font+size to Century Gothic Bold with exact line spacing
		{
			CHARFORMAT2W cf{}; cf.cbSize = sizeof(cf);
			cf.dwMask = CFM_FACE | CFM_SIZE | CFM_WEIGHT;
			wcscpy_s(cf.szFaceName, L"Century Gothic");
			int tw = RE_GetDefaultCharHeightTwips(hOverlayRichEdit); if (tw <= 0) tw = 240; cf.yHeight = tw; cf.wWeight = FW_BOLD;
			SendMessageW(hOverlayRichEdit, EM_SETCHARFORMAT, SCF_DEFAULT, (LPARAM)&cf);
			PARAFORMAT2 pf{}; pf.cbSize = sizeof(pf); pf.dwMask = PFM_LINESPACING; pf.bLineSpacingRule = 4; pf.dyLineSpacing = tw;
			SendMessageW(hOverlayRichEdit, EM_SETPARAFORMAT, 0, (LPARAM)&pf);
		}

		// Unlock editing
		SendMessage(hOverlayRichEdit, EM_SETREADONLY, FALSE, 0);
	}

	g_isDisplayMode = on;
}


static void CopyRawToClipboard() {
	// Build outgoing text from the editor snapshot, expanding tabs to spaces
	std::wstring plain;
	if (g_isDisplayMode) {
		// Use the exact text the user saw when Display was toggled
		plain = g_snapshotPlainText;
	}
	else {
		int len = GetWindowTextLengthW(hOverlayRichEdit);
		std::wstring t(len, L'\0');
		GetWindowTextW(hOverlayRichEdit, &t[0], len + 1);
		plain = t;
	}
	if (plain.empty()) return;

	// Expand tabs visually (game has no concept of TAB)
	std::wstring expanded = ExpandTabsForExport(plain, g_exportTabSize);

	// Convert placeholders to control characters for the game
	std::wstring raw = ConvertPlaceholdersToDC(expanded);
	g_lastRawText = raw; // keep snapshot for other consumers

	if (!OpenClipboard(hOverlayTextWnd ? hOverlayTextWnd : nullptr)) return;
	EmptyClipboard();
	size_t bytes = (raw.size() + 1) * sizeof(wchar_t);
	HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
	if (hMem) {
		void* p = GlobalLock(hMem);
		memcpy(p, raw.c_str(), bytes);
		GlobalUnlock(hMem);
		SetClipboardData(CF_UNICODETEXT, hMem);
	}
	CloseClipboard();
}

// ===== End Display/Edit Mode =====


#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
// Older SDKs may not define this constant; value 20 works on Win10 1903+
// and 19 worked on some earlier Insider builds. We'll try both.
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

static void TryEnableImmersiveDarkMode(HWND hwnd) {
	if (!hwnd) return;
	BOOL useDark = TRUE;
	// Try attribute 20
	HRESULT hr = DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &useDark, sizeof(useDark));
	if (FAILED(hr)) {
		// Fallback to 19 for older builds
		const DWORD DWMWA_USE_IMMERSIVE_DARK_MODE_OLD = 19;
		DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE_OLD, &useDark, sizeof(useDark));
	}
}


static std::wstring MT_PathJoin(const std::wstring& a, const std::wstring& b) {
	if (b.size() > 1 && (b[1] == L':' || b[0] == L'\\' || b[0] == L'/')) return b;
	std::wstring out = a;
	if (!out.empty() && out.back() != L'\\' && out.back() != L'/') out.push_back(L'\\');
	out += b;
	return out;
}

static std::wstring MT_GetExeDir() {
	wchar_t buf[32768] = { 0 };
	DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
	std::wstring path(buf, n ? n : 0);
	size_t pos = path.find_last_of(L"\\/");
	return (pos != std::wstring::npos) ? path.substr(0, pos) : L".";
}

static std::wstring MT_Utf8ToW(const std::string& s8) {
	if (s8.empty()) return std::wstring();
	int needed = MultiByteToWideChar(CP_UTF8, 0, s8.data(), (int)s8.size(), nullptr, 0);
	std::wstring w(needed, 0);
	MultiByteToWideChar(CP_UTF8, 0, s8.data(), (int)s8.size(), &w[0], needed);
	return w;
}

static std::wstring MT_LoadTextFileW(const std::wstring& path) {
	std::wstring content;
	FILE* f = nullptr;
	_wfopen_s(&f, path.c_str(), L"rb");
	if (!f) return content;
	std::string bytes;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz > 0) {
		bytes.resize(sz);
		fread(&bytes[0], 1, sz, f);
	}
	fclose(f);
	if (bytes.size() >= 2 && (unsigned char)bytes[0] == 0xFF && (unsigned char)bytes[1] == 0xFE) {
		// UTF-16 LE BOM
		size_t wcharCount = (bytes.size() - 2) / 2;
		const wchar_t* pw = reinterpret_cast<const wchar_t*>(bytes.data() + 2);
		content.assign(pw, pw + wcharCount);
	}
	else {
		size_t start = 0;
		if (bytes.size() >= 3 && (unsigned char)bytes[0] == 0xEF && (unsigned char)bytes[1] == 0xBB && (unsigned char)bytes[2] == 0xBF)
			start = 3;
		content = MT_Utf8ToW(std::string(bytes.data() + start, bytes.data() + bytes.size()));
	}
	return content;
}

static std::wstring MT_GetSettingsIni() {
	return MT_PathJoin(MT_PathJoin(MT_GetExeDir(), L"stassets"), L"settings.ini");
}

static std::wstring MT_GetTabFilePath(int tabIndex) {
	const wchar_t* keys[4] = { L"Lobby", L"Macro1", L"Macro2", L"Macro3" };
	const wchar_t* defaults[4] = { L"Default_Lobby.txt", L"Default_1.txt", L"Default_2.txt", L"Default_3.txt" };
	wchar_t buf[2048] = L"";
	std::wstring ini = MT_GetSettingsIni();
	GetPrivateProfileStringW(L"MacroTabs", keys[tabIndex], defaults[tabIndex], buf, 2048, ini.c_str());
	std::wstring filename = buf;
	std::wstring base = MT_PathJoin(MT_PathJoin(MT_GetExeDir(), L"stassets"), L"save");
	return MT_PathJoin(base, filename);
}



// Forward declarations & externs used by Save/Load helpers
extern int g_activeMacroTab;
static void MT_LoadTabIntoRichEdit(int tabIndex);
// ---- Save/Load helpers ----
static bool MT_WriteUtf8WithBOM(const std::wstring& path, const std::wstring& text) {
	FILE* f = nullptr;
	_wfopen_s(&f, path.c_str(), L"wb");
	if (!f) return false;
	unsigned char bom[3] = { 0xEF,0xBB,0xBF };
	fwrite(bom, 1, 3, f);
	int need = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0, nullptr, nullptr);
	std::string s8(need, '\0');
	WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), s8.data(), need, nullptr, nullptr);
	fwrite(s8.data(), 1, s8.size(), f);
	fclose(f);
	return true;
}
static std::wstring MT_GetCurrentRichEditText() {
	if (!hOverlayRichEdit) return L"";
	int len = GetWindowTextLengthW(hOverlayRichEdit);
	std::wstring text(len, L'\0');
	GetWindowTextW(hOverlayRichEdit, &text[0], len + 1);
	return text;
}
static std::wstring MT_GetSavePath(HWND owner) {
	wchar_t file[MAX_PATH] = L"";
	OPENFILENAMEW ofn{}; ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = owner;
	std::wstring initDir = MT_PathJoin(MT_PathJoin(MT_GetExeDir(), L"stassets"), L"save");
	ofn.lpstrInitialDir = initDir.c_str();
	ofn.lpstrFilter = L"Text Files (*.txt)\0*.txt\0All Files (*.*)\0*.*\0\0";
	ofn.nFilterIndex = 1;
	ofn.lpstrFile = file;
	ofn.nMaxFile = MAX_PATH;
	ofn.lpstrDefExt = L"txt";
	ofn.Flags = (OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR);
	if (GetSaveFileNameW(&ofn)) return std::wstring(file);
	return L"";
}
static std::wstring MT_GetOpenPath(HWND owner) {
	wchar_t file[MAX_PATH] = L"";
	OPENFILENAMEW ofn{}; ofn.lStructSize = sizeof(ofn);
	ofn.hwndOwner = owner;
	std::wstring initDir = MT_PathJoin(MT_PathJoin(MT_GetExeDir(), L"stassets"), L"save");
	ofn.lpstrInitialDir = initDir.c_str();
	ofn.lpstrFilter = L"Text Files (*.txt)\0*.txt\0All Files (*.*)\0*.*\0\0";
	ofn.nFilterIndex = 1;
	ofn.lpstrFile = file;
	ofn.nMaxFile = MAX_PATH;
	ofn.Flags = (OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR);
	if (GetOpenFileNameW(&ofn)) return std::wstring(file);
	return L"";
}
static const wchar_t* MT_TabKeyName(int idx) {
	static const wchar_t* keys[4] = { L"Lobby", L"Macro1", L"Macro2", L"Macro3" };
	return (idx >= 0 && idx < 4) ? keys[idx] : L"Lobby";
}

static bool MT_UpdateIniForTab(int tabIndex, const std::wstring& path) {
	std::wstring filename = path;
	size_t p = filename.find_last_of(L"\\/");
	if (p != std::wstring::npos) filename = filename.substr(p + 1);
	std::wstring ini = MT_PathJoin(MT_PathJoin(MT_GetExeDir(), L"stassets"), L"settings.ini");

	// Ensure the stassets directory exists (best effort)
	CreateDirectoryW(MT_PathJoin(MT_GetExeDir(), L"stassets").c_str(), nullptr);

	BOOL ok = WritePrivateProfileStringW(L"MacroTabs", MT_TabKeyName(tabIndex), filename.c_str(), ini.c_str());
	if (!ok) {
		std::wstring msg = L"Failed to write to settings.ini:\n" + ini + L"\nFile: " + filename;
		MessageBoxW(hOverlayTextWnd ? hOverlayTextWnd : nullptr, msg.c_str(), L"INI Write Error", MB_OK | MB_ICONERROR);
		return false;
	}
	return true;
}


// Save *raw* (expanded + DC-converted) text to the specified path.
static bool MT_SaveCurrentTabRaw_ToPath(const std::wstring& pathOut) {
	if (!hOverlayRichEdit) return false;
	std::wstring plain;
	if (g_isDisplayMode) {
		plain = g_snapshotPlainText; // snapshot at Display toggle
	}
	else {
		int len = GetWindowTextLengthW(hOverlayRichEdit);
		std::wstring t(len, L'\0');
		GetWindowTextW(hOverlayRichEdit, &t[0], len + 1);
		plain = t;
	}
	// Expand tabs then convert placeholders to DC chars
	std::wstring expanded = ExpandTabsForExport(plain, g_exportTabSize);
	std::wstring raw = ConvertPlaceholdersToDC(expanded);
	return MT_WriteUtf8WithBOM(pathOut, raw);
}
// If autosave enabled, save current tab to its bound file (no dialogs).
static void MT_AutoSaveIfEnabled() {
	if (!g_formatAutosaveEnabled) return;
	DWORD now = GetTickCount();
	if (now - g_autosaveLastTick < 150) return; // debounce
	std::wstring path = MT_GetTabFilePath(g_activeMacroTab);
	if (path.empty()) return;
	// dedupe by text
	std::wstring plain;
	if (g_isDisplayMode) {
		plain = g_snapshotPlainText;
	}
	else {
		int len = GetWindowTextLengthW(hOverlayRichEdit);
		std::wstring t(len, L'\0');
		GetWindowTextW(hOverlayRichEdit, &t[0], len + 1);
		plain = t;
	}
	if (plain == g_autosaveLastText) return;
	if (MT_SaveCurrentTabRaw_ToPath(path)) {
		g_autosaveLastText = std::move(plain);
		g_autosaveLastTick = now;
	}
}

static void MT_HandleSaveButton() {
	// Open Save dialog (defaulting to EXE\stassets\save), then save RAW text.
	HWND owner = hOverlayTextWnd ? hOverlayTextWnd : nullptr;
	std::wstring chosen = MT_GetSavePath(owner);
	if (chosen.empty()) return; // user canceled
	if (MT_SaveCurrentTabRaw_ToPath(chosen)) {
		// Bind this tab to the new filename so future Autosave continues there
		MT_UpdateIniForTab(g_activeMacroTab, chosen);
	}
}

static void MT_HandleLoadButton() {
	std::wstring sel = MT_GetOpenPath(hOverlayTextWnd ? hOverlayTextWnd : nullptr);
	if (sel.empty()) return;
	MT_UpdateIniForTab(g_activeMacroTab, sel);
	MT_LoadTabIntoRichEdit(g_activeMacroTab);
}
static void MT_LoadTabIntoRichEdit(int tabIndex) {
	if (g_isDisplayMode) { ApplyDisplayMode(false); }
	if (!hOverlayRichEdit) return;
	std::wstring path = MT_GetTabFilePath(tabIndex);
	std::wstring text = MT_LoadTextFileW(path);
	SetWindowTextW(hOverlayRichEdit, text.c_str());
	// place caret at end and keep typing live
	SendMessage(hOverlayRichEdit, EM_SETSEL, (WPARAM)-1, (LPARAM)-1);
	SendMessage(hOverlayRichEdit, EM_SCROLLCARET, 0, 0);
	SetFocus(hOverlayRichEdit);
}

#ifndef WM_APP_ENSURE_EDIT_FOCUS
#define WM_APP_ENSURE_EDIT_FOCUS (WM_APP + 42)
#endif
#ifndef FOCUS_TIMER_ID
#define FOCUS_TIMER_ID 1001
#endif


#define WM_HIDE_TEXTBOX_OVERLAY (WM_USER + 1)

extern HWND g_hwnd;
extern int currentTab;

using namespace Gdiplus;
using namespace std;
// ===== Wildcard tray (buttons that paste literal tokens) =====
struct WildBtn {
	Gdiplus::Rect rect;
	std::wstring label;
};
static std::vector<WildBtn> g_wildBtns;
static Gdiplus::Rect g_wildBox(0, 0, 0, 0);
static DWORD g_wildPressedUntil = 0;
static int   g_wildPressedIndex = -1;


// ===== Macro hotkey hit-rects (updated during DrawFormatTab) =====
static RECT g_macroKeyRect[3] = { {0,0,0,0},{0,0,0,0},{0,0,0,0} };
static RECT g_macroDisRect[3] = { {0,0,0,0},{0,0,0,0},{0,0,0,0} };


// ===== Left-side folding info panel state =====
struct InfoSection {
	std::wstring title;
	std::vector<std::wstring> lines;
	Gdiplus::Rect headerRect{};
	Gdiplus::Rect bodyRect{};
	bool open = false;
};
static std::vector<InfoSection> g_infoSections;
static bool g_infoInit = false;
static int  g_infoOpenIndex = 0; // only one open at a time
// Scroll state for FormatTab left info kiosk
static int g_formatInfoScrollY = 0;
static int g_formatInfoContentH = 0;
static Gdiplus::Rect g_formatInfoBox(0, 0, 0, 0);
static RECT g_formatScrollTrack{ 0,0,0,0 };
static RECT g_formatScrollThumb{ 0,0,0,0 };
static bool g_formatScrollDragging = false;
static int  g_formatDragStartY = 0;
static int  g_formatScrollAtDragStart = 0;
static inline int FormatInfo_ViewH() { return g_formatInfoBox.Height; }
static inline int FormatInfo_MaxScroll() { return (g_formatInfoContentH > FormatInfo_ViewH()) ? (g_formatInfoContentH - FormatInfo_ViewH()) : 0; }
static inline void FormatInfo_ClampScroll() { int mx = FormatInfo_MaxScroll(); if (g_formatInfoScrollY < 0) g_formatInfoScrollY = 0; if (g_formatInfoScrollY > mx) g_formatInfoScrollY = mx; }


static void EnsureInfoSections() {
	if (g_infoInit) return;
	g_infoSections.clear();

	// General
	InfoSection s1; s1.title = L"General";
	s1.lines = {
		L"• Formatting Tool lets you create manage text blocks to meet Stellaris' format rules.",
		L"• Built-in (Display) toggle shows how messages will appear in game.",
		L"• A curated icon database provides clickable icons in a scrollable tray, alongside color buttons and a closing bracket (X).",
		L"• This framework (should) make building styled text to Stellaris simple and intuitive."
	};


	// Colors & Icons — core rules first, then the $ placeholder
	InfoSection s2; s2.title = L"Colors & Icons";
	s2.lines = {
			L"• DC1 (  ) acts like a control bracket to start color and must be closed.",
			L"• Open: DC1 + letter  (e.g., DC1+B for blue).  Close: DC1+!",
			L"• Colors can be nested; close in reverse order.",
			L"• Color buttons and scrolling Icon Drawer (To the right) insert the correct code straight into the canvas."
	};
	// Advanced Edit — editing behaviors and drag-drop
	InfoSection sAE; sAE.title = L"Advanced Edit";
	sAE.lines = {
		L"• The edit box supports standard shortcuts like Ctrl+Z / Ctrl+C / Ctrl+V.",
		L"• Static toggle places the workspace into Overtype mode: typed characters replace existing ones.",
		L"• You can highlight text and drag & drop it around within the workspace."
	};


	// Tips — line independence + fragile rules
	InfoSection s3; s3.title = L"Tips";
	s3.lines = {
		L"• Formatting does not carry over between lines.",
		L"• Real in game Lobby chat visual bounds aprox:.",
		L"      10 Lines - 68 Char.",
		L"• Preview with Display before sending.",
		L"• Stellaris formatting is fragile — small mistakes can break output."
	};

	// Save / Load behavior
	InfoSection s4; s4.title = L"Save / Load";
	s4.lines = {
		L"• Each tab saves to a .txt in stassets/save.",
		L"• Load permanently binds a file to the tab (persists across restarts).",
		L"• Save allows for creation of new files or edits (also binds).",
		L"• Q-Save toggle automatically updates current file on focus loss of canvas.",
		L"• Hotkeys and Lobby read from the saved files, not the unsaved editor."
	};
	// Wildcards — concise definition and where to use them
	InfoSection sW; sW.title = L"Wildcards";
	sW.lines = {
		L"• {launch}, {host}, ect, are local wildcards that dynamically update with Lobby Tab data.",
		L"• Insert them with the buttons under the icon tray, and manage them in the Lobby Tab."
	};
	// Macros — hotkeys behavior and assignment
	InfoSection sM; sM.title = L"Macros";
	sM.lines = {
		L"• M1, M2, and M3 hotkeys paste the full contents of the file assigned to their Macro tabs.",
		L"• Assign each Macro’s hotkey below."
	};



	g_infoSections.push_back(s1);
	g_infoSections.push_back(s2);
	g_infoSections.push_back(sAE);
	g_infoSections.push_back(s4);
	g_infoSections.push_back(sW);
	g_infoSections.push_back(sM);
	g_infoSections.push_back(s3);
	// Open first section by default; only one open at a time
	g_infoOpenIndex = 0;
	for (size_t i = 0; i < g_infoSections.size(); ++i)
		g_infoSections[i].open = ((int)i == g_infoOpenIndex);

	g_infoInit = true;
}


static std::wstring canvasText;
static bool textBoxFocused = false;
static bool showCaret = false;
static DWORD lastCaretToggle = 0;
static HWND hEditBox = nullptr;


// Macro tab state (0=Lobby default)
static int g_activeMacroTab = 0;
static const wchar_t* g_macroLabels[4] = { L"Lobby", L"Macro 1", L"Macro 2", L"Macro 3" };
extern HWND hOverlayTextWnd;

static void RichEdit_SetRTF(HWND hRE, const std::string& rtf) {
	// Replace all content with RTF
	SendMessage(hRE, EM_SETSEL, 0, -1);
	EDITSTREAM es{};
	struct Ctx { const char* data; size_t pos, len; } ctx{ rtf.data(), 0, rtf.size() };
	es.dwCookie = (DWORD_PTR)&ctx;
	es.pfnCallback = RtfEditStreamInCb;
	// Clear first (avoid accidental append)
	SendMessage(hRE, EM_REPLACESEL, TRUE, (LPARAM)L"");
	SendMessage(hRE, EM_STREAMIN, (WPARAM)SF_RTF, (LPARAM)&es);
}
static void RichEdit_SetPlain(HWND hRE, const std::wstring& text) {
	// Replace all content with plain text
	SendMessage(hRE, EM_SETSEL, 0, -1);
	SendMessage(hRE, EM_REPLACESEL, TRUE, (LPARAM)L"");
	// WM_SETTEXT is fine for plain Unicode text
	SetWindowTextW(hRE, text.c_str());
	// Move caret to end
	SendMessage(hRE, EM_SETSEL, (WPARAM)-1, (LPARAM)-1);
	SendMessage(hRE, EM_SCROLLCARET, 0, 0);
}


#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
// Older SDKs may not define this constant; value 20 works on Win10 1903+
// and 19 worked on some earlier Insider builds. We'll try both.
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif


// (duplicate TryEnableImmersiveDarkMode removed)

	 // defined later in the file
extern HWND hOverlayRichEdit;    // set when the RichEdit is created



void FormatTab_HandleChar(WPARAM wParam) {
	wchar_t ch = static_cast<wchar_t>(wParam);
	if (ch >= 32 || ch == L'\n' || ch == L'\t')
		canvasText.push_back(ch);
}

void FormatTab_HandleKeyDown(WPARAM wParam) {
	if (wParam == VK_BACK && !canvasText.empty()) {
		canvasText.pop_back();
	}
}

// ===== Icon tray state =====
struct IconItem {
	std::wstring key;
	std::wstring file;     // exact filename (pipes allowed)
	Gdiplus::Image* img = nullptr;
};

struct IconGroup {
	std::wstring label;
	std::vector<IconItem> items;
	int startX = 0;        // content x-offset of this group
	int width = 0;        // width of group incl. divider space
};

static std::vector<IconGroup> g_groups;

#include <unordered_map>

// ==== Inline icon lookup for Display mode (DC3 name DC3) ====
static std::unordered_map<std::wstring, std::wstring> g_iconKeyToPath;
static bool g_iconPathMapBuilt = false;

static void BuildIconPathMapIfNeeded() {
	if (g_iconPathMapBuilt) return;

	// Ensure icon_database.json is loaded and g_groups/g_iconsPath are populated
	EnsureIconDatabaseLoaded();

	g_iconKeyToPath.clear();
	for (const auto& grp : g_groups) {
		for (const auto& it : grp.items) {
			// g_iconsPath already points to "stassets\\icons"
			g_iconKeyToPath[it.key] = g_iconsPath + L"\\" + it.file;
		}
	}
	g_iconPathMapBuilt = true;
}

static bool GetIconPathByKey(const std::wstring& key, std::wstring& outPath) {
	BuildIconPathMapIfNeeded();
	auto it = g_iconKeyToPath.find(key);
	if (it == g_iconKeyToPath.end()) return false;
	outPath = it->second;
	return true;
}



// --- Color palette for the 12 small buttons (11 colors + reset) ---
// Values mirror Stellaris text colors (white omitted on purpose).
static const Gdiplus::Color g_colorButtonColors[] = {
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
static const wchar_t g_colorButtonCodes[] = L"BEGHMPRSTWY"; // mapping for first 11 entries except the last (Y) comes last; we'll construct explicitly below
static const size_t g_numColorButtons = sizeof(g_colorButtonColors) / sizeof(g_colorButtonColors[0]);

static std::wstring g_iconsPath = L"stassets\\icons";
static bool g_iconsLoaded = false;
static int  g_trayScrollX = 0;     // negative means content moved left
static int  g_totalTrayWidth = 0;
static DWORD g_pressedUntil = 0;  // GetTickCount() deadline
static int   g_pressedGroup = -1;
static int   g_pressedIndex = -1;

static DWORD g_colorPressedUntil = 0;
static int   g_colorPressedIndex = -1;

static DWORD g_copyPressedUntil = 0;
static DWORD g_displayPressedUntil = 0;

static std::wstring GetExeDir() {
	wchar_t buf[MAX_PATH]; GetModuleFileNameW(nullptr, buf, MAX_PATH);
	if (auto p = wcsrchr(buf, L'\\')) *p = 0;
	return buf;
}

// very small JSON string finder:  "name": "value"
static bool JsonFindString(const std::wstring& s, const std::wstring& name, std::wstring& out) {
	std::wstring needle = L"\"" + name + L"\"";
	size_t p = s.find(needle); if (p == std::wstring::npos) return false;
	p = s.find(L':', p); p = s.find(L'"', p); size_t q = s.find(L'"', p + 1);
	if (p == std::wstring::npos || q == std::wstring::npos) return false;
	out = s.substr(p + 1, q - (p + 1)); return true;
}

// find next group → returns label + items array slice
static bool JsonNextGroup(const std::wstring& s, size_t& pos, std::wstring& label, std::wstring& itemsArr) {
	size_t l = s.find(L"\"label\"", pos); if (l == std::wstring::npos) return false;
	size_t c = s.find(L':', l); size_t q1 = s.find(L'"', c); size_t q2 = s.find(L'"', q1 + 1);
	label = s.substr(q1 + 1, q2 - (q1 + 1));
	size_t ip = s.find(L"\"items\"", q2); size_t b = s.find(L'[', ip);
	int depth = 0; size_t i = b; for (; i < s.size(); ++i) { if (s[i] == L'[')++depth; else if (s[i] == L']' && --depth == 0) { ++i; break; } }
	itemsArr = s.substr(b, i - b); pos = i; return true;
}

// extract {"key": "...", "file": "..."} from the items array
static std::vector<std::pair<std::wstring, std::wstring>> JsonExtractItems(const std::wstring& arr) {
	std::vector<std::pair<std::wstring, std::wstring>> v; size_t p = 0;
	while (true) {
		size_t k = arr.find(L"\"key\"", p); if (k == std::wstring::npos) break;
		size_t kc = arr.find(L':', k), kq1 = arr.find(L'"', kc), kq2 = arr.find(L'"', kq1 + 1);
		std::wstring key = arr.substr(kq1 + 1, kq2 - (kq1 + 1));
		size_t f = arr.find(L"\"file\"", kq2); size_t fc = arr.find(L':', f), fq1 = arr.find(L'"', fc), fq2 = arr.find(L'"', fq1 + 1);
		std::wstring file = arr.substr(fq1 + 1, fq2 - (fq1 + 1));
		v.emplace_back(std::move(key), std::move(file)); p = fq2;
	} return v;
}

static void ClampTrayScroll(int viewW) {
	int minScroll = std::min(0, viewW - g_totalTrayWidth); // if content wider than view
	if (g_trayScrollX < minScroll) g_trayScrollX = minScroll;
	if (g_trayScrollX > 0) g_trayScrollX = 0;
}

static void EnsureIconDatabaseLoaded() {
	if (g_iconsLoaded) return;

	std::wstring db = GetExeDir() + L"\\stassets\\icon_database.json";
	std::wifstream f(db); if (!f) { g_iconsLoaded = true; return; }
	std::wstringstream ss; ss << f.rdbuf(); std::wstring s = ss.str();

	std::wstring ip;
	if (JsonFindString(s, L"icons_path", ip)) {
		for (auto& ch : ip) if (ch == L'/') ch = L'\\';
		g_iconsPath = ip;
	}
	if (g_iconsPath.find(L":\\") == std::wstring::npos)
		g_iconsPath = GetExeDir() + L"\\" + g_iconsPath;

	g_groups.clear(); g_totalTrayWidth = 0;
	const int iconPad = 6;
	size_t pos = 0;
	while (true) {
		std::wstring label, arr; if (!JsonNextGroup(s, pos, label, arr)) break;
		IconGroup G; G.label = label;

		for (auto& pr : JsonExtractItems(arr)) {
			IconItem it; it.key = pr.first; it.file = pr.second;
			std::wstring full = g_iconsPath + L"\\" + it.file;
			it.img = new Gdiplus::Image(full.c_str());
			if (it.img && it.img->GetLastStatus() != Gdiplus::Ok) { delete it.img; it.img = nullptr; }
			G.items.push_back(std::move(it));
		}

		int perRow = (int)((G.items.size() + 1) / 2);
		int width = 40 + perRow * (36 + iconPad) + iconPad; // 2-row width
		G.startX = g_totalTrayWidth; G.width = width; g_totalTrayWidth += width;
		g_groups.push_back(std::move(G));
	}

	g_iconsLoaded = true;
}


static int ComputeLeftPanelHeight(const Gdiplus::Font& infoHeader,
	const Gdiplus::Font& infoBody,
	const Gdiplus::Rect& box,
	Gdiplus::Graphics& g) {
	const int headerH = 18;
	const int pad = 4;
	int yCursor = box.Y + pad;

	Gdiplus::StringFormat bodyFmt;
	bodyFmt.SetTrimming(Gdiplus::StringTrimmingEllipsisWord);

	for (size_t i = 0; i < g_infoSections.size(); ++i) {
		const auto& sec = g_infoSections[i];
		// header
		yCursor += headerH;

		if (sec.open) {
			// measure wrapped total line rightHeight
			int innerW = box.Width - 16;
			int contentH = 0;
			for (const auto& ln : sec.lines) {
				Gdiplus::RectF layout((Gdiplus::REAL)(box.X + 8),
					(Gdiplus::REAL)0,
					(Gdiplus::REAL)(innerW - 16),
					(Gdiplus::REAL)10000.0f);
				Gdiplus::RectF bounds;
				g.MeasureString(ln.c_str(), -1, &infoBody, layout, &bodyFmt, &bounds);
				int inc = (int)ceil(bounds.Height);
				if (inc < 14) inc = 14;
				contentH += inc;
			}
			int bodyH = 4 + contentH + 4;
			yCursor += bodyH + 6;
		}
		else {
			yCursor += 2;
		}
	}
	int minH = 410; // never smaller than original
	int computed = (yCursor + pad) - box.Y;
	if (computed < minH) computed = minH;
	return computed;
}
void DrawFormatTab(Graphics& g) {
	Pen outline(Color(100, 0, 120, 150));
	SolidBrush textCanvas(Color(255, 23, 28, 26));
	SolidBrush buttonBrush(Color(255, 40, 60, 70));
	SolidBrush barBrush(Color(255, 20, 25, 35));
	SolidBrush whiteBrush(Color(255, 255, 255, 255));

	FontFamily fontFamily(L"Segoe UI");
	Font font(&fontFamily, 14, FontStyleRegular, UnitPixel);

	int margin = 20;
	int top = 70;
	int rightHeight = 410; // keep right layout fixed
	int leftHeight = 410; // will be recomputed dynamically below
	int leftBoxWidth = 340;
	int rightBoxX = margin + leftBoxWidth + margin;
	int rightBoxWidth = 800 - rightBoxX - margin;

	// Left panel
	Rect leftBox(margin, top, leftBoxWidth, leftHeight);
	g.DrawRectangle(&outline, leftBox);

	// Folding Info Panel (moved to bottom to "touch" the M1/M2/M3 row)
	EnsureInfoSections();
	{
		const int headerH = 20;
		const int pad = 6;

		Gdiplus::SolidBrush headerBrush(Color(255, 28, 40, 48));
		Gdiplus::SolidBrush headerBrushOpen(Color(255, 38, 60, 72));
		Gdiplus::SolidBrush bodyBrush(Color(255, 18, 26, 32));
		Gdiplus::SolidBrush textBrush(Color(255, 240, 240, 240));
		Gdiplus::Pen        headLine(Color(120, 70, 110, 140), 1);

		Gdiplus::FontFamily infoFF(L"Segoe UI");
		Gdiplus::Font infoHeader(&infoFF, 12, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
		Gdiplus::Font infoBody(&infoFF, 11, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

		// Recompute left panel height dynamically (unchanged behavior)
		leftHeight = ComputeLeftPanelHeight(infoHeader, infoBody, leftBox, g);
		leftBox.Height = leftHeight;

		// Viewport anchored between editor bottom and macro row
		int anchorY = max(leftBox.Y + 1, kFormatEditTop + kFormatEditHeight + 4);
		const int kRowPad_forCalc = 8;  // must match macro-row layout
		const int kRowH_forCalc = 22;
		int macroRowY = leftBox.Y + leftBox.Height - kRowPad_forCalc - kRowH_forCalc;
		int bottomY = macroRowY - 4; // small gap above macros
		int viewH = max(24, bottomY - anchorY);
		g_formatInfoBox = Gdiplus::Rect(leftBox.X + 1, anchorY, leftBox.Width - 2, viewH);
		// Clip to viewport
		Gdiplus::Region oldClip;
		g.GetClip(&oldClip);
		g.SetClip(g_formatInfoBox);

		// Draw sections scrolled
		int yCursor = g_formatInfoBox.Y + pad - g_formatInfoScrollY;

		Gdiplus::StringFormat bodyFmt2;
		bodyFmt2.SetTrimming(Gdiplus::StringTrimmingEllipsisWord);

		for (size_t i = 0; i < g_infoSections.size(); ++i) {
			auto& sec = g_infoSections[i];
			// Header
			Gdiplus::Rect hdr(g_formatInfoBox.X + 1, yCursor, g_formatInfoBox.Width - 2, headerH);
			sec.headerRect = hdr;
			g.FillRectangle(sec.open ? &headerBrushOpen : &headerBrush, hdr);
			g.DrawRectangle(&headLine, hdr);
			// caret/chevron
			Gdiplus::PointF tri[3];
			int triX = hdr.X + 8;
			int triY = hdr.Y + headerH / 2 - 4;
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

			// Title text
			Gdiplus::RectF tRect((Gdiplus::REAL)(hdr.X + 22), (Gdiplus::REAL)hdr.Y, (Gdiplus::REAL)(hdr.Width - 24), (Gdiplus::REAL)hdr.Height);
			Gdiplus::StringFormat tFmt;
			g.DrawString(sec.title.c_str(), -1, &infoHeader, tRect, &tFmt, &textBrush);

			yCursor += headerH;

			if (sec.open) {
				int innerW = g_formatInfoBox.Width - 16;
				// 1) MEASURE
				int contentH = 0;
				int tmpY = yCursor + 4;
				for (const auto& ln : sec.lines) {
					Gdiplus::RectF layout((Gdiplus::REAL)(g_formatInfoBox.X + 8),
						(Gdiplus::REAL)tmpY,
						(Gdiplus::REAL)(innerW - 16),
						(Gdiplus::REAL)10000.0f);
					Gdiplus::RectF bounds;
					g.MeasureString(ln.c_str(), -1, &infoBody, layout, &bodyFmt2, &bounds);
					int inc = (int)ceil(bounds.Height);
					if (inc < 16) inc = 16;
					tmpY += inc;
				}
				contentH = tmpY - yCursor - 2;

				// 2) BACKGROUND
				Gdiplus::Rect body(g_formatInfoBox.X + 1, yCursor, g_formatInfoBox.Width - 2, contentH + 6);
				sec.bodyRect = body;
				g.FillRectangle(&bodyBrush, body);
				g.DrawRectangle(&headLine, body);

				// 3) TEXT
				int lineY = yCursor + 4;
				for (const auto& ln : sec.lines) {
					Gdiplus::RectF layout((Gdiplus::REAL)(g_formatInfoBox.X + 8),
						(Gdiplus::REAL)lineY,
						(Gdiplus::REAL)(innerW - 16),
						(Gdiplus::REAL)10000.0f);
					Gdiplus::RectF bounds;
					g.MeasureString(ln.c_str(), -1, &infoBody, layout, &bodyFmt2, &bounds);
					g.DrawString(ln.c_str(), -1, &infoBody, layout, &bodyFmt2, &textBrush);
					int inc = (int)ceil(bounds.Height);
					if (inc < 16) inc = 16;
					lineY += inc;
				}
				yCursor += contentH + 8;
			}
			else {
				yCursor += 4;
			}
		}

		// Content height relative to top
		g_formatInfoContentH = (yCursor + g_formatInfoScrollY) - (g_formatInfoBox.Y + pad);
		FormatInfo_ClampScroll();

		// Scrollbar
		SetRectEmpty(&g_formatScrollTrack);
		SetRectEmpty(&g_formatScrollThumb);
		int maxScroll = FormatInfo_MaxScroll();
		if (maxScroll > 0) {
			const int trackW = 10;
			int tx = g_formatInfoBox.X + g_formatInfoBox.Width - trackW - 2;
			int ty = g_formatInfoBox.Y + 2;
			int th = g_formatInfoBox.Height - 4;
			g_formatScrollTrack = { tx, ty, tx + trackW, ty + th };

			int thumbH = (int)((double)th * (double)FormatInfo_ViewH() / (double)g_formatInfoContentH);
			if (thumbH < 22) thumbH = 22;
			double frac = (double)g_formatInfoScrollY / (double)maxScroll;
			int thumbY = ty + (int)(((double)(th - thumbH) * frac) + 0.5);
			g_formatScrollThumb = { tx + 1, thumbY, tx + trackW - 1, thumbY + thumbH };

			Gdiplus::SolidBrush trackBrush(Color(120, 12, 22, 30));
			Gdiplus::Pen trackBorder(Color(120, 70, 110, 140), 1);
			g.FillRectangle(&trackBrush, Gdiplus::Rect(g_formatScrollTrack.left, g_formatScrollTrack.top,
				g_formatScrollTrack.right - g_formatScrollTrack.left, g_formatScrollTrack.bottom - g_formatScrollTrack.top));
			g.DrawRectangle(&trackBorder, Gdiplus::Rect(g_formatScrollTrack.left, g_formatScrollTrack.top,
				g_formatScrollTrack.right - g_formatScrollTrack.left, g_formatScrollTrack.bottom - g_formatScrollTrack.top));

			Gdiplus::SolidBrush thumbBrush(Color(200, 215, 140, 40)); // amber to match Lobby
			Gdiplus::Pen thumbBorder(Color(160, 160, 160, 160), 1);
			g.FillRectangle(&thumbBrush, Gdiplus::Rect(g_formatScrollThumb.left, g_formatScrollThumb.top,
				g_formatScrollThumb.right - g_formatScrollThumb.left, g_formatScrollThumb.bottom - g_formatScrollThumb.top));
			g.DrawRectangle(&thumbBorder, Gdiplus::Rect(g_formatScrollThumb.left, g_formatScrollThumb.top,
				g_formatScrollThumb.right - g_formatScrollThumb.left, g_formatScrollThumb.bottom - g_formatScrollThumb.top));
		}

		// Restore clip
		g.SetClip(&oldClip, CombineModeReplace);
	}	// Right panel
	Rect rightBox(rightBoxX, top, rightBoxWidth, rightHeight);
	g.DrawRectangle(&outline, rightBox);

	// Green text box (backing layer removed per spec; keep geometry only for layout)
	int canvasWidth = rightBoxWidth - 140;
	Rect rightCanvas(rightBoxX + 10, top + 10, canvasWidth, 280);


	// Compute bottom bar geometry early so we can anchor the color row in the exact gap
	int bbX = rightBoxX + 10;
	int bbY = top + rightHeight - 95;
	int bbW = rightBoxWidth - 20;
	int bbH = 75;

	// Reserve space for a color-button row positioned *exactly* in the gap
	// between the green edit canvas (rightCanvas) and the icon drawer (bottom bar).
	const int kInnerPad = 5;

	// Align color orbs row to Display-row top or editor bottom
	int by_for_calc = top + 10;            // same as 'by' later
	int bh_for_calc = 22;                  // button height
	int spacing_for_calc = 12;             // vertical spacing
	int dispTop = by_for_calc + 5 * (bh_for_calc + spacing_for_calc);
	int gapTop = (kFormatEditTop + kFormatEditHeight > dispTop)
		? (kFormatEditTop + kFormatEditHeight)
		: dispTop;
	int colorRowH = bh_for_calc + 4; // make orbs row same height as buttons
	Gdiplus::Rect colorRow(rightCanvas.X + kInnerPad, gapTop + 4, rightCanvas.Width - kInnerPad * 2, colorRowH);

	// Draw the typed text using the full canvas area (no overlay inside it)
	RectF textRect((REAL)rightCanvas.X + kInnerPad,
		(REAL)rightCanvas.Y + kInnerPad,
		(REAL)rightCanvas.Width - kInnerPad * 2,
		(REAL)rightCanvas.Height - kInnerPad * 2);
	g.DrawString(canvasText.c_str(), -1, &font, textRect, nullptr, &whiteBrush);

	// Caret logic
	if (textBoxFocused) {
		DWORD now = GetTickCount();
		if (now - lastCaretToggle >= 500) {
			showCaret = !showCaret;
			lastCaretToggle = now;
		}
		if (showCaret) {
			RectF caretRect;
			PointF origin(textRect.X, textRect.Y);
			g.MeasureString(canvasText.c_str(), (INT)canvasText.length(), &font, origin, nullptr, &caretRect);
			Pen caretPen(Color(255, 255, 255, 255), 1);
			g.DrawLine(&caretPen,
				PointF(caretRect.X + caretRect.Width, caretRect.Y),
				PointF(caretRect.X + caretRect.Width, caretRect.Y + caretRect.Height));
		}
	}

	// --- Color button row (11 colored orbs + 1 reset X) ---
	const int totalButtons = (int)g_numColorButtons + 1; // + reset
	const int minGap = 1;                                 // tighter horizontal padding
	int maxBtnFromH = colorRow.Height - 2;                // nearly full gap rightHeight
	int maxBtnFromW = (colorRow.Width - minGap * (totalButtons + 1)) / totalButtons;
	int btn = std::max(4, std::min(maxBtnFromH, maxBtnFromW));

	// Recompute the actual gap so the row is centered horizontally
	int gap = (colorRow.Width - (btn * totalButtons)) / (totalButtons + 1);
	if (gap < minGap) gap = minGap;

	int xStart = colorRow.X + gap;
	int yBtn = colorRow.Y;

	SolidBrush slotBrush(Color(255, 25, 45, 55));
	Pen crossPen(Color(255, 252, 86, 70), 2.0f);

	// Draw 11 orbs
	for (size_t i = 0; i < g_numColorButtons; ++i) {
		int bx = xStart + int(i) * (btn + gap);
		Gdiplus::Rect r(bx, yBtn, btn, btn);
		g.FillRectangle(&slotBrush, r);
		g.DrawRectangle(&outline, r);
		int inset = 2; // smaller inset so orb fills more of the square
		Gdiplus::Rect orb(bx + inset, yBtn + inset, btn - inset * 2, btn - inset * 2);
		SolidBrush orbBrush(g_colorButtonColors[i]);
		g.FillEllipse(&orbBrush, orb);

		// pressed highlight
		DWORD nowColorTick = GetTickCount();
		if (nowColorTick < g_colorPressedUntil && (int)i == g_colorPressedIndex) {
			Gdiplus::SolidBrush flash(Color(100, 255, 215, 0));
			Gdiplus::Pen       ring(Color(200, 255, 215, 0), 3);
			g.FillRectangle(&flash, r);
			g.DrawRectangle(&ring, r);
		}
	}
	// Reset/close bracket button with red X
	{
		int bx = xStart + (totalButtons - 1) * (btn + gap);
		Gdiplus::Rect r(bx, yBtn, btn, btn);
		g.FillRectangle(&slotBrush, r);
		g.DrawRectangle(&outline, r);
		int inset = 2;
		g.DrawLine(&crossPen, Gdiplus::PointF((REAL)(bx + inset), (REAL)(yBtn + inset)),
			Gdiplus::PointF((REAL)(bx + btn - inset), (REAL)(yBtn + btn - inset)));
		g.DrawLine(&crossPen, Gdiplus::PointF((REAL)(bx + btn - inset), (REAL)(yBtn + inset)),
			Gdiplus::PointF((REAL)(bx + inset), (REAL)(yBtn + btn - inset)));

		DWORD nowColorTick2 = GetTickCount();
		if (nowColorTick2 < g_colorPressedUntil && g_colorPressedIndex == (int)g_numColorButtons) {
			Gdiplus::SolidBrush flash(Color(120, 255, 255, 255));
			Gdiplus::Pen       ring(Color(255, 255, 255, 255), 3);
			g.FillRectangle(&flash, r);
			g.DrawRectangle(&ring, r);
		}
	}
	// Keep the color flash alive until timeout, then repaint to clear
	if (g_colorPressedUntil && GetTickCount() < g_colorPressedUntil)
		InvalidateRect(g_hwnd, NULL, FALSE);

	// Buttons (tab-like): Lobby, Macro 1, Macro 2, Macro 3
	int bx = rightBoxX + 10 + canvasWidth + 10;
	int by = top + 10;
	int bw = rightBoxX + rightBoxWidth - bx - 10;
	int bh = 22;
	int spacing = 12;

	// Active/inactive brushes to match theme
	SolidBrush buttonActiveBrush(Color(255, 55, 95, 115));   // slightly brighter/teal
	SolidBrush buttonInactiveBrush(Color(255, 40, 60, 70));  // existing buttonBrush tone
	SolidBrush textActiveBrush(Color(255, 255, 255, 255));
	SolidBrush textInactiveBrush(Color(220, 220, 230, 230));

	for (int i = 0; i < 4; ++i) {
		Rect button(bx, by + i * (bh + spacing), bw, bh);
		if (i == g_activeMacroTab) g.FillRectangle(&buttonActiveBrush, button);
		else                       g.FillRectangle(&buttonInactiveBrush, button);
		g.DrawRectangle(&outline, button);

		// Center the label text
		std::wstring label = g_macroLabels[i];
		RectF layout((REAL)button.X, (REAL)button.Y, (REAL)button.Width, (REAL)button.Height);
		StringFormat fmt;
		fmt.SetAlignment(StringAlignmentCenter);
		fmt.SetLineAlignment(StringAlignmentCenter);
		g.DrawString(label.c_str(), -1, &font, layout, &fmt, (i == g_activeMacroTab ? &textActiveBrush : &textInactiveBrush));
	}


	// --- Autosave slim toggle bar (above right button column) ---
	{
		int autoH = 18;
		int autoY = by - (spacing + autoH);
		int gap = 6;
		int halfW = (bw - gap) / 2;

		// Static on the LEFT (orange ON)
		Gdiplus::Rect staticRect(bx, autoY, halfW, autoH);
		g_formatStaticRect = { staticRect.X, staticRect.Y, staticRect.X + staticRect.Width, staticRect.Y + staticRect.Height };
		Gdiplus::SolidBrush staticBrush(g_formatStaticEnabled ? Gdiplus::Color(255, 230, 140, 20) : Gdiplus::Color(255, 40, 40, 40));
		g.FillRectangle(&staticBrush, staticRect);
		g.DrawRectangle(&outline, staticRect);
		{
			Gdiplus::RectF lr((Gdiplus::REAL)staticRect.X, (Gdiplus::REAL)staticRect.Y, (Gdiplus::REAL)staticRect.Width, (Gdiplus::REAL)staticRect.Height);
			Gdiplus::StringFormat fmtS; fmtS.SetAlignment(Gdiplus::StringAlignmentCenter); fmtS.SetLineAlignment(Gdiplus::StringAlignmentCenter);
			std::wstring labelS = L"Static";
			g.DrawString(labelS.c_str(), -1, &font, lr, &fmtS, &whiteBrush);
		}

		// Autosave on the RIGHT
		Gdiplus::Rect autoRect(bx + halfW + gap, autoY, halfW, autoH);
		g_formatAutosaveRect = { autoRect.X, autoRect.Y, autoRect.X + autoRect.Width, autoRect.Y + autoRect.Height };
		Gdiplus::SolidBrush autoBrush(g_formatAutosaveEnabled ? Gdiplus::Color(255, 40, 120, 60) : Gdiplus::Color(255, 40, 40, 40));
		g.FillRectangle(&autoBrush, autoRect);
		g.DrawRectangle(&outline, autoRect);
		{
			std::wstring label = L"Q-Save";
			Gdiplus::RectF lr((Gdiplus::REAL)autoRect.X, (Gdiplus::REAL)autoRect.Y, (Gdiplus::REAL)autoRect.Width, (Gdiplus::REAL)autoRect.Height);
			Gdiplus::StringFormat fmtA; fmtA.SetAlignment(Gdiplus::StringAlignmentCenter); fmtA.SetLineAlignment(Gdiplus::StringAlignmentCenter);
			g.DrawString(label.c_str(), -1, &font, lr, &fmtA, &whiteBrush);
		}
	}
	// Save / Load buttons row
	{
		int byLast = by + 3 * (bh + spacing);
		int yRow = byLast + bh + spacing;
		int gap = 10;
		int halfW = (bw - gap) / 2;
		Rect btnSave(bx, yRow, halfW, bh);
		Rect btnLoad(bx + halfW + gap, yRow, halfW, bh);

		SolidBrush slBrush(Color(255, 60, 120, 140));
		g.FillRectangle(&slBrush, btnSave);
		g.DrawRectangle(&outline, btnSave);
		g.FillRectangle(&slBrush, btnLoad);
		g.DrawRectangle(&outline, btnLoad);

		RectF rS((REAL)btnSave.X, (REAL)btnSave.Y, (REAL)btnSave.Width, (REAL)btnSave.Height); rS.X += 1; rS.Width -= 2;
		RectF rL((REAL)btnLoad.X, (REAL)btnLoad.Y, (REAL)btnLoad.Width, (REAL)btnLoad.Height); rL.X += 1; rL.Width -= 2;
		StringFormat fmt2; fmt2.SetFormatFlags(StringFormatFlagsNoWrap); fmt2.SetTrimming(StringTrimmingNone); fmt2.SetFormatFlags(StringFormatFlagsNoWrap); fmt2.SetAlignment(StringAlignmentCenter); fmt2.SetLineAlignment(StringAlignmentCenter);
		g.DrawString(L"Save", -1, &font, rS, &fmt2, &textActiveBrush);
		g.DrawString(L"Load", -1, &font, rL, &fmt2, &textActiveBrush);
	}

	// Display / Copy buttons row (below Save/Load)
	{
		int byLast = by + 3 * (bh + spacing);
		int yRow = byLast + bh + spacing; // Save/Load row
		int gap = 10;
		int halfW = (bw - gap) / 2;

		// One row below Save/Load
		int yRow2 = yRow + bh + spacing;
		Rect btnDisp(bx, yRow2, halfW, bh);
		Rect btnCopy(bx + halfW + gap, yRow2, halfW, bh);

		SolidBrush dispBrush(g_isDisplayMode ? Color(255, 70, 160, 90) : Color(255, 60, 120, 140));
		SolidBrush copyBrush(Color(255, 60, 120, 140));

		g.FillRectangle(&dispBrush, btnDisp);
		g.DrawRectangle(&outline, btnDisp);
		g.FillRectangle(&copyBrush, btnCopy);
		g.DrawRectangle(&outline, btnCopy);

		RectF rD((REAL)btnDisp.X, (REAL)btnDisp.Y, (REAL)btnDisp.Width, (REAL)btnDisp.Height); rD.X += 1; rD.Width -= 2;
		RectF rC((REAL)btnCopy.X, (REAL)btnCopy.Y, (REAL)btnCopy.Width, (REAL)btnCopy.Height); rC.X += 1; rC.Width -= 2;
		StringFormat fmtD; fmtD.SetFormatFlags(StringFormatFlagsNoWrap); fmtD.SetTrimming(StringTrimmingNone); fmtD.SetFormatFlags(StringFormatFlagsNoWrap); fmtD.SetAlignment(StringAlignmentCenter); fmtD.SetLineAlignment(StringAlignmentCenter);
		std::wstring dispLabel = g_isDisplayMode ? L"Display" : L"Display";
		g.DrawString(dispLabel.c_str(), -1, &font, rD, &fmtD, &textActiveBrush);
		// Display state overlay + flash
		{
			// Stronger highlight when in Display mode
			if (g_isDisplayMode) {
				Gdiplus::SolidBrush lit(Color(50, 120, 255, 120));
				g.FillRectangle(&lit, btnDisp);
			}
			// Flash when toggled
			DWORD nowTickDisp = GetTickCount();
			if (g_displayPressedUntil && nowTickDisp < g_displayPressedUntil) {
				Gdiplus::SolidBrush flash(Color(100, 255, 215, 0));
				Gdiplus::Pen       ring(Color(200, 255, 215, 0), 3);
				g.FillRectangle(&flash, btnDisp);
				g.DrawRectangle(&ring, btnDisp);
				InvalidateRect(g_hwnd, NULL, FALSE);
			}
		}
		g.DrawString(L"Copy", -1, &font, rC, &fmtD, &textActiveBrush);
		// Copy flash overlay (yellow ring) when pressed
		{
			DWORD nowTickCopy = GetTickCount();
			if (g_copyPressedUntil && nowTickCopy < g_copyPressedUntil) {
				Gdiplus::SolidBrush flash(Color(100, 255, 215, 0));
				Gdiplus::Pen       ring(Color(200, 255, 215, 0), 3);
				g.FillRectangle(&flash, btnCopy);
				g.DrawRectangle(&ring, btnCopy);
				InvalidateRect(g_hwnd, NULL, FALSE);
			}
		}
	}
	// Bottom bar (tray)
	bbY = colorRow.Y + colorRow.Height + kInnerPad;
	int remainingSpace = (top + rightHeight) - bbY - 10; // padding safety
	int bbH_dynamic = std::max(75, remainingSpace / 2);  // fill exactly half the empty space
	Rect bottomBar(bbX, bbY, bbW, bbH_dynamic);
	g.FillRectangle(&barBrush, bottomBar);
	g.DrawRectangle(&outline, bottomBar);
	// --- Macro hotkey row inside the LEFT panel bottom area ---
	{
		// Auto-fit a single horizontal row INSIDE leftBox
		const int kPad = 8;   // inner padding to the left/right edges of the left panel
		const int kRowH = 22;
		const int kGapW = 4;   // gap between label/key and key/X
		const int kGapCell = 8;   // gap between M1, M2, M3 cells
		const int kLabelW = 30;  // compact "M1"/"M2"/"M3"
		const int kBtnW = 20;  // 'X' clear button
		const int kKeyMin = 44;  // minimum width we allow for the key field

		// Available strip within the left panel
		const int rowY = leftBox.Y + leftBox.Height - kPad - kRowH;
		const int innerLeft = leftBox.X + kPad;
		const int innerRight = leftBox.X + leftBox.Width - kPad;
		const int availW = std::max(0, innerRight - innerLeft);

		// Total fixed width that does not depend on the key-field width:
		//   per-cell fixed = label + X + 2*GapW
		const int fixedPerCell = kLabelW + kBtnW + 2 * kGapW;
		const int fixedAll = 3 * fixedPerCell + 2 * kGapCell;

		// Whatever remains is split evenly among the three key fields.
		// Guarantee we never go below kKeyMin; if that would overflow, we clamp to fit.
		int keyW = kKeyMin;
		if (availW > fixedAll) {
			int spare = availW - fixedAll;
			keyW = std::max(kKeyMin, spare / 3);
		}
		// Now compute the total actually used width and anchor it at innerLeft
		const int totalW = fixedAll + 3 * keyW;
		int xCur = innerLeft; // left aligned; guaranteed to fit since totalW <= availW

		// Darker brush for 'X' buttons as visual separators
		SolidBrush xBtnBrush(Color(255, 30, 45, 55));

		Gdiplus::FontFamily ffUi(L"Segoe UI");
		// pick the size you want; 9.0f makes 4-5 characters very readable
		Gdiplus::Font keyFont(&ffUi, 10.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

		auto drawMacroCell = [&](int idx, const wchar_t* label) {
			// Label
			Rect rLabel(xCur, rowY, kLabelW, kRowH);
			g.FillRectangle(&buttonBrush, rLabel);
			g.DrawRectangle(&outline, rLabel);
			StringFormat fmtL; fmtL.SetAlignment(StringAlignmentCenter); fmtL.SetLineAlignment(StringAlignmentCenter);
			g.DrawString(label, -1, &font, RectF((REAL)rLabel.X, (REAL)rLabel.Y, (REAL)rLabel.Width, (REAL)rLabel.Height), &fmtL, &whiteBrush);
			xCur += kLabelW + kGapW;

			// Key box
			Rect rKey(xCur, rowY, keyW, kRowH);
			g.FillRectangle(&buttonBrush, rKey);
			g.DrawRectangle(&outline, rKey);
			bool waiting = (idx == 0 ? waitingForMacro1 : (idx == 1 ? waitingForMacro2 : waitingForMacro3));
			int  keyVal = (idx == 0 ? macro1Key : (idx == 1 ? macro2Key : macro3Key));
			std::wstring txt;
			if (waiting) txt = L"Press";
			else if (keyVal == 0) txt = L"NONE";
			else txt = GetKeyName(keyVal);
			StringFormat fmtK; fmtK.SetAlignment(StringAlignmentNear); fmtK.SetLineAlignment(StringAlignmentCenter);
			g.DrawString(txt.c_str(), -1, &keyFont, RectF((REAL)rKey.X + 4, (REAL)rKey.Y, (REAL)rKey.Width - 8, (REAL)rKey.Height), &fmtK, &whiteBrush);
			g_macroKeyRect[idx] = { rKey.X, rKey.Y, rKey.X + rKey.Width, rKey.Y + rKey.Height };
			xCur += keyW + kGapW;

			// 'X' button
			Rect rDis(xCur, rowY, kBtnW, kRowH);
			g.FillRectangle(&xBtnBrush, rDis);
			g.DrawRectangle(&outline, rDis);
			StringFormat fmtD; fmtD.SetAlignment(StringAlignmentCenter); fmtD.SetLineAlignment(StringAlignmentCenter);
			g.DrawString(L"X", -1, &font, RectF((REAL)rDis.X, (REAL)rDis.Y, (REAL)rDis.Width, (REAL)rDis.Height), &fmtD, &whiteBrush);
			g_macroDisRect[idx] = { rDis.X, rDis.Y, rDis.X + rDis.Width, rDis.Y + rDis.Height };
			xCur += kBtnW;
			};

		// Draw three cells with inter-cell gaps; guaranteed to end <= innerRight
		drawMacroCell(0, L"M1");
		xCur += kGapCell;
		drawMacroCell(1, L"M2");
		xCur += kGapCell;
		drawMacroCell(2, L"M3");
	}


	// ===== Wildcard tray box + buttons (below the icon tray) =====
	{
		// Anchor below icon tray; stretch to the bottom of the right panel
		int wbx = bottomBar.X;
		int wby = bottomBar.Y + bottomBar.Height + 6;
		int wbw = bottomBar.Width;
		int endY = top + rightHeight - 10; // respect panel padding
		int wbh = max(64, endY - wby);

		Gdiplus::Rect wildBox(wbx, wby, wbw, wbh);
		g_wildBox = wildBox;

		Gdiplus::SolidBrush wildBg(Color(255, 20, 25, 35));
		g.FillRectangle(&wildBg, wildBox);
		g.DrawRectangle(&outline, wildBox);

		// Labels
		std::vector<std::wstring> row1 = { L"{launch}", L"{host}", L"{ltime}", L"{htime}", L"{afktime}" };
		std::vector<std::wstring> row2 = { L"{afk[", L"]afk}", L"{here[", L"]here}" };

		// Layout: two rows, centered vertically with even spacing
		g_wildBtns.clear();
		const int outerPadX = 8;
		const int rowH = 26;                // a bit taller
		const int vGap = max(8, (wbh - (rowH * 2)) / 3); // distribute vertically
		int y1 = wby + vGap;
		int y2 = y1 + rowH + vGap;

		auto layoutRow = [&](const std::vector<std::wstring>& labels, int yTop) {
			const int pad = 8; // a bit more horizontal spacing
			int cols = (int)labels.size();
			if (cols <= 0) return;
			int usableW = wbw - outerPadX * 2 - pad * (cols - 1);
			int bw = usableW / cols;
			int bh = rowH;

			for (int i = 0; i < cols; ++i) {
				int x = wbx + outerPadX + i * (bw + pad);
				Gdiplus::Rect r(x, yTop, bw, bh);
				// draw
				g.FillRectangle(&buttonBrush, r);
				g.DrawRectangle(&outline, r);

				// center text
				RectF rr((REAL)r.X, (REAL)r.Y, (REAL)r.Width, (REAL)r.Height);
				StringFormat fmt; fmt.SetAlignment(StringAlignmentCenter); fmt.SetLineAlignment(StringAlignmentCenter);
				g.DrawString(labels[i].c_str(), -1, &font, rr, &fmt, &whiteBrush);

				// flash overlay when pressed
				DWORD nowWild = GetTickCount();
				int idxFlat = (int)g_wildBtns.size(); // index before we push this one
				if (g_wildPressedUntil && nowWild < g_wildPressedUntil && g_wildPressedIndex == idxFlat) {
					Gdiplus::SolidBrush flash(Color(100, 255, 215, 0));
					Gdiplus::Pen       ring(Color(200, 255, 215, 0), 3);
					g.FillRectangle(&flash, r);
					g.DrawRectangle(&ring, r);
				}

				// keep flash alive then clear like other buttons
				if (g_wildPressedUntil && GetTickCount() < g_wildPressedUntil)
					InvalidateRect(g_hwnd, NULL, FALSE);
				// store hit-rect
				g_wildBtns.push_back({ r, labels[i] });
			}
			};

		layoutRow(row1, y1);
		layoutRow(row2, y2);
	}

	// load once and draw icon tray


	EnsureIconDatabaseLoaded();

	// Compute visible rect and clip for the icon tray (FULL width; no macro column subtraction)
	int vx = bottomBar.X + 6;
	int vy = bottomBar.Y + 6;
	int vw = bottomBar.Width - 12;
	int vh = bottomBar.Height - 12;
	ClampTrayScroll(vw);
	Gdiplus::Region oldClip; g.GetClip(&oldClip);
	Gdiplus::Rect rClip;
	rClip.X = vx; rClip.Y = vy; rClip.Width = vw; rClip.Height = vh;
	g.SetClip(rClip, CombineModeReplace);
	DWORD nowTick = GetTickCount();

	// dividers + vertical labels + 2-row icons
	Gdiplus::FontFamily ff(L"Segoe UI");
	Gdiplus::Font lab(&ff, 11.0, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
	Gdiplus::SolidBrush white(Color(255, 255, 255, 255));
	Gdiplus::Pen divider(Color(120, 70, 110, 140), 1);

	const int iconPad = 6;
	const int rowH = max(20, (vh - iconPad - 2) / 2); // auto-fit
	const int y1 = vy + (vh - (2 * rowH + iconPad)) / 2; // centered
	const int y2 = y1 + rowH + iconPad;

	for (size_t gi = 0; gi < g_groups.size(); ++gi) {
		const auto& grp = g_groups[gi];
		int gx = vx + g_trayScrollX + grp.startX;

		// divider line
		g.DrawLine(&divider, gx, vy + 2, gx, vy + vh - 2);

		// angled label (bottom-left to top-right, steeper, no accent line)
		{
			const REAL kAngle = -65.0f; // steeper CCW tilt
			Gdiplus::FontFamily ff2(L"Segoe UI");
			Gdiplus::Font lab2(&ff2, 11, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
			g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

			// one-word, capped label
			std::wstring shortLabel = grp.label;
			size_t sp = shortLabel.find(L' ');
			if (sp != std::wstring::npos) shortLabel = shortLabel.substr(0, sp);
			if (shortLabel.size() > 12) shortLabel = shortLabel.substr(0, 12);

			// anchor inside the left margin area and center the text on that pivot
			Gdiplus::RectF mbox;
			g.MeasureString(shortLabel.c_str(), -1, &lab2, Gdiplus::PointF(0, 0), &mbox);
			GraphicsState st = g.Save();
			REAL baseX = (REAL)gx + 20.0f;           // safely inside the 36–40px left pad
			REAL baseY = (REAL)(vy + vh - 30.0f);    // near bottom edge
			g.TranslateTransform(baseX, baseY);
			g.RotateTransform(kAngle);

			// draw (shadow + text) centered at pivot so it won't intrude on icons
			Gdiplus::PointF center(-(mbox.Width * 0.5f), -(mbox.Height * 0.5f));
			Gdiplus::SolidBrush shadow(Color(160, 0, 0, 0));
			Gdiplus::SolidBrush textCol(Color(255, 240, 240, 240));
			g.DrawString(shortLabel.c_str(), -1, &lab2, Gdiplus::PointF(center.X + 1.0f, center.Y + 1.0f), &shadow);
			g.DrawString(shortLabel.c_str(), -1, &lab2, center, &textCol);
			g.Restore(st);
		}

		// --- icons in exactly two rows ---
		int contentX = gx + 36;                  // a bit tighter left pad
		int contentW = max(0, grp.width - 40);
		int step = rowH + iconPad;           // 32 + 8 horizontally
		int maxPerRow = max(1, (contentW - iconPad) / step);

		int n = (int)grp.items.size();
		// split roughly half/half regardless of width, but cap by visible capacity
		int nRow1 = min(maxPerRow, (n + 1) / 2);  // ceil(n/2)
		int nRow2 = min(maxPerRow, n - nRow1);

		const int yRow1 = y1;
		const int yRow2 = y1 + rowH + iconPad;

		// row 1
		for (int i = 0; i < nRow1; ++i) {
			int x = contentX + i * step;
			Gdiplus::Rect dst(x, yRow1, rowH, rowH);
			if (grp.items[i].img) g.DrawImage(grp.items[i].img, dst);
			else { Gdiplus::Pen p(Color(200, 180, 80, 80)); g.DrawRectangle(&p, dst); }

			// pressed highlight for row 1  (INSIDE the loop)
			const int idxRow1 = i;
			if (nowTick < g_pressedUntil && (int)gi == g_pressedGroup && idxRow1 == g_pressedIndex) {
				Gdiplus::SolidBrush flash(Color(100, 255, 215, 0));
				Gdiplus::Pen       ring(Color(200, 255, 215, 0), 3);
				g.FillRectangle(&flash, dst);
				g.DrawRectangle(&ring, dst);
			}
		}

		// row 2
		for (int i = 0; i < nRow2; ++i) {
			int x = contentX + i * step;
			Gdiplus::Rect dst(x, yRow2, rowH, rowH);
			if (grp.items[nRow1 + i].img) g.DrawImage(grp.items[nRow1 + i].img, dst);
			else { Gdiplus::Pen p(Color(200, 180, 80, 80)); g.DrawRectangle(&p, dst); }

			// pressed highlight for row 2  (INSIDE the loop)
			const int idxRow2 = nRow1 + i;
			if (nowTick < g_pressedUntil && (int)gi == g_pressedGroup && idxRow2 == g_pressedIndex) {
				Gdiplus::SolidBrush flash(Color(100, 255, 215, 0));
				Gdiplus::Pen       ring(Color(200, 255, 215, 0), 3);
				g.FillRectangle(&flash, dst);
				g.DrawRectangle(&ring, dst);
			}
		}

	}
	if (nowTick < g_pressedUntil) InvalidateRect(g_hwnd, NULL, FALSE);
	g.SetClip(&oldClip, CombineModeReplace);
}



void FormatTab_HandleMouse(UINT uMsg, WPARAM wParam, LPARAM lParam) {
	// Use client coordinates for all hit-tests
	POINT pt; GetCursorPos(&pt); ScreenToClient(g_hwnd, &pt);

	// Hover-gated mouse wheel handling
	if (uMsg == WM_MOUSEWHEEL) {
		// 1) Information kiosk: scroll only when hovering the viewport or scrollbar
		if (PtInRect(&g_formatScrollTrack, pt) ||
			(pt.x >= g_formatInfoBox.X && pt.x <= g_formatInfoBox.X + g_formatInfoBox.Width &&
				pt.y >= g_formatInfoBox.Y && pt.y <= g_formatInfoBox.Y + g_formatInfoBox.Height)) {
			int delta = GET_WHEEL_DELTA_WPARAM(wParam);
			int step = (delta > 0) ? -40 : 40;
			g_formatInfoScrollY += step;
			FormatInfo_ClampScroll();
			InvalidateRect(g_hwnd, NULL, FALSE);
			return;
		}

		// 2) Icon tray: scroll only when mouse is inside the tray viewport (vx,vy,vw,vh)
		{
			// Mirror the layout math from Draw/Click
			int margin = 20;
			int top = 70;
			int rightHeight = 410, leftHeight = 410;
			int leftBoxWidth = 340;
			int rightBoxX = margin + leftBoxWidth + margin;
			int rightBoxWidth = 800 - rightBoxX - margin;

			const int kInnerPad = 5;
			// Color row positioning
			int by_for_calc = top + 10;
			int bh_for_calc = 22;
			int spacing_for_calc = 12;
			int dispTop = by_for_calc + 5 * (bh_for_calc + spacing_for_calc);
			int gapTop = (kFormatEditTop + kFormatEditHeight > dispTop) ? (kFormatEditTop + kFormatEditHeight) : dispTop;
			int colorRowH = bh_for_calc + 4;

			// Bottom bar (tray) frame
			int bottomBarX = rightBoxX + 10;
			int bottomBarY = gapTop + colorRowH + 5;
			int remainingSpace = (top + rightHeight) - bottomBarY - 10;
			int bottomBarH = (remainingSpace / 2 > 75 ? remainingSpace / 2 : 75);
			int bottomBarW = rightBoxWidth - 20;

			// Inner viewport where icons are drawn
			const int iconPad = 6;
			int vx = bottomBarX + iconPad;
			int vy = bottomBarY + iconPad;
			int vw = bottomBarW - iconPad * 2;
			int vh = bottomBarH - iconPad * 2;

			if (pt.x >= vx && pt.x <= vx + vw && pt.y >= vy && pt.y <= vy + vh) {
				short delta = GET_WHEEL_DELTA_WPARAM(wParam);
				g_trayScrollX += (delta > 0 ? 60 : -60);
				ClampTrayScroll(vw);
				InvalidateRect(g_hwnd, NULL, FALSE);
				return;
			}
		}

		// Not over kiosk nor tray: let other widgets handle the wheel
	}

	// Existing drag, click-routing, and forwarding logic
	if (uMsg == WM_MOUSEMOVE) {
		if (g_formatScrollDragging) {
			int dy = pt.y - g_formatDragStartY;
			int trackLen = (g_formatScrollTrack.bottom - g_formatScrollTrack.top) - (g_formatScrollThumb.bottom - g_formatScrollThumb.top);
			if (trackLen < 1) trackLen = 1;
			double frac = (double)(pt.y - g_formatScrollTrack.top) / (double)(g_formatScrollTrack.bottom - g_formatScrollTrack.top);
			if (frac < 0) frac = 0; if (frac > 1) frac = 1;
			g_formatInfoScrollY = (int)(frac * (double)FormatInfo_MaxScroll());
			FormatInfo_ClampScroll();
			InvalidateRect(g_hwnd, NULL, FALSE);
			return;
		}
	}

	if (uMsg == WM_LBUTTONUP) {
		if (g_formatScrollDragging) { g_formatScrollDragging = false; InvalidateRect(g_hwnd, NULL, FALSE); return; }
	}

	if (uMsg == WM_LBUTTONDOWN) {
		// Scrollbar interactions
		if (PtInRect(&g_formatScrollThumb, pt)) {
			g_formatScrollDragging = true;
			g_formatDragStartY = pt.y;
			g_formatScrollAtDragStart = g_formatInfoScrollY;
			return;
		}
		if (PtInRect(&g_formatScrollTrack, pt)) {
			int th = g_formatScrollThumb.bottom - g_formatScrollThumb.top;
			int clickY = pt.y - g_formatScrollTrack.top - th / 2;
			int trackLen = (g_formatScrollTrack.bottom - g_formatScrollTrack.top) - th;
			if (clickY < 0) clickY = 0; if (clickY > trackLen) clickY = trackLen;
			double frac = (double)clickY / (double)trackLen;
			g_formatInfoScrollY = (int)(frac * (double)FormatInfo_MaxScroll());
			FormatInfo_ClampScroll();
			InvalidateRect(g_hwnd, NULL, FALSE);
			return;
		}
		// route clicks to existing handler
		int x = pt.x, y = pt.y;
		FormatTab_HandleClick(x, y);
		return;
	}

	if (hEditBox) SendMessage(hEditBox, uMsg, wParam, lParam);
}
void FormatTab_HandleClick(int x, int y) {
	// If click occurs outside the RichEdit overlay bounds, trigger autosave (custom-drawn UI doesn't steal focus)
	{ // AUTO_OUTSIDE_RE
		RECT re = { kFormatEditLeft, kFormatEditTop, kFormatEditLeft + kFormatEditWidth, kFormatEditTop + kFormatEditHeight };
		if (!(x >= re.left && x < re.right && y >= re.top && y < re.bottom)) {
			MT_AutoSaveIfEnabled();
		}
	}

	// Autosave toggle
	if (x >= g_formatAutosaveRect.left && x <= g_formatAutosaveRect.right &&
		y >= g_formatAutosaveRect.top && y <= g_formatAutosaveRect.bottom) {
		g_formatAutosaveEnabled = !g_formatAutosaveEnabled;
		InvalidateRect(g_hwnd, NULL, FALSE);
		return;
	}


	// Static toggle (left of Autosave)
	if (x >= g_formatStaticRect.left && x <= g_formatStaticRect.right &&
		y >= g_formatStaticRect.top && y <= g_formatStaticRect.bottom) {
		g_formatStaticEnabled = !g_formatStaticEnabled;
		InvalidateRect(g_hwnd, NULL, FALSE);
		return;
	}
	// --- Left panel folding headers toggle ---
	{
		int margin = 20;
		int top = 70;
		int rightHeight = 410;
		int leftHeight = 410;
		int leftBoxWidth = 340;
		Gdiplus::Rect leftBox(margin, top, leftBoxWidth, leftHeight);

		if (x >= leftBox.X && x <= leftBox.X + leftBox.Width &&
			y >= leftBox.Y && y <= leftBox.Y + leftBox.Height) {
			EnsureInfoSections();
			for (size_t i = 0; i < g_infoSections.size(); ++i) {
				const auto& sec = g_infoSections[i];
				if (y >= sec.headerRect.Y && y <= sec.headerRect.Y + sec.headerRect.Height &&
					x >= sec.headerRect.X && x <= sec.headerRect.X + sec.headerRect.Width) {
					g_infoOpenIndex = (int)i;
					for (size_t j = 0; j < g_infoSections.size(); ++j) g_infoSections[j].open = ((int)j == g_infoOpenIndex);
					InvalidateRect(g_hwnd, NULL, FALSE);
					return;
				}
				// --- Macro hotkey row clicks (left panel, bottom) ---
				{
					auto inside = [&](const RECT& r)->bool {
						return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
						};
					for (int idx = 0; idx < 3; ++idx) {
						if (inside(g_macroKeyRect[idx])) {
							waitingForMacro1 = waitingForMacro2 = waitingForMacro3 = false;
							waitingForModifier = waitingForKey = false;
							if (idx == 0) waitingForMacro1 = true;
							else if (idx == 1) waitingForMacro2 = true;
							else waitingForMacro3 = true;
							UpdateOverlayImage();
							BringOverlayTextboxToFront();
							return;
						}
						if (inside(g_macroDisRect[idx])) {
							if (idx == 0) macro1Key = 0;
							else if (idx == 1) macro2Key = 0;
							else macro3Key = 0;
							SaveSettings();
							UpdateOverlayImage();
							BringOverlayTextboxToFront();
							return;
						}
					}
				}

			}
		}
	}

	int margin = 20;
	int top = 70;
	int rightHeight = 410; int leftHeight = 410;
	int leftBoxWidth = 340;
	int rightBoxX = margin + leftBoxWidth + margin;
	int rightBoxWidth = 800 - rightBoxX - margin;
	int canvasWidth = rightBoxWidth - 140;
	Rect rightCanvas(rightBoxX + 10, top + 10, canvasWidth, 280);

	// Check tab-like buttons at right
	{
		int bx = rightBoxX + 10 + canvasWidth + 10;
		int by = top + 10;
		int bw = rightBoxX + rightBoxWidth - bx - 10;
		int bh = 22;
		int spacing = 12;
		for (int i = 0; i < 4; ++i) {
			Rect r(bx, by + i * (bh + spacing), bw, bh);
			if (x >= r.X && x <= r.X + r.Width && y >= r.Y && y <= r.Y + r.Height) {
				if (g_activeMacroTab != i) {
					g_activeMacroTab = i;
					InvalidateRect(g_hwnd, NULL, FALSE);

					MT_LoadTabIntoRichEdit(i);
				}
				// No text insertion; acts like a tab switch
				return;
			}
		}

		// Save/Load click handling
		{
			int byLast = by + 3 * (bh + spacing);
			int yRow = byLast + bh + spacing;
			int gap = 10;
			int halfW = (bw - gap) / 2;
			Rect btnSave(bx, yRow, halfW, bh);
			Rect btnLoad(bx + halfW + gap, yRow, halfW, bh);
			if (x >= btnSave.X && x <= btnSave.X + btnSave.Width && y >= btnSave.Y && y <= btnSave.Y + btnSave.Height) { MT_HandleSaveButton(); return; }
			if (x >= btnLoad.X && x <= btnLoad.X + btnLoad.Width && y >= btnLoad.Y && y <= btnLoad.Y + btnLoad.Height) { MT_HandleLoadButton(); return; }
		}
		// Display / Copy click handling
		{
			int byLast = by + 3 * (bh + spacing);
			int yRow = byLast + bh + spacing; // Save/Load row
			int gap = 10;
			int halfW = (bw - gap) / 2;

			// One row below Save/Load
			RECT btnDisp = { bx, yRow + bh + spacing, bx + halfW, yRow + bh + spacing + bh };
			RECT btnCopy = { bx + halfW + gap, yRow + bh + spacing, bx + halfW + gap + halfW, yRow + bh + spacing + bh };

			if (x >= btnDisp.left && x <= btnDisp.right && y >= btnDisp.top && y <= btnDisp.bottom) {
				g_displayPressedUntil = GetTickCount() + 150; InvalidateRect(g_hwnd, NULL, FALSE);
				ApplyDisplayMode(!g_isDisplayMode);
				return;
			}
			if (x >= btnCopy.left && x <= btnCopy.right && y >= btnCopy.top && y <= btnCopy.bottom) {
				g_copyPressedUntil = GetTickCount() + 150; InvalidateRect(g_hwnd, NULL, FALSE);
				CopyRawToClipboard();
				return;
			}
		}

	}

	// First check if the click occurred within the green canvas area. This
		// determines whether the drawn canvas should retain keyboard focus
		// for caret blinking. If not, the caret is hidden. We still continue
		// processing the click to detect if it falls within the icon tray.
	bool clickedCanvas = (x >= rightCanvas.X && x <= rightCanvas.X + rightCanvas.Width &&
		y >= rightCanvas.Y && y <= rightCanvas.Y + rightCanvas.Height);
	if (clickedCanvas) {
		textBoxFocused = true;
		showCaret = true;
		lastCaretToggle = GetTickCount();
	}
	else {
		textBoxFocused = false;
		showCaret = false;
	}

	// Determine if the click falls inside the bottom tray of icons. If so,
	// compute which group and icon index the click corresponds to. Upon a
	// successful hit, insert the Stellaris key into the overlay rich edit box.
	int bottomBarX = rightBoxX + 10;
	int bottomBarW = rightBoxWidth - 20;
	int bottomBarH = 75;
	// Recompute color-row anchor to derive the tray Y
	int by_for_calc = top + 10;
	int bh_for_calc = 22;
	int spacing_for_calc = 12;
	int dispTop = by_for_calc + 5 * (bh_for_calc + spacing_for_calc);
	int gapTop = (kFormatEditTop + kFormatEditHeight > dispTop) ? (kFormatEditTop + kFormatEditHeight) : dispTop;
	int colorRowH = bh_for_calc + 4;
	int bottomBarY = gapTop + colorRowH + 5; int remainingSpace = (top + rightHeight) - bottomBarY - 10;
	bottomBarH = std::max(75, remainingSpace / 2);

	// kInnerPad



		// --- Color row click detection (between canvas and bottom bar) ---
	{
		// Recompute geometry identical to DrawFormatTab
		int bbX = rightBoxX + 10;
		int bbY = top + rightHeight - 95;
		int bbW = rightBoxWidth - 20;
		int bbH = 75;
		const int kInnerPad = 5;
		// Recreate color-row geometry for hit-testing
		int by_for_calc = top + 10;
		int bh_for_calc = 22;
		int spacing_for_calc = 12;
		int dispTop = by_for_calc + 5 * (bh_for_calc + spacing_for_calc);
		int gapTop = (kFormatEditTop + kFormatEditHeight > dispTop) ? (kFormatEditTop + kFormatEditHeight) : dispTop;
		int colorRowH = bh_for_calc + 4;
		Gdiplus::Rect colorRow(
			rightCanvas.X + kInnerPad,
			gapTop + 4,
			rightCanvas.Width - kInnerPad * 2,
			colorRowH
		);

		if (x >= colorRow.X && x <= colorRow.X + colorRow.Width &&
			y >= colorRow.Y && y <= colorRow.Y + colorRow.Height) {
			const int totalButtons = (int)g_numColorButtons + 1; // + reset
			const int minGap = 1;
			int maxBtnFromH = colorRow.Height - 2;
			int maxBtnFromW = (colorRow.Width - minGap * (totalButtons + 1)) / totalButtons;
			int btn = max(4, min(maxBtnFromH, maxBtnFromW));
			int gap = (colorRow.Width - (btn * totalButtons)) / (totalButtons + 1);
			if (gap < minGap) gap = minGap;
			int xStart = colorRow.X + gap;

			// Compute index
			int localX = x - xStart;
			if (localX >= 0) {
				int step = btn + gap;
				int col = localX / step;
				int remainder = localX % step;
				if (col >= 0 && col < totalButtons && remainder < btn) {
					// Press animation
					g_colorPressedIndex = col;
					g_colorPressedUntil = GetTickCount() + 150;
					InvalidateRect(g_hwnd, NULL, FALSE);

					// Prepare text to insert
					std::wstring insertText;
					insertText.reserve(3);
					insertText.push_back(0x0011); // DC1 control

					if (col == (int)g_numColorButtons) {
						// Reset/close: DC1!
						insertText.push_back(L'!');                 // <-- add this line
					}
					else {
						// Map index -> letter
						static const wchar_t letters[] = L"BEGHLMPRSTWY"; // includes all 12 in our chosen order
						wchar_t codeCh = letters[col];
						insertText.push_back(codeCh);
					}

					if (hOverlayTextWnd) {
						ShowWindow(hOverlayTextWnd, SW_SHOW);
						SetWindowPos(hOverlayTextWnd, HWND_TOPMOST, 0, 0, 0, 0,
							SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
					}
					if (hOverlayRichEdit) {
						SetFocus(hOverlayRichEdit);
						SendMessageW(hOverlayRichEdit, EM_REPLACESEL, (WPARAM)TRUE, (LPARAM)insertText.c_str());
						SendMessage(hOverlayRichEdit, EM_SCROLLCARET, 0, 0);
						PostMessage(hOverlayTextWnd, WM_APP_ENSURE_EDIT_FOCUS, 0, 0);
						SetTimer(hOverlayTextWnd, FOCUS_TIMER_ID, 1, NULL);

					}
					return;
				}
			}
		}
	}
	if (x >= bottomBarX && x <= bottomBarX + bottomBarW &&
		y >= bottomBarY && y <= bottomBarY + bottomBarH) {
		// Detect clicks on LEFT macro row using stored rectangles
			{
				auto inside = [&](const RECT& r)->bool { return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom; };
				for (int idx = 0; idx < 3; ++idx) {
					if (inside(g_macroKeyRect[idx])) {
						waitingForMacro1 = waitingForMacro2 = waitingForMacro3 = false;
						waitingForModifier = waitingForKey = false;
						if (idx == 0) waitingForMacro1 = true;
						else if (idx == 1) waitingForMacro2 = true;
						else waitingForMacro3 = true;
						UpdateOverlayImage();
						BringOverlayTextboxToFront();
						return;
					}
					if (inside(g_macroDisRect[idx])) {
						if (idx == 0) macro1Key = 0;
						else if (idx == 1) macro2Key = 0;
						else macro3Key = 0;
						SaveSettings();
						UpdateOverlayImage();
						BringOverlayTextboxToFront();
						return;
					}
				}
			}
			// Inner content area of the tray (icons are drawn within this region)
			const int iconPad = 6;
			int vx = bottomBarX + 6;
			int vy = bottomBarY + 6;
			int vw = bottomBarW - 12;
			int vh = bottomBarH - 12;
			// Adjust for macro hotkey column: subtract its width and a spacer from the icon tray
			{}
			// Clamp the scroll value to avoid mismatched positions
			ClampTrayScroll(vw);

			// Compute row rightHeight and vertical positions exactly as in DrawFormatTab
			int rowH = max(20, (vh - iconPad - 2) / 2);
			int y1 = vy + (vh - (2 * rowH + iconPad)) / 2;
			// Determine which row the click occurred in (0 for first, 1 for second)
			int clickedRow = -1;
			if (y >= y1 && y < y1 + rowH) clickedRow = 0;
			else if (y >= y1 + rowH + iconPad && y < y1 + rowH + iconPad + rowH) clickedRow = 1;

			if (clickedRow != -1) {
				// Iterate through all groups to find which group and icon was clicked
				for (size_t gi = 0; gi < g_groups.size(); ++gi) {
					const auto& grp = g_groups[gi];
					int gx = vx + g_trayScrollX + grp.startX;
					// Horizontal divider and left padding inside group
					int contentX = gx + 36;
					int contentW = max(0, grp.width - 40);
					int step = rowH + iconPad;
					int n = (int)grp.items.size();
					int nRow1 = (n + 1) / 2;
					int nRow2 = n - nRow1;

					// Only test row if there are icons in that row
					if ((clickedRow == 0 && nRow1 > 0) || (clickedRow == 1 && nRow2 > 0)) {
						// Compute local x within this group's icon area
						int localX = x - contentX;
						if (localX >= 0) {
							// Determine column and remainder to ensure the click lies within an icon's square
							int col = localX / step;
							int remainder = localX % step;
							// The icon occupies the first rowH pixels of each step; the remainder beyond that is padding
							if (remainder < rowH) {
								// Ensure column is within the available icons for the row
								if ((clickedRow == 0 && col < nRow1) || (clickedRow == 1 && col < nRow2)) {
									int index = (clickedRow == 0) ? col : (nRow1 + col);
									if (index >= 0 && index < n) {
										// start a short-lived flash on this icon
										g_pressedGroup = (int)gi;
										g_pressedIndex = index;
										g_pressedUntil = GetTickCount() + 150;       // ~150ms flash
										InvalidateRect(g_hwnd, NULL, FALSE);
										// We have identified the clicked icon. Prepare the control
										// sequence: control character 0x13 surrounding the key.
										const IconItem& item = grp.items[index];
										std::wstring insertText;
										insertText.reserve(item.key.size() + 2);
										insertText.push_back(0x0013);
										insertText.append(item.key);
										insertText.push_back(0x0013);

										// Show and focus the overlay rich edit control
										if (hOverlayTextWnd) {
											// Ensure the overlay is visible on screen
											ShowWindow(hOverlayTextWnd, SW_SHOW);
											// Bring to topmost (without stealing focus)
											SetWindowPos(hOverlayTextWnd, HWND_TOPMOST, 0, 0, 0, 0,
												SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
										}
										if (hOverlayRichEdit) {
											// Set focus so the caret shows and input will go to this control
											SetFocus(hOverlayRichEdit);
											// Insert the control-sequence text at the caret
											SendMessageW(hOverlayRichEdit, EM_REPLACESEL, (WPARAM)TRUE, (LPARAM)insertText.c_str());
											SendMessage(hOverlayRichEdit, EM_SCROLLCARET, 0, 0);
											PostMessage(hOverlayTextWnd, WM_APP_ENSURE_EDIT_FOCUS, 0, 0);
											SetTimer(hOverlayTextWnd, FOCUS_TIMER_ID, 1, NULL);

										}
										// Once we handle the icon click, exit the loop
										return;
									}
								}
							}
						}
					}
					// Move to next group and continue searching
				}
			}
	}


	// --- Wildcard tray button clicks ---
	{
		auto insideRect = [&](const Gdiplus::Rect& r)->bool {
			return (x >= r.X && x <= r.X + r.Width && y >= r.Y && y <= r.Y + r.Height);
			};
		for (size_t iBtn = 0; iBtn < g_wildBtns.size(); ++iBtn) {
			const auto& wb = g_wildBtns[iBtn];
			if (insideRect(wb.rect)) {
				if (hOverlayRichEdit) {
					// Insert exactly the label text at caret
					SendMessageW(hOverlayRichEdit, EM_REPLACESEL, (WPARAM)TRUE, (LPARAM)wb.label.c_str());
					SendMessage(hOverlayRichEdit, EM_SCROLLCARET, 0, 0);
					PostMessage(hOverlayTextWnd, WM_APP_ENSURE_EDIT_FOCUS, 0, 0);
					SetTimer(hOverlayTextWnd, FOCUS_TIMER_ID, 1, NULL);
				}
				// set flash state for visual feedback
				g_wildPressedIndex = (int)iBtn;
				g_wildPressedUntil = GetTickCount() + 180; // short flash
				InvalidateRect(g_hwnd, NULL, FALSE);
				return;
			}
		}
	}
}

void FormatTab_Tick() {
	if (textBoxFocused) {
		DWORD now = GetTickCount();
		if (now - lastCaretToggle >= 500) {
			showCaret = !showCaret;
			lastCaretToggle = now;
			InvalidateRect(g_hwnd, NULL, FALSE);
		}
	}
}

void CreateFormatTabEditBox(HWND parent) {
	if (!hEditBox) {
		int margin = 20;
		int top = 70;
		int leftBoxWidth = 340;
		int rightBoxX = margin + leftBoxWidth + margin;
		int rightBoxWidth = 800 - rightBoxX - margin;
		int canvasWidth = rightBoxWidth - 140;

		hEditBox = CreateWindowEx(
			0, L"EDIT", L"",
			WS_CHILD | WS_BORDER | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
			rightBoxX + 10, top + 10, canvasWidth, 280,
			parent, NULL, GetModuleHandle(NULL), NULL
		);

		// Keep legacy EDIT out of hit-test path per overlay design
		ShowWindow(hEditBox, SW_HIDE);
		EnableWindow(hEditBox, FALSE);

		// Enable dark mode visual treatment + themed dark scrollbars when available
		TryEnableImmersiveDarkMode(hEditBox);
		SetWindowTheme(hEditBox, L"DarkMode_Explorer", nullptr);
		// Consolas 12pt for the plain EDIT so both editors match
		HDC hdcScreen = GetDC(NULL);
		int dpiY = GetDeviceCaps(hdcScreen, LOGPIXELSY);
		ReleaseDC(NULL, hdcScreen);
		int lfHeight = -MulDiv(12, dpiY, 72); // 12pt in logical units

		static HFONT hConsolas12 = CreateFontW(
			lfHeight, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
			DEFAULT_CHARSET, OUT_OUTLINE_PRECIS, CLIP_DEFAULT_PRECIS,
			CLEARTYPE_QUALITY, VARIABLE_PITCH, L"Consolas");

		SendMessage(hEditBox, WM_SETFONT, (WPARAM)hConsolas12, TRUE);

	}
}


void FormatTab_HandleFocus(UINT uMsg, WPARAM wParam, LPARAM lParam) {
	if (!hEditBox) return;
	// Do not redirect focus to the hidden edit box when we are on other tabs
	if (!IsWindowVisible(hEditBox)) return;
	if (uMsg == WM_SETFOCUS) {
		SetFocus(hEditBox);
	}
	else if (uMsg == WM_KILLFOCUS) {
		ShowCaret(hEditBox);
	}
}


// External overlay textbox window
static HWND hOverlayTextWnd = nullptr;
// Global handle to the RichEdit control inside the overlay. This is set when
// the overlay window is created in TextboxOverlayProc. It allows us to
// programmatically focus the control and insert text when an icon is clicked.
static HWND hOverlayRichEdit = nullptr;
extern "C" volatile bool g_sendingNow;  // from Studdy.cpp


void SetTextboxOverlayHotkeyVisible(bool visible) {
	if (!hOverlayTextWnd) return;

	if (visible && currentTab == 1) {
		ShowWindow(hOverlayTextWnd, SW_SHOW);
	}
	else {
		ShowWindow(hOverlayTextWnd, SW_HIDE);
	}
}

LRESULT CALLBACK TextboxOverlayProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	switch (msg) {
	case WM_COMMAND:
		// Notification from RichEdit child (requires control ID)
		if (HIWORD(wParam) == EN_KILLFOCUS && LOWORD(wParam) == IDC_FORMAT_RICHEDIT) {
			MT_AutoSaveIfEnabled();
			return 0;
		}
		break;

	case WM_NCHITTEST: return HTCLIENT;
	case WM_MOUSEACTIVATE:
		return MA_ACTIVATE;

	case WM_KILLFOCUS:
		// Overlay or its child lost focus -> autosave if enabled
		MT_AutoSaveIfEnabled();
		break;
	case WM_ACTIVATE:
		if (LOWORD(wParam) == WA_INACTIVE) {
			// App deactivated or focus moved to another window
			MT_AutoSaveIfEnabled();
		}
		break;
	case WM_TIMER:
		if (wParam == FOCUS_TIMER_ID) {

			if (g_sendingNow) { KillTimer(hwnd, FOCUS_TIMER_ID); return 0; }

			KillTimer(hwnd, FOCUS_TIMER_ID);
			HWND hEdit = GetWindow(hwnd, GW_CHILD);
			if (hEdit) {
				SetActiveWindow(hwnd); SetForegroundWindow(hwnd); SetFocus(hEdit);

			}
		}
		return 0;
	case WM_CREATE:
	{
		HWND hEdit = CreateWindowEx(
			0,
			L"RICHEDIT50W",
			L"",
			// add scroll bars; keep multiline + return
			WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL | WS_HSCROLL |
			ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
			0, 0, 100, 100,
			hwnd,
			nullptr,
			GetModuleHandle(nullptr),
			nullptr
		);
		// Tie global handle and set event mask for notifications we rely on
		hOverlayRichEdit = hEdit;
		{
			DWORD mask = (DWORD)SendMessage(hEdit, EM_GETEVENTMASK, 0, 0);
			mask |= ENM_KEYEVENTS | ENM_MOUSEEVENTS | ENM_SELCHANGE;
			SendMessage(hEdit, EM_SETEVENTMASK, 0, mask);
		}

		// Subclass for Static overwrite mode
		static WNDPROC s_RichOrigProc = nullptr;
		if (!s_RichOrigProc) {
			s_RichOrigProc = (WNDPROC)SetWindowLongPtr(hEdit, GWLP_WNDPROC, (LONG_PTR)+[](HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)->LRESULT {
				// helpers
				auto next_char_len = [](HWND h)->int {
					CHARRANGE cr{}; SendMessage(h, EM_EXGETSEL, 0, (LPARAM)&cr);
					TEXTRANGEW tr{}; wchar_t buf[3] = { 0 };
					tr.chrg.cpMin = cr.cpMax; tr.chrg.cpMax = cr.cpMax + 2; tr.lpstrText = buf;
					LRESULT got = SendMessage(h, EM_GETTEXTRANGE, 0, (LPARAM)&tr);
					if (got <= 0) return 0;
					if (buf[0] == L'\r' || buf[0] == L'\n') return 0;
					if (got >= 2 && (buf[0] >= 0xD800 && buf[0] <= 0xDBFF) && (buf[1] >= 0xDC00 && buf[1] <= 0xDFFF)) return 2;
					return 1;
					};
				auto count_overwrite_len = [](HWND h, size_t L)->int {
					CHARRANGE cr{}; SendMessage(h, EM_EXGETSEL, 0, (LPARAM)&cr);
					size_t want = (L * 2 + 4);
					std::wstring tmp; tmp.resize(want);
					TEXTRANGEW tr{}; tr.chrg.cpMin = cr.cpMax; tr.chrg.cpMax = cr.cpMax + (LONG)want; tr.lpstrText = (LPWSTR)tmp.data();
					LRESULT got = SendMessage(h, EM_GETTEXTRANGE, 0, (LPARAM)&tr);
					int nOver = 0;
					for (int i = 0; i < got && nOver < (int)L; ) {
						wchar_t c0 = tmp[i];
						if (c0 == L'\r' || c0 == L'\n') break;
						if (i + 1 < got && (c0 >= 0xD800 && c0 <= 0xDBFF) && (tmp[i + 1] >= 0xDC00 && tmp[i + 1] <= 0xDFFF)) { nOver += 2; i += 2; }
						else { nOver += 1; i += 1; }
					}
					return nOver;
					};
				auto overwrite_n = [](HWND h, int n, const wchar_t* text)->void {
					CHARRANGE cr{}; SendMessage(h, EM_EXGETSEL, 0, (LPARAM)&cr);
					CHARRANGE over = cr; over.cpMax = over.cpMin + n;
					SendMessage(h, EM_EXSETSEL, 0, (LPARAM)&over);
#ifdef EM_BEGINUNDOACTION

					SendMessage(h, EM_BEGINUNDOACTION, 0, 0);

#endif
					SendMessage(h, EM_REPLACESEL, TRUE, (LPARAM)text);

#ifdef EM_ENDUNDOACTION

					SendMessage(h, EM_ENDUNDOACTION, 0, 0);

#endif
					};

				if (g_isDisplayMode) return CallWindowProc(s_RichOrigProc, hwnd, msg, wParam, lParam);

				switch (msg) {
				case WM_CHAR:
					if (g_formatStaticEnabled) {
						wchar_t ch = (wchar_t)wParam;
						if (ch >= 0x20 && ch != 0x7F) {
							CHARRANGE cr{}; SendMessage(hwnd, EM_EXGETSEL, 0, (LPARAM)&cr);
							if (cr.cpMin == cr.cpMax) {
								int n = next_char_len(hwnd);
								if (n > 0) {
									wchar_t s[3] = { ch, 0, 0 };
									overwrite_n(hwnd, n, s);
									return 0;
								}
							}
						}
					}
					break;
				case WM_PASTE:
					if (g_formatStaticEnabled) {
						if (IsClipboardFormatAvailable(CF_UNICODETEXT) && OpenClipboard(hwnd)) {
							HANDLE h = GetClipboardData(CF_UNICODETEXT);
							const wchar_t* t = h ? (const wchar_t*)GlobalLock(h) : nullptr;
							if (t) {
								size_t L = wcslen(t);
								int nOver = count_overwrite_len(hwnd, L);
								overwrite_n(hwnd, nOver, t);
								GlobalUnlock(h);
								CloseClipboard();
								return 0;
							}
							if (h) GlobalUnlock(h);
							CloseClipboard();
						}
					}
					break;
				}
				return CallWindowProc(s_RichOrigProc, hwnd, msg, wParam, lParam);
				});
		}


		// Enable dark mode on both overlay window and the RichEdit child.
		TryEnableImmersiveDarkMode(hwnd);
		TryEnableImmersiveDarkMode(hEdit);
		SetWindowTheme(hEdit, L"DarkMode_Explorer", nullptr);
		// disable word wrap so long lines scroll horizontally
		SendMessage(hEdit, EM_SETTARGETDEVICE, (WPARAM)NULL, 1);

		// --- Font & color for overlay RichEdit (roomier & bigger) ---
		SendMessage(hEdit, EM_SETBKGNDCOLOR, 0, RGB(23, 28, 26)); // Dark green background
		SendMessage(hEdit, EM_SETLIMITTEXT, (WPARAM)-1, 0);
		SendMessage(hEdit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELONG(6, 6));
		SendMessage(hEdit, EM_SETOPTIONS, ECO_AUTOWORDSELECTION, ECO_AUTOWORDSELECTION);

		// Apply white text + Century Gothic 12pt Bold as the DEFAULT for Raw on first launch
		CHARFORMAT2 cf = { 0 };
		cf.cbSize = sizeof(CHARFORMAT2);
		cf.dwMask = CFM_COLOR | CFM_FACE | CFM_SIZE | CFM_WEIGHT; // color, face, size, weight
		cf.crTextColor = RGB(255, 255, 255);
		{
			int tw = RE_GetDefaultCharHeightTwips(hEdit); if (tw <= 0) tw = 240; // ~12pt
			cf.yHeight = tw; cf.wWeight = FW_BOLD;
		}
		lstrcpyW(cf.szFaceName, L"Century Gothic");
		SendMessage(hEdit, EM_SETCHARFORMAT, SCF_DEFAULT, (LPARAM)&cf); // default for future insertions

		// place caret at end for immediate typing (keeps your original behavior)
		SendMessage(hEdit, EM_SETSEL, (WPARAM)-1, (LPARAM)-1);


		// Store the handle to the rich edit control globally so that
		// we can programmatically focus it and insert text from the
		// icon tray click handler. Without capturing this handle we
		// would need to walk the window hierarchy every time.
		hOverlayRichEdit = hEdit;
		MT_LoadTabIntoRichEdit(0);

	}
	return 0;
	case WM_SIZE:
	{
		HWND hEdit = GetWindow(hwnd, GW_CHILD);
		if (hEdit) {
			RECT rcClient;
			GetClientRect(hwnd, &rcClient);
			MoveWindow(hEdit, 0, 0, rcClient.right, rcClient.bottom, TRUE);
		}
		return 0;
	}

	case WM_HIDE_TEXTBOX_OVERLAY:
		ShowWindow(hwnd, SW_HIDE);
		return 0;
	case WM_APP_ENSURE_EDIT_FOCUS:
	{
		if (g_sendingNow) { return 0; }
		HWND hEdit = GetWindow(hwnd, GW_CHILD);
		if (hEdit) {
			SetActiveWindow(hwnd);
			SetForegroundWindow(hwnd);
			SetFocus(hEdit);
			SendMessage(hEdit, EM_SCROLLCARET, 0, 0);
		}
		return 0;
	}
	case WM_DESTROY:
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProc(hwnd, msg, wParam, lParam);
}

void BringOverlayTextboxToFront() {
	if (hOverlayTextWnd) {
		SetWindowPos(hOverlayTextWnd, HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
	}
}

void SetTextboxOverlayVisible(bool visible) {
	if (!hOverlayTextWnd) return;

	if (visible) {
		ShowWindow(hOverlayTextWnd, SW_SHOW);
		// Keep underlying legacy edit hidden/disabled
		if (hEditBox) { ShowWindow(hEditBox, SW_HIDE); EnableWindow(hEditBox, FALSE); }
	}
	else {
		PostMessage(hOverlayTextWnd, WM_HIDE_TEXTBOX_OVERLAY, 0, 0);
		// Hide and disable the underlying EDIT control to prevent phantom I-beam/caret on other tabs
		if (hEditBox) { ShowWindow(hEditBox, SW_HIDE); EnableWindow(hEditBox, FALSE); }
	}
}


void UpdateTextboxOverlayPosition(HWND parent) {
	if (!hOverlayTextWnd) return;

	// Anchor to client (0,0) so we are independent of any side panels.
	POINT origin = { 0, 0 };
	ClientToScreen(parent, &origin);

	int x = origin.x + kFormatEditLeft;
	int y = origin.y + kFormatEditTop;

	SetWindowPos(hOverlayTextWnd, nullptr, x, y, kFormatEditWidth, kFormatEditHeight,
		SWP_NOZORDER | SWP_NOSENDCHANGING);
}




void CreateFormatTabEditOverlay(HWND parent) {
	LoadLibraryW(L"Msftedit.dll"); // ensure RICHEDIT50W class is registered
	if (hOverlayTextWnd) return;

	WNDCLASS wc = { 0 };
	wc.lpfnWndProc = TextboxOverlayProc;
	wc.hInstance = GetModuleHandle(nullptr);
	wc.lpszClassName = L"TextboxOverlayClass";
	RegisterClass(&wc);

	int margin = 20;
	int top = 70;
	int leftBoxWidth = 340;
	int rightBoxX = margin + leftBoxWidth + margin;
	int rightBoxWidth = 800 - rightBoxX - margin;
	int canvasWidth = rightBoxWidth - 140;

	POINT parentPos = { 0, 0 };
	ClientToScreen(parent, &parentPos);

	hOverlayTextWnd = CreateWindowEx(
		WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW,
		L"TextboxOverlayClass",
		nullptr,
		WS_POPUP | WS_VISIBLE,
		parentPos.x + kFormatEditLeft,
		parentPos.y + kFormatEditTop,
		kFormatEditWidth,
		kFormatEditHeight,
		nullptr,
		nullptr,
		GetModuleHandle(nullptr),
		nullptr
	);

	SetLayeredWindowAttributes(hOverlayTextWnd, 0, 255, LWA_ALPHA);
	ShowWindow(hOverlayTextWnd, SW_SHOW);
}