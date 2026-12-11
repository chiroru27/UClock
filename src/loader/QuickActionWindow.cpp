#include "loader/QuickActionWindow.h"
#include "loader/ResourceIds.h"
#include "loader/ShortcutExecutor.h"
#include "common/ClockFormatter.h"
#include "common/Config.h"
#include "common/Logger.h"

#include <commctrl.h>
#include <commdlg.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace uclock::loader {

namespace {

constexpr wchar_t kQuickActionWndClass[] = L"UClock_QuickActionWindow_v5";
constexpr wchar_t kCalibratorWndClass[] = L"UClock_ChargeCalibratorDialog_v1";
constexpr UINT_PTR kSnippetPreviewTimerId = 1;
constexpr UINT kSnippetPreviewTimerMs = 500;
constexpr UINT_PTR kPaletteCopyFeedbackTimerId = 2;
constexpr UINT kMsgReloadPalette = WM_APP + 20;
constexpr int kTabCount = 6;

// コントロール ID
constexpr int kIdTabControl = 3000;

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
constexpr int kIdShortcutCombo = 3301;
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

// 下部共通
constexpr int kIdResetBtn = 3601;
constexpr int kIdApplyBtn = 3602;
constexpr int kIdCopyrightText = 3603;

// 計測ダイアログ用 ID
constexpr int kIdCalPreviewBox = 3701;
constexpr int kIdCalResetBtn = 3702;
constexpr int kIdCalOkBtn = 3703;
constexpr int kIdCalCancelBtn = 3704;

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
};

constexpr ActionOption kDblClickActions[] = {
    { L"None", L"何もしない" },
    { L"CopySnippet", L"定型テキスト（パターン1）をコピー" },
    { L"StartTimer", L"タイマーを開始" },
    { L"ExecuteShortcut", L"ショートカットを実行" },
    { L"ToggleCaffeine", L"カフェインを切替" },
    { L"StartEyedropper", L"スポイトを開始" },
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

COLORREF QueryTabBodyColor(HWND tabCtrl) {
    // Windows 11 の TABP_BODY はビットマップ描画のため TMT_FILLCOLOR がダミーの青を返す。
    // 小さなメモリビットマップへ実際に DrawThemeBackground して中央ピクセル色を取得する。
    COLORREF result = RGB(249, 249, 249);
    if (tabCtrl) {
        HTHEME hTheme = OpenThemeData(tabCtrl, L"TAB");
        if (hTheme) {
            HDC screenDc = GetDC(nullptr);
            if (screenDc) {
                HDC memDc = CreateCompatibleDC(screenDc);
                HBITMAP memBmp = CreateCompatibleBitmap(screenDc, 16, 16);
                if (memDc && memBmp) {
                    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);
                    RECT rc{ 0, 0, 16, 16 };
                    HBRUSH initBr = CreateSolidBrush(result);
                    FillRect(memDc, &rc, initBr);
                    DeleteObject(initBr);

                    if (SUCCEEDED(DrawThemeBackground(hTheme, memDc, TABP_BODY, 0, &rc, nullptr))) {
                        const COLORREF sampled = GetPixel(memDc, 8, 8);
                        if (sampled != CLR_INVALID) {
                            result = sampled;
                        }
                    }
                    SelectObject(memDc, oldBmp);
                }
                if (memBmp) DeleteObject(memBmp);
                if (memDc) DeleteDC(memDc);
                ReleaseDC(nullptr, screenDc);
            }
            CloseThemeData(hTheme);
        }
    }
    return result;
}

int FindIconPresetIndex(const std::wstring& glyph) {
    for (size_t i = 0; i < std::size(kFluentIconPresets); ++i) {
        if (glyph == kFluentIconPresets[i].glyph) {
            return static_cast<int>(i);
        }
    }
    return 0;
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
// スクロール量（チャージしきい値）を実際に回して直感計測するミニダイアログ
// ==============================================================================
struct CalibratorState {
    HINSTANCE hInstance = nullptr;
    UINT dpi = 96;
    HFONT uiFont = nullptr;
    HFONT helpFont = nullptr;
    HFONT boldFont = nullptr;
    HBRUSH previewBgBrush = nullptr;
    COLORREF accentColor = RGB(0, 145, 234);
    int signedDelta = 0; // -2400..+2400（中央0原点：上回転で+右、下回転で-左）
    bool accepted = false;
    bool finished = false;

    int Scale(int px) const {
        return MulDiv(px, static_cast<int>(dpi), 96);
    }

    ~CalibratorState() {
        if (uiFont) DeleteObject(uiFont);
        if (helpFont) DeleteObject(helpFont);
        if (boldFont) DeleteObject(boldFont);
        if (previewBgBrush) DeleteObject(previewBgBrush);
    }
};

void UpdateCalibratorOkButton(HWND hwnd, const CalibratorState& st) {
    HWND okBtn = GetDlgItem(hwnd, kIdCalOkBtn);
    if (okBtn) {
        EnableWindow(okBtn, std::abs(st.signedDelta) >= 60 ? TRUE : FALSE);
    }
}

LRESULT CALLBACK CalibratorWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<CalibratorState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = reinterpret_cast<CalibratorState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

        st->dpi = GetDpiForWindow(hwnd);
        if (st->dpi == 0) st->dpi = 96;
        auto S = [&](int px) { return st->Scale(px); };

        NONCLIENTMETRICSW ncm{};
        ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
            ncm.lfMessageFont.lfHeight = -MulDiv(9, static_cast<int>(st->dpi), 72);
            st->uiFont = CreateFontIndirectW(&ncm.lfMessageFont);
            LOGFONTW helpLf = ncm.lfMessageFont;
            helpLf.lfHeight = -MulDiv(8, static_cast<int>(st->dpi), 72);
            st->helpFont = CreateFontIndirectW(&helpLf);
            LOGFONTW boldLf = ncm.lfMessageFont;
            boldLf.lfHeight = -MulDiv(11, static_cast<int>(st->dpi), 72);
            boldLf.lfWeight = FW_SEMIBOLD;
            st->boldFont = CreateFontIndirectW(&boldLf);
        } else {
            st->uiFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
            st->helpFont = st->uiFont;
            st->boldFont = st->uiFont;
        }
        st->previewBgBrush = CreateSolidBrush(RGB(32, 32, 32));

        const int margin = S(14);
        const int contentW = S(372);
        int y = S(12);

        CreateChild(
            hwnd, st->hInstance, L"STATIC",
            L"このウィンドウ上でホイールまたはタッチパッドを上下どちらかに回して、\r\nちょうど良いチャージ量を決めてください（中央 0 から左右へ伸びます）。",
            SS_LEFT, 0, margin, y, contentW, S(34), 0, st->uiFont);
        y += S(40);

        CreateChild(
            hwnd, st->hInstance, L"STATIC", L"",
            SS_OWNERDRAW, WS_EX_STATICEDGE,
            margin, y, contentW, S(104), kIdCalPreviewBox, st->uiFont);
        y += S(116);

        const int btnH = S(30);
        const int btnW = S(106);
        CreateChild(
            hwnd, st->hInstance, L"BUTTON", L"リセット (0)",
            BS_PUSHBUTTON | WS_TABSTOP, 0,
            margin, y, S(96), btnH, kIdCalResetBtn, st->uiFont);
        CreateChild(
            hwnd, st->hInstance, L"BUTTON", L"この量に決定",
            BS_DEFPUSHBUTTON | WS_TABSTOP, 0,
            margin + contentW - btnW * 2 - S(8), y, btnW, btnH, kIdCalOkBtn, st->uiFont);
        CreateChild(
            hwnd, st->hInstance, L"BUTTON", L"キャンセル",
            BS_PUSHBUTTON | WS_TABSTOP, 0,
            margin + contentW - btnW, y, btnW, btnH, kIdCalCancelBtn, st->uiFont);

        UpdateCalibratorOkButton(hwnd, *st);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (st) {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (delta != 0) {
                st->signedDelta = std::clamp(st->signedDelta + delta, -2400, 2400);
                UpdateCalibratorOkButton(hwnd, *st);
                HWND preview = GetDlgItem(hwnd, kIdCalPreviewBox);
                if (preview) {
                    InvalidateRect(preview, nullptr, FALSE);
                }
            }
        }
        return 0;
    }

    case WM_DRAWITEM: {
        auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (st && dis && dis->CtlID == kIdCalPreviewBox) {
            const int w = dis->rcItem.right - dis->rcItem.left;
            const int h = dis->rcItem.bottom - dis->rcItem.top;
            if (w > 0 && h > 0) {
                HDC memDc = CreateCompatibleDC(dis->hDC);
                HBITMAP memBmp = CreateCompatibleBitmap(dis->hDC, w, h);
                if (memDc && memBmp) {
                    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);
                    RECT localRc{ 0, 0, w, h };
                    FillRect(memDc, &localRc, st->previewBgBrush);

                    const int absDelta = std::abs(st->signedDelta);
                    const double ratio = std::clamp(static_cast<double>(absDelta) / 2400.0, 0.0, 1.0);
                    const int leftBoxW = st->Scale(92);

                    const int minFontPx = st->Scale(16);
                    const int maxFontPx = st->Scale(48);
                    const int iconPx = minFontPx + static_cast<int>(std::round((maxFontPx - minFontPx) * ratio));
                    HFONT iconFont = CreateFontW(
                        -iconPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe Fluent Icons");
                    HGDIOBJ oldF = SelectObject(memDc, iconFont ? iconFont : st->boldFont);
                    SetBkMode(memDc, TRANSPARENT);
                    SetTextColor(memDc, (absDelta >= 60) ? st->accentColor : RGB(150, 150, 150));
                    RECT iconRc{ st->Scale(8), 0, leftBoxW, h };
                    const wchar_t* glyph = L"\uE945"; // LightningBolt（ショートカットアイコンと統一）
                    DrawTextW(memDc, glyph, -1, &iconRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(memDc, oldF);
                    if (iconFont) DeleteObject(iconFont);

                    const int rightX = leftBoxW + st->Scale(8);
                    const int rightW = w - rightX - st->Scale(14);

                    wchar_t numBuf[96]{};
                    const double notches = static_cast<double>(absDelta) / 120.0;
                    const wchar_t* dirMark = (st->signedDelta > 0) ? L" \u2191" : ((st->signedDelta < 0) ? L" \u2193" : L"");
                    swprintf_s(numBuf, L"チャージ量: %d  (約 %.1f ノッチ%s)", absDelta, notches, dirMark);
                    HGDIOBJ oldB = SelectObject(memDc, st->boldFont);
                    SetTextColor(memDc, RGB(245, 245, 245));
                    RECT numRc{ rightX, st->Scale(16), rightX + rightW, st->Scale(44) };
                    DrawTextW(memDc, numBuf, -1, &numRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(memDc, oldB);

                    const int barTop = st->Scale(50);
                    const int barBottom = st->Scale(66);
                    RECT barBg{ rightX, barTop, rightX + rightW, barBottom };
                    HBRUSH trackBr = CreateSolidBrush(RGB(68, 68, 68));
                    FillRect(memDc, &barBg, trackBr);
                    DeleteObject(trackBr);

                    const int centerX = rightX + rightW / 2;
                    const int halfW = rightW / 2;
                    const int fillSpan = static_cast<int>(std::round(halfW * ratio));
                    if (fillSpan > 0) {
                        RECT barFill = (st->signedDelta > 0)
                            ? RECT{ centerX, barTop, centerX + fillSpan, barBottom }
                            : RECT{ centerX - fillSpan, barTop, centerX, barBottom };
                        HBRUSH fillBr = CreateSolidBrush((absDelta >= 60) ? st->accentColor : RGB(180, 90, 90));
                        FillRect(memDc, &barFill, fillBr);
                        DeleteObject(fillBr);
                    }

                    RECT zeroTick{ centerX - 1, barTop - st->Scale(2), centerX + 1, barBottom + st->Scale(2) };
                    HBRUSH tickBr = CreateSolidBrush(RGB(220, 220, 220));
                    FillRect(memDc, &zeroTick, tickBr);
                    DeleteObject(tickBr);

                    HGDIOBJ oldH = SelectObject(memDc, st->helpFont);
                    SetTextColor(memDc, RGB(185, 185, 185));
                    RECT noteRc{ rightX, st->Scale(72), rightX + rightW, st->Scale(94) };
                    const wchar_t* note = (absDelta < 60)
                        ? L"※ 上下どちらかに 60 以上回すと決定できます。"
                        : L"※ 推奨目安: 360〜600（3〜5ノッチ相当）";
                    DrawTextW(memDc, note, -1, &noteRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(memDc, oldH);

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

    case WM_COMMAND: {
        if (!st) break;
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);
        if (code == BN_CLICKED) {
            if (id == kIdCalResetBtn) {
                st->signedDelta = 0;
                UpdateCalibratorOkButton(hwnd, *st);
                InvalidateRect(GetDlgItem(hwnd, kIdCalPreviewBox), nullptr, FALSE);
                return 0;
            }
            if (id == kIdCalOkBtn) {
                const int absDelta = std::abs(st->signedDelta);
                if (absDelta >= 60) {
                    st->signedDelta = std::clamp(absDelta, 60, 2400);
                    st->accepted = true;
                    st->finished = true;
                    DestroyWindow(hwnd);
                }
                return 0;
            }
            if (id == kIdCalCancelBtn || id == IDCANCEL) {
                st->accepted = false;
                st->finished = true;
                DestroyWindow(hwnd);
                return 0;
            }
        }
        break;
    }

    case WM_CLOSE:
        if (st) {
            st->accepted = false;
            st->finished = true;
        }
        DestroyWindow(hwnd);
        return 0;

    default:
        break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ShowChargeCalibratorDialog(HWND parentHwnd, HINSTANCE hInstance, COLORREF accentColor, int& outDelta) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = CalibratorWndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kCalibratorWndClass;
    RegisterClassExW(&wc);

    CalibratorState st;
    st.hInstance = hInstance;
    st.accentColor = accentColor;
    st.signedDelta = 0;

    const UINT dpi = GetDpiForWindow(parentHwnd);
    const UINT effDpi = (dpi > 0) ? dpi : 96;
    RECT rc{ 0, 0, MulDiv(400, static_cast<int>(effDpi), 96), MulDiv(208, static_cast<int>(effDpi), 96) };
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    const DWORD exStyle = WS_EX_DLGMODALFRAME;
    AdjustWindowRectExForDpi(&rc, style, FALSE, exStyle, effDpi);

    const int winW = rc.right - rc.left;
    const int winH = rc.bottom - rc.top;
    RECT parentRc{};
    GetWindowRect(parentHwnd, &parentRc);
    const int posX = parentRc.left + ((parentRc.right - parentRc.left) - winW) / 2;
    const int posY = parentRc.top + ((parentRc.bottom - parentRc.top) - winH) / 2;

    HWND dlg = CreateWindowExW(
        exStyle,
        kCalibratorWndClass,
        L"チャージ量のスクロール計測",
        style,
        posX, posY, winW, winH,
        parentHwnd,
        nullptr,
        hInstance,
        &st);
    if (!dlg) {
        return false;
    }

    EnableWindow(parentHwnd, FALSE);
    ShowWindow(dlg, SW_SHOWNORMAL);
    UpdateWindow(dlg);
    SetForegroundWindow(dlg);

    MSG msg{};
    while (!st.finished && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_MOUSEWHEEL) {
            SendMessageW(dlg, WM_MOUSEWHEEL, msg.wParam, msg.lParam);
            continue;
        }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    EnableWindow(parentHwnd, TRUE);
    SetForegroundWindow(parentHwnd);

    if (st.accepted) {
        outDelta = std::clamp(std::abs(st.signedDelta), 60, 2400);
        return true;
    }
    return false;
}

// ==============================================================================
// 6 タブ完全独立 クイックアクション設定ウィンドウ本体
// ==============================================================================
struct QuickActionState {
    HINSTANCE hInstance = nullptr;
    std::wstring iniPath;
    std::function<void()> onConfigSaved;
    UClockConfig baseConfig;

    UINT dpi = 96;
    HFONT uiFont = nullptr;
    HFONT helpFont = nullptr;
    HFONT fluentIconFont = nullptr;
    HBRUSH previewBgBrush = nullptr;
    COLORREF tabPageBgColor = RGB(249, 249, 249);
    HBRUSH tabPageBgBrush = nullptr;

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

    // アクセントカラー状態
    COLORREF customAccentColor = RGB(0, 120, 212);
    COLORREF customPalette[16] = {
        RGB(0, 120, 212), RGB(0, 153, 188), RGB(0, 178, 148), RGB(16, 124, 16),
        RGB(255, 185, 0), RGB(247, 99, 12), RGB(232, 17, 35), RGB(227, 0, 140),
        RGB(136, 23, 152), RGB(116, 77, 169), RGB(76, 74, 72), RGB(105, 121, 126),
        RGB(96, 205, 255), RGB(108, 203, 95), RGB(252, 225, 0), RGB(255, 153, 164),
    };

    bool suppressChangeEvents = false;

    int Scale(int px) const {
        return MulDiv(px, static_cast<int>(dpi), 96);
    }

    bool IsCustomAccentSelected(HWND hwnd) const {
        HWND modeCb = GetDlgItem(hwnd, kIdAccentModeCombo);
        const LRESULT sel = modeCb ? SendMessageW(modeCb, CB_GETCURSEL, 0, 0) : 0;
        return sel == 1;
    }

    COLORREF GetEffectivePreviewAccent(HWND hwnd) const {
        return IsCustomAccentSelected(hwnd) ? customAccentColor : GetWindowsAccentColorRef();
    }

    ~QuickActionState() {
        if (uiFont) DeleteObject(uiFont);
        if (helpFont) DeleteObject(helpFont);
        if (fluentIconFont) DeleteObject(fluentIconFont);
        if (previewBgBrush) DeleteObject(previewBgBrush);
        if (tabPageBgBrush) DeleteObject(tabPageBgBrush);
    }
};

void UpdateAccentUi(HWND hwnd, QuickActionState& state) {
    const bool isCustom = state.IsCustomAccentSelected(hwnd);
    const COLORREF col = state.GetEffectivePreviewAccent(hwnd);
    const std::wstring hex = ColorRefToHex(col) + (isCustom ? L"" : L" (標準)");
    SetWindowTextW(GetDlgItem(hwnd, kIdAccentHexLabel), hex.c_str());

    HWND swatch = GetDlgItem(hwnd, kIdAccentSwatch);
    if (swatch) {
        InvalidateRect(swatch, nullptr, FALSE);
    }
}

void UpdatePaletteUi(HWND hwnd, const QuickActionState& state) {
    for (int i = 0; i < kColorPaletteSlots; ++i) {
        const std::wstring& hex = state.paletteHex[static_cast<size_t>(i)];
        const bool hasColor = !hex.empty();
        SetWindowTextW(GetDlgItem(hwnd, kIdPaletteHexBase + i), hasColor ? hex.c_str() : L"未登録");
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

void RefreshSlotRowsUi(HWND hwnd, QuickActionState& state) {
    if (state.slots.empty()) {
        state.slots.push_back({ L"\uE823", L"yyyy/mm/dd(ddd) HH:nn:ss" });
    }
    if (static_cast<int>(state.slots.size()) > kMaxSnippetSlots) {
        state.slots.resize(static_cast<size_t>(kMaxSnippetSlots));
    }

    const int count = static_cast<int>(state.slots.size());
    const bool isSnippetTab = (state.activeTab == 2);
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
        MoveWindow(previewCtrl, state.snippetPreviewX, previewY, state.snippetPreviewW, previewH, TRUE);
        ShowWindow(previewCtrl, isSnippetTab ? SW_SHOW : SW_HIDE);
    }

    if (state.activePreviewSlotIndex >= count) {
        state.activePreviewSlotIndex = count - 1;
    }
    UpdateSnippetPreview(hwnd, state, true);
}

void SwitchActiveTab(HWND hwnd, QuickActionState& state, int newTab) {
    state.activeTab = std::clamp(newTab, 0, kTabCount - 1);

    for (int t = 0; t < kTabCount; ++t) {
        const bool show = (t == state.activeTab);
        for (HWND ctrl : state.tabControls[static_cast<size_t>(t)]) {
            if (ctrl) {
                ShowWindow(ctrl, show ? SW_SHOW : SW_HIDE);
            }
        }
    }

    RefreshSlotRowsUi(hwnd, state);
    if (state.activeTab == 5) {
        UpdatePaletteUi(hwnd, state);
    }
    InvalidateRect(hwnd, nullptr, TRUE);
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

void PopulateFromConfig(HWND hwnd, QuickActionState& state, const UClockConfig& cfg) {
    state.suppressChangeEvents = true;

    // タブ 0: 全般
    SelectComboByActionId(GetDlgItem(hwnd, kIdWheelUpCombo), kWheelActions, std::size(kWheelActions), cfg.wheelUpAction, 1);
    SelectComboByActionId(GetDlgItem(hwnd, kIdWheelDownCombo), kWheelActions, std::size(kWheelActions), cfg.wheelDownAction, 2);
    SelectComboByActionId(GetDlgItem(hwnd, kIdDblClickActionCombo), kDblClickActions, std::size(kDblClickActions), cfg.doubleClickAction, 1);
    SetWindowTextW(GetDlgItem(hwnd, kIdChargeThresholdEdit), std::to_wstring(cfg.chargeThreshold).c_str());
    SendMessageW(GetDlgItem(hwnd, kIdChargePreventRepeatCheck), BM_SETCHECK, cfg.chargePreventRepeat ? BST_CHECKED : BST_UNCHECKED, 0);
    SelectComboByActionId(GetDlgItem(hwnd, kIdAccentModeCombo), kAccentModes, std::size(kAccentModes), cfg.accentColorMode, 0);
    state.customAccentColor = ParseHexToColorRef(cfg.accentColorHex);

    // タブ 1: タイマー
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

    // タブ 2: 定型テキスト
    SendMessageW(GetDlgItem(hwnd, kIdSnippetLoopCheck), BM_SETCHECK, cfg.snippetLoop ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(GetDlgItem(hwnd, kIdMenuShowCopyCheck), BM_SETCHECK, cfg.menuShowSnippet ? BST_CHECKED : BST_UNCHECKED, 0);
    state.slots = cfg.snippetSlots;
    if (state.slots.empty()) {
        state.slots.push_back({ L"\uE823", L"yyyy/mm/dd(ddd) HH:nn:ss" });
    }
    state.activePreviewSlotIndex = 0;

    // タブ 3: ショートカット
    SetWindowTextW(GetDlgItem(hwnd, kIdShortcutCombo), cfg.shortcutKeys.empty() ? L"Win+Tab" : cfg.shortcutKeys.c_str());
    SendMessageW(GetDlgItem(hwnd, kIdMenuShowShortcutCheck), BM_SETCHECK, cfg.menuShowShortcut ? BST_CHECKED : BST_UNCHECKED, 0);

    // タブ 4: カフェイン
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

    // タブ 5: スポイト
    state.paletteHex = cfg.colorPalette;
    SendMessageW(GetDlgItem(hwnd, kIdEyedropperAutoCopyCheck), BM_SETCHECK, cfg.eyedropperAutoCopy ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(GetDlgItem(hwnd, kIdEyedropperLoopCheck), BM_SETCHECK, cfg.eyedropperLoop ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(GetDlgItem(hwnd, kIdMenuShowEyedropperCheck), BM_SETCHECK, cfg.menuShowEyedropper ? BST_CHECKED : BST_UNCHECKED, 0);

    state.suppressChangeEvents = false;
    UpdateAccentUi(hwnd, state);
    UpdatePaletteUi(hwnd, state);
    UpdateChargeNotchLabel(hwnd);
    SwitchActiveTab(hwnd, state, state.activeTab);
}

bool SaveAndApply(HWND hwnd, QuickActionState& state) {
    UClockConfig cfg = ConfigManager::Load(state.iniPath);

    int pomMinutes = 25;
    if (!ParseIntInRange(GetControlText(hwnd, kIdPomodoroMinutesEdit), 1, 180, pomMinutes)) {
        MessageBoxW(
            hwnd,
            L"タイマーの既定時間は 1〜180 の整数（分）で入力してください。",
            L"UClock 設定エラー",
            MB_OK | MB_ICONWARNING);
        TabCtrl_SetCurSel(GetDlgItem(hwnd, kIdTabControl), 1);
        SwitchActiveTab(hwnd, state, 1);
        return false;
    }

    int chargeThreshold = 480;
    if (!ParseIntInRange(GetControlText(hwnd, kIdChargeThresholdEdit), 60, 2400, chargeThreshold)) {
        MessageBoxW(
            hwnd,
            L"チャージしきい値は 60〜2400 の整数で入力してください。\n（「スクロールで計測...」ボタンで自動設定できます）",
            L"UClock 設定エラー",
            MB_OK | MB_ICONWARNING);
        TabCtrl_SetCurSel(GetDlgItem(hwnd, kIdTabControl), 0);
        SwitchActiveTab(hwnd, state, 0);
        return false;
    }

    const std::wstring shortcutText = Trim(GetControlText(hwnd, kIdShortcutCombo));
    if (shortcutText.empty() || !ShortcutExecutor::IsValid(shortcutText)) {
        MessageBoxW(
            hwnd,
            L"ショートカットキーの指定が正しくありません。\n例: Win+Tab, Win+Shift+S, Ctrl+Alt+T",
            L"UClock 設定エラー",
            MB_OK | MB_ICONWARNING);
        TabCtrl_SetCurSel(GetDlgItem(hwnd, kIdTabControl), 3);
        SwitchActiveTab(hwnd, state, 3);
        return false;
    }

    // タブ 0: 全般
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

    const LRESULT accentSel = SendMessageW(GetDlgItem(hwnd, kIdAccentModeCombo), CB_GETCURSEL, 0, 0);
    if (accentSel >= 0 && accentSel < static_cast<LRESULT>(std::size(kAccentModes))) {
        cfg.accentColorMode = kAccentModes[accentSel].id;
    }
    cfg.accentColorHex = ColorRefToHex(state.customAccentColor);
    cfg.chargeThreshold = chargeThreshold;
    cfg.chargePreventRepeat = (SendMessageW(GetDlgItem(hwnd, kIdChargePreventRepeatCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);

    // タブ 1: タイマー
    const LRESULT stepSel = SendMessageW(GetDlgItem(hwnd, kIdWheelStepCombo), CB_GETCURSEL, 0, 0);
    if (stepSel >= 0 && stepSel < static_cast<LRESULT>(std::size(kWheelSteps))) {
        cfg.wheelStepMinutes = kWheelSteps[stepSel];
    }
    cfg.timerMinutes = pomMinutes;
    cfg.enableTimerNotification = (SendMessageW(GetDlgItem(hwnd, kIdNotifyCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.confirmTimerCancel = (SendMessageW(GetDlgItem(hwnd, kIdConfirmCancelCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.menuShowTimer = (SendMessageW(GetDlgItem(hwnd, kIdMenuShowPomodoroCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);

    // タブ 2: 定型テキスト
    ReadSlotsFromControls(hwnd, state);
    cfg.snippetLoop = (SendMessageW(GetDlgItem(hwnd, kIdSnippetLoopCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.menuShowSnippet = (SendMessageW(GetDlgItem(hwnd, kIdMenuShowCopyCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.snippetSlots = state.slots;
    for (size_t i = 0; i < cfg.snippetSlots.size(); ++i) {
        if (cfg.snippetSlots[i].icon.empty()) {
            cfg.snippetSlots[i].icon = (i == 0) ? L"\uE823" : L"\uE8C8";
        }
    }

    // タブ 3: ショートカット
    cfg.shortcutKeys = shortcutText;
    cfg.menuShowShortcut = (SendMessageW(GetDlgItem(hwnd, kIdMenuShowShortcutCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);

    // タブ 4: カフェイン
    const LRESULT cafSel = SendMessageW(GetDlgItem(hwnd, kIdCaffeineMaxCombo), CB_GETCURSEL, 0, 0);
    if (cafSel >= 0 && cafSel < static_cast<LRESULT>(std::size(kCaffeineDurations))) {
        cfg.caffeineMaxMinutes = kCaffeineDurations[cafSel].minutes;
    }
    cfg.menuShowCaffeine = (SendMessageW(GetDlgItem(hwnd, kIdMenuShowCaffeineCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);

    // タブ 5: スポイト
    cfg.colorPalette = state.paletteHex;
    cfg.eyedropperAutoCopy = (SendMessageW(GetDlgItem(hwnd, kIdEyedropperAutoCopyCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.eyedropperLoop = (SendMessageW(GetDlgItem(hwnd, kIdEyedropperLoopCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    cfg.menuShowEyedropper = (SendMessageW(GetDlgItem(hwnd, kIdMenuShowEyedropperCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);

    if (!ConfigManager::Save(state.iniPath, cfg)) {
        MessageBoxW(
            hwnd,
            L"uclock.ini の保存に失敗しました。\nフォルダに書き込み権限があるか確認してください。",
            L"UClock 保存エラー",
            MB_OK | MB_ICONERROR);
        return false;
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
        ncm.lfMessageFont.lfHeight = -MulDiv(9, static_cast<int>(state.dpi), 72);
        state.uiFont = CreateFontIndirectW(&ncm.lfMessageFont);
        LOGFONTW helpLf = ncm.lfMessageFont;
        helpLf.lfHeight = -MulDiv(8, static_cast<int>(state.dpi), 72);
        state.helpFont = CreateFontIndirectW(&helpLf);
    } else {
        state.uiFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        state.helpFont = state.uiFont;
    }
    state.fluentIconFont = CreateFontW(
        -MulDiv(11, static_cast<int>(state.dpi), 72),
        0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
        L"Segoe Fluent Icons");
    state.previewBgBrush = CreateSolidBrush(RGB(32, 32, 32));

    const int margin = S(14);
    const int contentW = S(548);
    const int tabY = S(12);
    const int tabH = S(390);

    // 6 タブ完全独立（全般 / タイマー / 定型テキスト / ショートカット / カフェイン / スポイト）
    HWND tabCtrl = CreateChild(
        hwnd, state.hInstance, WC_TABCONTROLW, L"",
        WS_CLIPSIBLINGS | WS_TABSTOP, 0,
        margin, tabY, contentW, tabH, kIdTabControl, state.uiFont);

    state.tabPageBgColor = QueryTabBodyColor(tabCtrl);
    state.tabPageBgBrush = CreateSolidBrush(state.tabPageBgColor);

    const wchar_t* tabLabels[kTabCount] = {
        L"全般",
        L"タイマー",
        L"定型テキスト",
        L"ショートカット",
        L"カフェイン",
        L"スポイト",
    };
    for (int i = 0; i < kTabCount; ++i) {
        TCITEMW tie{};
        tie.mask = TCIF_TEXT;
        tie.pszText = const_cast<LPWSTR>(tabLabels[i]);
        TabCtrl_InsertItem(tabCtrl, i, &tie);
    }

    auto AddToTab = [&](int tabIdx, HWND ctrl) {
        if (ctrl) {
            state.tabControls[static_cast<size_t>(tabIdx)].push_back(ctrl);
        }
        return ctrl;
    };

    const int pageX = margin + S(14);
    const int pageY = tabY + S(36);
    const int pageW = contentW - S(28);
    const int pageBottom = tabY + tabH - S(12);

    // ==========================================================================
    // タブ 0: 全般（割り当て・共通チャージ操作・アクセントカラー）
    // ==========================================================================
    {
        int y = pageY;
        const int gx = pageX;
        const int gw = pageW;
        const int ix = gx + S(14);
        const int labelW = S(104);
        const int fieldX = ix + labelW + S(8);
        const int fieldW = gw - S(28) - labelW - S(8);

        AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"操作の割り当て（タスクバー時計上での操作）",
            BS_GROUPBOX, 0, gx, y, gw, S(128), 0, state.uiFont));

        int iy = y + S(24);
        AddToTab(0, CreateChild(hwnd, state.hInstance, L"STATIC", L"上スクロール:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        HWND upCb = AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP, 0,
            fieldX, iy, fieldW, S(180), kIdWheelUpCombo, state.uiFont));

        iy += S(31);
        AddToTab(0, CreateChild(hwnd, state.hInstance, L"STATIC", L"下スクロール:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        HWND downCb = AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP, 0,
            fieldX, iy, fieldW, S(180), kIdWheelDownCombo, state.uiFont));

        for (const auto& act : kWheelActions) {
            SendMessageW(upCb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(act.label));
            SendMessageW(downCb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(act.label));
        }

        iy += S(31);
        AddToTab(0, CreateChild(hwnd, state.hInstance, L"STATIC", L"ダブルクリック:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        HWND dblCb = AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP, 0,
            fieldX, iy, fieldW, S(180), kIdDblClickActionCombo, state.uiFont));
        for (const auto& act : kDblClickActions) {
            SendMessageW(dblCb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(act.label));
        }

        y += S(136);

        // チャージ共通設定グループ（ショートカット・カフェイン共通）
        AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"チャージ操作（ショートカット・カフェイン共通）",
            BS_GROUPBOX, 0, gx, y, gw, S(106), 0, state.uiFont));

        iy = y + S(24);
        AddToTab(0, CreateChild(hwnd, state.hInstance, L"STATIC", L"チャージ量(delta):", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"EDIT", L"",
            ES_AUTOHSCROLL | ES_NUMBER | WS_TABSTOP, WS_EX_CLIENTEDGE,
            fieldX, iy, S(64), S(23), kIdChargeThresholdEdit, state.uiFont));
        AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"スクロールで計測...",
            BS_PUSHBUTTON | WS_TABSTOP, 0,
            fieldX + S(72), iy - S(1), S(134), S(25), kIdChargeMeasureBtn, state.uiFont));
        AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"（約 4.0 ノッチ相当）",
            SS_LEFT, 0, fieldX + S(212), iy + S(4), (gx + gw - S(12)) - (fieldX + S(212)), S(18), kIdChargeNotchLabel, state.helpFont));

        iy += S(32);
        AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"発火後の連続発動を防止する（カーソルを外すまでロック）",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdChargePreventRepeatCheck, state.uiFont));

        iy += S(24);
        AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ オフにすると発火後もカーソルを外さずに続けて再チャージ・連続発動できます。",
            SS_LEFT, 0, ix + S(18), iy, gw - S(44), S(18), 0, state.helpFont));

        y += S(114);

        AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"アクセントカラー（ドットインジケーター／発動演出の色）",
            BS_GROUPBOX, 0, gx, y, gw, S(82), 0, state.uiFont));

        iy = y + S(24);
        AddToTab(0, CreateChild(hwnd, state.hInstance, L"STATIC", L"色の種類:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        const int modeCbW = S(196);
        HWND accentCb = AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP, 0,
            fieldX, iy, modeCbW, S(120), kIdAccentModeCombo, state.uiFont));
        for (const auto& opt : kAccentModes) {
            SendMessageW(accentCb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(opt.label));
        }

        const int swatchX = fieldX + modeCbW + S(8);
        const int swatchW = S(34);
        AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"",
            SS_OWNERDRAW | SS_NOTIFY, WS_EX_STATICEDGE,
            swatchX, iy, swatchW, S(23), kIdAccentSwatch, state.uiFont));

        const int hexX = swatchX + swatchW + S(8);
        const int hexW = (gx + gw - S(12)) - hexX;
        AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"#0078D4 (標準)",
            SS_LEFT, 0,
            hexX, iy + S(4), hexW, S(18), kIdAccentHexLabel, state.helpFont));

        iy += S(28);
        AddToTab(0, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ 横の色見本をクリックするとカラーチャートから自由に色を選べます。",
            SS_LEFT, 0, fieldX, iy, fieldW, S(18), 0, state.helpFont));
    }

    // ==========================================================================
    // タブ 1: タイマー
    // ==========================================================================
    {
        int y = pageY;
        const int gx = pageX;
        const int gw = pageW;
        const int ix = gx + S(14);
        const int labelW = S(130);
        const int fieldX = ix + labelW + S(8);

        AddToTab(1, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"タイマー設定",
            BS_GROUPBOX, 0, gx, y, gw, S(206), 0, state.uiFont));

        int iy = y + S(26);
        AddToTab(1, CreateChild(hwnd, state.hInstance, L"STATIC", L"ホイール1目盛りの増減:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        HWND stepCombo = AddToTab(1, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP, 0,
            fieldX, iy, S(120), S(120), kIdWheelStepCombo, state.uiFont));
        SendMessageW(stepCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"1分 刻み"));
        SendMessageW(stepCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"5分 刻み"));
        SendMessageW(stepCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"10分 刻み"));

        iy += S(32);
        AddToTab(1, CreateChild(hwnd, state.hInstance, L"STATIC", L"タイマー既定時間:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        AddToTab(1, CreateChild(
            hwnd, state.hInstance, L"EDIT", L"",
            ES_AUTOHSCROLL | ES_NUMBER | WS_TABSTOP, WS_EX_CLIENTEDGE,
            fieldX, iy, S(76), S(23), kIdPomodoroMinutesEdit, state.uiFont));
        AddToTab(1, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"分（1〜180 / ダブルクリック開始時）",
            SS_LEFT, 0, fieldX + S(84), iy + S(4), S(240), S(18), 0, state.helpFont));

        iy += S(34);
        AddToTab(1, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"タイマー終了時に Windows 通知センターへ通知する",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdNotifyCheck, state.uiFont));

        iy += S(26);
        AddToTab(1, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"タイマー停止時に確認ダイアログを表示する",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdConfirmCancelCheck, state.uiFont));

        iy += S(26);
        AddToTab(1, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"コンテキストメニューに追加",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdMenuShowPomodoroCheck, state.uiFont));

        y += S(216);
        AddToTab(1, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ タイマー稼働中に割り当て方向へスクロールすると残り時間を確認でき、ダブルクリックで停止できます。",
            SS_LEFT, 0, pageX + S(4), y, pageW - S(8), S(32), 0, state.helpFont));
    }

    // ==========================================================================
    // タブ 2: 定型テキスト（パターン 1〜5 行・モノクロアイコン選択＋動的プレビュー）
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

        AddToTab(2, CreateChild(hwnd, state.hInstance, L"STATIC", L"アイコン", SS_LEFT, 0, pageX, iy, iconW, S(16), 0, state.helpFont));
        AddToTab(2, CreateChild(hwnd, state.hInstance, L"STATIC", L"定型文・日時パターン（改行は \\n / タグは {yyyy/mm/dd HH:nn} 等）", SS_LEFT, 0, textX, iy, textW + btnMiniW * 2, S(16), 0, state.helpFont));
        iy += S(18);

        state.snippetRowsTopY = iy;
        state.snippetRowStepY = S(28);
        state.snippetPreviewX = pageX;
        state.snippetPreviewW = pageW;
        // 下部のチェックボックス 2 行と絶対に重ならないようプレビュー下端を確保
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

        // 他タブと統一し、オプション＆コンテキストメニュー追加チェックを下部へ配置
        AddToTab(2, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"末尾から先頭へループする",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            pageX + S(4), pageBottom - S(54), pageW - S(8), S(22), kIdSnippetLoopCheck, state.uiFont));
        AddToTab(2, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"コンテキストメニューに追加",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            pageX + S(4), pageBottom - S(28), pageW - S(8), S(22), kIdMenuShowCopyCheck, state.uiFont));
    }

    // ==========================================================================
    // タブ 3: ショートカット
    // ==========================================================================
    {
        int y = pageY;
        const int gx = pageX;
        const int gw = pageW;
        const int ix = gx + S(14);
        const int labelW = S(104);
        const int fieldX = ix + labelW + S(8);

        AddToTab(3, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"ショートカットキー設定",
            BS_GROUPBOX, 0, gx, y, gw, S(126), 0, state.uiFont));

        int iy = y + S(28);
        AddToTab(3, CreateChild(hwnd, state.hInstance, L"STATIC", L"ショートカット:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        HWND scCb = AddToTab(3, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWN | CBS_AUTOHSCROLL | WS_VSCROLL | WS_TABSTOP, 0,
            fieldX, iy, S(204), S(160), kIdShortcutCombo, state.uiFont));
        for (const auto* sc : kShortcutPresets) {
            SendMessageW(scCb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(sc));
        }

        iy += S(28);
        AddToTab(3, CreateChild(
            hwnd, state.hInstance, L"STATIC", L"例: Win+Tab / Win+Shift+S / Ctrl+Shift+Esc（自由入力可）",
            SS_LEFT, 0, fieldX, iy, gw - S(28) - labelW - S(8), S(18), 0, state.helpFont));

        iy += S(30);
        AddToTab(3, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"コンテキストメニューに追加",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdMenuShowShortcutCheck, state.uiFont));

        y += S(140);
        AddToTab(3, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ ホイール操作時のチャージ量や連続発動防止の設定は「全般」タブで調整できます。",
            SS_LEFT, 0, pageX + S(4), y, pageW - S(8), S(32), 0, state.helpFont));
    }

    // ==========================================================================
    // タブ 4: カフェイン
    // ==========================================================================
    {
        int y = pageY;
        const int gx = pageX;
        const int gw = pageW;
        const int ix = gx + S(14);
        const int labelW = S(116);
        const int fieldX = ix + labelW + S(8);

        AddToTab(4, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"カフェイン（スリープ／画面消灯抑止）",
            BS_GROUPBOX, 0, gx, y, gw, S(132), 0, state.uiFont));

        int iy = y + S(28);
        AddToTab(4, CreateChild(hwnd, state.hInstance, L"STATIC", L"最大有効時間:", SS_LEFT, 0, ix, iy + S(3), labelW, S(20), 0, state.uiFont));
        HWND cafCb = AddToTab(4, CreateChild(
            hwnd, state.hInstance, L"COMBOBOX", L"",
            CBS_DROPDOWNLIST | WS_TABSTOP, 0,
            fieldX, iy, S(156), S(180), kIdCaffeineMaxCombo, state.uiFont));
        for (const auto& d : kCaffeineDurations) {
            SendMessageW(cafCb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(d.label));
        }

        iy += S(28);
        AddToTab(4, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ 設定した時間を過ぎると自動でカフェインを解除します（切り忘れ防止）。",
            SS_LEFT, 0, fieldX, iy, gw - S(28) - labelW - S(8), S(18), 0, state.helpFont));

        iy += S(30);
        AddToTab(4, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"コンテキストメニューに追加",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            ix, iy, gw - S(28), S(22), kIdMenuShowCaffeineCheck, state.uiFont));

        y += S(146);
        AddToTab(4, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"・有効中は時計の左側にオレンジ色の小さな円形ドットを常時表示します。\r\n"
            L"・有効中に時計へカーソルを乗せると、ツールチップに抑止ステータスと残り時間を表示します。\r\n"
            L"・ホイール操作時のチャージ量や連続発動防止の設定は「全般」タブで調整できます。",
            SS_LEFT, 0, pageX + S(4), y, pageW - S(8), S(68), 0, state.helpFont));
    }

    // ==========================================================================
    // タブ 5: スポイト（カラーパレット 5 色）
    // ==========================================================================
    {
        int y = pageY;
        const int gx = pageX;
        const int gw = pageW;
        const int ix = gx + S(14);

        AddToTab(5, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"カラーパレット（5色・丸をクリックして色を変更）",
            BS_GROUPBOX, 0, gx, y, gw, S(138), 0, state.uiFont));

        const int innerW = gw - S(28);
        const int colW = innerW / kColorPaletteSlots;
        const int orbSz = S(34);
        const int orbY = y + S(22);
        const int hexY = orbY + orbSz + S(4);
        const int copyY = hexY + S(18);
        const int clrY = copyY + S(25);
        const int btnW = S(50);

        for (int i = 0; i < kColorPaletteSlots; ++i) {
            const int cellX = ix + i * colW;
            const int orbX = cellX + (colW - orbSz) / 2;
            const int btnX = cellX + (colW - btnW) / 2;

            AddToTab(5, CreateChild(
                hwnd, state.hInstance, L"STATIC", L"",
                SS_OWNERDRAW | SS_NOTIFY, 0,
                orbX, orbY, orbSz, orbSz, kIdPaletteSwatchBase + i, state.uiFont));

            AddToTab(5, CreateChild(
                hwnd, state.hInstance, L"STATIC", L"未登録",
                SS_CENTER, 0,
                cellX, hexY, colW, S(16), kIdPaletteHexBase + i, state.helpFont));

            AddToTab(5, CreateChild(
                hwnd, state.hInstance, L"BUTTON", L"コピー",
                BS_PUSHBUTTON | WS_TABSTOP, 0,
                btnX, copyY, btnW, S(21), kIdPaletteCopyBase + i, state.helpFont));

            AddToTab(5, CreateChild(
                hwnd, state.hInstance, L"BUTTON", L"クリア",
                BS_PUSHBUTTON | WS_TABSTOP, 0,
                btnX, clrY, btnW, S(21), kIdPaletteClearBase + i, state.helpFont));
        }

        y += S(146);

        AddToTab(5, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"色を取得したときに自動でクリップボードへコピーする",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            pageX + S(4), y, pageW - S(118), S(22), kIdEyedropperAutoCopyCheck, state.uiFont));
        AddToTab(5, CreateChild(
            hwnd, state.hInstance, L"BUTTON", L"すべてクリア",
            BS_PUSHBUTTON | WS_TABSTOP, 0,
            pageX + pageW - S(104), y - S(1), S(104), S(24), kIdPaletteClearAllBtn, state.uiFont));

        y += S(26);
        AddToTab(5, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"末尾から先頭へループする",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            pageX + S(4), y, pageW - S(8), S(22), kIdEyedropperLoopCheck, state.uiFont));

        y += S(26);
        AddToTab(5, CreateChild(
            hwnd, state.hInstance, L"BUTTON",
            L"コンテキストメニューに追加",
            BS_AUTOCHECKBOX | WS_TABSTOP, 0,
            pageX + S(4), y, pageW - S(8), S(22), kIdMenuShowEyedropperCheck, state.uiFont));

        y += S(28);
        AddToTab(5, CreateChild(
            hwnd, state.hInstance, L"STATIC",
            L"※ スポイト方向へスクロールすると自動で抽出モードになり、ホイールでパレット 1〜5 を切替できます。\r\n"
            L"※ 画面クリックで選択中パレットへ上書き、時計クリックで既存色をコピーします（右クリック/Esc/逆戻しで中止）。",
            SS_LEFT, 0, pageX + S(4), y, pageW - S(8), S(40), 0, state.helpFont));
    }

    // ==========================================================================
    // 下部共通ボタン行 ＋ コピーライト
    // ==========================================================================
    const int btnY = tabY + tabH + S(12);
    const int btnH = S(30);
    const int btnW = S(88);
    const int btnGap = S(8);
    const int rightEnd = margin + contentW;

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

    CreateChild(
        hwnd, state.hInstance, L"STATIC", L"UClock v1.2.0  \u00A9 2026 chiroru",
        SS_RIGHT | SS_NOPREFIX, 0,
        margin, btnY + btnH + S(8), contentW, S(18), kIdCopyrightText, state.helpFont);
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

LRESULT CALLBACK QuickActionWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<QuickActionState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        state = reinterpret_cast<QuickActionState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));

        state->dpi = GetDpiForWindow(hwnd);
        if (state->dpi == 0) state->dpi = 96;

        RECT rc{ 0, 0, state->Scale(576), state->Scale(476) };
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

    case WM_NOTIFY: {
        auto* nm = reinterpret_cast<NMHDR*>(lParam);
        if (state && nm && nm->idFrom == kIdTabControl && nm->code == TCN_SELCHANGE) {
            const int sel = TabCtrl_GetCurSel(nm->hwndFrom);
            SwitchActiveTab(hwnd, *state, sel);
            return 0;
        }
        break;
    }

    case WM_TIMER:
        if (state && wParam == kSnippetPreviewTimerId && state->activeTab == 2) {
            UpdateSnippetPreview(hwnd, *state);
            return 0;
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
            KillTimer(hwnd, kPaletteCopyFeedbackTimerId);
            const UClockConfig latestCfg = ConfigManager::Load(state->iniPath);
            state->paletteHex = latestCfg.colorPalette;
            state->copiedPaletteFeedbackIdx = -1;
            UpdatePaletteUi(hwnd, *state);
        }
        return 0;

    case WM_DRAWITEM: {
        auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (!state || !dis) break;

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
            UClockConfig defCfg;
            PopulateFromConfig(hwnd, *state, defCfg);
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

        // パレット色見本クリック -> カラーチャートで色を設定
        if (id >= kIdPaletteSwatchBase && id < kIdPaletteSwatchBase + kColorPaletteSlots && code == STN_CLICKED) {
            OpenPaletteSlotColorPicker(hwnd, *state, id - kIdPaletteSwatchBase);
            return 0;
        }
        // パレット個別コピー
        if (id >= kIdPaletteCopyBase && id < kIdPaletteCopyBase + kColorPaletteSlots && code == BN_CLICKED) {
            const int idx = id - kIdPaletteCopyBase;
            const std::wstring& hex = state->paletteHex[static_cast<size_t>(idx)];
            if (!hex.empty() && CopyUnicodeToClipboard(hwnd, hex)) {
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
    std::function<void()> onConfigSaved) {
    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES | ICC_TAB_CLASSES;
    InitCommonControlsEx(&icc);

    HICON hBigIcon = static_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    HICON hSmallIcon = static_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));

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

    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        kQuickActionWndClass,
        L"UClock - クイックアクションの設定",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 576, 394,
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
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (hBigIcon) DestroyIcon(hBigIcon);
    if (hSmallIcon) DestroyIcon(hSmallIcon);
}

} // namespace

void QuickActionWindow::OpenOrActivate(
    HINSTANCE hInstance,
    const std::wstring& iniPath,
    std::function<void()> onConfigSaved) {
    std::lock_guard<std::mutex> lock(g_qaWindowMutex);

    if (g_qaActiveHwnd && IsWindow(g_qaActiveHwnd)) {
        ShowWindow(g_qaActiveHwnd, SW_RESTORE);
        SetForegroundWindow(g_qaActiveHwnd);
        return;
    }

    if (g_qaUiThread.joinable()) {
        g_qaUiThread.join();
    }

    g_qaUiThread = std::thread(
        RunQuickActionUiThread,
        hInstance,
        iniPath,
        std::move(onConfigSaved));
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
