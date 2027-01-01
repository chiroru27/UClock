#include "loader/QuickActionWindow.h"
#include "loader/ChargeCalibratorDialog.h"
#include "loader/ResourceIds.h"
#include "loader/ShortcutCaptureDialog.h"
#include "loader/ShortcutExecutor.h"
#include "loader/UpdateChecker.h"
#include "common/ClockFormatter.h"
#include "common/ColorFormat.h"
#include "common/Config.h"
#include "common/IpcProtocol.h"
#include "common/Logger.h"
#include "common/StartupManager.h"

#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <objidl.h>
#include <shellapi.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Gdiplus {
using std::max;
using std::min;
}
#include <gdiplus.h>

namespace uclock::loader {

namespace {

constexpr wchar_t kQuickActionWndClass[] = L"UClock_QuickActionWindow_v6";
constexpr wchar_t kNavSidebarWndClass[] = L"UClock_QuickActionNavSidebar_v1";
constexpr wchar_t kPaneFadeOverlayWndClass[] = L"UClock_QuickActionPaneFade_v1";
constexpr UINT_PTR kSnippetPreviewTimerId = 1;
constexpr UINT kSnippetPreviewTimerMs = 500;
constexpr UINT_PTR kPaletteCopyFeedbackTimerId = 2;
constexpr UINT_PTR kAboutEasterTimerId = 10;
constexpr UINT kAboutEasterHoldMs = 5000;
constexpr double kAboutEasterAnimMs = 300.0;
constexpr UINT kMsgReloadPalette = WM_APP + 20;
constexpr UINT kMsgNavSelectionChanged = WM_APP + 21;
constexpr UINT kMsgPaneFinishTransition = WM_APP + 22;
constexpr UINT kMsgSwitchTab = WM_APP + 23;
constexpr UINT kMsgUpdateCheckDone = WM_APP + 24;
constexpr UINT kMsgDownloadProgress = WM_APP + 25;
constexpr UINT kMsgDownloadDone = WM_APP + 26;
constexpr int kTabCount = 9;
constexpr int kContentCardRadiusPx = 4;
constexpr COLORREF kContentCardBorderColor = RGB(224, 224, 224);

constexpr int kTabClockFormat = 0;
constexpr int kTabGeneral = 1;
constexpr int kTabTimer = 2;
constexpr int kTabSnippet = 3;
constexpr int kTabShortcut = 4;
constexpr int kTabCaffeine = 5;
constexpr int kTabEyedropper = 6;
constexpr int kTabWindowPin = 7;
constexpr int kTabAbout = 8;

// 設定ウィンドウ表示中のみ GDI+ を有効化する RAII ガード
struct ScopedGdiplus {
    ULONG_PTR token = 0;
    bool initialized = false;

    ScopedGdiplus() {
        Gdiplus::GdiplusStartupInput input;
        initialized = (Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok);
    }
    ~ScopedGdiplus() {
        if (initialized) {
            Gdiplus::GdiplusShutdown(token);
        }
    }
    ScopedGdiplus(const ScopedGdiplus&) = delete;
    ScopedGdiplus& operator=(const ScopedGdiplus&) = delete;
};

void AddRoundedRectToPath(
    Gdiplus::GraphicsPath& path,
    float x,
    float y,
    float w,
    float h,
    float radius) {
    const float maxR = std::min(w, h) * 0.5f;
    const float r = std::clamp(radius, 0.0f, maxR);
    if (r <= 0.0f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    const float d = r * 2.0f;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

// 右ペインの角丸カード（背景塗り＋1px アンチエイリアス枠線）を描画する
void DrawRoundedCard(
    HDC hdc,
    const RECT& rc,
    COLORREF fillColor,
    COLORREF borderColor,
    int radiusPx,
    bool fillInterior) {
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (!hdc || w <= 2 || h <= 2) {
        return;
    }

    Gdiplus::Graphics g(hdc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

    const float x = static_cast<float>(rc.left) + 0.5f;
    const float y = static_cast<float>(rc.top) + 0.5f;
    const float fw = static_cast<float>(w) - 1.0f;
    const float fh = static_cast<float>(h) - 1.0f;
    const float r = static_cast<float>(std::max(0, radiusPx));

    Gdiplus::GraphicsPath path;
    AddRoundedRectToPath(path, x, y, fw, fh, r);

    if (fillInterior) {
        Gdiplus::SolidBrush fillBrush(Gdiplus::Color(
            255, GetRValue(fillColor), GetGValue(fillColor), GetBValue(fillColor)));
        g.FillPath(&fillBrush, &path);
    }

    Gdiplus::Pen borderPen(
        Gdiplus::Color(255, GetRValue(borderColor), GetGValue(borderColor), GetBValue(borderColor)),
        1.0f);
    g.DrawPath(&borderPen, &path);
}

// マイクロ秒精度で現在の経過ミリ秒を取得する（周波数は初回のみ取得して再利用）
double NowMs() {
    static const double kFreqInvMs = []() {
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            return 1000.0 / static_cast<double>(freq.QuadPart);
        }
        return 0.0;
    }();
    LARGE_INTEGER now{};
    if (kFreqInvMs > 0.0 && QueryPerformanceCounter(&now)) {
        return static_cast<double>(now.QuadPart) * kFreqInvMs;
    }
    return static_cast<double>(GetTickCount64());
}

// コントロール ID
constexpr int kIdNavList = 3000;

struct NavItem {
    const wchar_t* glyph;
    const wchar_t* label;
};

constexpr NavItem kNavItems[kTabCount] = {
    { L"\uE823", L"時計の書式" },
    { L"\uE713", L"全般" },
    { L"\uE916", L"タイマー" },
    { L"\uE8C8", L"定型テキスト" },
    { L"\uE945", L"ショートカット" },
    { L"\uEC32", L"カフェイン" },
    { L"\uEF3C", L"スポイト" },
    { L"\uE718", L"ピン留め" },
    { L"\uE946", L"UClock について" },
};

// タブ 0: 時計の書式
constexpr int kIdClockPreviewText = 2901;
constexpr int kIdClockPresetCombo = 2902;
constexpr int kIdClockPatternEdit = 2903;
constexpr int kIdClockLocaleCombo = 2904;
constexpr int kIdClockIntervalEdit = 2905;
constexpr int kIdFontFamilyCombo = 2906;
constexpr int kIdClockFontSizeEdit = 2907;
constexpr int kIdClockLineHeightEdit = 2908;
constexpr int kIdClockFontWeightCombo = 2909;
constexpr int kIdClockMarginLeftEdit = 2910;
constexpr int kIdClockMarginTopEdit = 2911;
constexpr int kIdClockMarginRightEdit = 2912;
constexpr int kIdClockMarginBottomEdit = 2913;
constexpr int kIdClockRelaxClipCheck = 2914;
constexpr int kIdClockStartupCheck = 2915;
constexpr int kIdClockReserveBadgeSpaceCheck = 2916;

// タブ 7: ピン留め
constexpr int kIdMenuShowWindowPinCheck = 3560;
constexpr int kIdWindowPinUnpinAllBtn = 3561;
constexpr int kIdWindowPinAllowMultipleCheck = 3562;

// タブ 8: UClock について
constexpr int kIdAboutIconBox = 3580;
constexpr int kIdAboutTitleLabel = 3581;
constexpr int kIdAboutCheckUpdateBtn = 3582;
constexpr int kIdAboutDownloadBtn = 3583;
constexpr int kIdAboutOpenReleaseBtn = 3584;
constexpr int kIdAboutStatusText = 3585;
constexpr int kIdAboutOpenGitHubBtn = 3586;
constexpr int kIdAboutOpenIniBtn = 3587;
constexpr int kIdAboutVersionLabel = 3588;
constexpr int kIdAboutDescLabel = 3589;

struct ClockPresetItem {
    const wchar_t* label;
    const wchar_t* pattern;
    const wchar_t* locale;
};

constexpr ClockPresetItem kClockPresets[] = {
    { L"（プリセットを選択して反映）", L"", L"" },
    { L"標準 2行・秒付き  (2026/12/07(月) / 19:57:14)", L"yyyy/mm/dd(ddd)\\nHH:nn:ss", L"ja" },
    { L"コンパクト 2行・秒付き  (12/07(月) / 19:57:14)", L"mm/dd(ddd)\\nHH:nn:ss", L"ja" },
    { L"標準 2行・秒なし  (2026/12/07(月) / 19:57)", L"yyyy/mm/dd(ddd)\\nHH:nn", L"ja" },
    { L"1行表示・秒付き  (2026/12/07(月) 19:57:14)", L"yyyy/mm/dd(ddd) HH:nn:ss", L"ja" },
    { L"12時間表記  (12/7(月) / 午後 7:57:14)", L"m/d(ddd)\\ntt h:nn:ss", L"ja" },
    { L"英語表記 2行  (Dec 7 (Mon) / 19:57:14)", L"mmm d (ddd)\\nHH:nn:ss", L"en" },
};

constexpr const wchar_t* kClockFontWeights[] = {
    L"Light",
    L"Normal",
    L"Medium",
    L"SemiBold",
    L"Bold",
};

// タブ 0: 全般
constexpr int kIdWheelUpCombo = 3001;
constexpr int kIdWheelDownCombo = 3002;
constexpr int kIdDblClickActionCombo = 3003;
constexpr int kIdAccentModeCombo = 3004;
constexpr int kIdAccentSwatch = 3005;
constexpr int kIdAccentHexLabel = 3007;
constexpr int kIdChargeThresholdEdit = 3008;
constexpr int kIdChargeMeasureBtn = 3009;
constexpr int kIdChargeNotchLabel = 3010;
constexpr int kIdChargePreventRepeatCheck = 3011;
constexpr int kIdDblClickSuppressNotifyCheck = 3012;

// タブ 1: タイマー
constexpr int kIdWheelStepCombo = 3101;
constexpr int kIdPomodoroMinutesEdit = 3102;
constexpr int kIdNotifyCheck = 3103;
constexpr int kIdConfirmCancelCheck = 3104;
constexpr int kIdMenuShowPomodoroCheck = 3105;

// タブ 2: 定型テキスト
constexpr int kIdSnippetLoopCheck = 3201;
constexpr int kIdMenuShowCopyCheck = 3202;
constexpr int kIdSnippetPreview = 3203;
constexpr int kIdSlotIconBase = 3210;   // 3210..3214
constexpr int kIdSlotTextBase = 3220;   // 3220..3224
constexpr int kIdSlotAddBase = 3230;    // 3230..3234
constexpr int kIdSlotRemoveBase = 3240; // 3240..3244

// タブ 3: ショートカット
constexpr int kIdShortcutKeycaps = 3301;
constexpr int kIdShortcutEditBtn = 3302;
constexpr int kIdShortcutPresetCombo = 3303;
constexpr int kIdMenuShowShortcutCheck = 3305;

// タブ 4: カフェイン
constexpr int kIdCaffeineMaxCombo = 3401;
constexpr int kIdMenuShowCaffeineCheck = 3402;

// タブ 5: スポイト（カラーパレット 5 色）
constexpr int kIdPaletteSwatchBase = 3510; // 3510..3514
constexpr int kIdPaletteHexBase = 3520;    // 3520..3524
constexpr int kIdPaletteClearBase = 3530;  // 3530..3534
constexpr int kIdPaletteCopyBase = 3535;   // 3535..3539
constexpr int kIdEyedropperAutoCopyCheck = 3540;
constexpr int kIdMenuShowEyedropperCheck = 3541;
constexpr int kIdPaletteClearAllBtn = 3542;
constexpr int kIdEyedropperLoopCheck = 3543;
constexpr int kIdEyedropperCopyFormatCombo = 3544;
constexpr int kIdEyedropperShowMagnifierCheck = 3545;

// 下部共通
constexpr int kIdResetBtn = 3601;
constexpr int kIdApplyBtn = 3602;
constexpr int kIdCopyrightText = 3603;

struct ActionOption {
    const wchar_t* id;
    const wchar_t* label;
};

constexpr ActionOption kWheelActions[] = {
    { L"None", L"なし" },
    { L"Timer", L"タイマー" },
    { L"Snippet", L"定型テキスト" },
    { L"Shortcut", L"ショートカット" },
    { L"Caffeine", L"カフェイン" },
    { L"Eyedropper", L"スポイト" },
    { L"WindowPin", L"ピン留め" },
};

constexpr ActionOption kDblClickActions[] = {
    { L"None", L"何もしない" },
    { L"OpenSettings", L"時計書式の設定画面を開く" },
    { L"CopySnippet", L"定型テキスト（パターン1）をコピー" },
    { L"StartTimer", L"タイマーを開始" },
    { L"ExecuteShortcut", L"ショートカットを実行" },
    { L"ToggleCaffeine", L"カフェインを切替" },
    { L"StartEyedropper", L"スポイトを開始" },
    { L"StartWindowPin", L"ピン留めを開始" },
};

constexpr ActionOption kAccentModes[] = {
    { L"System", L"Windows のアクセントカラー" },
    { L"Custom", L"カスタムカラー" },
};

struct CaffeineDurationOption {
    int minutes;
    const wchar_t* label;
};

constexpr CaffeineDurationOption kCaffeineDurations[] = {
    { 0,   L"無制限 (∞)" },
    { 30,  L"30分" },
    { 60,  L"1時間" },
    { 120, L"2時間" },
    { 180, L"3時間" },
    { 240, L"4時間" },
    { 300, L"5時間" },
};

struct FluentIconOption {
    const wchar_t* glyph;
    const wchar_t* label;
};

constexpr FluentIconOption kFluentIconPresets[] = {
    { L"\uE823", L"時計" },
    { L"\uE787", L"カレンダー" },
    { L"\uE8C8", L"コピー" },
    { L"\uE715", L"メール" },
    { L"\uE70B", L"メモ" },
    { L"\uE73E", L"チェック" },
    { L"\uE71B", L"リンク" },
    { L"\uE945", L"クイック" },
    { L"\uE718", L"ピン" },
    { L"\uE728", L"スター" },
    { L"\uE8F2", L"クリップ" },
    { L"\uE8D2", L"タグ" },
};

constexpr const wchar_t* kShortcutPresets[] = {
    L"Win+Tab",
    L"Win+D",
    L"Win+Shift+S",
    L"Win+E",
    L"Win+V",
    L"Alt+Tab",
    L"Ctrl+Shift+Esc",
};

constexpr int kWheelSteps[] = { 1, 5, 10 };

std::mutex g_qaWindowMutex;
HWND g_qaActiveHwnd = nullptr;
std::thread g_qaUiThread;

bool CopyUnicodeToClipboard(HWND owner, const std::wstring& text) {
    if (text.empty() || !OpenClipboard(owner)) {
        return false;
    }
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hMem) {
        CloseClipboard();
        return false;
    }
    void* dst = GlobalLock(hMem);
    if (dst) {
        std::memcpy(dst, text.c_str(), bytes);
        GlobalUnlock(hMem);
    }
    if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
        GlobalFree(hMem);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

std::wstring GetControlText(HWND hwnd, int controlId) {
    HWND ctrl = GetDlgItem(hwnd, controlId);
    if (!ctrl) return {};
    const int len = GetWindowTextLengthW(ctrl);
    if (len <= 0) return {};
    std::wstring text(static_cast<size_t>(len) + 1, L'\0');
    const int copied = GetWindowTextW(ctrl, text.data(), len + 1);
    text.resize(static_cast<size_t>((copied > 0) ? copied : 0));
    return text;
}

std::wstring Trim(const std::wstring& s) {
    size_t start = 0;
    while (start < s.size() && std::iswspace(s[start])) ++start;
    size_t end = s.size();
    while (end > start && std::iswspace(s[end - 1])) --end;
    return s.substr(start, end - start);
}

bool ParseIntInRange(const std::wstring& text, int minVal, int maxVal, int& outVal) {
    const std::wstring trimmed = Trim(text);
    if (trimmed.empty()) return false;
    try {
        size_t pos = 0;
        const int v = std::stoi(trimmed, &pos);
        if (pos != trimmed.size() || v < minVal || v > maxVal) {
            return false;
        }
        outVal = v;
        return true;
    } catch (...) {
        return false;
    }
}

std::wstring FormatNotchSummary(int deltaVal) {
    const double notches = static_cast<double>(deltaVal) / 120.0;
    wchar_t buf[64]{};
    swprintf_s(buf, L"（約 %.1f ノッチ相当）", notches);
    return buf;
}

bool TryParseHexToColorRef(const std::wstring& hexText, COLORREF& outCol) {
    std::wstring s = Trim(hexText);
    if (!s.empty() && s.front() == L'#') {
        s.erase(s.begin());
    }
    if (s.size() != 6) return false;
    try {
        size_t pos = 0;
        const unsigned long rgb = std::stoul(s, &pos, 16);
        if (pos != 6) return false;
        outCol = RGB((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);
        return true;
    } catch (...) {
        return false;
    }
}

COLORREF ParseHexToColorRef(const std::wstring& hexText) {
    COLORREF col = RGB(0, 120, 212);
    TryParseHexToColorRef(hexText, col);
    return col;
}

std::wstring ColorRefToHex(COLORREF col) {
    wchar_t buf[16]{};
    swprintf_s(buf, L"#%02X%02X%02X", GetRValue(col), GetGValue(col), GetBValue(col));
    return buf;
}

COLORREF GetWindowsAccentColorRef() {
    DWORD abgr = 0;
    DWORD size = sizeof(abgr);
    if (RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\DWM",
            L"AccentColor",
            RRF_RT_REG_DWORD,
            nullptr,
            &abgr,
            &size) == ERROR_SUCCESS) {
        return RGB(abgr & 0xFF, (abgr >> 8) & 0xFF, (abgr >> 16) & 0xFF);
    }
    return RGB(0, 120, 212);
}

int FindIconPresetIndex(const std::wstring& glyph) {
    for (size_t i = 0; i < std::size(kFluentIconPresets); ++i) {
        if (glyph == kFluentIconPresets[i].glyph) {
            return static_cast<int>(i);
        }
    }
    return 0;
}

std::wstring FormatDoubleForEdit(double value, bool alwaysDecimal) {
    wchar_t buf[64]{};
    swprintf_s(buf, L"%.2f", value);
    std::wstring s(buf);
    while (!s.empty() && s.back() == L'0') {
        s.pop_back();
    }
    if (!s.empty() && s.back() == L'.') {
        if (alwaysDecimal) {
            s.push_back(L'0');
        } else {
            s.pop_back();
        }
    }
    return s.empty() ? L"0" : s;
}

bool ParseDoubleOrFallback(const std::wstring& text, double fallback, double& outValue) {
    const std::wstring trimmed = Trim(text);
    if (trimmed.empty()) {
        outValue = fallback;
        return true;
    }
    try {
        size_t pos = 0;
        const double val = std::stod(trimmed, &pos);
        if (pos != trimmed.size()) {
            return false;
        }
        outValue = val;
        return true;
    } catch (...) {
        return false;
    }
}

bool ParseIntOrFallback(const std::wstring& text, int fallback, int& outValue) {
    const std::wstring trimmed = Trim(text);
    if (trimmed.empty()) {
        outValue = fallback;
        return true;
    }
    try {
        size_t pos = 0;
        const int val = std::stoi(trimmed, &pos);
        if (pos != trimmed.size()) {
            return false;
        }
        outValue = val;
        return true;
    } catch (...) {
        return false;
    }
}

int ParseWeightToGdi(const std::wstring& name) {
    if (_wcsicmp(name.c_str(), L"Bold") == 0) return FW_BOLD;
    if (_wcsicmp(name.c_str(), L"SemiBold") == 0) return FW_SEMIBOLD;
    if (_wcsicmp(name.c_str(), L"Medium") == 0) return FW_MEDIUM;
    if (_wcsicmp(name.c_str(), L"Light") == 0) return FW_LIGHT;
    return FW_NORMAL;
}

std::wstring ToLowerStr(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return s;
}

struct FontEntry {
    std::wstring name;   // 空文字列は「標準フォントを維持」を表す
    bool isSymbol = false;
};

struct FontEnumContext {
    std::vector<FontEntry> entries;
    std::unordered_set<std::wstring> seenLower;
};

int CALLBACK EnumFontFamiliesProc(
    const LOGFONTW* lpelfe,
    const TEXTMETRICW* /*lpntme*/,
    DWORD /*fontType*/,
    LPARAM lParam) {
    auto* ctx = reinterpret_cast<FontEnumContext*>(lParam);
    if (!ctx || !lpelfe) return 1;

    const std::wstring name(lpelfe->lfFaceName);
    if (name.empty() || name[0] == L'@') {
        return 1;
    }

    const std::wstring lower = ToLowerStr(name);
    if (ctx->seenLower.insert(lower).second) {
        FontEntry entry;
        entry.name = name;
        entry.isSymbol = (lpelfe->lfCharSet == SYMBOL_CHARSET);
        ctx->entries.push_back(std::move(entry));
    }
    return 1;
}

std::vector<FontEntry> CollectInstalledFonts(HWND hwnd) {
    FontEnumContext ctx;
    HDC hdc = GetDC(hwnd);
    if (hdc) {
        LOGFONTW lf{};
        lf.lfCharSet = DEFAULT_CHARSET;
        EnumFontFamiliesExW(hdc, &lf, EnumFontFamiliesProc, reinterpret_cast<LPARAM>(&ctx), 0);
        ReleaseDC(hwnd, hdc);
    }

    std::sort(ctx.entries.begin(), ctx.entries.end(), [](const FontEntry& a, const FontEntry& b) {
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });

    ctx.entries.insert(ctx.entries.begin(), FontEntry{ L"", false });
    return ctx.entries;
}

HWND CreateChild(
    HWND parent,
    HINSTANCE hInst,
    const wchar_t* cls,
    const wchar_t* text,
    DWORD style,
    DWORD exStyle,
    int x,
    int y,
    int w,
    int h,
    int id,
    HFONT font) {
    HWND ctrl = CreateWindowExW(
        exStyle,
        cls,
        text,
        WS_CHILD | WS_VISIBLE | style,
        x, y, w, h,
        parent,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        hInst,
        nullptr);
    if (ctrl && font) {
        SendMessageW(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
    }
    return ctrl;
}

// ==============================================================================
// 左サイドバー＋右ペイン クイックアクション設定ウィンドウ本体
// ==============================================================================
struct NavSidebarState {
    int selectedIdx = 0;
    int hoverIdx = -1;
    bool trackingMouse = false;
    bool animating = false;
    bool indicatorInitialized = false;
    double curTop = 0.0;
    double curBottom = 0.0;
    double startTop = 0.0;
    double startBottom = 0.0;
    double targetTop = 0.0;
    double targetBottom = 0.0;
    double animStartMs = 0.0;
    double animDurationMs = 360.0;
    bool easterTriggered = false;
    bool easterAnimating = false;
    double easterAnimStartMs = 0.0;
    double easterStartProgress = 0.0;
    double easterTargetProgress = 0.0;
    double easterProgress = 0.0;
    HBITMAP backBmp = nullptr;
    int backW = 0;
    int backH = 0;
};

struct QuickActionState {
    HINSTANCE hInstance = nullptr;
    std::wstring iniPath;
    std::function<void()> onConfigSaved;
    UClockConfig baseConfig;

    UINT dpi = 96;
    HFONT uiFont = nullptr;
    HFONT helpFont = nullptr;
    bool ownsUiFonts = false;
    HFONT fluentIconFont = nullptr;
    HBRUSH previewBgBrush = nullptr;
    COLORREF tabPageBgColor = RGB(250, 250, 250);
    HBRUSH tabPageBgBrush = nullptr;
    RECT contentPaneRect{};
    HWND paneFadeHwnd = nullptr;
    HBITMAP paneSnapBmp = nullptr;
    int paneSnapW = 0;
    int paneSnapH = 0;
    HBITMAP paneBackBmp = nullptr;
    int paneBackW = 0;
    int paneBackH = 0;
    BYTE paneFadeAlpha = 0;
    int paneSlideOffsetY = 0;
    bool paneFading = false;
    double paneFadeStartMs = 0.0;
    NavSidebarState nav;

    bool IsAnimating() const {
        return nav.animating || nav.easterAnimating || paneFading;
    }

    int activeTab = 0;
    std::array<std::vector<HWND>, kTabCount> tabControls;

    // 定型テキストタブ内のレイアウト基準座標
    int snippetRowsTopY = 0;
    int snippetRowStepY = 0;
    int snippetPreviewX = 0;
    int snippetPreviewW = 0;
    int snippetTabBottomY = 0;

    std::vector<SnippetSlot> slots;
    int activePreviewSlotIndex = 0;
    std::wstring previewText;

    // 絵の具パレット 5 スロット状態
    std::array<std::wstring, kColorPaletteSlots> paletteHex{};
    int copiedPaletteFeedbackIdx = -1;

    // ショートカットタブ状態（手入力なし・キートップ＋専用入力ダイアログ）
    std::wstring shortcutKeys = L"Win+Tab";
    HFONT shortcutKeycapFont = nullptr;
    bool shortcutEditHover = false;

    // アクセントカラー状態
    COLORREF cachedSystemAccent = RGB(0, 120, 212);
    COLORREF customAccentColor = RGB(0, 120, 212);
    COLORREF customPalette[16] = {
        RGB(0, 120, 212), RGB(0, 153, 188), RGB(0, 178, 148), RGB(16, 124, 16),
        RGB(255, 185, 0), RGB(247, 99, 12), RGB(232, 17, 35), RGB(227, 0, 140),
        RGB(136, 23, 152), RGB(116, 77, 169), RGB(76, 74, 72), RGB(105, 121, 126),
        RGB(96, 205, 255), RGB(108, 203, 95), RGB(252, 225, 0), RGB(255, 153, 164),
    };

    // 時計の書式タブ状態
    HFONT clockPreviewFont = nullptr;
    std::wstring clockPreviewText;
    std::vector<FontEntry> fontEntries;
    std::unordered_map<std::wstring, HFONT> comboFontCache;

    // UClock についてタブ・アップデート確認状態
    HFONT aboutTitleFont = nullptr;
    HFONT aboutLinkFont = nullptr;
    HICON aboutBigIcon = nullptr;
    UpdateCheckResult latestUpdateResult;
    std::atomic<bool> updateTaskRunning{ false };
    UpdateCancelContext updateCancelCtx;
    std::mutex updateMutex;
    std::thread updateWorkerThread;
    std::wstring downloadProgressText;
    std::wstring downloadDestPath;
    std::wstring downloadErrorText;
    bool downloadSucceeded = false;

    bool suppressChangeEvents = false;

    void StopUpdateWorker() {
        updateCancelCtx.Cancel();
        if (updateWorkerThread.joinable()) {
            updateWorkerThread.join();
        }
        updateTaskRunning.store(false);
    }

    int Scale(int px) const {
        return MulDiv(px, static_cast<int>(dpi) * 115, 96 * 100);
    }

    bool IsCustomAccentSelected(HWND hwnd) const {
        HWND modeCb = GetDlgItem(hwnd, kIdAccentModeCombo);
        const LRESULT sel = modeCb ? SendMessageW(modeCb, CB_GETCURSEL, 0, 0) : 0;
        return sel == 1;
    }

    COLORREF GetEffectivePreviewAccent(HWND hwnd) const {
        return IsCustomAccentSelected(hwnd) ? customAccentColor : cachedSystemAccent;
    }

    ~QuickActionState() {
        StopUpdateWorker();
        for (auto& kv : comboFontCache) {
            if (kv.second) DeleteObject(kv.second);
        }
        comboFontCache.clear();
        if (clockPreviewFont) DeleteObject(clockPreviewFont);
        if (shortcutKeycapFont) DeleteObject(shortcutKeycapFont);
        if (aboutTitleFont) DeleteObject(aboutTitleFont);
        if (aboutLinkFont) DeleteObject(aboutLinkFont);
        if (aboutBigIcon) DestroyIcon(aboutBigIcon);
        if (ownsUiFonts) {
            if (uiFont) DeleteObject(uiFont);
            if (helpFont) DeleteObject(helpFont);
        }
        if (fluentIconFont) DeleteObject(fluentIconFont);
        if (previewBgBrush) DeleteObject(previewBgBrush);
        if (tabPageBgBrush) DeleteObject(tabPageBgBrush);
        if (paneSnapBmp) DeleteObject(paneSnapBmp);
        if (paneBackBmp) DeleteObject(paneBackBmp);
        if (nav.backBmp) DeleteObject(nav.backBmp);
    }
};

// 左サイドバー各項目の Y 座標（0-1 間に区切り線、UClock については下端へ下揃え配置）
int GetNavItemTopY(const QuickActionState& state, int idx) {
    const int itemH = state.Scale(36);
    const int sepH = state.Scale(11);
    if (idx == kTabAbout) {
        const int navH = state.contentPaneRect.bottom - state.contentPaneRect.top;
        const int fallbackY = idx * itemH + sepH * 2;
        return (navH > itemH) ? std::max(fallbackY, navH - itemH) : fallbackY;
    }
    int y = idx * itemH;
    if (idx >= kTabGeneral) y += sepH;
    return y;
}

int HitTestNavItem(const QuickActionState& state, int ptY) {
    const int itemH = state.Scale(36);
    for (int i = 0; i < kTabCount; ++i) {
        const int top = GetNavItemTopY(state, i);
        if (ptY >= top && ptY < top + itemH) {
            return i;
        }
    }
    return -1;
}

COLORREF LerpColor(COLORREF a, COLORREF b, double t) {
    const double k = std::clamp(t, 0.0, 1.0);
    const int r = static_cast<int>(std::round(static_cast<double>(GetRValue(a)) + (static_cast<double>(GetRValue(b)) - static_cast<double>(GetRValue(a))) * k));
    const int g = static_cast<int>(std::round(static_cast<double>(GetGValue(a)) + (static_cast<double>(GetGValue(b)) - static_cast<double>(GetGValue(a))) * k));
    const int bl = static_cast<int>(std::round(static_cast<double>(GetBValue(a)) + (static_cast<double>(GetBValue(b)) - static_cast<double>(GetBValue(a))) * k));
    return RGB(std::clamp(r, 0, 255), std::clamp(g, 0, 255), std::clamp(bl, 0, 255));
}

void ResetAboutEasterEgg(HWND navHwnd, QuickActionState& state, bool animateOut = false) {
    if (navHwnd) {
        KillTimer(navHwnd, kAboutEasterTimerId);
    }
    state.nav.easterTriggered = false;
    if (animateOut && state.nav.easterProgress > 0.001) {
        // ホバー解除時は現在位置から 0.0 へ向かって滑らかに逆アニメーションで戻す
        state.nav.easterStartProgress = state.nav.easterProgress;
        state.nav.easterTargetProgress = 0.0;
        state.nav.easterAnimStartMs = NowMs();
        state.nav.easterAnimating = true;
    } else {
        state.nav.easterAnimating = false;
        state.nav.easterStartProgress = 0.0;
        state.nav.easterTargetProgress = 0.0;
        state.nav.easterProgress = 0.0;
    }
}

void NavSidebarSetSelection(HWND navHwnd, QuickActionState& state, int newIdx, bool animate) {
    newIdx = std::clamp(newIdx, 0, kTabCount - 1);
    const int itemH = state.Scale(36);
    const int barInset = state.Scale(10);
    const int itemTop = GetNavItemTopY(state, newIdx);
    const double newTop = static_cast<double>(itemTop + barInset);
    const double newBottom = static_cast<double>(itemTop + itemH - barInset);

    if (newIdx != kTabAbout) {
        ResetAboutEasterEgg(navHwnd, state);
    } else if (navHwnd && state.nav.hoverIdx == kTabAbout && !state.nav.easterTriggered) {
        // クリック直後からそのまま 5 秒ホバーされた場合も発動するようタイマーを開始
        SetTimer(navHwnd, kAboutEasterTimerId, kAboutEasterHoldMs, nullptr);
    }

    if (!state.nav.indicatorInitialized || !animate || newIdx == state.nav.selectedIdx) {
        state.nav.selectedIdx = newIdx;
        state.nav.curTop = state.nav.startTop = state.nav.targetTop = newTop;
        state.nav.curBottom = state.nav.startBottom = state.nav.targetBottom = newBottom;
        state.nav.indicatorInitialized = true;
        state.nav.animating = false;
        if (navHwnd) {
            InvalidateRect(navHwnd, nullptr, FALSE);
        }
        return;
    }

    const int stepDist = std::abs(newIdx - state.nav.selectedIdx);
    state.nav.selectedIdx = newIdx;
    state.nav.startTop = state.nav.curTop;
    state.nav.startBottom = state.nav.curBottom;
    state.nav.targetTop = newTop;
    state.nav.targetBottom = newBottom;
    state.nav.animStartMs = NowMs();
    state.nav.animDurationMs = std::clamp(380.0 + std::max(0, stepDist - 1) * 18.0, 380.0, 450.0);
    state.nav.animating = true;
    if (navHwnd) {
        InvalidateRect(navHwnd, nullptr, FALSE);
    }
}

void StepNavSidebarAnimation(HWND navHwnd, QuickActionState& state, double nowMs) {
    bool needsRedraw = false;

    if (state.nav.animating) {
        const double durationMs = std::max(1.0, state.nav.animDurationMs);
        const double elapsed = nowMs - state.nav.animStartMs;
        const double t = std::clamp(elapsed / durationMs, 0.0, 1.0);
        if (t >= 1.0) {
            state.nav.curTop = state.nav.targetTop;
            state.nav.curBottom = state.nav.targetBottom;
            state.nav.animating = false;
        } else {
            constexpr double kHoldMs = 55.0;
            if (elapsed <= kHoldMs) {
                // 動き出し前に一瞬グッと溜める
                state.nav.curTop = state.nav.startTop;
                state.nav.curBottom = state.nav.startBottom;
            } else {
                const double moveDuration = std::max(1.0, durationMs - kHoldMs);
                const double moveT = std::clamp((elapsed - kHoldMs) / moveDuration, 0.0, 1.0);

                // cubic-bezier(0.72, 0.0, 0.15, 1.0): 溜めから滑らかに加速して着地
                auto evalCubicBezier = [](double targetX, double x1, double x2) {
                    double lo = 0.0;
                    double hi = 1.0;
                    double u = targetX;
                    for (int iter = 0; iter < 14; ++iter) {
                        u = 0.5 * (lo + hi);
                        const double inv = 1.0 - u;
                        const double bx = 3.0 * inv * inv * u * x1 + 3.0 * inv * u * u * x2 + u * u * u;
                        if (bx < targetX) {
                            lo = u;
                        } else {
                            hi = u;
                        }
                    }
                    u = 0.5 * (lo + hi);
                    const double inv = 1.0 - u;
                    return 3.0 * inv * u * u + u * u * u;
                };

                constexpr double kPi = 3.14159265358979323846;
                const double progress = evalCubicBezier(moveT, 0.72, 0.15);
                const double startCenter = (state.nav.startTop + state.nav.startBottom) * 0.5;
                const double targetCenter = (state.nav.targetTop + state.nav.targetBottom) * 0.5;
                const double curCenter = startCenter + (targetCenter - startCenter) * progress;
                const double restH = std::max(4.0, state.nav.targetBottom - state.nav.targetTop);
                // 移動距離に応じて伸び率を変化させる（隣接タブ約 1.45 倍〜長距離移動時最大約 1.95 倍）
                const double travel = std::abs(targetCenter - startCenter);
                const double stretch = std::clamp(0.35 + (travel / restH) * 0.04, 0.45, 0.95);
                const double curH = restH * (1.0 + stretch * std::sin(kPi * progress));
                const double halfH = curH * 0.5;
                state.nav.curTop = curCenter - halfH;
                state.nav.curBottom = curCenter + halfH;
            }
        }
        needsRedraw = true;
    }

    if (state.nav.easterAnimating) {
        const double elapsed = nowMs - state.nav.easterAnimStartMs;
        const double t = std::clamp(elapsed / kAboutEasterAnimMs, 0.0, 1.0);
        const double inv = 1.0 - t;
        const double inv2 = inv * inv;
        const double eased = 1.0 - inv2 * inv2;
        state.nav.easterProgress =
            state.nav.easterStartProgress +
            (state.nav.easterTargetProgress - state.nav.easterStartProgress) * eased;
        if (t >= 1.0) {
            state.nav.easterProgress = state.nav.easterTargetProgress;
            state.nav.easterAnimating = false;
        }
        needsRedraw = true;
    }

    if (needsRedraw && navHwnd) {
        InvalidateRect(navHwnd, nullptr, FALSE);
    }
}

LRESULT CALLBACK NavSidebarWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<QuickActionState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        state = reinterpret_cast<QuickActionState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_GETDLGCODE:
        return DLGC_WANTARROWS;

    case WM_MOUSEMOVE:
        if (state) {
            if (!state->nav.trackingMouse) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                TrackMouseEvent(&tme);
                state->nav.trackingMouse = true;
            }
            const int ptY = static_cast<int>(static_cast<short>(HIWORD(lParam)));
            const int clampedHit = HitTestNavItem(*state, ptY);
            if (clampedHit != state->nav.hoverIdx) {
                state->nav.hoverIdx = clampedHit;
                if (state->nav.selectedIdx == kTabAbout && clampedHit == kTabAbout) {
                    if (!state->nav.easterTriggered) {
                        SetTimer(hwnd, kAboutEasterTimerId, kAboutEasterHoldMs, nullptr);
                    }
                } else {
                    ResetAboutEasterEgg(hwnd, *state, state->nav.selectedIdx == kTabAbout);
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;

    case WM_MOUSELEAVE:
        if (state) {
            state->nav.trackingMouse = false;
            const bool hadEaster = state->nav.easterTriggered || state->nav.easterAnimating || state->nav.easterProgress > 0.001;
            ResetAboutEasterEgg(hwnd, *state, state->nav.selectedIdx == kTabAbout);
            if (state->nav.hoverIdx != -1 || hadEaster) {
                state->nav.hoverIdx = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;

    case WM_TIMER:
        if (state && wParam == kAboutEasterTimerId) {
            KillTimer(hwnd, kAboutEasterTimerId);
            if (state->nav.selectedIdx == kTabAbout && state->nav.hoverIdx == kTabAbout) {
                state->nav.easterTriggered = true;
                state->nav.easterStartProgress = state->nav.easterProgress;
                state->nav.easterTargetProgress = 1.0;
                state->nav.easterAnimStartMs = NowMs();
                state->nav.easterAnimating = true;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        break;

    case WM_LBUTTONDOWN:
        if (state) {
            SetFocus(hwnd);
            const int ptY = static_cast<int>(static_cast<short>(HIWORD(lParam)));
            const int hitIdx = HitTestNavItem(*state, ptY);
            if (hitIdx >= 0 && hitIdx < kTabCount && hitIdx != state->nav.selectedIdx) {
                HWND parent = GetParent(hwnd);
                if (parent) {
                    SendMessageW(parent, kMsgNavSelectionChanged, static_cast<WPARAM>(hitIdx), 0);
                }
            }
        }
        return 0;

    case WM_KEYDOWN:
        if (state) {
            int nextIdx = state->nav.selectedIdx;
            if (wParam == VK_UP) {
                nextIdx = std::max(0, state->nav.selectedIdx - 1);
            } else if (wParam == VK_DOWN) {
                nextIdx = std::min(kTabCount - 1, state->nav.selectedIdx + 1);
            } else if (wParam == VK_HOME) {
                nextIdx = 0;
            } else if (wParam == VK_END) {
                nextIdx = kTabCount - 1;
            } else {
                break;
            }
            if (nextIdx != state->nav.selectedIdx) {
                HWND parent = GetParent(hwnd);
                if (parent) {
                    SendMessageW(parent, kMsgNavSelectionChanged, static_cast<WPARAM>(nextIdx), 0);
                }
            }
            return 0;
        }
        break;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        if (state && hdc && w > 0 && h > 0) {
            HDC memDc = CreateCompatibleDC(hdc);
            if (!state->nav.backBmp || state->nav.backW != w || state->nav.backH != h) {
                if (state->nav.backBmp) {
                    DeleteObject(state->nav.backBmp);
                    state->nav.backBmp = nullptr;
                }
                state->nav.backBmp = CreateCompatibleBitmap(hdc, w, h);
                state->nav.backW = w;
                state->nav.backH = h;
            }
            HBITMAP memBmp = state->nav.backBmp;
            if (memDc && memBmp) {
                HGDIOBJ oldBmp = SelectObject(memDc, memBmp);
                FillRect(memDc, &rc, GetSysColorBrush(COLOR_BTNFACE));

                const int itemH = state->Scale(36);
                const int sepH = state->Scale(11);
                HWND parent = GetParent(hwnd);
                const COLORREF accent = parent ? state->GetEffectivePreviewAccent(parent) : RGB(0, 120, 212);
                SetBkMode(memDc, TRANSPARENT);

                // グループ区切り線（時計の書式 / クイックアクション / UClock について）
                auto drawSeparatorAbove = [&](int idx) {
                    const int lineY = GetNavItemTopY(*state, idx) - sepH / 2;
                    RECT sepRc{ state->Scale(10), lineY, w - state->Scale(10), lineY + 1 };
                    HBRUSH sepBr = CreateSolidBrush(RGB(218, 218, 218));
                    if (sepBr) {
                        FillRect(memDc, &sepRc, sepBr);
                        DeleteObject(sepBr);
                    }
                };
                drawSeparatorAbove(kTabGeneral);
                drawSeparatorAbove(kTabAbout);

                const bool aboutSelected = (state->nav.selectedIdx == kTabAbout);
                const double easterP = aboutSelected ? std::clamp(state->nav.easterProgress, 0.0, 1.0) : 0.0;
                constexpr COLORREF kUClockHandBlue = RGB(37, 133, 255);    // #2585FF（短針側メインブルー）
                constexpr COLORREF kUClockHandCyan = RGB(14, 199, 241);    // #0EC7F1（長針側シアン）
                constexpr COLORREF kUClockBarGoldTop = RGB(255, 208, 38);  // #FFD026（イースターバー上側イエロー）
                constexpr COLORREF kUClockEmojiGold = RGB(235, 170, 0);    // #EBAA00（明るく映える山吹ゴールド）

                for (int i = 0; i < kTabCount; ++i) {
                    const bool selected = (i == state->nav.selectedIdx);
                    const bool hovered = (!selected && i == state->nav.hoverIdx);
                    const bool isAboutEaster = (i == kTabAbout && selected && easterP > 0.001);
                    const int itemTop = GetNavItemTopY(*state, i);
                    RECT pillRc{
                        state->Scale(2),
                        itemTop + state->Scale(2),
                        w - state->Scale(2),
                        itemTop + itemH - state->Scale(2)
                    };

                    const COLORREF pillBg = selected ? RGB(226, 226, 226) : RGB(233, 233, 233);
                    if (selected || hovered) {
                        HBRUSH bgBr = CreateSolidBrush(pillBg);
                        HGDIOBJ oldPen = SelectObject(memDc, GetStockObject(NULL_PEN));
                        HGDIOBJ oldBr = SelectObject(memDc, bgBr);
                        RoundRect(
                            memDc,
                            pillRc.left, pillRc.top, pillRc.right, pillRc.bottom,
                            state->Scale(kContentCardRadiusPx * 2),
                            state->Scale(kContentCardRadiusPx * 2));
                        SelectObject(memDc, oldBr);
                        SelectObject(memDc, oldPen);
                        DeleteObject(bgBr);
                    }

                    const auto& navItem = kNavItems[i];
                    RECT iconRc{
                        pillRc.left + state->Scale(12),
                        pillRc.top,
                        pillRc.left + state->Scale(32),
                        pillRc.bottom
                    };
                    HGDIOBJ oldIconF = SelectObject(
                        memDc,
                        state->fluentIconFont ? state->fluentIconFont : state->uiFont);
                    if (isAboutEaster) {
                        // 5 秒ホバーで Emoji4 (\uF353) が下からふわっとフェードイン（解除時は逆再生）
                        const int iw = iconRc.right - iconRc.left;
                        const int ih = iconRc.bottom - iconRc.top;
                        if (easterP < 0.65) {
                            const double fadeOut = std::clamp(easterP / 0.65, 0.0, 1.0);
                            SetTextColor(memDc, LerpColor(kUClockHandBlue, pillBg, fadeOut));
                            DrawTextW(memDc, navItem.glyph, -1, &iconRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                        }
                        if (iw > 0 && ih > 0) {
                            HDC iconDc = CreateCompatibleDC(memDc);
                            HBITMAP iconBmp = CreateCompatibleBitmap(hdc, iw, ih);
                            if (iconDc && iconBmp) {
                                HGDIOBJ oldIBmp = SelectObject(iconDc, iconBmp);
                                RECT localIRc{ 0, 0, iw, ih };
                                HBRUSH pBr = CreateSolidBrush(pillBg);
                                FillRect(iconDc, &localIRc, pBr);
                                DeleteObject(pBr);
                                HGDIOBJ oldIF = SelectObject(iconDc, state->fluentIconFont ? state->fluentIconFont : state->uiFont);
                                SetBkMode(iconDc, TRANSPARENT);
                                SetTextColor(iconDc, kUClockEmojiGold);
                                DrawTextW(iconDc, L"\uF353", -1, &localIRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                                SelectObject(iconDc, oldIF);

                                const int dy = static_cast<int>(std::round(static_cast<double>(state->Scale(10)) * (1.0 - easterP)));
                                const int drawH = ih - dy;
                                if (drawH > 0) {
                                    BLENDFUNCTION bf{};
                                    bf.BlendOp = AC_SRC_OVER;
                                    bf.SourceConstantAlpha = static_cast<BYTE>(std::clamp(std::round(255.0 * std::min(1.0, easterP * 1.25)), 0.0, 255.0));
                                    AlphaBlend(memDc, iconRc.left, iconRc.top + dy, iw, drawH, iconDc, 0, 0, iw, drawH, bf);
                                }
                                SelectObject(iconDc, oldIBmp);
                            }
                            if (iconBmp) DeleteObject(iconBmp);
                            if (iconDc) DeleteDC(iconDc);
                        }
                    } else {
                        const COLORREF iconCol = (i == kTabAbout && selected)
                            ? kUClockHandBlue
                            : (selected ? accent : RGB(82, 82, 82));
                        SetTextColor(memDc, iconCol);
                        DrawTextW(memDc, navItem.glyph, -1, &iconRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    }
                    SelectObject(memDc, oldIconF);

                    RECT textRc{
                        iconRc.right + state->Scale(6),
                        pillRc.top,
                        pillRc.right - state->Scale(8),
                        pillRc.bottom
                    };
                    HGDIOBJ oldTextF = SelectObject(memDc, state->uiFont);
                    SetTextColor(memDc, selected ? RGB(20, 20, 20) : RGB(42, 42, 42));
                    DrawTextW(memDc, navItem.label, -1, &textRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(memDc, oldTextF);
                }

                // ぬるっと伸びて追いつくアクセントバー（全項目をまたいで滑らかに描画）
                if (state->nav.indicatorInitialized) {
                    const int barW = std::max(3, state->Scale(3));
                    const int barLeft = state->Scale(4);
                    const int barTop = static_cast<int>(std::round(state->nav.curTop));
                    const int barBottom = std::max(
                        barTop + barW,
                        static_cast<int>(std::round(state->nav.curBottom)));
                    if (aboutSelected) {
                        // UClock について選択時：短針ブルー (#2585FF) -> 長針シアン (#0EC7F1)
                        // イースターエッグ発動時は顔アイコンと揃うゴールド〜山吹色グラデーションへ変化
                        const COLORREF topCol = (easterP > 0.001) ? LerpColor(kUClockHandBlue, kUClockBarGoldTop, easterP) : kUClockHandBlue;
                        const COLORREF botCol = (easterP > 0.001) ? LerpColor(kUClockHandCyan, kUClockEmojiGold, easterP) : kUClockHandCyan;
                        HRGN barRgn = CreateRoundRectRgn(barLeft, barTop, barLeft + barW + 1, barBottom + 1, barW, barW);
                        const int savedClip = SaveDC(memDc);
                        if (barRgn) {
                            SelectClipRgn(memDc, barRgn);
                        }
                        TRIVERTEX verts[2]{};
                        verts[0].x = barLeft;
                        verts[0].y = barTop;
                        verts[0].Red = static_cast<COLOR16>((topCol & 0xFFu) << 8);
                        verts[0].Green = static_cast<COLOR16>(((topCol >> 8) & 0xFFu) << 8);
                        verts[0].Blue = static_cast<COLOR16>(((topCol >> 16) & 0xFFu) << 8);
                        verts[0].Alpha = 0xFF00;
                        verts[1].x = barLeft + barW;
                        verts[1].y = barBottom;
                        verts[1].Red = static_cast<COLOR16>((botCol & 0xFFu) << 8);
                        verts[1].Green = static_cast<COLOR16>(((botCol >> 8) & 0xFFu) << 8);
                        verts[1].Blue = static_cast<COLOR16>(((botCol >> 16) & 0xFFu) << 8);
                        verts[1].Alpha = 0xFF00;
                        GRADIENT_RECT gRect{ 0, 1 };
                        GradientFill(memDc, verts, 2, &gRect, 1, GRADIENT_FILL_RECT_V);
                        RestoreDC(memDc, savedClip);
                        if (barRgn) DeleteObject(barRgn);
                    } else {
                        HPEN barPen = CreatePen(PS_SOLID, 1, accent);
                        HBRUSH barBr = CreateSolidBrush(accent);
                        HGDIOBJ oldPen = SelectObject(memDc, barPen);
                        HGDIOBJ oldBr = SelectObject(memDc, barBr);
                        RoundRect(memDc, barLeft, barTop, barLeft + barW, barBottom, barW, barW);
                        SelectObject(memDc, oldBr);
                        SelectObject(memDc, oldPen);
                        DeleteObject(barBr);
                        DeleteObject(barPen);
                    }
                }

                BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
                SelectObject(memDc, oldBmp);
            }
            if (memDc) DeleteDC(memDc);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_DESTROY:
        KillTimer(hwnd, kAboutEasterTimerId);
        return 0;

    default:
        break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK PaneFadeOverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<QuickActionState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        state = reinterpret_cast<QuickActionState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN: {
        HWND parent = GetParent(hwnd);
        if (parent) {
            SendMessageW(parent, kMsgPaneFinishTransition, 0, 0);
        }
        return 0;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        if (state && hdc && state->tabPageBgBrush && w > 0 && h > 0) {
            HDC memDc = CreateCompatibleDC(hdc);
            if (!state->paneBackBmp || state->paneBackW != w || state->paneBackH != h) {
                if (state->paneBackBmp) {
                    DeleteObject(state->paneBackBmp);
                    state->paneBackBmp = nullptr;
                }
                state->paneBackBmp = CreateCompatibleBitmap(hdc, w, h);
                state->paneBackW = w;
                state->paneBackH = h;
            }
            HBITMAP memBmp = state->paneBackBmp;
            if (memDc && memBmp) {
                HGDIOBJ oldBmp = SelectObject(memDc, memBmp);
                // 角丸カードの内側矩形だけを高速 GDI で合成する（VSync フルレート維持）
                FillRect(memDc, &rc, state->tabPageBgBrush);

                if (state->paneSnapBmp && state->paneFadeAlpha > 0 &&
                    state->paneSnapW == w && state->paneSnapH == h) {
                    const int dy = std::clamp(state->paneSlideOffsetY, 0, h);
                    const int drawH = h - dy;
                    if (drawH > 0) {
                        HDC srcDc = CreateCompatibleDC(hdc);
                        if (srcDc) {
                            HGDIOBJ oldSrc = SelectObject(srcDc, state->paneSnapBmp);
                            BLENDFUNCTION bf{};
                            bf.BlendOp = AC_SRC_OVER;
                            bf.SourceConstantAlpha = state->paneFadeAlpha;
                            AlphaBlend(memDc, 0, dy, w, drawH, srcDc, 0, 0, w, drawH, bf);
                            SelectObject(srcDc, oldSrc);
                            DeleteDC(srcDc);
                        }
                    }
                }

                BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
                SelectObject(memDc, oldBmp);
            }
            if (memDc) DeleteDC(memDc);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    default:
        break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void UpdateAccentUi(HWND hwnd, QuickActionState& state) {
    const bool isCustom = state.IsCustomAccentSelected(hwnd);
    const COLORREF col = state.GetEffectivePreviewAccent(hwnd);
    const std::wstring hex = ColorRefToHex(col) + (isCustom ? L"" : L" (標準)");
    SetWindowTextW(GetDlgItem(hwnd, kIdAccentHexLabel), hex.c_str());

    HWND swatch = GetDlgItem(hwnd, kIdAccentSwatch);
    if (swatch) {
        InvalidateRect(swatch, nullptr, FALSE);
    }
    HWND navList = GetDlgItem(hwnd, kIdNavList);
    if (navList) {
        InvalidateRect(navList, nullptr, FALSE);
    }
}

void UpdatePaletteUi(HWND hwnd, const QuickActionState& state) {
    EyedropperColorFormat copyFmt = EyedropperColorFormat::Hex;
    if (HWND fmtCombo = GetDlgItem(hwnd, kIdEyedropperCopyFormatCombo)) {
        const LRESULT fmtSel = SendMessageW(fmtCombo, CB_GETCURSEL, 0, 0);
        if (fmtSel != CB_ERR) {
            copyFmt = EyedropperColorFormatFromInt(static_cast<int32_t>(fmtSel));
        }
    }
    for (int i = 0; i < kColorPaletteSlots; ++i) {
        const std::wstring& hex = state.paletteHex[static_cast<size_t>(i)];
        const bool hasColor = !hex.empty();
        const std::wstring disp = hasColor ? FormatColorValueFromHex(hex, copyFmt) : L"未登録";
        SetWindowTextW(GetDlgItem(hwnd, kIdPaletteHexBase + i), disp.c_str());
        HWND copyBtn = GetDlgItem(hwnd, kIdPaletteCopyBase + i);
        if (copyBtn) {
            EnableWindow(copyBtn, hasColor ? TRUE : FALSE);
            SetWindowTextW(copyBtn, (hasColor && state.copiedPaletteFeedbackIdx == i) ? L"完了" : L"コピー");
        }
        HWND clearBtn = GetDlgItem(hwnd, kIdPaletteClearBase + i);
        if (clearBtn) {
            EnableWindow(clearBtn, hasColor ? TRUE : FALSE);
        }
        HWND sw = GetDlgItem(hwnd, kIdPaletteSwatchBase + i);
        if (sw) {
            InvalidateRect(sw, nullptr, FALSE);
        }
    }
}

void ReadSlotsFromControls(HWND hwnd, QuickActionState& state) {
    for (size_t i = 0; i < state.slots.size() && i < static_cast<size_t>(kMaxSnippetSlots); ++i) {
        HWND iconCb = GetDlgItem(hwnd, kIdSlotIconBase + static_cast<int>(i));
        if (iconCb) {
            const LRESULT sel = SendMessageW(iconCb, CB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < static_cast<LRESULT>(std::size(kFluentIconPresets))) {
                state.slots[i].icon = kFluentIconPresets[sel].glyph;
            }
        }
        state.slots[i].text = GetControlText(hwnd, kIdSlotTextBase + static_cast<int>(i));
    }
}

void UpdateSnippetPreview(HWND hwnd, QuickActionState& state, bool forceRedraw = false) {
    ReadSlotsFromControls(hwnd, state);

    std::wstring rawText;
    const int slotIdx = std::clamp(
        state.activePreviewSlotIndex,
        0,
        std::max(0, static_cast<int>(state.slots.size()) - 1));
    if (!state.slots.empty()) {
        rawText = state.slots[static_cast<size_t>(slotIdx)].text;
    }
    const std::wstring effective = rawText.empty() ? state.baseConfig.pattern : rawText;
    const std::wstring expanded = ClockFormatter::FormatSnippetNow(effective, state.baseConfig.locale);
    const std::wstring combined = L"パターン" + std::to_wstring(slotIdx + 1) + L" プレビュー:\n" + expanded;

    if (!forceRedraw && state.previewText == combined) {
        return;
    }
    state.previewText = combined;
    HWND previewCtrl = GetDlgItem(hwnd, kIdSnippetPreview);
    if (previewCtrl) {
        InvalidateRect(previewCtrl, nullptr, FALSE);
    }
}

void RefreshSlotRowsUi(HWND hwnd, QuickActionState& state, bool applyVisibility = true) {
    if (state.slots.empty()) {
        state.slots.push_back({ L"\uE823", L"yyyy/mm/dd(ddd) HH:nn:ss" });
    }
    if (static_cast<int>(state.slots.size()) > kMaxSnippetSlots) {
        state.slots.resize(static_cast<size_t>(kMaxSnippetSlots));
    }

    const int count = static_cast<int>(state.slots.size());
    const bool isSnippetTab = (state.activeTab == kTabSnippet);
    const bool canAdd = (count < kMaxSnippetSlots);
    const bool canRemove = (count > kMinSnippetSlots);

    state.suppressChangeEvents = true;
    for (int i = 0; i < kMaxSnippetSlots; ++i) {
        const bool rowActive = (i < count);
        const bool visible = isSnippetTab && rowActive;
        HWND iconCb = GetDlgItem(hwnd, kIdSlotIconBase + i);
        HWND textEd = GetDlgItem(hwnd, kIdSlotTextBase + i);
        HWND addBtn = GetDlgItem(hwnd, kIdSlotAddBase + i);
        HWND remBtn = GetDlgItem(hwnd, kIdSlotRemoveBase + i);

        if (applyVisibility) {
            const int showCmd = visible ? SW_SHOW : SW_HIDE;
            if (iconCb) ShowWindow(iconCb, showCmd);
            if (textEd) ShowWindow(textEd, showCmd);
            if (addBtn) {
                ShowWindow(addBtn, showCmd);
                EnableWindow(addBtn, visible && canAdd);
            }
            if (remBtn) {
                ShowWindow(remBtn, showCmd);
                EnableWindow(remBtn, visible && canRemove);
            }
        }

        if (rowActive) {
            const auto& slot = state.slots[static_cast<size_t>(i)];
            if (iconCb) {
                const int iconIdx = FindIconPresetIndex(slot.icon);
                SendMessageW(iconCb, CB_SETCURSEL, static_cast<WPARAM>(iconIdx), 0);
            }
            if (textEd) SetWindowTextW(textEd, slot.text.c_str());
        }
    }
    state.suppressChangeEvents = false;

    HWND previewCtrl = GetDlgItem(hwnd, kIdSnippetPreview);
    if (previewCtrl) {
        const int previewY = state.snippetRowsTopY + count * state.snippetRowStepY + state.Scale(6);
        const int availH = std::max(state.Scale(48), state.snippetTabBottomY - previewY);
        const int previewH = std::min(availH, state.Scale(96));
        MoveWindow(previewCtrl, state.snippetPreviewX, previewY, state.snippetPreviewW, previewH, applyVisibility ? TRUE : FALSE);
        if (applyVisibility) {
            ShowWindow(previewCtrl, isSnippetTab ? SW_SHOW : SW_HIDE);
        }
    }

    if (state.activePreviewSlotIndex >= count) {
        state.activePreviewSlotIndex = count - 1;
    }
    UpdateSnippetPreview(hwnd, state, true);
}

void SetActiveTabControlsVisible(HWND hwnd, QuickActionState& state, bool showActive) {
    for (int t = 0; t < kTabCount; ++t) {
        const bool show = showActive && (t == state.activeTab);
        for (HWND ctrl : state.tabControls[static_cast<size_t>(t)]) {
            if (ctrl) {
                ShowWindow(ctrl, show ? SW_SHOW : SW_HIDE);
            }
        }
    }

    if (showActive) {
        RefreshSlotRowsUi(hwnd, state);
    } else {
        for (int i = 0; i < kMaxSnippetSlots; ++i) {
            if (HWND c = GetDlgItem(hwnd, kIdSlotIconBase + i)) ShowWindow(c, SW_HIDE);
            if (HWND c = GetDlgItem(hwnd, kIdSlotTextBase + i)) ShowWindow(c, SW_HIDE);
            if (HWND c = GetDlgItem(hwnd, kIdSlotAddBase + i)) ShowWindow(c, SW_HIDE);
            if (HWND c = GetDlgItem(hwnd, kIdSlotRemoveBase + i)) ShowWindow(c, SW_HIDE);
        }
        if (HWND previewCtrl = GetDlgItem(hwnd, kIdSnippetPreview)) {
            ShowWindow(previewCtrl, SW_HIDE);
        }
    }
}

void UpdateShortcutUi(HWND hwnd, QuickActionState& state) {
    std::wstring norm = ShortcutExecutor::Normalize(state.shortcutKeys);
    if (norm.empty()) {
        norm = L"Win+Tab";
    }
    state.shortcutKeys = norm;

    if (HWND presetCb = GetDlgItem(hwnd, kIdShortcutPresetCombo)) {
        int selIdx = 0; // 0 = （カスタム設定）
        for (size_t i = 0; i < std::size(kShortcutPresets); ++i) {
            if (_wcsicmp(norm.c_str(), kShortcutPresets[i]) == 0) {
                selIdx = static_cast<int>(i) + 1;
                break;
            }
        }
        const bool prevSuppress = state.suppressChangeEvents;
        state.suppressChangeEvents = true;
        SendMessageW(presetCb, CB_SETCURSEL, static_cast<WPARAM>(selIdx), 0);
        state.suppressChangeEvents = prevSuppress;
    }

    if (HWND keycaps = GetDlgItem(hwnd, kIdShortcutKeycaps)) {
        InvalidateRect(keycaps, nullptr, FALSE);
    }
    if (HWND editBtn = GetDlgItem(hwnd, kIdShortcutEditBtn)) {
        InvalidateRect(editBtn, nullptr, FALSE);
    }
}

void FinishRightPaneTransition(HWND hwnd, QuickActionState& state) {
    state.paneFading = false;
    SendMessageW(hwnd, WM_SETREDRAW, FALSE, 0);
    SetActiveTabControlsVisible(hwnd, state, true);
    if (state.activeTab == kTabShortcut) {
        UpdateShortcutUi(hwnd, state);
    } else if (state.activeTab == kTabEyedropper) {
        UpdatePaletteUi(hwnd, state);
    }
    if (state.paneFadeHwnd && IsWindow(state.paneFadeHwnd)) {
        ShowWindow(state.paneFadeHwnd, SW_HIDE);
    }
    SendMessageW(hwnd, WM_SETREDRAW, TRUE, 0);
    RedrawWindow(
        hwnd,
        &state.contentPaneRect,
        nullptr,
        RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

bool CaptureRightPaneSnapshot(HWND hwnd, QuickActionState& state) {
    // 角丸枠線の内側に収まる範囲だけを撮影し、外側の固定カード枠へ影響させない
    const int inset = state.Scale(kContentCardRadiusPx + 1);
    const int paneX = state.contentPaneRect.left + inset;
    const int paneY = state.contentPaneRect.top + inset;
    const int paneW = (state.contentPaneRect.right - state.contentPaneRect.left) - inset * 2;
    const int paneH = (state.contentPaneRect.bottom - state.contentPaneRect.top) - inset * 2;
    if (paneW <= 0 || paneH <= 0 || !state.tabPageBgBrush) {
        return false;
    }

    HDC wndDc = GetDC(hwnd);
    if (!wndDc) {
        return false;
    }

    if (!state.paneSnapBmp || state.paneSnapW != paneW || state.paneSnapH != paneH) {
        if (state.paneSnapBmp) {
            DeleteObject(state.paneSnapBmp);
            state.paneSnapBmp = nullptr;
        }
        state.paneSnapBmp = CreateCompatibleBitmap(wndDc, paneW, paneH);
        state.paneSnapW = paneW;
        state.paneSnapH = paneH;
    }

    bool captured = false;
    if (state.paneSnapBmp) {
        HDC snapDc = CreateCompatibleDC(wndDc);
        if (snapDc) {
            HGDIOBJ oldSnapBmp = SelectObject(snapDc, state.paneSnapBmp);
            RECT fullRc{ 0, 0, paneW, paneH };
            FillRect(snapDc, &fullRc, state.tabPageBgBrush);

            auto renderCtrlOffscreen = [&](HWND ctrl) {
                if (!ctrl || !IsWindow(ctrl)) return;
                RECT cr{};
                if (!GetWindowRect(ctrl, &cr)) return;
                const int cw = cr.right - cr.left;
                const int ch = cr.bottom - cr.top;
                if (cw <= 0 || ch <= 0) return;

                MapWindowPoints(HWND_DESKTOP, hwnd, reinterpret_cast<LPPOINT>(&cr), 2);
                const int localX = cr.left - paneX;
                const int localY = cr.top - paneY;
                const int ctrlId = GetDlgCtrlID(ctrl);

                const bool isOwnerStatic =
                    (ctrlId == kIdClockPreviewText) ||
                    (ctrlId == kIdAccentSwatch) ||
                    (ctrlId == kIdSnippetPreview) ||
                    (ctrlId == kIdShortcutKeycaps) ||
                    (ctrlId == kIdShortcutEditBtn) ||
                    (ctrlId == kIdAboutIconBox) ||
                    (ctrlId >= kIdPaletteSwatchBase && ctrlId < kIdPaletteSwatchBase + kColorPaletteSlots);

                if (isOwnerStatic) {
                    RECT itemRc{ localX, localY, localX + cw, localY + ch };
                    const LONG_PTR exStyle = GetWindowLongPtrW(ctrl, GWL_EXSTYLE);
                    if ((exStyle & WS_EX_STATICEDGE) != 0 && cw > 2 && ch > 2) {
                        DrawEdge(snapDc, &itemRc, BDR_SUNKENOUTER, BF_RECT | BF_FLAT);
                        InflateRect(&itemRc, -1, -1);
                    }
                    DRAWITEMSTRUCT dis{};
                    dis.CtlType = ODT_STATIC;
                    dis.CtlID = static_cast<UINT>(ctrlId);
                    dis.itemAction = ODA_DRAWENTIRE;
                    dis.hwndItem = ctrl;
                    dis.hDC = snapDc;
                    dis.rcItem = itemRc;
                    SendMessageW(hwnd, WM_DRAWITEM, static_cast<WPARAM>(ctrlId), reinterpret_cast<LPARAM>(&dis));
                } else {
                    // 非表示状態だと ComboBox 等の標準コントロールが文字描画をスキップするため、
                    // WM_PRINT の間だけ WS_VISIBLE ビットを立てて本物そのままを描かせる
                    const LONG_PTR origStyle = GetWindowLongPtrW(ctrl, GWL_STYLE);
                    const bool tempVisible = ((origStyle & WS_VISIBLE) == 0);
                    if (tempVisible) {
                        SetWindowLongPtrW(ctrl, GWL_STYLE, origStyle | WS_VISIBLE);
                    }

                    const int saved = SaveDC(snapDc);
                    SetViewportOrgEx(snapDc, localX, localY, nullptr);
                    SendMessageW(
                        ctrl,
                        WM_PRINT,
                        reinterpret_cast<WPARAM>(snapDc),
                        PRF_CLIENT | PRF_NONCLIENT | PRF_CHILDREN | PRF_ERASEBKGND);
                    RestoreDC(snapDc, saved);

                    if (tempVisible) {
                        SetWindowLongPtrW(ctrl, GWL_STYLE, origStyle);
                    }
                }
            };

            const auto& tabCtrls = state.tabControls[static_cast<size_t>(state.activeTab)];
            for (HWND ctrl : tabCtrls) {
                renderCtrlOffscreen(ctrl);
            }
            if (state.activeTab == kTabSnippet) {
                const int count = std::min(kMaxSnippetSlots, static_cast<int>(state.slots.size()));
                for (int i = 0; i < count; ++i) {
                    renderCtrlOffscreen(GetDlgItem(hwnd, kIdSlotIconBase + i));
                    renderCtrlOffscreen(GetDlgItem(hwnd, kIdSlotTextBase + i));
                    renderCtrlOffscreen(GetDlgItem(hwnd, kIdSlotAddBase + i));
                    renderCtrlOffscreen(GetDlgItem(hwnd, kIdSlotRemoveBase + i));
                }
                renderCtrlOffscreen(GetDlgItem(hwnd, kIdSnippetPreview));
            }

            SelectObject(snapDc, oldSnapBmp);
            DeleteDC(snapDc);
            captured = true;
        }
    }

    ReleaseDC(hwnd, wndDc);
    return captured;
}

void SwitchActiveTab(HWND hwnd, QuickActionState& state, int newTab, bool animate = true) {
    const int clamped = std::clamp(newTab, 0, kTabCount - 1);
    const bool tabChanged = (clamped != state.activeTab);

    if (HWND resetBtn = GetDlgItem(hwnd, kIdResetBtn)) {
        // 「UClock について」タブには初期化対象の設定がないため無効化する
        EnableWindow(resetBtn, (clamped != kTabAbout) ? TRUE : FALSE);
    }

    if (animate && tabChanged) {
        state.paneFading = false;
        // 新しいページを表示する前に本物コントロールを隠し、即座に背景色キャンバスを表示する
        SetActiveTabControlsVisible(hwnd, state, false);
        state.paneFadeAlpha = 0;
        state.paneSlideOffsetY = state.Scale(32);
        if (state.paneFadeHwnd && IsWindow(state.paneFadeHwnd)) {
            SetWindowPos(
                state.paneFadeHwnd,
                HWND_TOP,
                0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            InvalidateRect(state.paneFadeHwnd, nullptr, FALSE);
            UpdateWindow(state.paneFadeHwnd);
        }

        state.activeTab = clamped;
        NavSidebarSetSelection(GetDlgItem(hwnd, kIdNavList), state, state.activeTab, true);

        // 非表示のまま最新値へ更新してから裏描画でスナップショットを取得
        if (state.activeTab == kTabSnippet) {
            RefreshSlotRowsUi(hwnd, state, false);
        } else if (state.activeTab == kTabShortcut) {
            UpdateShortcutUi(hwnd, state);
        } else if (state.activeTab == kTabEyedropper) {
            UpdatePaletteUi(hwnd, state);
        }

        if (state.paneFadeHwnd && IsWindow(state.paneFadeHwnd) && CaptureRightPaneSnapshot(hwnd, state)) {
            state.paneFadeStartMs = NowMs();
            state.paneFading = true;
        } else {
            FinishRightPaneTransition(hwnd, state);
        }
        return;
    }

    state.paneFading = false;
    if (state.paneFadeHwnd && IsWindow(state.paneFadeHwnd)) {
        ShowWindow(state.paneFadeHwnd, SW_HIDE);
    }

    state.activeTab = clamped;
    NavSidebarSetSelection(GetDlgItem(hwnd, kIdNavList), state, state.activeTab, false);
    SetActiveTabControlsVisible(hwnd, state, true);
    if (state.activeTab == kTabShortcut) {
        UpdateShortcutUi(hwnd, state);
    } else if (state.activeTab == kTabEyedropper) {
        UpdatePaletteUi(hwnd, state);
    }
    InvalidateRect(hwnd, &state.contentPaneRect, FALSE);
}

void StepRightPaneAnimation(HWND hwnd, QuickActionState& state, double nowMs) {
    if (!state.paneFading) {
        return;
    }

    constexpr double kClearMs = 45.0;
    constexpr double kEnterMs = 300.0;
    const double elapsed = nowMs - state.paneFadeStartMs;
    if (elapsed <= kClearMs) {
        state.paneFadeAlpha = 0;
        state.paneSlideOffsetY = state.Scale(32);
        if (state.paneFadeHwnd && IsWindow(state.paneFadeHwnd)) {
            InvalidateRect(state.paneFadeHwnd, nullptr, FALSE);
        }
    } else if (elapsed < kClearMs + kEnterMs) {
        const double t = std::clamp((elapsed - kClearMs) / kEnterMs, 0.0, 1.0);
        const double alphaT = std::min(1.0, t * 1.4);
        const double invA = 1.0 - alphaT;
        const double alphaEased = 1.0 - invA * invA * invA;

        const double invS = 1.0 - t;
        const double invS2 = invS * invS;
        const double slideEased = 1.0 - invS2 * invS2;

        state.paneFadeAlpha = static_cast<BYTE>(std::clamp(std::round(255.0 * alphaEased), 0.0, 255.0));
        state.paneSlideOffsetY = static_cast<int>(std::round(static_cast<double>(state.Scale(32)) * (1.0 - slideEased)));
        if (state.paneFadeHwnd && IsWindow(state.paneFadeHwnd)) {
            InvalidateRect(state.paneFadeHwnd, nullptr, FALSE);
        }
    } else {
        FinishRightPaneTransition(hwnd, state);
    }
}

void StepAllAnimations(HWND hwnd, QuickActionState& state) {
    const double nowMs = NowMs();
    StepNavSidebarAnimation(GetDlgItem(hwnd, kIdNavList), state, nowMs);
    StepRightPaneAnimation(hwnd, state, nowMs);
    UpdateWindow(hwnd);
}

void UpdateChargeNotchLabel(HWND hwnd) {
    int val = 480;
    if (ParseIntInRange(GetControlText(hwnd, kIdChargeThresholdEdit), 60, 2400, val)) {
        SetWindowTextW(GetDlgItem(hwnd, kIdChargeNotchLabel), FormatNotchSummary(val).c_str());
    } else {
        SetWindowTextW(GetDlgItem(hwnd, kIdChargeNotchLabel), L"（60〜2400 の整数）");
    }
}

void SelectComboByActionId(HWND combo, const ActionOption* options, size_t count, const std::wstring& id, int fallbackIdx) {
    if (!combo) return;
    int sel = fallbackIdx;
    for (size_t i = 0; i < count; ++i) {
        if (_wcsicmp(id.c_str(), options[i].id) == 0) {
            sel = static_cast<int>(i);
            break;
        }
    }
    SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(sel), 0);
}

std::wstring GetSelectedFontFamily(HWND hwnd, const QuickActionState& state) {
    HWND fontCombo = GetDlgItem(hwnd, kIdFontFamilyCombo);
    if (!fontCombo) return {};
    const LRESULT sel = SendMessageW(fontCombo, CB_GETCURSEL, 0, 0);
    if (sel >= 0 && static_cast<size_t>(sel) < state.fontEntries.size()) {
        return state.fontEntries[static_cast<size_t>(sel)].name;
    }
    return {};
}

HFONT GetOrCreateComboItemFont(QuickActionState& state, const std::wstring& fontName) {
    if (fontName.empty()) {
        return state.uiFont;
    }
    auto it = state.comboFontCache.find(fontName);
    if (it != state.comboFontCache.end()) {
        return it->second ? it->second : state.uiFont;
    }

    LOGFONTW lf{};
    lf.lfHeight = -MulDiv(21, static_cast<int>(state.dpi), 144);
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    wcsncpy_s(lf.lfFaceName, fontName.c_str(), _TRUNCATE);

    HFONT created = CreateFontIndirectW(&lf);
    state.comboFontCache.emplace(fontName, created);
    return created ? created : state.uiFont;
}

void RebuildClockPreviewFont(HWND hwnd, QuickActionState& state) {
    if (state.clockPreviewFont) {
        DeleteObject(state.clockPreviewFont);
        state.clockPreviewFont = nullptr;
    }

    const std::wstring fontFamily = Trim(GetSelectedFontFamily(hwnd, state));
    double fontSize = 11.0;
    if (!ParseDoubleOrFallback(GetControlText(hwnd, kIdClockFontSizeEdit), 11.0, fontSize) || fontSize <= 0.0) {
        fontSize = 11.0;
    }
    fontSize = std::clamp(fontSize, 7.0, 28.0);

    std::wstring weightName = L"Normal";
    HWND weightCombo = GetDlgItem(hwnd, kIdClockFontWeightCombo);
    if (weightCombo) {
        const LRESULT sel = SendMessageW(weightCombo, CB_GETCURSEL, 0, 0);
        if (sel >= 0 && sel < static_cast<LRESULT>(std::size(kClockFontWeights))) {
            weightName = kClockFontWeights[sel];
        }
    }

    LOGFONTW lf{};
    // タスクバー実寸プレビューを維持するため、1.15 倍ではなく標準 DPI 基準で生成
    lf.lfHeight = -MulDiv(static_cast<int>(fontSize * 10.0), static_cast<int>(state.dpi), 720);
    lf.lfWeight = ParseWeightToGdi(weightName);
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    const std::wstring face = fontFamily.empty() ? L"Segoe UI Variable Small" : fontFamily;
    wcsncpy_s(lf.lfFaceName, face.c_str(), _TRUNCATE);

    state.clockPreviewFont = CreateFontIndirectW(&lf);
}

void UpdateClockPreviewText(HWND hwnd, QuickActionState& state, bool forceRedraw = false) {
    const std::wstring pattern = GetControlText(hwnd, kIdClockPatternEdit);
    std::wstring locale = L"ja";
    HWND localeCombo = GetDlgItem(hwnd, kIdClockLocaleCombo);
    if (localeCombo && SendMessageW(localeCombo, CB_GETCURSEL, 0, 0) == 1) {
        locale = L"en";
    }

    const std::wstring formatted = ClockFormatter::FormatNow(pattern, locale);
    if (!forceRedraw && state.clockPreviewText == formatted) {
        return;
    }

    state.clockPreviewText = formatted;
    HWND previewCtrl = GetDlgItem(hwnd, kIdClockPreviewText);
    if (previewCtrl) {
        InvalidateRect(previewCtrl, nullptr, FALSE);
    }
}

void PopulateClockTabFromConfig(HWND hwnd, QuickActionState& state, const UClockConfig& cfg) {
    SetWindowTextW(GetDlgItem(hwnd, kIdClockPatternEdit), cfg.pattern.c_str());

    if (HWND localeCombo = GetDlgItem(hwnd, kIdClockLocaleCombo)) {
        const bool isEn = (_wcsicmp(cfg.locale.c_str(), L"en") == 0);
        SendMessageW(localeCombo, CB_SETCURSEL, isEn ? 1 : 0, 0);
    }

    SetWindowTextW(GetDlgItem(hwnd, kIdClockIntervalEdit), std::to_wstring(cfg.updateIntervalMs).c_str());

    if (HWND fontCombo = GetDlgItem(hwnd, kIdFontFamilyCombo)) {
        int selIdx = 0;
        const std::wstring targetFont = Trim(cfg.fontFamily);
        if (!targetFont.empty()) {
            bool found = false;
            for (size_t i = 1; i < state.fontEntries.size(); ++i) {
                if (_wcsicmp(state.fontEntries[i].name.c_str(), targetFont.c_str()) == 0) {
                    selIdx = static_cast<int>(i);
                    found = true;
                    break;
                }
            }
            if (!found) {
                state.fontEntries.push_back(FontEntry{ targetFont, false });
                SendMessageW(fontCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(targetFont.c_str()));
                selIdx = static_cast<int>(state.fontEntries.size() - 1);
            }
        }
        SendMessageW(fontCombo, CB_SETCURSEL, static_cast<WPARAM>(selIdx), 0);
    }

    SetWindowTextW(GetDlgItem(hwnd, kIdClockFontSizeEdit), FormatDoubleForEdit(cfg.fontSize, true).c_str());
    SetWindowTextW(GetDlgItem(hwnd, kIdClockLineHeightEdit), FormatDoubleForEdit(cfg.lineHeight, true).c_str());

    if (HWND weightCombo = GetDlgItem(hwnd, kIdClockFontWeightCombo)) {
        int selIdx = 1; // Normal
        for (size_t i = 0; i < std::size(kClockFontWeights); ++i) {
            if (_wcsicmp(cfg.fontWeight.c_str(), kClockFontWeights[i]) == 0) {
                selIdx = static_cast<int>(i);
                break;
            }
        }
        SendMessageW(weightCombo, CB_SETCURSEL, static_cast<WPARAM>(selIdx), 0);
    }

    SetWindowTextW(GetDlgItem(hwnd, kIdClockMarginLeftEdit), FormatDoubleForEdit(cfg.marginLeft, false).c_str());
    SetWindowTextW(GetDlgItem(hwnd, kIdClockMarginTopEdit), FormatDoubleForEdit(cfg.marginTop, false).c_str());
    SetWindowTextW(GetDlgItem(hwnd, kIdClockMarginRightEdit), FormatDoubleForEdit(cfg.marginRight, false).c_str());
    SetWindowTextW(GetDlgItem(hwnd, kIdClockMarginBottomEdit), FormatDoubleForEdit(cfg.marginBottom, false).c_str());

    SendMessageW(
        GetDlgItem(hwnd, kIdClockRelaxClipCheck),
        BM_SETCHECK,
        cfg.relaxParentClip ? BST_CHECKED : BST_UNCHECKED,
        0);
    SendMessageW(
        GetDlgItem(hwnd, kIdClockReserveBadgeSpaceCheck),
        BM_SETCHECK,
        cfg.reserveBadgeSpace ? BST_CHECKED : BST_UNCHECKED,
        0);

    if (HWND presetCombo = GetDlgItem(hwnd, kIdClockPresetCombo)) {
        SendMessageW(presetCombo, CB_SETCURSEL, 0, 0);
    }

    RebuildClockPreviewFont(hwnd, state);
    UpdateClockPreviewText(hwnd, state, true);
}

void PopulateFromConfig(HWND hwnd, QuickActionState& state, const UClockConfig& cfg) {
    state.suppressChangeEvents = true;

    // タブ 0: 時計の書式
    PopulateClockTabFromConfig(hwnd, state, cfg);
    const std::wstring exePath = ConfigManager::GetModuleDirectory(state.hInstance) + L"\\UClock.exe";
    SendMessageW(
        GetDlgItem(hwnd, kIdClockStartupCheck),
        BM_SETCHECK,
        StartupManager::IsEnabled(exePath) ? BST_CHECKED : BST_UNCHECKED,
        0);

    // タブ 1: 全般
    SelectComboByActionId(GetDlgItem(hwnd, kIdWheelUpCombo), kWheelActions, std::size(kWheelActions), cfg.wheelUpAction, 0);
    SelectComboByActionId(GetDlgItem(hwnd, kIdWheelDownCombo), kWheelActions, std::size(kWheelActions), cfg.wheelDownAction, 0);
    SelectComboByActionId(GetDlgItem(hwnd, kIdDblClickActionCombo), kDblClickActions, std::size(kDblClickActions), cfg.doubleClickAction, 1);
    SendMessageW(GetDlgItem(hwnd, kIdDblClickSuppressNotifyCheck), BM_SETCHECK, cfg.doubleClickSuppressNotification ? BST_CHECKED : BST_UNCHECKED, 0);
    SetWindowTextW(GetDlgItem(hwnd, kIdChargeThresholdEdit), std::to_wstring(cfg.chargeThreshold).c_str());
    SendMessageW(GetDlgItem(hwnd, kIdChargePreventRepeatCheck), BM_SETCHECK, cfg.chargePreventRepeat ? BST_CHECKED : BST_UNCHECKED, 0);
    SelectComboByActionId(GetDlgItem(hwnd, kIdAccentModeCombo), kAccentModes, std::size(kAccentModes), cfg.accentColorMode, 0);
    state.customAccentColor = ParseHexToColorRef(cfg.accentColorHex);

    // タブ 2: タイマー
    HWND stepCombo = GetDlgItem(hwnd, kIdWheelStepCombo);
    if (stepCombo) {
        int selIdx = 0;
        for (size_t i = 0; i < std::size(kWheelSteps); ++i) {
            if (kWheelSteps[i] == cfg.wheelStepMinutes) {
                selIdx = static_cast<int>(i);
                break;
            }
        }
        SendMessageW(stepCombo, CB_SETCURSEL, static_cast<WPARAM>(selIdx), 0);
    }
    SetWindowTextW(GetDlgItem(hwnd, kIdPomodoroMinutesEdit), std::to_wstring(cfg.timerMinutes).c_str());
    SendMessageW(GetDlgItem(hwnd, kIdNotifyCheck), BM_SETCHECK, cfg.enableTimerNotification ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(GetDlgItem(hwnd, kIdConfirmCancelCheck), BM_SETCHECK, cfg.confirmTimerCancel ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(GetDlgItem(hwnd, kIdMenuShowPomodoroCheck), BM_SETCHECK, cfg.menuShowTimer ? BST_CHECKED : BST_UNCHECKED, 0);

    // タブ 3: 定型テキスト
    SendMessageW(GetDlgItem(hwnd, kIdSnippetLoopCheck), BM_SETCHECK, cfg.snippetLoop ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(GetDlgItem(hwnd, kIdMenuShowCopyCheck), BM_SETCHECK, cfg.menuShowSnippet ? BST_CHECKED : BST_UNCHECKED, 0);
    state.slots = cfg.snippetSlots;
    if (state.slots.empty()) {
        state.slots.push_back({ L"\uE823", L"yyyy/mm/dd(ddd) HH:nn:ss" });
    }
    state.activePreviewSlotIndex = 0;

    // タブ 4: ショートカット
    state.shortcutKeys = ShortcutExecutor::Normalize(cfg.shortcutKeys);
    if (state.shortcutKeys.empty()) {
        state.shortcutKeys = L"Win+Tab";
    }
    UpdateShortcutUi(hwnd, state);
    SendMessageW(GetDlgItem(hwnd, kIdMenuShowShortcutCheck), BM_SETCHECK, cfg.menuShowShortcut ? BST_CHECKED : BST_UNCHECKED, 0);

    // タブ 5: カフェイン
    HWND cafCombo = GetDlgItem(hwnd, kIdCaffeineMaxCombo);
    if (cafCombo) {
        int selIdx = 0;
        for (size_t i = 0; i < std::size(kCaffeineDurations); ++i) {
            if (kCaffeineDurations[i].minutes == cfg.caffeineMaxMinutes) {
                selIdx = static_cast<int>(i);
                break;
            }
        }
        SendMessageW(cafCombo, CB_SETCURSEL, static_cast<WPARAM>(selIdx), 0);
    }
    SendMessageW(GetDlgItem(hwnd, kIdMenuShowCaffeineCheck), BM_SETCHECK, cfg.menuShowCaffeine ? BST_CHECKED : BST_UNCHECKED, 0);

    // タブ 6: スポイト
    state.paletteHex = cfg.colorPalette;
    if (HWND fmtCombo = GetDlgItem(hwnd, kIdEyedropperCopyFormatCombo)) {
        const int fmtIdx = static_cast<int>(ParseEyedropperColorFormat(cfg.eyedropperCopyFormat));
        SendMessageW(fmtCombo, CB_SETCURSEL, static_cast<WPARAM>(fmtIdx), 0);
    }
    SendMessageW(GetDlgItem(hwnd, kIdEyedropperAutoCopyCheck), BM_SETCHECK, cfg.eyedropperAutoCopy ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(GetDlgItem(hwnd, kIdEyedropperShowMagnifierCheck), BM_SETCHECK, cfg.eyedropperShowMagnifier ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(GetDlgItem(hwnd, kIdEyedropperLoopCheck), BM_SETCHECK, cfg.eyedropperLoop ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(GetDlgItem(hwnd, kIdMenuShowEyedropperCheck), BM_SETCHECK, cfg.menuShowEyedropper ? BST_CHECKED : BST_UNCHECKED, 0);

    // タブ 7: ピン留め
    SendMessageW(GetDlgItem(hwnd, kIdWindowPinAllowMultipleCheck), BM_SETCHECK, cfg.windowPinAllowMultiple ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(GetDlgItem(hwnd, kIdMenuShowWindowPinCheck), BM_SETCHECK, cfg.menuShowWindowPin ? BST_CHECKED : BST_UNCHECKED, 0);

    state.suppressChangeEvents = false;
    UpdateAccentUi(hwnd, state);
    UpdatePaletteUi(hwnd, state);
    UpdateChargeNotchLabel(hwnd);
    SwitchActiveTab(hwnd, state, state.activeTab, false);
}

// 現在選択中のタブの設定項目だけを初期値へ戻す
void ResetActiveTabToDefaults(HWND hwnd, QuickActionState& state) {
    UClockConfig defCfg;
    state.suppressChangeEvents = true;

    switch (state.activeTab) {
    case kTabClockFormat:
        PopulateClockTabFromConfig(hwnd, state, defCfg);
        break;
    case kTabGeneral:
        SelectComboByActionId(GetDlgItem(hwnd, kIdWheelUpCombo), kWheelActions, std::size(kWheelActions), defCfg.wheelUpAction, 0);
        SelectComboByActionId(GetDlgItem(hwnd, kIdWheelDownCombo), kWheelActions, std::size(kWheelActions), defCfg.wheelDownAction, 0);
        SelectComboByActionId(GetDlgItem(hwnd, kIdDblClickActionCombo), kDblClickActions, std::size(kDblClickActions), defCfg.doubleClickAction, 1);
        SendMessageW(GetDlgItem(hwnd, kIdDblClickSuppressNotifyCheck), BM_SETCHECK, defCfg.doubleClickSuppressNotification ? BST_CHECKED : BST_UNCHECKED, 0);
        SetWindowTextW(GetDlgItem(hwnd, kIdChargeThresholdEdit), std::to_wstring(defCfg.chargeThreshold).c_str());
        SendMessageW(GetDlgItem(hwnd, kIdChargePreventRepeatCheck), BM_SETCHECK, defCfg.chargePreventRepeat ? BST_CHECKED : BST_UNCHECKED, 0);
        SelectComboByActionId(GetDlgItem(hwnd, kIdAccentModeCombo), kAccentModes, std::size(kAccentModes), defCfg.accentColorMode, 0);
        state.customAccentColor = ParseHexToColorRef(defCfg.accentColorHex);
        break;
    case kTabTimer:
        if (HWND stepCombo = GetDlgItem(hwnd, kIdWheelStepCombo)) {
            int selIdx = 0;
            for (size_t i = 0; i < std::size(kWheelSteps); ++i) {
                if (kWheelSteps[i] == defCfg.wheelStepMinutes) {
                    selIdx = static_cast<int>(i);
                    break;
                }
            }
            SendMessageW(stepCombo, CB_SETCURSEL, static_cast<WPARAM>(selIdx), 0);
        }
        SetWindowTextW(GetDlgItem(hwnd, kIdPomodoroMinutesEdit), std::to_wstring(defCfg.timerMinutes).c_str());
        SendMessageW(GetDlgItem(hwnd, kIdNotifyCheck), BM_SETCHECK, defCfg.enableTimerNotification ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(GetDlgItem(hwnd, kIdConfirmCancelCheck), BM_SETCHECK, defCfg.confirmTimerCancel ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(GetDlgItem(hwnd, kIdMenuShowPomodoroCheck), BM_SETCHECK, defCfg.menuShowTimer ? BST_CHECKED : BST_UNCHECKED, 0);
        break;
    case kTabSnippet:
        SendMessageW(GetDlgItem(hwnd, kIdSnippetLoopCheck), BM_SETCHECK, defCfg.snippetLoop ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(GetDlgItem(hwnd, kIdMenuShowCopyCheck), BM_SETCHECK, defCfg.menuShowSnippet ? BST_CHECKED : BST_UNCHECKED, 0);
        state.slots = defCfg.snippetSlots;
        if (state.slots.empty()) {
            state.slots.push_back({ L"\uE823", L"yyyy/mm/dd(ddd) HH:nn:ss" });
        }
        state.activePreviewSlotIndex = 0;
        break;
    case kTabShortcut:
        state.shortcutKeys = defCfg.shortcutKeys.empty() ? L"Win+Tab" : defCfg.shortcutKeys;
        UpdateShortcutUi(hwnd, state);
        SendMessageW(GetDlgItem(hwnd, kIdMenuShowShortcutCheck), BM_SETCHECK, defCfg.menuShowShortcut ? BST_CHECKED : BST_UNCHECKED, 0);
        break;
    case kTabCaffeine:
        if (HWND cafCombo = GetDlgItem(hwnd, kIdCaffeineMaxCombo)) {
            int selIdx = 0;
            for (size_t i = 0; i < std::size(kCaffeineDurations); ++i) {
                if (kCaffeineDurations[i].minutes == defCfg.caffeineMaxMinutes) {
                    selIdx = static_cast<int>(i);
                    break;
                }
            }
            SendMessageW(cafCombo, CB_SETCURSEL, static_cast<WPARAM>(selIdx), 0);
        }
        SendMessageW(GetDlgItem(hwnd, kIdMenuShowCaffeineCheck), BM_SETCHECK, defCfg.menuShowCaffeine ? BST_CHECKED : BST_UNCHECKED, 0);
        break;
    case kTabEyedropper:
        KillTimer(hwnd, kPaletteCopyFeedbackTimerId);
        state.copiedPaletteFeedbackIdx = -1;
        state.paletteHex = defCfg.colorPalette;
        if (HWND fmtCombo = GetDlgItem(hwnd, kIdEyedropperCopyFormatCombo)) {
            const int fmtIdx = static_cast<int>(ParseEyedropperColorFormat(defCfg.eyedropperCopyFormat));
            SendMessageW(fmtCombo, CB_SETCURSEL, static_cast<WPARAM>(fmtIdx), 0);
        }
        SendMessageW(GetDlgItem(hwnd, kIdEyedropperAutoCopyCheck), BM_SETCHECK, defCfg.eyedropperAutoCopy ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(GetDlgItem(hwnd, kIdEyedropperShowMagnifierCheck), BM_SETCHECK, defCfg.eyedropperShowMagnifier ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(GetDlgItem(hwnd, kIdEyedropperLoopCheck), BM_SETCHECK, defCfg.eyedropperLoop ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(GetDlgItem(hwnd, kIdMenuShowEyedropperCheck), BM_SETCHECK, defCfg.menuShowEyedropper ? BST_CHECKED : BST_UNCHECKED, 0);
        break;
    case kTabWindowPin:
        SendMessageW(GetDlgItem(hwnd, kIdWindowPinAllowMultipleCheck), BM_SETCHECK, defCfg.windowPinAllowMultiple ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(GetDlgItem(hwnd, kIdMenuShowWindowPinCheck), BM_SETCHECK, defCfg.menuShowWindowPin ? BST_CHECKED : BST_UNCHECKED, 0);
        break;
    default:
        break;
    }

    state.suppressChangeEvents = false;
    if (state.activeTab == kTabGeneral) {
        UpdateAccentUi(hwnd, state);
        UpdateChargeNotchLabel(hwnd);
    } else if (state.activeTab == kTabSnippet) {
        RefreshSlotRowsUi(hwnd, state);
    } else if (state.activeTab == kTabEyedropper) {
        UpdatePaletteUi(hwnd, state);
    }
}

bool SaveAndApply(HWND hwnd, QuickActionState& state) {
    UClockConfig cfg = ConfigManager::Load(state.iniPath);

    // タブ 0: 時計の書式 検証＆読込
    const std::wstring pattern = GetControlText(hwnd, kIdClockPatternEdit);
    if (pattern.empty()) {
        MessageBoxW(hwnd, L"表示書式パターンを入力してください。", L"UClock 設定エラー", MB_OK | MB_ICONWARNING);
        SwitchActiveTab(hwnd, state, kTabClockFormat);
        return false;
    }
    int intervalMs = 500;
    if (!ParseIntOrFallback(GetControlText(hwnd, kIdClockIntervalEdit), 500, intervalMs) ||
        intervalMs < 100 || intervalMs > 60000) {
        MessageBoxW(hwnd, L"更新間隔は 100〜60000 の整数（ミリ秒）で入力してください。", L"UClock 設定エラー", MB_OK | MB_ICONWARNING);
        SwitchActiveTab(hwnd, state, kTabClockFormat);
        return false;
    }
    double fontSize = 11.0;
    if (!ParseDoubleOrFallback(GetControlText(hwnd, kIdClockFontSizeEdit), 0.0, fontSize) || fontSize < 0.0 || fontSize > 72.0) {
        MessageBoxW(hwnd, L"フォントサイズは 0〜72 の数値で入力してください（0 で標準維持）。", L"UClock 設定エラー", MB_OK | MB_ICONWARNING);
        SwitchActiveTab(hwnd, state, kTabClockFormat);
        return false;
    }
    double lineHeight = 12.0;
    if (!ParseDoubleOrFallback(GetControlText(hwnd, kIdClockLineHeightEdit), 0.0, lineHeight) || lineHeight < 0.0 || lineHeight > 100.0) {
        MessageBoxW(hwnd, L"行間は 0〜100 の数値で入力してください（0 で自動）。", L"UClock 設定エラー", MB_OK | MB_ICONWARNING);
        SwitchActiveTab(hwnd, state, kTabClockFormat);
        return false;
    }
    double mLeft = 0.0, mTop = 0.0, mRight = 0.0, mBottom = 0.0;
    if (!ParseDoubleOrFallback(GetControlText(hwnd, kIdClockMarginLeftEdit), 0.0, mLeft) ||
        !ParseDoubleOrFallback(GetControlText(hwnd, kIdClockMarginTopEdit), 0.0, mTop) ||
        !ParseDoubleOrFallback(GetControlText(hwnd, kIdClockMarginRightEdit), 0.0, mRight) ||
        !ParseDoubleOrFallback(GetControlText(hwnd, kIdClockMarginBottomEdit), 0.0, mBottom)) {
        MessageBoxW(hwnd, L"余白（左・上・右・下）には数値を入力してください。", L"UClock 設定エラー", MB_OK | MB_ICONWARNING);
        SwitchActiveTab(hwnd, state, kTabClockFormat);
        return false;
    }

    int pomMinutes = 25;
    if (!ParseIntInRange(GetControlText(hwnd, kIdPomodoroMinutesEdit), 1, 180, pomMinutes)) {
        MessageBoxW(
            hwnd,
            L"タイマーの既定時間は 1〜180 の整数（分）で入力してください。",
            L"UClock 設定エラー",
            MB_OK | MB_ICONWARNING);
        SwitchActiveTab(hwnd, state, kTabTimer);
        return false;
    }

    int chargeThreshold = 480;
    if (!ParseIntInRange(GetControlText(hwnd, kIdChargeThresholdEdit), 60, 2400, chargeThreshold)) {
        MessageBoxW(
            hwnd,
            L"チャージしきい値は 60〜2400 の整数で入力してください。\n（「スクロールで計測...」ボタンで自動設定できます）",
            L"UClock 設定エラー",
            MB_OK | MB_ICONWARNING);
        SwitchActiveTab(hwnd, state, kTabGeneral);
        return false;
    }

    const std::wstring shortcutText = ShortcutExecutor::Normalize(state.shortcutKeys);
    if (shortcutText.empty()) {
        MessageBoxW(
            hwnd,
            L"ショートカットキーが設定されていません。\n編集ボタンから登録したいキーを押して設定してください。",
            L"UClock 設定エラー",
            MB_OK | MB_ICONWARNING);
        SwitchActiveTab(hwnd, state, kTabShortcut);
        return false;
    }

    // タブ 0: 時計の書式 反映
    cfg.pattern = pattern;
    HWND localeCombo = GetDlgItem(hwnd, kIdClockLocaleCombo);
    cfg.locale = (localeCombo && SendMessageW(localeCombo, CB_GETCURSEL, 0, 0) == 1) ? L"en" : L"ja";
    cfg.updateIntervalMs = intervalMs;
    cfg.fontFamily = Trim(GetSelectedFontFamily(hwnd, state));
    cfg.fontSize = fontSize;
    cfg.lineHeight = lineHeight;
    cfg.fontWeight = L"Normal";
    if (HWND weightCombo = GetDlgItem(hwnd, kIdClockFontWeightCombo)) {
        const LRESULT sel = SendMessageW(weightCombo, CB_GETCURSEL, 0, 0);
        if (sel >= 0 && sel < static_cast<LRESULT>(std::size(kClockFontWeights))) {
            cfg.fontWeight = kClockFontWeights[sel];
        }
    }
    cfg.marginLeft = mLeft;
    cfg.marginTop = mTop;
    cfg.marginRight = mRight;
    cfg.marginBottom = mBottom;
    cfg.relaxParentClip = (SendMessageW(GetDlgItem(hwnd, kIdClockRelaxClipCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.reserveBadgeSpace = (SendMessageW(GetDlgItem(hwnd, kIdClockReserveBadgeSpaceCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);

    // タブ 1: 全般
    const LRESULT upSel = SendMessageW(GetDlgItem(hwnd, kIdWheelUpCombo), CB_GETCURSEL, 0, 0);
    if (upSel >= 0 && upSel < static_cast<LRESULT>(std::size(kWheelActions))) {
        cfg.wheelUpAction = kWheelActions[upSel].id;
    }
    const LRESULT downSel = SendMessageW(GetDlgItem(hwnd, kIdWheelDownCombo), CB_GETCURSEL, 0, 0);
    if (downSel >= 0 && downSel < static_cast<LRESULT>(std::size(kWheelActions))) {
        cfg.wheelDownAction = kWheelActions[downSel].id;
    }

    const LRESULT actSel = SendMessageW(GetDlgItem(hwnd, kIdDblClickActionCombo), CB_GETCURSEL, 0, 0);
    if (actSel >= 0 && actSel < static_cast<LRESULT>(std::size(kDblClickActions))) {
        cfg.doubleClickAction = kDblClickActions[actSel].id;
    }
    cfg.doubleClickSuppressNotification =
        (SendMessageW(GetDlgItem(hwnd, kIdDblClickSuppressNotifyCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);

    const LRESULT accentSel = SendMessageW(GetDlgItem(hwnd, kIdAccentModeCombo), CB_GETCURSEL, 0, 0);
    if (accentSel >= 0 && accentSel < static_cast<LRESULT>(std::size(kAccentModes))) {
        cfg.accentColorMode = kAccentModes[accentSel].id;
    }
    cfg.accentColorHex = ColorRefToHex(state.customAccentColor);
    cfg.chargeThreshold = chargeThreshold;
    cfg.chargePreventRepeat = (SendMessageW(GetDlgItem(hwnd, kIdChargePreventRepeatCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);

    // タブ 2: タイマー
    const LRESULT stepSel = SendMessageW(GetDlgItem(hwnd, kIdWheelStepCombo), CB_GETCURSEL, 0, 0);
    if (stepSel >= 0 && stepSel < static_cast<LRESULT>(std::size(kWheelSteps))) {
        cfg.wheelStepMinutes = kWheelSteps[stepSel];
    }
    cfg.timerMinutes = pomMinutes;
    cfg.enableTimerNotification = (SendMessageW(GetDlgItem(hwnd, kIdNotifyCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.confirmTimerCancel = (SendMessageW(GetDlgItem(hwnd, kIdConfirmCancelCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.menuShowTimer = (SendMessageW(GetDlgItem(hwnd, kIdMenuShowPomodoroCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);

    // タブ 3: 定型テキスト
    ReadSlotsFromControls(hwnd, state);
    cfg.snippetLoop = (SendMessageW(GetDlgItem(hwnd, kIdSnippetLoopCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.menuShowSnippet = (SendMessageW(GetDlgItem(hwnd, kIdMenuShowCopyCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.snippetSlots = state.slots;
    for (size_t i = 0; i < cfg.snippetSlots.size(); ++i) {
        if (cfg.snippetSlots[i].icon.empty()) {
            cfg.snippetSlots[i].icon = (i == 0) ? L"\uE823" : L"\uE8C8";
        }
    }

    // タブ 4: ショートカット
    cfg.shortcutKeys = shortcutText;
    cfg.menuShowShortcut = (SendMessageW(GetDlgItem(hwnd, kIdMenuShowShortcutCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);

    // タブ 5: カフェイン
    const LRESULT cafSel = SendMessageW(GetDlgItem(hwnd, kIdCaffeineMaxCombo), CB_GETCURSEL, 0, 0);
    if (cafSel >= 0 && cafSel < static_cast<LRESULT>(std::size(kCaffeineDurations))) {
        cfg.caffeineMaxMinutes = kCaffeineDurations[cafSel].minutes;
    }
    cfg.menuShowCaffeine = (SendMessageW(GetDlgItem(hwnd, kIdMenuShowCaffeineCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);

    // タブ 6: スポイト
    cfg.colorPalette = state.paletteHex;
    {
        const LRESULT fmtSel = SendMessageW(GetDlgItem(hwnd, kIdEyedropperCopyFormatCombo), CB_GETCURSEL, 0, 0);
        cfg.eyedropperCopyFormat = EyedropperColorFormatToIniName(
            EyedropperColorFormatFromInt(static_cast<int32_t>(fmtSel)));
    }
    cfg.eyedropperAutoCopy = (SendMessageW(GetDlgItem(hwnd, kIdEyedropperAutoCopyCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.eyedropperShowMagnifier = (SendMessageW(GetDlgItem(hwnd, kIdEyedropperShowMagnifierCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.eyedropperLoop = (SendMessageW(GetDlgItem(hwnd, kIdEyedropperLoopCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.menuShowEyedropper = (SendMessageW(GetDlgItem(hwnd, kIdMenuShowEyedropperCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);

    // タブ 7: ピン留め
    cfg.windowPinAllowMultiple = (SendMessageW(GetDlgItem(hwnd, kIdWindowPinAllowMultipleCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.menuShowWindowPin = (SendMessageW(GetDlgItem(hwnd, kIdMenuShowWindowPinCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);

    if (!ConfigManager::Save(state.iniPath, cfg)) {
        MessageBoxW(
            hwnd,
            L"uclock.ini の保存に失敗しました。\nフォルダに書き込み権限があるか確認してください。",
            L"UClock 保存エラー",
            MB_OK | MB_ICONERROR);
        return false;
    }

    // スタートアップ登録のショートカット作成／削除を反映
    const bool wantStartup =
        (SendMessageW(GetDlgItem(hwnd, kIdClockStartupCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    const std::wstring exePath = ConfigManager::GetModuleDirectory(state.hInstance) + L"\\UClock.exe";
    if (!StartupManager::SetEnabled(exePath, wantStartup)) {
        MessageBoxW(
            hwnd,
            L"スタートアップ登録の更新に失敗しました。",
            L"UClock 警告",
            MB_OK | MB_ICONWARNING);
    }

    state.baseConfig = cfg;
    if (state.onConfigSaved) {
        state.onConfigSaved();
    }
    return true;
}

void BuildControls(HWND hwnd, QuickActionState& state) {
    auto S = [&](int px) { return state.Scale(px); };

    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
        ncm.lfMessageFont.lfHeight = -MulDiv(21, static_cast<int>(state.dpi), 144);
        state.uiFont = CreateFontIndirectW(&ncm.lfMessageFont);
        LOGFONTW helpLf = ncm.lfMessageFont;
        helpLf.lfHeight = -MulDiv(9, static_cast<int>(state.dpi), 72);
        state.helpFont = CreateFontIndirectW(&helpLf);
        LOGFONTW linkLf = helpLf;
        linkLf.lfUnderline = TRUE;
        state.aboutLinkFont = CreateFontIndirectW(&linkLf);
        LOGFONTW titleLf = ncm.lfMessageFont;
        titleLf.lfHeight = -MulDiv(15, static_cast<int>(state.dpi), 72);
        titleLf.lfWeight = FW_SEMIBOLD;
        state.aboutTitleFont = CreateFontIndirectW(&titleLf);
        LOGFONTW keycapLf = ncm.lfMessageFont;
        keycapLf.lfHeight = -MulDiv(20, static_cast<int>(state.dpi), 144);
        keycapLf.lfWeight = FW_SEMIBOLD;
        state.shortcutKeycapFont = CreateFontIndirectW(&keycapLf);
        state.ownsUiFonts = true;
    } else {
        state.uiFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        state.helpFont = state.uiFont;
        state.ownsUiFonts = false;
    }
    state.aboutBigIcon = static_cast<HICON>(LoadImageW(
        state.hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        S(64), S(64), LR_DEFAULTCOLOR));
    state.fluentIconFont = CreateFontW(
        -MulDiv(25, static_cast<int>(state.dpi), 144),
        0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
        L"Segoe Fluent Icons");
    state.previewBgBrush = CreateSolidBrush(RGB(32, 32, 32));
    state.tabPageBgColor = RGB(250, 250, 250);
    state.tabPageBgBrush = CreateSolidBrush(state.tabPageBgColor);

    const int margin = S(12);
    const int navW = S(156);
    const int navGap = S(10);
    const int paneX = margin + navW + navGap;
    const int paneY = S(12);
    const int paneW = S(544);
    const int paneH = S(488);
    state.contentPaneRect = RECT{ paneX, paneY, paneX + paneW, paneY + paneH };

    // 左サイドバー（Windows 11 設定風のアニメーション付きカテゴリ一覧）
    CreateWindowExW(
        0,
        kNavSidebarWndClass,
        L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP,
        margin, paneY, navW, paneH,
        hwnd,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdNavList)),
        state.hInstance,
        &state);

    auto AddToTab = [&](int tabIdx, HWND ctrl) {
        if (ctrl) {
            state.tabControls[static_cast<size_t>(tabIdx)].push_back(ctrl);
        }
        return ctrl;
    };

    const int pageX = paneX + S(14);
    const int pageY = paneY + S(12);
    const int pageW = paneW - S(28);
    const int pageBottom = paneY + paneH - S(12);

    // ==========================================================================
    // タブ 0: 時計の書式（プレビュー・表示書式・スタイル・自動起動）
    // ==========================================================================
    {
        int y = pageY;
        const int gx = pageX;
        const int gw = pageW;
        const int labelX = gx + S(14);
        const int labelW = S(108);
        const int fieldX = labelX + labelW + S(6);
        const int fieldW = gw - S(28) - labelW - S(6);

        // 1. リアルタイムプレビュー枠
        AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"表示プレビュー",
            BS_GROUPBOX, 0, gx, y, gw, S(64), 0, state.uiFont));
        AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"",
            SS_OWNERDRAW, WS_EX_STATICEDGE,
            gx + S(14), y + S(20), gw - S(28), S(35), kIdClockPreviewText, state.uiFont));

        y += S(72);

        // 2. 表示書式設定グループ
        const int fmtGroupY = y;
        AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"表示書式設定",
            BS_GROUPBOX, 0, gx, fmtGroupY, gw, S(148), 0, state.uiFont));

        int innerY = fmtGroupY + S(21);
        AddToTab(kTabClockFormat, CreateChild(hwnd, state.hInstance, L"STATIC", L"プリセット:", SS_LEFT, 0, labelX, innerY + S(3), labelW, S(20), 0, state.uiFont));
        HWND presetCombo = AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 0,
            fieldX, innerY, fieldW, S(200), kIdClockPresetCombo, state.uiFont));
        for (const auto& preset : kClockPresets) {
            SendMessageW(presetCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(preset.label));
        }

        innerY += S(28);
        AddToTab(kTabClockFormat, CreateChild(hwnd, state.hInstance, L"STATIC", L"書式パターン:", SS_LEFT, 0, labelX, innerY + S(3), labelW, S(20), 0, state.uiFont));
        AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"EDIT", L"",
            ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE,
            fieldX, innerY, fieldW, S(23), kIdClockPatternEdit, state.uiFont));

        innerY += S(26);
        AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"トークン: yyyy/yy=年  mm/m=月  dd/d=日  ddd/dddd=曜日  HH/h=時  nn=分  ss=秒  tt=午前/午後  \\n=改行",
            SS_LEFT, 0, labelX, innerY, gw - S(28), S(28), 0, state.helpFont));

        innerY += S(33);
        AddToTab(kTabClockFormat, CreateChild(hwnd, state.hInstance, L"STATIC", L"曜日・月の言語:", SS_LEFT, 0, labelX, innerY + S(3), labelW, S(20), 0, state.uiFont));
        HWND localeCombo = AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP, 0,
            fieldX, innerY, S(130), S(100), kIdClockLocaleCombo, state.uiFont));
        SendMessageW(localeCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"日本語 (ja)"));
        SendMessageW(localeCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"英語 (en)"));

        AddToTab(kTabClockFormat, CreateChild(hwnd, state.hInstance, L"STATIC", L"更新間隔(ms):", SS_LEFT, 0, fieldX + S(146), innerY + S(3), S(90), S(20), 0, state.uiFont));
        AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"EDIT", L"",
            ES_AUTOHSCROLL | ES_NUMBER | WS_TABSTOP, WS_EX_CLIENTEDGE,
            fieldX + S(240), innerY, fieldW - S(240), S(23), kIdClockIntervalEdit, state.uiFont));

        y += S(156);

        // 3. 見た目・スタイル設定グループ
        const int styleGroupY = y;
        AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"見た目・スタイル設定",
            BS_GROUPBOX, 0, gx, styleGroupY, gw, S(202), 0, state.uiFont));

        innerY = styleGroupY + S(21);
        AddToTab(kTabClockFormat, CreateChild(hwnd, state.hInstance, L"STATIC", L"フォント:", SS_LEFT, 0, labelX, innerY + S(3), labelW, S(20), 0, state.uiFont));
        HWND fontCombo = AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP, 0,
            fieldX, innerY, fieldW, S(280), kIdFontFamilyCombo, state.uiFont));
        SendMessageW(fontCombo, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), S(18));
        SendMessageW(fontCombo, CB_SETITEMHEIGHT, 0, S(24));
        state.fontEntries = CollectInstalledFonts(hwnd);
        for (const auto& entry : state.fontEntries) {
            const wchar_t* lbl = entry.name.empty() ? L"（標準フォントを維持）" : entry.name.c_str();
            SendMessageW(fontCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(lbl));
        }

        innerY += S(28);
        AddToTab(kTabClockFormat, CreateChild(hwnd, state.hInstance, L"STATIC", L"サイズ (0=標準):", SS_LEFT, 0, labelX, innerY + S(3), labelW, S(20), 0, state.uiFont));
        AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"EDIT", L"",
            ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE,
            fieldX, innerY, S(86), S(23), kIdClockFontSizeEdit, state.uiFont));

        AddToTab(kTabClockFormat, CreateChild(hwnd, state.hInstance, L"STATIC", L"行間 px (0=自動):", SS_LEFT, 0, fieldX + S(104), innerY + S(3), S(108), S(20), 0, state.uiFont));
        AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"EDIT", L"",
            ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE,
            fieldX + S(216), innerY, fieldW - S(216), S(23), kIdClockLineHeightEdit, state.uiFont));

        innerY += S(28);
        AddToTab(kTabClockFormat, CreateChild(hwnd, state.hInstance, L"STATIC", L"文字の太さ:", SS_LEFT, 0, labelX, innerY + S(3), labelW, S(20), 0, state.uiFont));
        HWND weightCombo = AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP, 0,
            fieldX, innerY, S(140), S(140), kIdClockFontWeightCombo, state.uiFont));
        for (const auto* wName : kClockFontWeights) {
            SendMessageW(weightCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wName));
        }

        innerY += S(28);
        AddToTab(kTabClockFormat, CreateChild(hwnd, state.hInstance, L"STATIC", L"余白 (左/上/右/下):", SS_LEFT, 0, labelX, innerY + S(3), labelW, S(20), 0, state.uiFont));
        const int mBoxW = S(68);
        const int mGap = S(10);
        AddToTab(kTabClockFormat, CreateChild(hwnd, state.hInstance, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, fieldX + (mBoxW + mGap) * 0, innerY, mBoxW, S(23), kIdClockMarginLeftEdit, state.uiFont));
        AddToTab(kTabClockFormat, CreateChild(hwnd, state.hInstance, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, fieldX + (mBoxW + mGap) * 1, innerY, mBoxW, S(23), kIdClockMarginTopEdit, state.uiFont));
        AddToTab(kTabClockFormat, CreateChild(hwnd, state.hInstance, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, fieldX + (mBoxW + mGap) * 2, innerY, mBoxW, S(23), kIdClockMarginRightEdit, state.uiFont));
        AddToTab(kTabClockFormat, CreateChild(hwnd, state.hInstance, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, fieldX + (mBoxW + mGap) * 3, innerY, mBoxW, S(23), kIdClockMarginBottomEdit, state.uiFont));

        innerY += S(29);
        AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"親コンテナの高さ・余白制限を緩和する（細いタスクバーでの見切れ防止）",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            labelX, innerY, gw - S(28), S(22), kIdClockRelaxClipCheck, state.uiFont));

        innerY += S(24);
        AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"ステータスバッジ用の余白を常に確保する（横揺れ防止）",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            labelX, innerY, gw - S(28), S(22), kIdClockReserveBadgeSpaceCheck, state.uiFont));

        y += S(208);
        AddToTab(kTabClockFormat, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"Windows 起動時に UClock を自動起動する（スタートアップにショートカットを作成）",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            pageX + S(4), y, pageW - S(8), S(22), kIdClockStartupCheck, state.uiFont));
    }

    // ==========================================================================
    // タブ 1: 全般（割り当て・共通チャージ操作・アクセントカラー）
    // ==========================================================================
    {
        int y = pageY;
        const int gx = pageX;
        const int gw = pageW;
        const int ix = gx + S(14);
        const int labelW = S(104);
        const int fieldX = ix + labelW + S(8);
        const int fieldW = gw - S(28) - labelW - S(8);

        AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"操作の割り当て（タスクバー時計上での操作）",
            BS_GROUPBOX, 0, gx, y, gw, S(186), 0, state.uiFont));

        int iy = y + S(24);
        AddToTab(kTabGeneral, CreateChild(hwnd, state.hInstance, L"STATIC", L"上スクロール:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        HWND upCb = AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP, 0,
            fieldX, iy, fieldW, S(180), kIdWheelUpCombo, state.uiFont));

        iy += S(31);
        AddToTab(kTabGeneral, CreateChild(hwnd, state.hInstance, L"STATIC", L"下スクロール:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        HWND downCb = AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP, 0,
            fieldX, iy, fieldW, S(180), kIdWheelDownCombo, state.uiFont));

        for (const auto& act : kWheelActions) {
            SendMessageW(upCb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(act.label));
            SendMessageW(downCb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(act.label));
        }

        iy += S(31);
        AddToTab(kTabGeneral, CreateChild(hwnd, state.hInstance, L"STATIC", L"ダブルクリック:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        HWND dblCb = AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP, 0,
            fieldX, iy, fieldW, S(180), kIdDblClickActionCombo, state.uiFont));
        for (const auto& act : kDblClickActions) {
            SendMessageW(dblCb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(act.label));
        }

        iy += S(32);
        AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"ダブルクリック時の操作を優先させる",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdDblClickSuppressNotifyCheck, state.uiFont));

        iy += S(24);
        AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ 1回目のクリックをフックし、通知センターが開くのを緩和する。（通知センターを開くのが約0.2秒遅くなります）",
            SS_LEFT, 0, ix + S(18), iy, gw - S(44), S(32), 0, state.helpFont));

        y += S(194);

        // チャージ共通設定グループ（ショートカット・カフェイン・ピン留め共通）
        AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"チャージ操作（ショートカット・カフェイン・ピン留め共通）",
            BS_GROUPBOX, 0, gx, y, gw, S(106), 0, state.uiFont));

        iy = y + S(24);
        AddToTab(kTabGeneral, CreateChild(hwnd, state.hInstance, L"STATIC", L"チャージ量(delta):", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"EDIT", L"",
            ES_AUTOHSCROLL | ES_NUMBER | WS_TABSTOP, WS_EX_CLIENTEDGE,
            fieldX, iy, S(64), S(23), kIdChargeThresholdEdit, state.uiFont));
        AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"スクロールで計測...",
            BS_PUSHBUTTON | WS_TABSTOP, 0,
            fieldX + S(72), iy - S(1), S(134), S(25), kIdChargeMeasureBtn, state.uiFont));
        AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"（約 4.0 ノッチ相当）",
            SS_LEFT, 0, fieldX + S(212), iy + S(4), (gx + gw - S(12)) - (fieldX + S(212)), S(18), kIdChargeNotchLabel, state.helpFont));

        iy += S(32);
        AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"発火後の連続発動を防止する（カーソルを外すまでロック）",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdChargePreventRepeatCheck, state.uiFont));

        iy += S(24);
        AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ オフにすると発火後もカーソルを外さずに続けて再チャージ・連続発動できます。",
            SS_LEFT, 0, ix + S(18), iy, gw - S(44), S(18), 0, state.helpFont));

        y += S(114);

        AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"アクセントカラー（ドットインジケーター／発動演出の色）",
            BS_GROUPBOX, 0, gx, y, gw, S(82), 0, state.uiFont));

        iy = y + S(24);
        AddToTab(kTabGeneral, CreateChild(hwnd, state.hInstance, L"STATIC", L"色の種類:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        const int modeCbW = S(196);
        HWND accentCb = AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP, 0,
            fieldX, iy, modeCbW, S(120), kIdAccentModeCombo, state.uiFont));
        for (const auto& opt : kAccentModes) {
            SendMessageW(accentCb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(opt.label));
        }

        const int swatchX = fieldX + modeCbW + S(8);
        const int swatchW = S(34);
        AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"",
            SS_OWNERDRAW | SS_NOTIFY, WS_EX_STATICEDGE,
            swatchX, iy, swatchW, S(23), kIdAccentSwatch, state.uiFont));

        const int hexX = swatchX + swatchW + S(8);
        const int hexW = (gx + gw - S(12)) - hexX;
        AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"#0078D4 (標準)",
            SS_LEFT, 0,
            hexX, iy + S(4), hexW, S(18), kIdAccentHexLabel, state.helpFont));

        iy += S(28);
        AddToTab(kTabGeneral, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ 横の色見本をクリックするとカラーチャートから自由に色を選べます。",
            SS_LEFT, 0, fieldX, iy, fieldW, S(18), 0, state.helpFont));
    }

    // ==========================================================================
    // タブ 2: タイマー
    // ==========================================================================
    {
        int y = pageY;
        const int gx = pageX;
        const int gw = pageW;
        const int ix = gx + S(14);
        const int labelW = S(130);
        const int fieldX = ix + labelW + S(8);

        AddToTab(kTabTimer, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"タイマー設定",
            BS_GROUPBOX, 0, gx, y, gw, S(206), 0, state.uiFont));

        int iy = y + S(26);
        AddToTab(kTabTimer, CreateChild(hwnd, state.hInstance, L"STATIC", L"ホイール1目盛りの増減:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        HWND stepCombo = AddToTab(kTabTimer, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP, 0,
            fieldX, iy, S(120), S(120), kIdWheelStepCombo, state.uiFont));
        SendMessageW(stepCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"1分 刻み"));
        SendMessageW(stepCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"5分 刻み"));
        SendMessageW(stepCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"10分 刻み"));

        iy += S(32);
        AddToTab(kTabTimer, CreateChild(hwnd, state.hInstance, L"STATIC", L"タイマー既定時間:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        AddToTab(kTabTimer, CreateChild(
            hwnd, state.hInstance, L"EDIT", L"",
            ES_AUTOHSCROLL | ES_NUMBER | WS_TABSTOP, WS_EX_CLIENTEDGE,
            fieldX, iy, S(76), S(23), kIdPomodoroMinutesEdit, state.uiFont));
        AddToTab(kTabTimer, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"分（1〜180 / ダブルクリック開始時）",
            SS_LEFT, 0, fieldX + S(84), iy + S(4), S(240), S(18), 0, state.helpFont));

        iy += S(34);
        AddToTab(kTabTimer, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"タイマー終了時に Windows 通知センターへ通知する",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdNotifyCheck, state.uiFont));

        iy += S(26);
        AddToTab(kTabTimer, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"タイマー停止時に確認ダイアログを表示する",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdConfirmCancelCheck, state.uiFont));

        iy += S(26);
        AddToTab(kTabTimer, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"コンテキストメニューに追加",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdMenuShowPomodoroCheck, state.uiFont));

        y += S(216);
        AddToTab(kTabTimer, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ タイマー稼働中に割り当て方向へスクロールすると残り時間を確認でき、ダブルクリックで停止できます。\r\n"
            L"※ コンテキストメニューからの停止は確認ダイアログを出さずに実行されます。",
            SS_LEFT, 0, pageX + S(4), y, pageW - S(8), S(48), 0, state.helpFont));
    }

    // ==========================================================================
    // タブ 3: 定型テキスト（パターン 1〜5 行・モノクロアイコン選択＋動的プレビュー）
    // ==========================================================================
    {
        int iy = pageY;

        const int iconW = S(56);
        const int gap = S(6);
        const int btnMiniW = S(26);
        const int textX = pageX + iconW + gap;
        const int textW = pageW - iconW - gap * 3 - btnMiniW * 2;
        const int addX = textX + textW + gap;
        const int remX = addX + btnMiniW + gap;

        AddToTab(kTabSnippet, CreateChild(hwnd, state.hInstance, L"STATIC", L"アイコン", SS_LEFT, 0, pageX, iy, iconW, S(16), 0, state.helpFont));
        AddToTab(kTabSnippet, CreateChild(hwnd, state.hInstance, L"STATIC", L"定型文・日時パターン（改行は \\n / タグは {yyyy/mm/dd HH:nn} 等）", SS_LEFT, 0, textX, iy, textW + btnMiniW * 2, S(16), 0, state.helpFont));
        iy += S(18);

        state.snippetRowsTopY = iy;
        state.snippetRowStepY = S(28);
        state.snippetPreviewX = pageX;
        state.snippetPreviewW = pageW;
        state.snippetTabBottomY = pageBottom - S(62);

        for (int i = 0; i < kMaxSnippetSlots; ++i) {
            HWND iconCb = CreateChild(
                hwnd, state.hInstance, L"COMBOBOX", L"",
                CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP, 0,
                pageX, iy, iconW, S(210), kIdSlotIconBase + i, state.uiFont);
            SendMessageW(iconCb, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), S(19));
            SendMessageW(iconCb, CB_SETITEMHEIGHT, 0, S(22));
            SendMessageW(iconCb, CB_SETDROPPEDWIDTH, S(128), 0);
            for (const auto& preset : kFluentIconPresets) {
                SendMessageW(iconCb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(preset.label));
            }

            CreateChild(
                hwnd, state.hInstance, L"EDIT", L"",
                ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE,
                textX, iy, textW, S(24), kIdSlotTextBase + i, state.uiFont);

            CreateChild(
                hwnd, state.hInstance, L"BUTTON", L"＋",
                BS_PUSHBUTTON | WS_TABSTOP, 0,
                addX, iy, btnMiniW, S(24), kIdSlotAddBase + i, state.uiFont);

            CreateChild(
                hwnd, state.hInstance, L"BUTTON", L"－",
                BS_PUSHBUTTON | WS_TABSTOP, 0,
                remX, iy, btnMiniW, S(24), kIdSlotRemoveBase + i, state.uiFont);

            iy += state.snippetRowStepY;
        }

        CreateChild(
            hwnd, state.hInstance, L"STATIC", L"",
            SS_OWNERDRAW, WS_EX_STATICEDGE,
            pageX, iy, pageW, S(54), kIdSnippetPreview, state.uiFont);

        AddToTab(kTabSnippet, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"末尾から先頭へループする",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            pageX + S(4), pageBottom - S(54), pageW - S(8), S(22), kIdSnippetLoopCheck, state.uiFont));
        AddToTab(kTabSnippet, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"コンテキストメニューに追加",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            pageX + S(4), pageBottom - S(28), pageW - S(8), S(22), kIdMenuShowCopyCheck, state.uiFont));
    }

    // ==========================================================================
    // タブ 4: ショートカット
    // ==========================================================================
    {
        int y = pageY;
        const int gx = pageX;
        const int gw = pageW;
        const int ix = gx + S(14);
        const int labelW = S(104);
        const int fieldX = ix + labelW + S(8);

        AddToTab(kTabShortcut, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"ショートカットキー設定",
            BS_GROUPBOX, 0, gx, y, gw, S(172), 0, state.uiFont));

        int iy = y + S(26);
        AddToTab(kTabShortcut, CreateChild(hwnd, state.hInstance, L"STATIC", L"ショートカット:", SS_LEFT, 0, ix, iy + S(6), labelW, S(20), 0, state.uiFont));
        const int editBtnSize = S(30);
        const int keycapsW = (gw - S(28) - labelW - S(8)) - editBtnSize - S(8);
        AddToTab(kTabShortcut, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"",
            SS_OWNERDRAW | SS_NOTIFY, 0,
            fieldX, iy, keycapsW, S(30), kIdShortcutKeycaps, state.uiFont));
        AddToTab(kTabShortcut, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"編集",
            BS_OWNERDRAW | WS_TABSTOP, 0,
            fieldX + keycapsW + S(8), iy, editBtnSize, editBtnSize, kIdShortcutEditBtn, state.uiFont));

        iy += S(34);
        AddToTab(kTabShortcut, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"登録済みキーまたは編集ボタンをクリックすることで、任意のショートカットを登録できます。",
            SS_LEFT, 0, fieldX, iy, gw - S(28) - labelW - S(8), S(30), 0, state.helpFont));

        iy += S(36);
        AddToTab(kTabShortcut, CreateChild(hwnd, state.hInstance, L"STATIC", L"プリセット:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        HWND presetCb = AddToTab(kTabShortcut, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0,
            fieldX, iy, S(204), S(180), kIdShortcutPresetCombo, state.uiFont));
        SendMessageW(presetCb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"（カスタム設定）"));
        for (const auto* sc : kShortcutPresets) {
            SendMessageW(presetCb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(sc));
        }

        iy += S(34);
        AddToTab(kTabShortcut, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"コンテキストメニューに追加",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdMenuShowShortcutCheck, state.uiFont));

        y += S(186);
        AddToTab(kTabShortcut, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ ホイール操作時のチャージ量や連続発動防止の設定は「全般」タブで調整できます。",
            SS_LEFT, 0, pageX + S(4), y, pageW - S(8), S(32), 0, state.helpFont));
    }

    // ==========================================================================
    // タブ 5: カフェイン
    // ==========================================================================
    {
        int y = pageY;
        const int gx = pageX;
        const int gw = pageW;
        const int ix = gx + S(14);
        const int labelW = S(116);
        const int fieldX = ix + labelW + S(8);

        AddToTab(kTabCaffeine, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"カフェイン（スリープ／画面消灯抑止）",
            BS_GROUPBOX, 0, gx, y, gw, S(132), 0, state.uiFont));

        int iy = y + S(28);
        AddToTab(kTabCaffeine, CreateChild(hwnd, state.hInstance, L"STATIC", L"最大有効時間:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        HWND cafCb = AddToTab(kTabCaffeine, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP, 0,
            fieldX, iy, S(156), S(180), kIdCaffeineMaxCombo, state.uiFont));
        for (const auto& d : kCaffeineDurations) {
            SendMessageW(cafCb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(d.label));
        }

        iy += S(28);
        AddToTab(kTabCaffeine, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ 設定した時間を過ぎると自動でカフェインを解除します（切り忘れ防止）。",
            SS_LEFT, 0, fieldX, iy, gw - S(28) - labelW - S(8), S(18), 0, state.helpFont));

        iy += S(30);
        AddToTab(kTabCaffeine, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"コンテキストメニューに追加",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdMenuShowCaffeineCheck, state.uiFont));

        y += S(146);
        AddToTab(kTabCaffeine, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"・有効中は時計の左側にオレンジ色の小さな円形ドットを常時表示します。\r\n"
            L"・有効中に時計へカーソルを乗せると、ツールチップに抑止ステータスと残り時間を表示します。\r\n"
            L"・ホイール操作時のチャージ量や連続発動防止の設定は「全般」タブで調整できます。",
            SS_LEFT, 0, pageX + S(4), y, pageW - S(8), S(68), 0, state.helpFont));
    }

    // ==========================================================================
    // タブ 6: スポイト（カラーパレット 5 色）
    // ==========================================================================
    {
        int y = pageY;
        const int gx = pageX;
        const int gw = pageW;

        AddToTab(kTabEyedropper, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"カラーパレット（5色・丸をクリックして色を変更）",
            BS_GROUPBOX, 0, gx, y, gw, S(138), 0, state.uiFont));

        const int palPadX = S(6);
        const int innerW = gw - palPadX * 2;
        const int colW = innerW / kColorPaletteSlots;
        const int orbSz = S(34);
        const int orbY = y + S(22);
        const int hexY = orbY + orbSz + S(4);
        const int copyY = hexY + S(18);
        const int clrY = copyY + S(25);
        const int btnW = S(50);

        for (int i = 0; i < kColorPaletteSlots; ++i) {
            const int cellX = gx + palPadX + i * colW;
            const int orbX = cellX + (colW - orbSz) / 2;
            const int btnX = cellX + (colW - btnW) / 2;

            AddToTab(kTabEyedropper, CreateChild(
                hwnd, state.hInstance, L"STATIC", L"",
                SS_OWNERDRAW | SS_NOTIFY, 0,
                orbX, orbY, orbSz, orbSz, kIdPaletteSwatchBase + i, state.uiFont));

            AddToTab(kTabEyedropper, CreateChild(
                hwnd, state.hInstance, L"STATIC", L"未登録",
                SS_CENTER | SS_ENDELLIPSIS | SS_NOPREFIX, 0,
                cellX, hexY, colW, S(16), kIdPaletteHexBase + i, state.helpFont));

            AddToTab(kTabEyedropper, CreateChild(
                hwnd, state.hInstance, L"BUTTON", L"コピー",
                BS_PUSHBUTTON | WS_TABSTOP, 0,
                btnX, copyY, btnW, S(21), kIdPaletteCopyBase + i, state.helpFont));

            AddToTab(kTabEyedropper, CreateChild(
                hwnd, state.hInstance, L"BUTTON", L"クリア",
                BS_PUSHBUTTON | WS_TABSTOP, 0,
                btnX, clrY, btnW, S(21), kIdPaletteClearBase + i, state.helpFont));
        }

        y += S(146);

        AddToTab(kTabEyedropper, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"カラーコードの形式:",
            SS_LEFT, 0,
            pageX + S(4), y + S(4), S(124), S(20), 0, state.uiFont));
        HWND fmtCombo = AddToTab(kTabEyedropper, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0,
            pageX + S(130), y, S(236), S(200), kIdEyedropperCopyFormatCombo, state.uiFont));
        if (fmtCombo) {
            for (int i = 0; i < kEyedropperColorFormatCount; ++i) {
                SendMessageW(
                    fmtCombo,
                    CB_ADDSTRING,
                    0,
                    reinterpret_cast<LPARAM>(EyedropperColorFormatDisplayLabel(EyedropperColorFormatFromInt(i))));
            }
            SendMessageW(fmtCombo, CB_SETCURSEL, 0, 0);
        }
        AddToTab(kTabEyedropper, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"すべてクリア",
            BS_PUSHBUTTON | WS_TABSTOP, 0,
            pageX + pageW - S(104), y, S(104), S(24), kIdPaletteClearAllBtn, state.uiFont));

        y += S(32);
        AddToTab(kTabEyedropper, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"色を取得したときに自動でクリップボードへコピーする",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            pageX + S(4), y, pageW - S(8), S(22), kIdEyedropperAutoCopyCheck, state.uiFont));

        y += S(26);
        AddToTab(kTabEyedropper, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"標準で拡大鏡を表示する",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            pageX + S(4), y, pageW - S(8), S(22), kIdEyedropperShowMagnifierCheck, state.uiFont));

        y += S(26);
        AddToTab(kTabEyedropper, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"末尾から先頭へループする",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            pageX + S(4), y, pageW - S(8), S(22), kIdEyedropperLoopCheck, state.uiFont));

        y += S(26);
        AddToTab(kTabEyedropper, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"コンテキストメニューに追加",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            pageX + S(4), y, pageW - S(8), S(22), kIdMenuShowEyedropperCheck, state.uiFont));

        y += S(28);
        AddToTab(kTabEyedropper, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ スポイト方向へスクロールすると自動で抽出モードになり、ホイールでパレット 1〜5 を切替できます。\r\n"
            L"※ 抽出中に Shift キーを押している間は拡大鏡を表示します（画面クリックで上書き・時計クリックでコピー）。",
            SS_LEFT, 0, pageX + S(4), y, pageW - S(8), S(40), 0, state.helpFont));
    }

    // ==========================================================================
    // タブ 7: ピン留め（ウィンドウ最前面固定）
    // ==========================================================================
    {
        int y = pageY;
        const int gx = pageX;
        const int gw = pageW;
        const int ix = gx + S(14);

        AddToTab(kTabWindowPin, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"ウィンドウのピン留め",
            BS_GROUPBOX, 0, gx, y, gw, S(144), 0, state.uiFont));

        int iy = y + S(28);
        AddToTab(kTabWindowPin, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"複数のピン留めを許可（最大 3 件）",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdWindowPinAllowMultipleCheck, state.uiFont));

        iy += S(28);
        AddToTab(kTabWindowPin, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"コンテキストメニューに追加",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdMenuShowWindowPinCheck, state.uiFont));

        iy += S(34);
        AddToTab(kTabWindowPin, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"ピン留めをすべて解除",
            BS_PUSHBUTTON | WS_TABSTOP, 0,
            ix, iy, S(172), S(28), kIdWindowPinUnpinAllBtn, state.uiFont));

        y += S(156);
        AddToTab(kTabWindowPin, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ 任意のウィンドウをクリックすると最前面表示の ON / OFF を切り替えられます（右クリック / Esc で中止）。\r\n"
            L"※ 通常（1 件）時は別ウィンドウを選ぶと自動切替、複数許可時は 3 件上限で新規ピン留め不可になります。\r\n"
            L"※ ピン留め中のウィンドウがある間は時計の左側に赤いドットを表示し、ホバーで状態を確認できます。\r\n"
            L"※ ピン留めしたウィンドウを閉じると、赤いドットは自動的に消えます。",
            SS_LEFT, 0, pageX + S(4), y, pageW - S(8), S(96), 0, state.helpFont));
    }

    // ==========================================================================
    // タブ 8: UClock について（バージョン情報・アップデート確認・設定ファイル）
    // ==========================================================================
    {
        int y = pageY + S(4);
        const int gx = pageX;
        const int gw = pageW;
        const int ix = gx + S(16);

        // 1. アプリ情報ヘッダー（グループ枠なしのシンプルなレイアウト）
        const int hdrX = gx + S(4);
        const int hdrW = gw - S(8);
        const int iconSz = S(64);
        AddToTab(kTabAbout, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"",
            SS_OWNERDRAW, 0,
            hdrX, y, iconSz, iconSz, kIdAboutIconBox, state.uiFont));

        const int infoX = hdrX + iconSz + S(16);
        const int infoW = (hdrX + hdrW) - infoX;
        AddToTab(kTabAbout, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"UClock",
            SS_LEFT | SS_NOPREFIX, 0,
            infoX, y + S(10), infoW, S(26), kIdAboutTitleLabel,
            state.aboutTitleFont ? state.aboutTitleFont : state.uiFont));

        const std::wstring verSub =
            std::wstring(L"バージョン ") + kAppVersion + L"  \u2022  MIT License";
        AddToTab(kTabAbout, CreateChild(
            hwnd, state.hInstance, L"STATIC", verSub.c_str(),
            SS_LEFT | SS_NOPREFIX, 0,
            infoX, y + S(40), infoW, S(18), kIdAboutVersionLabel, state.helpFont));

        AddToTab(kTabAbout, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"細いタスクバーでの 2 段表示や書式カスタマイズに加え、様々なクイックアクションを備えた軽量な常駐時計ツールです。",
            SS_LEFT | SS_NOPREFIX, 0,
            hdrX, y + S(74), hdrW, S(34), kIdAboutDescLabel, state.helpFont));

        const std::wstring ghLinkText = std::wstring(L"GitHub: ") + kRepoUrl;
        AddToTab(kTabAbout, CreateChild(
            hwnd, state.hInstance, L"STATIC", ghLinkText.c_str(),
            SS_LEFT | SS_NOTIFY | SS_NOPREFIX, 0,
            hdrX, y + S(114), hdrW, S(18), kIdAboutOpenGitHubBtn,
            state.aboutLinkFont ? state.aboutLinkFont : state.helpFont));

        y += S(142);

        // 2. アップデート確認グループ
        AddToTab(kTabAbout, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"アップデート確認（GitHub Releases）",
            BS_GROUPBOX, 0, gx, y, gw, S(136), 0, state.uiFont));

        int iy = y + S(28);
        const int uBtnH = S(28);
        AddToTab(kTabAbout, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"最新版を確認",
            BS_PUSHBUTTON | WS_TABSTOP, 0,
            ix, iy, S(124), uBtnH, kIdAboutCheckUpdateBtn, state.uiFont));
        HWND dlBtn = AddToTab(kTabAbout, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"最新版を DL...",
            BS_PUSHBUTTON | WS_TABSTOP, 0,
            ix + S(134), iy, S(128), uBtnH, kIdAboutDownloadBtn, state.uiFont));
        if (dlBtn) {
            EnableWindow(dlBtn, FALSE);
        }
        AddToTab(kTabAbout, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"リリースページを開く",
            BS_PUSHBUTTON | WS_TABSTOP, 0,
            ix + S(272), iy, S(148), uBtnH, kIdAboutOpenReleaseBtn, state.uiFont));

        iy += S(38);
        AddToTab(kTabAbout, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"「最新版を確認」を押すと、GitHub の最新リリースを確認します。\r\n（自動通信は行わず、ボタンを押したときだけ確認します）",
            SS_LEFT | SS_NOPREFIX, 0,
            ix, iy, gw - S(32), S(54), kIdAboutStatusText, state.helpFont));

        y += S(148);

        // 3. 設定ファイルグループ
        AddToTab(kTabAbout, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"設定ファイル",
            BS_GROUPBOX, 0, gx, y, gw, S(94), 0, state.uiFont));

        iy = y + S(28);
        AddToTab(kTabAbout, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"設定ファイル (uclock.ini) を開く",
            BS_PUSHBUTTON | WS_TABSTOP, 0,
            ix, iy, S(214), uBtnH, kIdAboutOpenIniBtn, state.uiFont));
        iy += S(34);
        AddToTab(kTabAbout, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ 詳細設定の編集やバックアップ用に uclock.ini を既定のエディタで開きます。",
            SS_LEFT | SS_NOPREFIX, 0,
            ix, iy, gw - S(32), S(18), 0, state.helpFont));
    }

    // ==========================================================================
    // 下部共通ボタン行 ＋ コピーライト
    // ==========================================================================
    const int btnY = paneY + paneH + S(12);
    const int btnH = S(30);
    const int btnW = S(88);
    const int btnGap = S(8);
    const int rightEnd = paneX + paneW;

    CreateChild(
        hwnd, state.hInstance, L"BUTTON", L"既定に戻す",
        BS_PUSHBUTTON | WS_TABSTOP, 0,
        margin, btnY, S(100), btnH, kIdResetBtn, state.uiFont);
    CreateChild(
        hwnd, state.hInstance, L"BUTTON", L"適用",
        BS_PUSHBUTTON | WS_TABSTOP, 0,
        rightEnd - btnW, btnY, btnW, btnH, kIdApplyBtn, state.uiFont);
    CreateChild(
        hwnd, state.hInstance, L"BUTTON", L"キャンセル",
        BS_PUSHBUTTON | WS_TABSTOP, 0,
        rightEnd - btnW * 2 - btnGap, btnY, btnW, btnH, IDCANCEL, state.uiFont);
    CreateChild(
        hwnd, state.hInstance, L"BUTTON", L"OK",
        BS_DEFPUSHBUTTON | WS_TABSTOP, 0,
        rightEnd - btnW * 3 - btnGap * 2, btnY, btnW, btnH, IDOK, state.uiFont);

    const std::wstring footerVer = std::wstring(L"UClock v") + kAppVersion + L"  \u00A9 2026 chiroru";
    CreateChild(
        hwnd, state.hInstance, L"STATIC", footerVer.c_str(),
        SS_RIGHT | SS_NOPREFIX, 0,
        margin, btnY + btnH + S(8), rightEnd - margin, S(18), kIdCopyrightText, state.helpFont);

    // 右ペイン切替フェードイン用の高速キャンバス（角丸枠線の内側に配置・初期非表示）
    const int fadeInset = S(kContentCardRadiusPx + 1);
    state.paneFadeHwnd = CreateWindowExW(
        0,
        kPaneFadeOverlayWndClass,
        L"",
        WS_CHILD,
        paneX + fadeInset, paneY + fadeInset, paneW - fadeInset * 2, paneH - fadeInset * 2,
        hwnd,
        nullptr,
        state.hInstance,
        &state);
}

void OpenAccentColorPicker(HWND hwnd, QuickActionState& state) {
    CHOOSECOLORW cc{};
    cc.lStructSize = sizeof(cc);
    cc.hwndOwner = hwnd;
    cc.rgbResult = state.GetEffectivePreviewAccent(hwnd);
    cc.lpCustColors = state.customPalette;
    cc.Flags = CC_FULLOPEN | CC_RGBINIT;

    if (ChooseColorW(&cc)) {
        state.customAccentColor = cc.rgbResult;
        state.suppressChangeEvents = true;
        SendMessageW(GetDlgItem(hwnd, kIdAccentModeCombo), CB_SETCURSEL, 1, 0);
        state.suppressChangeEvents = false;
        UpdateAccentUi(hwnd, state);
    }
}

void OpenPaletteSlotColorPicker(HWND hwnd, QuickActionState& state, int slotIdx) {
    if (slotIdx < 0 || slotIdx >= kColorPaletteSlots) return;
    COLORREF initial = RGB(0, 120, 212);
    TryParseHexToColorRef(state.paletteHex[static_cast<size_t>(slotIdx)], initial);

    CHOOSECOLORW cc{};
    cc.lStructSize = sizeof(cc);
    cc.hwndOwner = hwnd;
    cc.rgbResult = initial;
    cc.lpCustColors = state.customPalette;
    cc.Flags = CC_FULLOPEN | CC_RGBINIT;

    if (ChooseColorW(&cc)) {
        state.paletteHex[static_cast<size_t>(slotIdx)] = ColorRefToHex(cc.rgbResult);
        UpdatePaletteUi(hwnd, state);
    }
}

void StartUpdateCheckAsync(HWND hwnd, QuickActionState& state) {
    bool expected = false;
    if (!state.updateTaskRunning.compare_exchange_strong(expected, true)) {
        return;
    }
    if (state.updateWorkerThread.joinable()) {
        state.updateWorkerThread.join();
    }
    state.updateCancelCtx.Reset();

    if (HWND chkBtn = GetDlgItem(hwnd, kIdAboutCheckUpdateBtn)) EnableWindow(chkBtn, FALSE);
    if (HWND dlBtn = GetDlgItem(hwnd, kIdAboutDownloadBtn)) EnableWindow(dlBtn, FALSE);
    SetWindowTextW(GetDlgItem(hwnd, kIdAboutStatusText), L"GitHub で最新リリースを確認中...");

    state.updateWorkerThread = std::thread([hwnd, &state]() {
        UpdateCheckResult res = CheckLatestReleaseSync(kAppVersion, &state.updateCancelCtx);
        {
            std::lock_guard<std::mutex> lock(state.updateMutex);
            state.latestUpdateResult = std::move(res);
        }
        state.updateTaskRunning.store(false);
        if (!state.updateCancelCtx.IsCancelled() && IsWindow(hwnd)) {
            PostMessageW(hwnd, kMsgUpdateCheckDone, 0, 0);
        }
    });
}

void StartUpdateDownloadAsync(HWND hwnd, QuickActionState& state, const std::wstring& destPath) {
    std::wstring dlUrl;
    {
        std::lock_guard<std::mutex> lock(state.updateMutex);
        dlUrl = state.latestUpdateResult.assetDownloadUrl;
    }
    if (dlUrl.empty()) {
        return;
    }

    bool expected = false;
    if (!state.updateTaskRunning.compare_exchange_strong(expected, true)) {
        return;
    }
    if (state.updateWorkerThread.joinable()) {
        state.updateWorkerThread.join();
    }
    state.updateCancelCtx.Reset();

    if (HWND chkBtn = GetDlgItem(hwnd, kIdAboutCheckUpdateBtn)) EnableWindow(chkBtn, FALSE);
    if (HWND dlBtn = GetDlgItem(hwnd, kIdAboutDownloadBtn)) EnableWindow(dlBtn, FALSE);
    SetWindowTextW(GetDlgItem(hwnd, kIdAboutStatusText), L"最新版をダウンロード中... 0%");

    state.updateWorkerThread = std::thread([hwnd, &state, dlUrl, destPath]() {
        std::wstring err;
        const bool ok = DownloadFileWithProgressSync(
            dlUrl,
            destPath,
            state.updateCancelCtx,
            [hwnd, &state](int percent, uint64_t receivedBytes, uint64_t /*totalBytes*/) {
                std::wstring txt;
                if (percent >= 0) {
                    txt = L"最新版をダウンロード中... " + std::to_wstring(percent) + L"%";
                } else {
                    const uint64_t kb = receivedBytes / 1024;
                    txt = L"最新版をダウンロード中... (" + std::to_wstring(kb) + L" KB)";
                }
                {
                    std::lock_guard<std::mutex> lock(state.updateMutex);
                    state.downloadProgressText = std::move(txt);
                }
                if (!state.updateCancelCtx.IsCancelled() && IsWindow(hwnd)) {
                    PostMessageW(hwnd, kMsgDownloadProgress, 0, 0);
                }
            },
            err);
        {
            std::lock_guard<std::mutex> lock(state.updateMutex);
            state.downloadSucceeded = ok;
            state.downloadDestPath = destPath;
            state.downloadErrorText = std::move(err);
        }
        state.updateTaskRunning.store(false);
        if (!state.updateCancelCtx.IsCancelled() && IsWindow(hwnd)) {
            PostMessageW(hwnd, kMsgDownloadDone, 0, 0);
        }
    });
}

LRESULT CALLBACK QuickActionWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<QuickActionState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        state = reinterpret_cast<QuickActionState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));

        state->dpi = GetDpiForWindow(hwnd);
        if (state->dpi == 0) state->dpi = 96;
        state->cachedSystemAccent = GetWindowsAccentColorRef();

        RECT rc{ 0, 0, state->Scale(734), state->Scale(576) };
        const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
        const DWORD exStyle = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
        AdjustWindowRectExForDpi(&rc, style, FALSE, exStyle, state->dpi);

        const int winW = rc.right - rc.left;
        const int winH = rc.bottom - rc.top;
        RECT workArea{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
        const int posX = workArea.left + ((workArea.right - workArea.left) - winW) / 2;
        const int posY = workArea.top + ((workArea.bottom - workArea.top) - winH) / 2;
        SetWindowPos(hwnd, HWND_TOP, posX, posY, winW, winH, SWP_NOACTIVATE);

        BuildControls(hwnd, *state);
        state->baseConfig = ConfigManager::Load(state->iniPath);
        PopulateFromConfig(hwnd, *state, state->baseConfig);

        SetTimer(hwnd, kSnippetPreviewTimerId, kSnippetPreviewTimerMs, nullptr);
        return 0;
    }

    case WM_ERASEBKGND: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        if (state && hdc && state->tabPageBgBrush) {
            RECT clientRc{};
            GetClientRect(hwnd, &clientRc);
            FillRect(hdc, &clientRc, GetSysColorBrush(COLOR_BTNFACE));
            DrawRoundedCard(
                hdc,
                state->contentPaneRect,
                state->tabPageBgColor,
                kContentCardBorderColor,
                state->Scale(kContentCardRadiusPx),
                true);
            return 1;
        }
        break;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        if (state && hdc) {
            DrawRoundedCard(
                hdc,
                state->contentPaneRect,
                state->tabPageBgColor,
                kContentCardBorderColor,
                state->Scale(kContentCardRadiusPx),
                false);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case kMsgNavSelectionChanged:
        if (state) {
            SwitchActiveTab(hwnd, *state, static_cast<int>(wParam), true);
        }
        return 0;

    case kMsgSwitchTab:
        if (state) {
            SwitchActiveTab(hwnd, *state, static_cast<int>(wParam), true);
        }
        return 0;

    case kMsgUpdateCheckDone:
        if (state) {
            UpdateCheckResult res;
            {
                std::lock_guard<std::mutex> lock(state->updateMutex);
                res = state->latestUpdateResult;
            }
            if (HWND chkBtn = GetDlgItem(hwnd, kIdAboutCheckUpdateBtn)) EnableWindow(chkBtn, TRUE);
            const bool canDirectDl = (res.success && res.hasUpdate && !res.assetDownloadUrl.empty());
            if (HWND dlBtn = GetDlgItem(hwnd, kIdAboutDownloadBtn)) EnableWindow(dlBtn, canDirectDl ? TRUE : FALSE);

            std::wstring statusMsg;
            if (!res.success) {
                statusMsg = res.errorMessage.empty() ? L"最新版の取得に失敗しました。" : res.errorMessage;
            } else if (res.hasUpdate) {
                statusMsg = L"新しいバージョン（" + res.latestTag + L"）が公開されています！\r\n"
                            L"「最新版を DL...」から ZIP を直接保存するか、リリースページから確認できます。";
            } else {
                statusMsg = L"最新バージョン（v" + std::wstring(kAppVersion) + L"）をお使いです。";
            }
            SetWindowTextW(GetDlgItem(hwnd, kIdAboutStatusText), statusMsg.c_str());
        }
        return 0;

    case kMsgDownloadProgress:
        if (state) {
            std::wstring txt;
            {
                std::lock_guard<std::mutex> lock(state->updateMutex);
                txt = state->downloadProgressText;
            }
            SetWindowTextW(GetDlgItem(hwnd, kIdAboutStatusText), txt.c_str());
        }
        return 0;

    case kMsgDownloadDone:
        if (state) {
            bool ok = false;
            std::wstring destPath;
            std::wstring err;
            bool canRetryDl = false;
            {
                std::lock_guard<std::mutex> lock(state->updateMutex);
                ok = state->downloadSucceeded;
                destPath = state->downloadDestPath;
                err = state->downloadErrorText;
                canRetryDl = (state->latestUpdateResult.success &&
                              state->latestUpdateResult.hasUpdate &&
                              !state->latestUpdateResult.assetDownloadUrl.empty());
            }
            if (HWND chkBtn = GetDlgItem(hwnd, kIdAboutCheckUpdateBtn)) EnableWindow(chkBtn, TRUE);
            if (HWND dlBtn = GetDlgItem(hwnd, kIdAboutDownloadBtn)) EnableWindow(dlBtn, canRetryDl ? TRUE : FALSE);

            if (ok) {
                SetWindowTextW(
                    GetDlgItem(hwnd, kIdAboutStatusText),
                    (L"保存が完了しました:\r\n" + destPath).c_str());
                const int ans = MessageBoxW(
                    hwnd,
                    (L"最新版のダウンロードが完了しました。\n保存先フォルダを開きますか？\n\n" + destPath).c_str(),
                    L"UClock - ダウンロード完了",
                    MB_YESNO | MB_ICONINFORMATION);
                if (ans == IDYES) {
                    const std::wstring arg = L"/select,\"" + destPath + L"\"";
                    ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
                }
            } else {
                SetWindowTextW(
                    GetDlgItem(hwnd, kIdAboutStatusText),
                    (err.empty() ? L"ダウンロードに失敗しました。" : err).c_str());
            }
        }
        return 0;

    case kMsgPaneFinishTransition:
        if (state && state->paneFading) {
            FinishRightPaneTransition(hwnd, *state);
        }
        return 0;

    case WM_ENTERSIZEMOVE:
        if (state && state->IsAnimating()) {
            // ドラッグやリサイズ開始時はモーダルループへ入るため進行中のアニメを綺麗に完了させる
            if (state->nav.animating || state->nav.easterAnimating) {
                state->nav.curTop = state->nav.targetTop;
                state->nav.curBottom = state->nav.targetBottom;
                state->nav.animating = false;
                state->nav.easterProgress = state->nav.easterTargetProgress;
                state->nav.easterAnimating = false;
                if (HWND navHwnd = GetDlgItem(hwnd, kIdNavList)) {
                    InvalidateRect(navHwnd, nullptr, FALSE);
                }
            }
            if (state->paneFading) {
                FinishRightPaneTransition(hwnd, *state);
            }
        }
        break;

    case WM_DWMCOLORIZATIONCOLORCHANGED:
        if (state) {
            state->cachedSystemAccent = GetWindowsAccentColorRef();
            UpdateAccentUi(hwnd, *state);
        }
        return 0;

    case WM_TIMER:
        if (state && wParam == kSnippetPreviewTimerId) {
            if (state->activeTab == kTabClockFormat) {
                UpdateClockPreviewText(hwnd, *state);
                return 0;
            }
            if (state->activeTab == kTabSnippet) {
                UpdateSnippetPreview(hwnd, *state);
                return 0;
            }
        }
        if (state && wParam == kPaletteCopyFeedbackTimerId) {
            KillTimer(hwnd, kPaletteCopyFeedbackTimerId);
            state->copiedPaletteFeedbackIdx = -1;
            UpdatePaletteUi(hwnd, *state);
            return 0;
        }
        break;

    case kMsgReloadPalette:
        if (state) {
            if (state->paneFading) {
                FinishRightPaneTransition(hwnd, *state);
            }
            KillTimer(hwnd, kPaletteCopyFeedbackTimerId);
            const UClockConfig latestCfg = ConfigManager::Load(state->iniPath);
            state->paletteHex = latestCfg.colorPalette;
            state->copiedPaletteFeedbackIdx = -1;
            UpdatePaletteUi(hwnd, *state);
        }
        return 0;

    case WM_MEASUREITEM: {
        auto* mis = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
        if (mis && mis->CtlID == kIdFontFamilyCombo) {
            UINT dpi = state ? state->dpi : GetDpiForWindow(hwnd);
            if (dpi == 0) dpi = 96;
            mis->itemHeight = state
                ? static_cast<UINT>(state->Scale(24))
                : static_cast<UINT>(MulDiv(24, static_cast<int>(dpi) * 115, 96 * 100));
            return TRUE;
        }
        break;
    }

    case WM_DRAWITEM: {
        auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (!state || !dis) break;

        // タブ 0: 時計の書式リアルタイムプレビュー
        if (dis->CtlID == kIdClockPreviewText) {
            const int w = dis->rcItem.right - dis->rcItem.left;
            const int h = dis->rcItem.bottom - dis->rcItem.top;
            if (w > 0 && h > 0) {
                HDC memDc = CreateCompatibleDC(dis->hDC);
                HBITMAP memBmp = CreateCompatibleBitmap(dis->hDC, w, h);
                if (memDc && memBmp) {
                    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);
                    RECT localRc{ 0, 0, w, h };
                    FillRect(memDc, &localRc, state->previewBgBrush);

                    HFONT font = state->clockPreviewFont ? state->clockPreviewFont : state->uiFont;
                    HGDIOBJ oldFont = SelectObject(memDc, font);
                    SetTextColor(memDc, RGB(255, 255, 255));
                    SetBkMode(memDc, TRANSPARENT);

                    RECT calcRc = localRc;
                    const int textH = DrawTextW(
                        memDc,
                        state->clockPreviewText.c_str(),
                        static_cast<int>(state->clockPreviewText.size()),
                        &calcRc,
                        DT_CENTER | DT_NOPREFIX | DT_CALCRECT);

                    RECT drawRc = localRc;
                    drawRc.top = (h - textH) / 2;
                    drawRc.bottom = drawRc.top + textH;
                    DrawTextW(
                        memDc,
                        state->clockPreviewText.c_str(),
                        static_cast<int>(state->clockPreviewText.size()),
                        &drawRc,
                        DT_CENTER | DT_NOPREFIX);

                    SelectObject(memDc, oldFont);
                    BitBlt(dis->hDC, dis->rcItem.left, dis->rcItem.top, w, h, memDc, 0, 0, SRCCOPY);
                    SelectObject(memDc, oldBmp);
                }
                if (memBmp) DeleteObject(memBmp);
                if (memDc) DeleteDC(memDc);
            }
            return TRUE;
        }

        // タブ 0: フォント選択ドロップダウン（各書体でオーナードロー表示）
        if (dis->CtlID == kIdFontFamilyCombo) {
            if (dis->itemID == static_cast<UINT>(-1)) {
                return TRUE;
            }
            const bool isSelected = (dis->itemState & ODS_SELECTED) != 0;
            const COLORREF bgColor = GetSysColor(isSelected ? COLOR_HIGHLIGHT : COLOR_WINDOW);
            const COLORREF textColor = GetSysColor(isSelected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT);

            HBRUSH bgBrush = CreateSolidBrush(bgColor);
            FillRect(dis->hDC, &dis->rcItem, bgBrush);
            DeleteObject(bgBrush);

            if (dis->itemID < state->fontEntries.size()) {
                const FontEntry& entry = state->fontEntries[dis->itemID];
                const std::wstring displayText =
                    entry.name.empty() ? L"（標準フォントを維持）" : entry.name;
                HFONT itemFont = (entry.name.empty() || entry.isSymbol)
                    ? state->uiFont
                    : GetOrCreateComboItemFont(*state, entry.name);

                HGDIOBJ oldFont = SelectObject(dis->hDC, itemFont);
                SetTextColor(dis->hDC, textColor);
                SetBkMode(dis->hDC, TRANSPARENT);

                RECT textRect = dis->rcItem;
                textRect.left += state->Scale(5);
                textRect.right -= state->Scale(4);
                DrawTextW(
                    dis->hDC,
                    displayText.c_str(),
                    static_cast<int>(displayText.size()),
                    &textRect,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                SelectObject(dis->hDC, oldFont);
            }

            if ((dis->itemState & ODS_FOCUS) != 0) {
                DrawFocusRect(dis->hDC, &dis->rcItem);
            }
            return TRUE;
        }

        // タブ 8: UClock についてのアプリアイコン描画
        if (dis->CtlID == kIdAboutIconBox) {
            FillRect(dis->hDC, &dis->rcItem, state->tabPageBgBrush);
            if (state->aboutBigIcon) {
                const int w = dis->rcItem.right - dis->rcItem.left;
                const int h = dis->rcItem.bottom - dis->rcItem.top;
                DrawIconEx(dis->hDC, dis->rcItem.left, dis->rcItem.top, state->aboutBigIcon, w, h, 0, nullptr, DI_NORMAL);
            }
            return TRUE;
        }

        // 絵の具パレット丸色見本（スロット 1〜5）
        if (dis->CtlID >= static_cast<UINT>(kIdPaletteSwatchBase) &&
            dis->CtlID < static_cast<UINT>(kIdPaletteSwatchBase + kColorPaletteSlots)) {
            const int idx = static_cast<int>(dis->CtlID) - kIdPaletteSwatchBase;
            const int w = dis->rcItem.right - dis->rcItem.left;
            const int h = dis->rcItem.bottom - dis->rcItem.top;
            if (w > 0 && h > 0) {
                HDC memDc = CreateCompatibleDC(dis->hDC);
                HBITMAP memBmp = CreateCompatibleBitmap(dis->hDC, w, h);
                if (memDc && memBmp) {
                    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);
                    RECT localRc{ 0, 0, w, h };
                    FillRect(memDc, &localRc, state->tabPageBgBrush);

                    COLORREF col = RGB(220, 220, 220);
                    const bool hasColor = TryParseHexToColorRef(state->paletteHex[static_cast<size_t>(idx)], col);

                    const int pad = state->Scale(2);
                    HPEN pen = hasColor
                        ? CreatePen(PS_SOLID, std::max(1, state->Scale(1)), RGB(120, 120, 120))
                        : CreatePen(PS_DOT, 1, RGB(155, 155, 155));
                    HBRUSH br = hasColor
                        ? CreateSolidBrush(col)
                        : CreateSolidBrush(RGB(238, 238, 238));
                    HGDIOBJ oldPen = SelectObject(memDc, pen);
                    HGDIOBJ oldBr = SelectObject(memDc, br);
                    SetBkColor(memDc, state->tabPageBgColor);
                    Ellipse(memDc, pad, pad, w - pad, h - pad);
                    SelectObject(memDc, oldBr);
                    SelectObject(memDc, oldPen);
                    DeleteObject(br);
                    DeleteObject(pen);

                    if (!hasColor) {
                        HGDIOBJ oldF = SelectObject(memDc, state->helpFont);
                        SetBkMode(memDc, TRANSPARENT);
                        SetTextColor(memDc, RGB(130, 130, 130));
                        const std::wstring numStr = std::to_wstring(idx + 1);
                        DrawTextW(memDc, numStr.c_str(), -1, &localRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                        SelectObject(memDc, oldF);
                    }

                    BitBlt(dis->hDC, dis->rcItem.left, dis->rcItem.top, w, h, memDc, 0, 0, SRCCOPY);
                    SelectObject(memDc, oldBmp);
                }
                if (memBmp) DeleteObject(memBmp);
                if (memDc) DeleteDC(memDc);
            }
            return TRUE;
        }

        // 定型テキストスロットのモノクロ線画アイコンドロップダウン描画
        if (dis->CtlID >= static_cast<UINT>(kIdSlotIconBase) &&
            dis->CtlID < static_cast<UINT>(kIdSlotIconBase + kMaxSnippetSlots)) {
            if (dis->itemID == static_cast<UINT>(-1) ||
                dis->itemID >= std::size(kFluentIconPresets)) {
                return TRUE;
            }
            const bool selected = (dis->itemState & ODS_SELECTED) != 0;
            const bool isEditField = (dis->itemState & ODS_COMBOBOXEDIT) != 0;
            const COLORREF bg = selected ? GetSysColor(COLOR_HIGHLIGHT) : GetSysColor(COLOR_WINDOW);
            const COLORREF fg = selected ? GetSysColor(COLOR_HIGHLIGHTTEXT) : GetSysColor(COLOR_WINDOWTEXT);

            HBRUSH bgBr = CreateSolidBrush(bg);
            FillRect(dis->hDC, &dis->rcItem, bgBr);
            DeleteObject(bgBr);

            SetBkMode(dis->hDC, TRANSPARENT);
            SetTextColor(dis->hDC, fg);

            const auto& preset = kFluentIconPresets[dis->itemID];
            if (isEditField) {
                HGDIOBJ oldF = SelectObject(dis->hDC, state->fluentIconFont ? state->fluentIconFont : state->uiFont);
                DrawTextW(dis->hDC, preset.glyph, -1, &dis->rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                SelectObject(dis->hDC, oldF);
            } else {
                RECT iconRc = dis->rcItem;
                iconRc.left += state->Scale(6);
                iconRc.right = iconRc.left + state->Scale(22);
                HGDIOBJ oldF = SelectObject(dis->hDC, state->fluentIconFont ? state->fluentIconFont : state->uiFont);
                DrawTextW(dis->hDC, preset.glyph, -1, &iconRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                SelectObject(dis->hDC, oldF);

                RECT lblRc = dis->rcItem;
                lblRc.left = iconRc.right + state->Scale(6);
                HGDIOBJ oldU = SelectObject(dis->hDC, state->uiFont);
                DrawTextW(dis->hDC, preset.label, -1, &lblRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                SelectObject(dis->hDC, oldU);
            }
            return TRUE;
        }

        if (dis->CtlID == kIdShortcutKeycaps) {
            const int w = dis->rcItem.right - dis->rcItem.left;
            const int h = dis->rcItem.bottom - dis->rcItem.top;
            if (w > 0 && h > 0) {
                HDC memDc = CreateCompatibleDC(dis->hDC);
                HBITMAP memBmp = CreateCompatibleBitmap(dis->hDC, w, h);
                if (memDc && memBmp) {
                    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);
                    RECT localRc{ 0, 0, w, h };
                    FillRect(memDc, &localRc, state->tabPageBgBrush);

                    const COLORREF accent = state->GetEffectivePreviewAccent(hwnd);
                    const auto blend = [](COLORREF a, COLORREF b, double t) -> COLORREF {
                        return RGB(
                            static_cast<BYTE>(std::lround(GetRValue(a) * (1.0 - t) + GetRValue(b) * t)),
                            static_cast<BYTE>(std::lround(GetGValue(a) * (1.0 - t) + GetGValue(b) * t)),
                            static_cast<BYTE>(std::lround(GetBValue(a) * (1.0 - t) + GetBValue(b) * t)));
                    };

                    ShortcutKeycapStyle capStyle;
                    capStyle.bgColor = blend(accent, RGB(255, 255, 255), 0.88);
                    capStyle.borderColor = blend(accent, RGB(0, 0, 0), 0.08);
                    capStyle.textColor = blend(accent, RGB(0, 0, 0), 0.28);
                    capStyle.heightPx = state->Scale(28);
                    capStyle.minWidthPx = state->Scale(30);
                    capStyle.padXPx = state->Scale(10);
                    capStyle.gapPx = state->Scale(6);
                    capStyle.radiusPx = state->Scale(6);
                    capStyle.borderWidthPx = 1.15f;
                    capStyle.centerHorizontally = false;

                    const std::vector<std::wstring> tokens = ShortcutExecutor::ParseDisplayTokens(state->shortcutKeys);
                    DrawShortcutKeycaps(
                        memDc,
                        localRc,
                        tokens,
                        state->shortcutKeycapFont ? state->shortcutKeycapFont : state->uiFont,
                        capStyle);

                    BitBlt(dis->hDC, dis->rcItem.left, dis->rcItem.top, w, h, memDc, 0, 0, SRCCOPY);
                    SelectObject(memDc, oldBmp);
                }
                if (memBmp) DeleteObject(memBmp);
                if (memDc) DeleteDC(memDc);
            }
            return TRUE;
        }

        if (dis->CtlID == kIdShortcutEditBtn) {
            const int w = dis->rcItem.right - dis->rcItem.left;
            const int h = dis->rcItem.bottom - dis->rcItem.top;
            if (w > 0 && h > 0) {
                HDC memDc = CreateCompatibleDC(dis->hDC);
                HBITMAP memBmp = CreateCompatibleBitmap(dis->hDC, w, h);
                if (memDc && memBmp) {
                    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);
                    RECT localRc{ 0, 0, w, h };
                    FillRect(memDc, &localRc, state->tabPageBgBrush);

                    const bool pressed = (dis->itemState & ODS_SELECTED) != 0;
                    if (pressed || state->shortcutEditHover) {
                        DrawRoundedCard(
                            memDc,
                            localRc,
                            pressed ? RGB(230, 233, 238) : RGB(238, 240, 244),
                            RGB(216, 220, 226),
                            state->Scale(5),
                            true);
                    }

                    SetBkMode(memDc, TRANSPARENT);
                    SetTextColor(memDc, RGB(64, 64, 64));
                    HGDIOBJ oldF = SelectObject(memDc, state->fluentIconFont ? state->fluentIconFont : state->uiFont);
                    DrawTextW(memDc, L"\uE70F", 1, &localRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(memDc, oldF);

                    BitBlt(dis->hDC, dis->rcItem.left, dis->rcItem.top, w, h, memDc, 0, 0, SRCCOPY);
                    SelectObject(memDc, oldBmp);
                }
                if (memBmp) DeleteObject(memBmp);
                if (memDc) DeleteDC(memDc);
            }
            return TRUE;
        }

        if (dis->CtlID == kIdAccentSwatch) {
            const COLORREF col = state->GetEffectivePreviewAccent(hwnd);
            HBRUSH br = CreateSolidBrush(col);
            FillRect(dis->hDC, &dis->rcItem, br);
            DeleteObject(br);
            HBRUSH borderBr = CreateSolidBrush(RGB(130, 130, 130));
            FrameRect(dis->hDC, &dis->rcItem, borderBr);
            DeleteObject(borderBr);
            return TRUE;
        }

        if (dis->CtlID == kIdSnippetPreview) {
            const int w = dis->rcItem.right - dis->rcItem.left;
            const int h = dis->rcItem.bottom - dis->rcItem.top;
            if (w > 0 && h > 0) {
                HDC memDc = CreateCompatibleDC(dis->hDC);
                HBITMAP memBmp = CreateCompatibleBitmap(dis->hDC, w, h);
                if (memDc && memBmp) {
                    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);
                    RECT localRc{ 0, 0, w, h };
                    FillRect(memDc, &localRc, state->previewBgBrush);

                    HGDIOBJ oldFont = SelectObject(memDc, state->uiFont);
                    SetTextColor(memDc, RGB(245, 245, 245));
                    SetBkMode(memDc, TRANSPARENT);

                    RECT drawRc{ state->Scale(8), state->Scale(6), w - state->Scale(8), h - state->Scale(6) };
                    DrawTextW(
                        memDc,
                        state->previewText.c_str(),
                        static_cast<int>(state->previewText.size()),
                        &drawRc,
                        DT_LEFT | DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX | DT_END_ELLIPSIS);

                    SelectObject(memDc, oldFont);
                    BitBlt(dis->hDC, dis->rcItem.left, dis->rcItem.top, w, h, memDc, 0, 0, SRCCOPY);
                    SelectObject(memDc, oldBmp);
                }
                if (memBmp) DeleteObject(memBmp);
                if (memDc) DeleteDC(memDc);
            }
            return TRUE;
        }
        break;
    }

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        if (state) {
            HWND ctrl = reinterpret_cast<HWND>(lParam);
            HDC hdc = reinterpret_cast<HDC>(wParam);
            if (ctrl == GetDlgItem(hwnd, kIdCopyrightText)) {
                SetTextColor(hdc, RGB(115, 115, 115));
                SetBkMode(hdc, TRANSPARENT);
                return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
            }
            const int ctrlId = GetDlgCtrlID(ctrl);
            if (ctrlId == kIdAboutOpenGitHubBtn) {
                SetTextColor(hdc, RGB(0, 102, 204));
                SetBkMode(hdc, TRANSPARENT);
                SetBkColor(hdc, state->tabPageBgColor);
                return reinterpret_cast<LRESULT>(state->tabPageBgBrush);
            }
            if (ctrlId == kIdAboutVersionLabel || ctrlId == kIdAboutDescLabel) {
                SetTextColor(hdc, RGB(96, 96, 96));
                SetBkMode(hdc, TRANSPARENT);
                SetBkColor(hdc, state->tabPageBgColor);
                return reinterpret_cast<LRESULT>(state->tabPageBgBrush);
            }
            if (ctrlId == kIdResetBtn || ctrlId == kIdApplyBtn || ctrlId == IDOK || ctrlId == IDCANCEL) {
                SetBkMode(hdc, TRANSPARENT);
                return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
            }
            SetBkMode(hdc, TRANSPARENT);
            SetBkColor(hdc, state->tabPageBgColor);
            return reinterpret_cast<LRESULT>(state->tabPageBgBrush);
        }
        break;
    }

    case WM_SETCURSOR: {
        const HWND target = reinterpret_cast<HWND>(wParam);
        const bool onEditBtn = (target == GetDlgItem(hwnd, kIdShortcutEditBtn));
        if (state && state->shortcutEditHover != onEditBtn) {
            state->shortcutEditHover = onEditBtn;
            if (HWND editBtn = GetDlgItem(hwnd, kIdShortcutEditBtn)) {
                InvalidateRect(editBtn, nullptr, FALSE);
            }
        }
        if (target == GetDlgItem(hwnd, kIdAboutOpenGitHubBtn) ||
            target == GetDlgItem(hwnd, kIdShortcutKeycaps) ||
            onEditBtn) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        break;
    }

    case WM_COMMAND: {
        if (!state) break;
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);

        if (id == IDOK && code == BN_CLICKED) {
            if (SaveAndApply(hwnd, *state)) {
                DestroyWindow(hwnd);
            }
            return 0;
        }
        if (id == IDCANCEL && code == BN_CLICKED) {
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == kIdApplyBtn && code == BN_CLICKED) {
            SaveAndApply(hwnd, *state);
            return 0;
        }
        if (id == kIdResetBtn && code == BN_CLICKED) {
            if (state->activeTab >= 0 && state->activeTab < kTabCount && state->activeTab != kTabAbout) {
                const std::wstring tabLabel = kNavItems[state->activeTab].label;
                const std::wstring confirmMsg = L"「" + tabLabel + L"」設定を初期化しますか？";
                const int ans = MessageBoxW(
                    hwnd,
                    confirmMsg.c_str(),
                    L"UClock - 設定の初期化",
                    MB_YESNO | MB_ICONQUESTION);
                if (ans == IDYES) {
                    ResetActiveTabToDefaults(hwnd, *state);
                }
            }
            return 0;
        }
        if (id == kIdAboutCheckUpdateBtn && code == BN_CLICKED) {
            StartUpdateCheckAsync(hwnd, *state);
            return 0;
        }
        if (id == kIdAboutDownloadBtn && code == BN_CLICKED) {
            std::wstring assetName;
            {
                std::lock_guard<std::mutex> lock(state->updateMutex);
                assetName = state->latestUpdateResult.assetName;
            }
            std::wstring destPath;
            if (PromptSaveZipPath(hwnd, assetName, destPath)) {
                StartUpdateDownloadAsync(hwnd, *state, destPath);
            }
            return 0;
        }
        if (id == kIdAboutOpenReleaseBtn && code == BN_CLICKED) {
            std::wstring url = kReleasesUrl;
            {
                std::lock_guard<std::mutex> lock(state->updateMutex);
                if (!state->latestUpdateResult.releaseUrl.empty()) {
                    url = state->latestUpdateResult.releaseUrl;
                }
            }
            ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        if (id == kIdAboutOpenGitHubBtn && (code == STN_CLICKED || code == BN_CLICKED)) {
            ShellExecuteW(nullptr, L"open", kRepoUrl, nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        if (id == kIdAboutOpenIniBtn && code == BN_CLICKED) {
            ShellExecuteW(nullptr, L"open", state->iniPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        if (id == kIdAccentSwatch && code == STN_CLICKED) {
            OpenAccentColorPicker(hwnd, *state);
            return 0;
        }
        if (id == kIdChargeMeasureBtn && code == BN_CLICKED) {
            int measured = 0;
            const COLORREF previewAccent = state->GetEffectivePreviewAccent(hwnd);
            if (ShowChargeCalibratorDialog(hwnd, state->hInstance, previewAccent, measured)) {
                state->suppressChangeEvents = true;
                SetWindowTextW(GetDlgItem(hwnd, kIdChargeThresholdEdit), std::to_wstring(measured).c_str());
                state->suppressChangeEvents = false;
                UpdateChargeNotchLabel(hwnd);
            }
            return 0;
        }

        // ショートカット: キートップまたは鉛筆ボタンクリック -> 専用入力ダイアログを開く
        if ((id == kIdShortcutKeycaps && code == STN_CLICKED) ||
            (id == kIdShortcutEditBtn && code == BN_CLICKED)) {
            std::wstring captured;
            const COLORREF previewAccent = state->GetEffectivePreviewAccent(hwnd);
            if (ShowShortcutCaptureDialog(hwnd, state->hInstance, previewAccent, state->shortcutKeys, captured)) {
                state->shortcutKeys = captured;
                UpdateShortcutUi(hwnd, *state);
            }
            return 0;
        }
        // ショートカット: プリセット選択
        if (id == kIdShortcutPresetCombo && code == CBN_SELCHANGE) {
            if (!state->suppressChangeEvents) {
                const LRESULT sel = SendMessageW(GetDlgItem(hwnd, kIdShortcutPresetCombo), CB_GETCURSEL, 0, 0);
                if (sel >= 1 && sel <= static_cast<LRESULT>(std::size(kShortcutPresets))) {
                    state->shortcutKeys = kShortcutPresets[sel - 1];
                    UpdateShortcutUi(hwnd, *state);
                }
            }
            return 0;
        }

        // カラーコード形式の変更 -> パレット表示を即座に選択書式へ変換
        if (id == kIdEyedropperCopyFormatCombo && code == CBN_SELCHANGE) {
            if (!state->suppressChangeEvents) {
                UpdatePaletteUi(hwnd, *state);
            }
            return 0;
        }
        // パレット色見本クリック -> カラーチャートで色を設定
        if (id >= kIdPaletteSwatchBase && id < kIdPaletteSwatchBase + kColorPaletteSlots && code == STN_CLICKED) {
            OpenPaletteSlotColorPicker(hwnd, *state, id - kIdPaletteSwatchBase);
            return 0;
        }
        // パレット個別コピー（選択中のコピー書式へ変換してコピー）
        if (id >= kIdPaletteCopyBase && id < kIdPaletteCopyBase + kColorPaletteSlots && code == BN_CLICKED) {
            const int idx = id - kIdPaletteCopyBase;
            const std::wstring& hex = state->paletteHex[static_cast<size_t>(idx)];
            const LRESULT fmtSel = SendMessageW(GetDlgItem(hwnd, kIdEyedropperCopyFormatCombo), CB_GETCURSEL, 0, 0);
            const EyedropperColorFormat copyFmt = EyedropperColorFormatFromInt(static_cast<int32_t>(fmtSel));
            const std::wstring formatted = FormatColorValueFromHex(hex, copyFmt);
            if (!hex.empty() && CopyUnicodeToClipboard(hwnd, formatted)) {
                state->copiedPaletteFeedbackIdx = idx;
                UpdatePaletteUi(hwnd, *state);
                SetTimer(hwnd, kPaletteCopyFeedbackTimerId, 1000, nullptr);
            }
            return 0;
        }
        // パレット個別クリア
        if (id >= kIdPaletteClearBase && id < kIdPaletteClearBase + kColorPaletteSlots && code == BN_CLICKED) {
            const int idx = id - kIdPaletteClearBase;
            state->paletteHex[static_cast<size_t>(idx)].clear();
            if (state->copiedPaletteFeedbackIdx == idx) {
                KillTimer(hwnd, kPaletteCopyFeedbackTimerId);
                state->copiedPaletteFeedbackIdx = -1;
            }
            UpdatePaletteUi(hwnd, *state);
            return 0;
        }
        // パレット全クリア
        if (id == kIdPaletteClearAllBtn && code == BN_CLICKED) {
            KillTimer(hwnd, kPaletteCopyFeedbackTimerId);
            state->copiedPaletteFeedbackIdx = -1;
            for (auto& hex : state->paletteHex) {
                hex.clear();
            }
            UpdatePaletteUi(hwnd, *state);
            return 0;
        }
        // ピン留めをすべて解除
        if (id == kIdWindowPinUnpinAllBtn && code == BN_CLICKED) {
            uclock::ipc::SendUnpinWindowCommand(0);
            return 0;
        }

        // スロット行の「＋」挿入ボタン
        if (id >= kIdSlotAddBase && id < kIdSlotAddBase + kMaxSnippetSlots && code == BN_CLICKED) {
            const int row = id - kIdSlotAddBase;
            ReadSlotsFromControls(hwnd, *state);
            if (static_cast<int>(state->slots.size()) < kMaxSnippetSlots) {
                const size_t insertPos = std::min(state->slots.size(), static_cast<size_t>(row + 1));
                state->slots.insert(
                    state->slots.begin() + static_cast<ptrdiff_t>(insertPos),
                    SnippetSlot{ L"\uE8C8", L"" });
                state->activePreviewSlotIndex = static_cast<int>(insertPos);
                RefreshSlotRowsUi(hwnd, *state);
                SetFocus(GetDlgItem(hwnd, kIdSlotTextBase + static_cast<int>(insertPos)));
            }
            return 0;
        }

        // スロット行の「－」削除ボタン
        if (id >= kIdSlotRemoveBase && id < kIdSlotRemoveBase + kMaxSnippetSlots && code == BN_CLICKED) {
            const int row = id - kIdSlotRemoveBase;
            ReadSlotsFromControls(hwnd, *state);
            if (static_cast<int>(state->slots.size()) > kMinSnippetSlots &&
                row >= 0 && row < static_cast<int>(state->slots.size())) {
                state->slots.erase(state->slots.begin() + row);
                state->activePreviewSlotIndex = std::clamp(row, 0, static_cast<int>(state->slots.size()) - 1);
                RefreshSlotRowsUi(hwnd, *state);
            }
            return 0;
        }

        if (state->suppressChangeEvents) {
            return 0;
        }

        // タブ 0: 時計の書式変更イベント
        if (id == kIdClockPresetCombo && code == CBN_SELCHANGE) {
            HWND presetCombo = GetDlgItem(hwnd, kIdClockPresetCombo);
            const LRESULT sel = SendMessageW(presetCombo, CB_GETCURSEL, 0, 0);
            if (sel > 0 && sel < static_cast<LRESULT>(std::size(kClockPresets))) {
                state->suppressChangeEvents = true;
                SetWindowTextW(GetDlgItem(hwnd, kIdClockPatternEdit), kClockPresets[sel].pattern);
                const bool isEn = (_wcsicmp(kClockPresets[sel].locale, L"en") == 0);
                SendMessageW(GetDlgItem(hwnd, kIdClockLocaleCombo), CB_SETCURSEL, isEn ? 1 : 0, 0);
                state->suppressChangeEvents = false;
                UpdateClockPreviewText(hwnd, *state);
            }
            return 0;
        }
        if ((id == kIdClockPatternEdit && code == EN_CHANGE) ||
            (id == kIdClockLocaleCombo && code == CBN_SELCHANGE)) {
            UpdateClockPreviewText(hwnd, *state);
            return 0;
        }
        if ((id == kIdFontFamilyCombo && code == CBN_SELCHANGE) ||
            (id == kIdClockFontSizeEdit && code == EN_CHANGE) ||
            (id == kIdClockFontWeightCombo && code == CBN_SELCHANGE)) {
            RebuildClockPreviewFont(hwnd, *state);
            UpdateClockPreviewText(hwnd, *state, true);
            return 0;
        }

        if (id == kIdAccentModeCombo && code == CBN_SELCHANGE) {
            UpdateAccentUi(hwnd, *state);
            return 0;
        }
        if (id >= kIdSlotTextBase && id < kIdSlotTextBase + kMaxSnippetSlots) {
            if (code == EN_SETFOCUS || code == EN_CHANGE) {
                state->activePreviewSlotIndex = id - kIdSlotTextBase;
                UpdateSnippetPreview(hwnd, *state, true);
                return 0;
            }
        }
        if (id >= kIdSlotIconBase && id < kIdSlotIconBase + kMaxSnippetSlots) {
            if (code == CBN_SETFOCUS || code == CBN_SELCHANGE) {
                state->activePreviewSlotIndex = id - kIdSlotIconBase;
                UpdateSnippetPreview(hwnd, *state, true);
                return 0;
            }
        }
        if (id == kIdChargeThresholdEdit && code == EN_CHANGE) {
            UpdateChargeNotchLabel(hwnd);
            return 0;
        }
        break;
    }

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, kSnippetPreviewTimerId);
        KillTimer(hwnd, kPaletteCopyFeedbackTimerId);
        if (state) {
            state->nav.animating = false;
            state->nav.easterAnimating = false;
            state->paneFading = false;
            state->StopUpdateWorker();
        }
        {
            std::lock_guard<std::mutex> lock(g_qaWindowMutex);
            if (g_qaActiveHwnd == hwnd) {
                g_qaActiveHwnd = nullptr;
            }
        }
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void RunQuickActionUiThread(
    HINSTANCE hInstance,
    std::wstring iniPath,
    std::function<void()> onConfigSaved,
    int initialTab) {
    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    ScopedGdiplus gdiplusGuard;

    HICON hBigIcon = static_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    HICON hSmallIcon = static_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));

    WNDCLASSEXW navWc{};
    navWc.cbSize = sizeof(navWc);
    navWc.lpfnWndProc = NavSidebarWndProc;
    navWc.hInstance = hInstance;
    navWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    navWc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    navWc.lpszClassName = kNavSidebarWndClass;
    RegisterClassExW(&navWc);

    WNDCLASSEXW fadeWc{};
    fadeWc.cbSize = sizeof(fadeWc);
    fadeWc.lpfnWndProc = PaneFadeOverlayWndProc;
    fadeWc.hInstance = hInstance;
    fadeWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    fadeWc.lpszClassName = kPaneFadeOverlayWndClass;
    RegisterClassExW(&fadeWc);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = QuickActionWndProc;
    wc.hInstance = hInstance;
    wc.hIcon = hBigIcon;
    wc.hIconSm = hSmallIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kQuickActionWndClass;
    RegisterClassExW(&wc);

    auto state = std::make_unique<QuickActionState>();
    state->hInstance = hInstance;
    state->iniPath = std::move(iniPath);
    state->onConfigSaved = std::move(onConfigSaved);
    state->activeTab = std::clamp(initialTab, 0, kTabCount - 1);

    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_COMPOSITED,
        kQuickActionWndClass,
        L"UClock - 設定",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 734, 576,
        nullptr,
        nullptr,
        hInstance,
        state.get());

    if (!hwnd) {
        Logger::Error(L"クイックアクション設定ウィンドウの作成に失敗しました。");
        if (hBigIcon) DestroyIcon(hBigIcon);
        if (hSmallIcon) DestroyIcon(hSmallIcon);
        return;
    }

    if (hBigIcon) SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hBigIcon));
    if (hSmallIcon) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hSmallIcon));

    {
        std::lock_guard<std::mutex> lock(g_qaWindowMutex);
        g_qaActiveHwnd = hwnd;
    }

    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);
    SetForegroundWindow(hwnd);

    MSG msg{};
    bool running = true;
    while (running) {
        if (state->IsAnimating()) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    running = false;
                    break;
                }
                if (!IsDialogMessageW(hwnd, &msg)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }
            if (!running) {
                break;
            }
            if (IsWindow(hwnd) && state->IsAnimating()) {
                // モニタの垂直同期 (VSync) に合わせて 1 フレームずつ両アニメを同期進行する
                if (FAILED(DwmFlush())) {
                    Sleep(8);
                }
                if (IsWindow(hwnd) && state->IsAnimating()) {
                    StepAllAnimations(hwnd, *state);
                }
            }
        } else {
            const BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
            if (gm <= 0) {
                break;
            }
            if (!IsDialogMessageW(hwnd, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    }

    if (hBigIcon) DestroyIcon(hBigIcon);
    if (hSmallIcon) DestroyIcon(hSmallIcon);
}

} // namespace

void QuickActionWindow::OpenOrActivate(
    HINSTANCE hInstance,
    const std::wstring& iniPath,
    std::function<void()> onConfigSaved,
    int initialTab) {
    std::lock_guard<std::mutex> lock(g_qaWindowMutex);

    const int clampedTab = std::clamp(initialTab, 0, kTabCount - 1);
    if (g_qaActiveHwnd && IsWindow(g_qaActiveHwnd)) {
        ShowWindow(g_qaActiveHwnd, SW_RESTORE);
        SetForegroundWindow(g_qaActiveHwnd);
        PostMessageW(g_qaActiveHwnd, kMsgSwitchTab, static_cast<WPARAM>(clampedTab), 0);
        return;
    }

    if (g_qaUiThread.joinable()) {
        g_qaUiThread.join();
    }

    g_qaUiThread = std::thread(
        RunQuickActionUiThread,
        hInstance,
        iniPath,
        std::move(onConfigSaved),
        clampedTab);
}

void QuickActionWindow::NotifyPaletteUpdated() {
    HWND target = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_qaWindowMutex);
        target = g_qaActiveHwnd;
    }
    if (target && IsWindow(target)) {
        PostMessageW(target, kMsgReloadPalette, 0, 0);
    }
}

void QuickActionWindow::CloseIfOpen() {
    HWND hwndToClose = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_qaWindowMutex);
        hwndToClose = g_qaActiveHwnd;
    }

    if (hwndToClose && IsWindow(hwndToClose)) {
        PostMessageW(hwndToClose, WM_CLOSE, 0, 0);
    }

    std::thread threadToJoin;
    {
        std::lock_guard<std::mutex> lock(g_qaWindowMutex);
        if (g_qaUiThread.joinable()) {
            threadToJoin = std::move(g_qaUiThread);
        }
    }
    if (threadToJoin.joinable()) {
        threadToJoin.join();
    }
}

} // namespace uclock::loader
