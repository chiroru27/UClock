#include "loader/EyedropperTool.h"
#include "loader/ScreenPickHelper.h"
#include "common/Logger.h"

#include <dwmapi.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#ifndef WM_POINTERWHEEL
#define WM_POINTERWHEEL 0x024E
#endif

namespace uclock::loader {

namespace {

constexpr wchar_t kOverlayWndClass[] = L"UClock_EyedropperCursorCatcher_v2";
constexpr wchar_t kPreviewWndClass[] = L"UClock_EyedropperPreview_v2";
constexpr int kCursorCatcherSize = 48;
constexpr UINT_PTR kCloseDelayTimerId = 1;
constexpr UINT kMsgEyedropperMove = WM_APP + 1;
constexpr UINT kMsgEyedropperWheel = WM_APP + 2;
constexpr UINT kMsgEyedropperLeftClick = WM_APP + 3;
constexpr UINT kMsgEyedropperCancel = WM_APP + 4;
constexpr UINT kMsgEyedropperTouchpadWheel = WM_APP + 5;

std::mutex g_eyeMutex;
std::atomic<bool> g_eyeActive{ false };
std::atomic<bool> g_eyeCancelRequested{ false };
std::atomic<HWND> g_eyeHookTargetHwnd{ nullptr };
std::atomic<bool> g_eyeHookFinished{ false };
std::atomic<int> g_eyeSwallowButtonUp{ 0 }; // 1=LBUTTONUP, 2=RBUTTONUP, 3=MBUTTONUP
HWND g_eyeOverlayHwnd = nullptr;
std::thread g_eyeThread;

LRESULT CALLBACK EyedropperLowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && lParam) {
        HWND target = g_eyeHookTargetHwnd.load();
        if (target) {
            const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
            if (g_eyeHookFinished.load()) {
                // クリック確定直後の対応する BUTTONUP だけ 1 回飲み込んで裏アプリへの誤爆を防ぐ
                const int expectedUp = g_eyeSwallowButtonUp.load();
                if ((expectedUp == 1 && wParam == WM_LBUTTONUP) ||
                    (expectedUp == 2 && wParam == WM_RBUTTONUP) ||
                    (expectedUp == 3 && wParam == WM_MBUTTONUP)) {
                    g_eyeSwallowButtonUp.store(0);
                    PostMessageW(target, WM_CLOSE, 0, 0);
                    return 1;
                }
                return CallNextHookEx(nullptr, nCode, wParam, lParam);
            }

            if (wParam == WM_MOUSEMOVE) {
                PostMessageW(
                    target,
                    kMsgEyedropperMove,
                    static_cast<WPARAM>(static_cast<intptr_t>(ms->pt.x)),
                    static_cast<LPARAM>(static_cast<intptr_t>(ms->pt.y)));
            } else if (wParam == WM_MOUSEWHEEL) {
                const int delta = static_cast<short>(HIWORD(ms->mouseData));
                if (delta != 0) {
                    PostMessageW(target, kMsgEyedropperWheel, static_cast<WPARAM>(static_cast<intptr_t>(delta)), 0);
                }
                return 1;
            } else if (wParam == WM_LBUTTONDOWN) {
                g_eyeHookFinished.store(true);
                g_eyeSwallowButtonUp.store(1);
                PostMessageW(
                    target,
                    kMsgEyedropperLeftClick,
                    static_cast<WPARAM>(static_cast<intptr_t>(ms->pt.x)),
                    static_cast<LPARAM>(static_cast<intptr_t>(ms->pt.y)));
                return 1;
            } else if (wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN) {
                g_eyeHookFinished.store(true);
                g_eyeSwallowButtonUp.store((wParam == WM_RBUTTONDOWN) ? 2 : 3);
                PostMessageW(target, kMsgEyedropperCancel, 0, 0);
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT CALLBACK EyedropperLowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (kb && kb->vkCode == VK_ESCAPE) {
            HWND target = g_eyeHookTargetHwnd.load();
            if (target && !g_eyeHookFinished.exchange(true)) {
                PostMessageW(target, kMsgEyedropperCancel, 0, 0);
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

bool CopyUnicodeToClipboard(const std::wstring& text) {
    if (!OpenClipboard(nullptr)) {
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
    SetClipboardData(CF_UNICODETEXT, hMem);
    CloseClipboard();
    return true;
}

std::wstring FormatHexColor(uint32_t rgb24) {
    wchar_t buf[16]{};
    swprintf_s(
        buf,
        L"#%02X%02X%02X",
        static_cast<unsigned>((rgb24 >> 16) & 0xFF),
        static_cast<unsigned>((rgb24 >> 8) & 0xFF),
        static_cast<unsigned>(rgb24 & 0xFF));
    return buf;
}

struct EyedropperSession {
    HINSTANCE hInstance = nullptr;
    EyedropperStartParams params;
    EyedropperTool::SlotChangedCallback onSlotChanged;
    int wheelDeltaAccum = 0;
    ULONGLONG lastDirectWheelTick = 0;

    int vx = 0;
    int vy = 0;
    int vw = 0;
    int vh = 0;
    HDC snapDc = nullptr;
    HBITMAP snapBmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    const uint32_t* pixels = nullptr;

    HWND overlayHwnd = nullptr;
    HWND previewHwnd = nullptr;
    HFONT titleFont = nullptr;
    HFONT subFont = nullptr;
    HFONT badgeFont = nullptr;
    HFONT glyphFont = nullptr;
    UINT previewDpi = 0;
    bool cachedIsLightTheme = false;
    bool themeInitialized = false;

    bool cursorInClockRect = false;
    bool previewHasColor = true;
    uint32_t currentRgb = 0;
    std::wstring currentHex = L"#000000";
    std::wstring titleLine = L"#000000";
    std::wstring badgeText = L"パレット 1";
    std::wstring hintText = L"クリックで取得";

    int cachedW = 220;
    int cachedH = 56;
    int cachedBadgeW = 0;
    bool layoutDirty = true;
    int lastMeasuredSlot = -1;
    bool lastMeasuredInClock = false;
    bool lastMeasuredHasColor = false;

    EyedropperOutcome outcome = EyedropperOutcome::Cancelled;
    bool finished = false;

    void DestroyFonts() {
        if (titleFont) { DeleteObject(titleFont); titleFont = nullptr; }
        if (subFont) { DeleteObject(subFont); subFont = nullptr; }
        if (badgeFont) { DeleteObject(badgeFont); badgeFont = nullptr; }
        if (glyphFont) { DeleteObject(glyphFont); glyphFont = nullptr; }
    }

    ~EyedropperSession() {
        DestroyFonts();
        if (snapDc && oldBmp) SelectObject(snapDc, oldBmp);
        if (snapBmp) DeleteObject(snapBmp);
        if (snapDc) DeleteDC(snapDc);
    }

    void EnsureThemeCached() {
        if (!themeInitialized) {
            cachedIsLightTheme = IsSystemLightTheme();
            themeInitialized = true;
        }
    }

    int CurrentSlot() const {
        return std::clamp(params.slotIndex, 0, kEyedropperPaletteCount - 1);
    }

    bool CurrentSlotHasColor() const {
        const size_t idx = static_cast<size_t>(CurrentSlot());
        return params.paletteHasColor[idx] && !params.paletteHex[idx].empty();
    }

    uint32_t CurrentSlotRgb() const {
        return params.paletteRgb[static_cast<size_t>(CurrentSlot())];
    }

    const std::wstring& CurrentSlotHex() const {
        return params.paletteHex[static_cast<size_t>(CurrentSlot())];
    }

    bool IsPointInClockException(POINT pt) const {
        if (!params.hasClockRect) return false;
        return PtInRect(&params.clockRect, pt) != FALSE;
    }

    bool CaptureDesktopSnapshot() {
        vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
        vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (vw <= 0 || vh <= 0) {
            return false;
        }

        HDC screenDc = GetDC(nullptr);
        if (!screenDc) {
            return false;
        }

        snapDc = CreateCompatibleDC(screenDc);
        if (!snapDc) {
            ReleaseDC(nullptr, screenDc);
            return false;
        }

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = vw;
        bmi.bmiHeader.biHeight = -vh;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* rawBits = nullptr;
        snapBmp = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &rawBits, nullptr, 0);
        if (!snapBmp || !rawBits) {
            ReleaseDC(nullptr, screenDc);
            return false;
        }

        oldBmp = SelectObject(snapDc, snapBmp);
        BitBlt(snapDc, 0, 0, vw, vh, screenDc, vx, vy, SRCCOPY | CAPTUREBLT);
        ReleaseDC(nullptr, screenDc);

        pixels = static_cast<const uint32_t*>(rawBits);
        return true;
    }

    uint32_t SamplePixelAtScreen(int sx, int sy) const {
        if (pixels && vw > 0 && vh > 0) {
            const int x = std::clamp(sx - vx, 0, vw - 1);
            const int y = std::clamp(sy - vy, 0, vh - 1);
            return pixels[static_cast<size_t>(y) * static_cast<size_t>(vw) + static_cast<size_t>(x)] & 0x00FFFFFFu;
        }
        HDC dc = GetDC(nullptr);
        if (!dc) return 0;
        const COLORREF cr = GetPixel(dc, sx, sy);
        ReleaseDC(nullptr, dc);
        return (static_cast<uint32_t>(GetRValue(cr)) << 16) |
               (static_cast<uint32_t>(GetGValue(cr)) << 8) |
               static_cast<uint32_t>(GetBValue(cr));
    }

    void EnsurePreviewFont(UINT dpi) {
        if (dpi == 0) dpi = 96;
        if (titleFont && previewDpi == dpi) return;
        DestroyFonts();

        NONCLIENTMETRICSW ncm{};
        ncm.cbSize = sizeof(ncm);
        LOGFONTW baseLf{};
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
            baseLf = ncm.lfMessageFont;
        } else {
            wcsncpy_s(baseLf.lfFaceName, L"Segoe UI", _TRUNCATE);
            baseLf.lfCharSet = DEFAULT_CHARSET;
        }
        baseLf.lfQuality = CLEARTYPE_QUALITY;

        LOGFONTW tLf = baseLf;
        tLf.lfHeight = -MulDiv(10, static_cast<int>(dpi), 72);
        tLf.lfWeight = FW_SEMIBOLD;
        titleFont = CreateFontIndirectW(&tLf);

        LOGFONTW sLf = baseLf;
        sLf.lfHeight = -MulDiv(17, static_cast<int>(dpi), 144); // 8.5pt
        sLf.lfWeight = FW_NORMAL;
        subFont = CreateFontIndirectW(&sLf);

        LOGFONTW bLf = baseLf;
        bLf.lfHeight = -MulDiv(8, static_cast<int>(dpi), 72);
        bLf.lfWeight = FW_SEMIBOLD;
        badgeFont = CreateFontIndirectW(&bLf);

        glyphFont = CreateFontW(
            -MulDiv(15, static_cast<int>(dpi), 72),
            0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
            L"Segoe Fluent Icons");

        previewDpi = dpi;
        layoutDirty = true;
    }

    void UpdateCursorShape() const {
        if (cursorInClockRect) {
            SetCursor(LoadCursorW(nullptr, CurrentSlotHasColor() ? IDC_HAND : IDC_ARROW));
        } else {
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        }
    }

    void UpdatePreviewAtPoint(POINT pt) {
        cursorInClockRect = IsPointInClockException(pt);

        // 48x48px の極小カーソル追従窓をカーソル中心へ移動（全画面判定を完全に回避しつつ十字/指カーソルを維持）
        if (overlayHwnd && IsWindow(overlayHwnd) && !finished) {
            SetWindowPos(
                overlayHwnd,
                HWND_TOPMOST,
                pt.x - kCursorCatcherSize / 2,
                pt.y - kCursorCatcherSize / 2,
                kCursorCatcherSize,
                kCursorCatcherSize,
                SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        UpdateCursorShape();

        const int slotNo = CurrentSlot() + 1;
        badgeText = L"パレット " + std::to_wstring(slotNo);
        if (cursorInClockRect) {
            if (CurrentSlotHasColor()) {
                previewHasColor = true;
                currentRgb = CurrentSlotRgb();
                currentHex = CurrentSlotHex();
                titleLine = currentHex;
                hintText = L"クリックでコピー  ・  右クリックで中止";
            } else {
                previewHasColor = false;
                currentRgb = 0;
                currentHex.clear();
                titleLine = L"未登録";
                hintText = L"画面の色をクリックして登録";
            }
        } else {
            previewHasColor = true;
            currentRgb = SamplePixelAtScreen(pt.x, pt.y);
            currentHex = FormatHexColor(currentRgb);
            titleLine = currentHex;
            hintText = L"クリックで取得  ・  ホイールで切替";
        }

        if (slotNo != lastMeasuredSlot ||
            cursorInClockRect != lastMeasuredInClock ||
            previewHasColor != lastMeasuredHasColor) {
            lastMeasuredSlot = slotNo;
            lastMeasuredInClock = cursorInClockRect;
            lastMeasuredHasColor = previewHasColor;
            layoutDirty = true;
        }

        if (!previewHwnd || !IsWindow(previewHwnd)) return;

        UINT dpi = GetDpiForWindow(previewHwnd);
        if (dpi == 0) dpi = 96;
        EnsurePreviewFont(dpi);

        if (layoutDirty) {
            const int S = static_cast<int>(dpi);
            auto Sc = [S](int px) { return MulDiv(px, S, 96); };
            const int padX = Sc(12);
            const int iconBox = Sc(30);
            const int iconGap = Sc(10);
            int line1W = Sc(100);
            int line2W = Sc(160);
            cachedBadgeW = 0;

            HDC hdc = GetDC(previewHwnd);
            if (hdc) {
                HGDIOBJ oldF = titleFont ? SelectObject(hdc, titleFont) : nullptr;
                // HEX 文字列は 7 文字固定のため代表幅（#FFFFFF）も加味して移動中の幅ブレを防ぐ
                const std::wstring sampleTitle = previewHasColor ? L"#FFFFFF" : titleLine;
                RECT r1{ 0, 0, 0, 0 };
                DrawTextW(hdc, sampleTitle.c_str(), static_cast<int>(sampleTitle.size()), &r1, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
                line1W = r1.right - r1.left;

                int badgeTotalW = 0;
                if (!badgeText.empty()) {
                    if (badgeFont) SelectObject(hdc, badgeFont);
                    RECT rb{ 0, 0, 0, 0 };
                    DrawTextW(hdc, badgeText.c_str(), static_cast<int>(badgeText.size()), &rb, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
                    cachedBadgeW = (rb.right - rb.left) + Sc(12);
                    badgeTotalW = cachedBadgeW + Sc(7);
                }

                if (subFont) SelectObject(hdc, subFont);
                RECT r2{ 0, 0, 0, 0 };
                DrawTextW(hdc, hintText.c_str(), static_cast<int>(hintText.size()), &r2, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
                line2W = badgeTotalW + (r2.right - r2.left);

                if (oldF) SelectObject(hdc, oldF);
                ReleaseDC(previewHwnd, hdc);
            }

            const int contentW = std::clamp(std::max(line1W, line2W), Sc(160), Sc(340));
            cachedW = padX + iconBox + iconGap + contentW + padX;
            cachedH = Sc(56);
            layoutDirty = false;
        }

        PositionFloatingTipNearPoint(previewHwnd, pt, cachedW, cachedH, dpi);
        InvalidateRect(previewHwnd, nullptr, FALSE);
        UpdateWindow(previewHwnd);
    }

    void UpdatePreviewAtCursor() {
        POINT pt{};
        if (GetCursorPos(&pt)) {
            UpdatePreviewAtPoint(pt);
        }
    }
};

LRESULT CALLBACK PreviewWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* sess = reinterpret_cast<EyedropperSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        sess = reinterpret_cast<EyedropperSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(sess));
        ApplyRoundedTipCorners(hwnd);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        if (sess && hdc && w > 0 && h > 0) {
            HDC memDc = CreateCompatibleDC(hdc);
            HBITMAP memBmp = memDc ? CreateCompatibleBitmap(hdc, w, h) : nullptr;
            if (memDc && memBmp) {
                HGDIOBJ oldBmp = SelectObject(memDc, memBmp);

                sess->EnsureThemeCached();
                const bool isLight = sess->cachedIsLightTheme;
                const int dpi = (sess->previewDpi > 0) ? static_cast<int>(sess->previewDpi) : 96;
                auto Sc = [dpi](int px) { return MulDiv(px, dpi, 96); };

                const COLORREF bgCol = isLight ? RGB(251, 251, 251) : RGB(40, 40, 44);
                const COLORREF borderCol = isLight ? RGB(208, 208, 212) : RGB(82, 82, 88);
                const COLORREF titleCol = isLight ? RGB(24, 24, 26) : RGB(246, 246, 248);
                const COLORREF hintCol = isLight ? RGB(96, 96, 102) : RGB(182, 182, 190);
                const COLORREF iconWellBg = isLight ? RGB(240, 242, 245) : RGB(54, 54, 60);

                RECT localRc{ 0, 0, w, h };
                HBRUSH bgBr = CreateSolidBrush(bgCol);
                FillRect(memDc, &localRc, bgBr);
                DeleteObject(bgBr);

                HBRUSH bdBr = CreateSolidBrush(borderCol);
                FrameRect(memDc, &localRc, bdBr);
                DeleteObject(bdBr);

                const int padX = Sc(12);
                const int iconBox = Sc(30);
                const int iconX = padX;
                const int iconY = (h - iconBox) / 2;

                // 左側アイコンエリア（色あり＝角丸色見本、未登録＝角丸枠＋スポイト記号）
                if (sess->previewHasColor) {
                    const COLORREF pickedCr = RGB(
                        (sess->currentRgb >> 16) & 0xFF,
                        (sess->currentRgb >> 8) & 0xFF,
                        sess->currentRgb & 0xFF);
                    const COLORREF swBorder = isLight ? RGB(150, 154, 162) : RGB(195, 198, 206);
                    HPEN swPen = CreatePen(PS_SOLID, 1, swBorder);
                    HBRUSH swBr = CreateSolidBrush(pickedCr);
                    HGDIOBJ oldPen = SelectObject(memDc, swPen);
                    HGDIOBJ oldBr = SelectObject(memDc, swBr);
                    RoundRect(memDc, iconX, iconY, iconX + iconBox, iconY + iconBox, Sc(7), Sc(7));
                    SelectObject(memDc, oldBr);
                    SelectObject(memDc, oldPen);
                    DeleteObject(swBr);
                    DeleteObject(swPen);
                } else {
                    HBRUSH wellBr = CreateSolidBrush(iconWellBg);
                    HGDIOBJ oldPen = SelectObject(memDc, GetStockObject(NULL_PEN));
                    HGDIOBJ oldBr = SelectObject(memDc, wellBr);
                    RoundRect(memDc, iconX, iconY, iconX + iconBox, iconY + iconBox, Sc(7), Sc(7));
                    SelectObject(memDc, oldBr);
                    SelectObject(memDc, oldPen);
                    DeleteObject(wellBr);

                    RECT glyphRc{ iconX, iconY, iconX + iconBox, iconY + iconBox };
                    HGDIOBJ oldG = sess->glyphFont ? SelectObject(memDc, sess->glyphFont) : nullptr;
                    SetBkMode(memDc, TRANSPARENT);
                    SetTextColor(memDc, isLight ? RGB(88, 94, 104) : RGB(205, 208, 216));
                    DrawTextW(memDc, L"\uEF3C", 1, &glyphRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    if (oldG) SelectObject(memDc, oldG);
                }

                const int textX = iconX + iconBox + Sc(10);
                const int textRight = w - padX;
                const int row1Top = Sc(8);
                const int row1Bottom = Sc(28);
                const int row2Top = Sc(30);
                const int row2Bottom = h - Sc(8);

                SetBkMode(memDc, TRANSPARENT);

                // 1 行目: カラーコード（SemiBold）
                HGDIOBJ oldF = sess->titleFont ? SelectObject(memDc, sess->titleFont) : nullptr;
                RECT r1{ textX, row1Top, textRight, row1Bottom };
                SetTextColor(memDc, titleCol);
                DrawTextW(memDc, sess->titleLine.c_str(), static_cast<int>(sess->titleLine.size()), &r1,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

                // 2 行目: パレット番号ピルバッジ ＋ 操作案内
                int hintX = textX;
                if (!sess->badgeText.empty() && sess->cachedBadgeW > 0) {
                    const COLORREF pillBg = isLight ? RGB(236, 240, 246) : RGB(58, 60, 66);
                    const COLORREF pillBd = isLight ? RGB(208, 214, 224) : RGB(92, 96, 106);
                    const COLORREF pillFg = isLight ? RGB(60, 70, 86) : RGB(214, 218, 226);

                    const int badgeH = Sc(17);
                    const int badgeY = row2Top + std::max(0, ((row2Bottom - row2Top) - badgeH) / 2);
                    RECT pillRc{ textX, badgeY, std::min(textRight, textX + sess->cachedBadgeW), badgeY + badgeH };

                    HPEN pPen = CreatePen(PS_SOLID, 1, pillBd);
                    HBRUSH pBr = CreateSolidBrush(pillBg);
                    HGDIOBJ oldP = SelectObject(memDc, pPen);
                    HGDIOBJ oldB = SelectObject(memDc, pBr);
                    RoundRect(memDc, pillRc.left, pillRc.top, pillRc.right, pillRc.bottom, Sc(6), Sc(6));
                    SelectObject(memDc, oldB);
                    SelectObject(memDc, oldP);
                    DeleteObject(pBr);
                    DeleteObject(pPen);

                    if (sess->badgeFont) SelectObject(memDc, sess->badgeFont);
                    SetTextColor(memDc, pillFg);
                    DrawTextW(memDc, sess->badgeText.c_str(), static_cast<int>(sess->badgeText.size()), &pillRc,
                        DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

                    hintX = pillRc.right + Sc(7);
                }

                if (hintX < textRight) {
                    if (sess->subFont) SelectObject(memDc, sess->subFont);
                    RECT r2{ hintX, row2Top, textRight, row2Bottom };
                    SetTextColor(memDc, hintCol);
                    DrawTextW(memDc, sess->hintText.c_str(), static_cast<int>(sess->hintText.size()), &r2,
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                }

                if (oldF) SelectObject(memDc, oldF);

                BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
                SelectObject(memDc, oldBmp);
            }
            if (memBmp) DeleteObject(memBmp);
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

void HandleEyedropperWheel(HWND hwnd, EyedropperSession* sess, int delta) {
    if (!sess || sess->finished || delta == 0) {
        return;
    }

    // スポイトに入った方向を進行方向とする（メニュー等から起動した場合は下スクロールを進行方向）
    const int forwardDir = (sess->params.wheelEnterDir != 0) ? sess->params.wheelEnterDir : -1;
    const int dir = (delta > 0) ? 1 : -1;
    const bool sameDir = (dir == forwardDir);
    const int signedDelta = sameDir ? std::abs(delta) : -std::abs(delta);
    // 高精度タッチパッドでスクロール方向を反転させた場合は前の累積をリセットする
    if ((sess->wheelDeltaAccum > 0 && signedDelta < 0) ||
        (sess->wheelDeltaAccum < 0 && signedDelta > 0)) {
        sess->wheelDeltaAccum = 0;
    }
    sess->wheelDeltaAccum += signedDelta;

    int slot = sess->CurrentSlot();
    bool slotChanged = false;
    bool shouldCancel = false;

    while (sess->wheelDeltaAccum >= 120) {
        sess->wheelDeltaAccum -= 120;
        if (slot + 1 < kEyedropperPaletteCount) {
            ++slot;
            slotChanged = true;
        } else if (sess->params.loopPalette) {
            slot = 0;
            slotChanged = true;
        }
    }
    while (sess->wheelDeltaAccum <= -120) {
        sess->wheelDeltaAccum += 120;
        if (slot > 0) {
            --slot;
            slotChanged = true;
        } else {
            // パレット1からさらに逆スクロールされたらキャンセルして通常時計へ戻る
            shouldCancel = true;
            sess->wheelDeltaAccum = 0;
            break;
        }
    }

    if (shouldCancel) {
        g_eyeHookFinished.store(true);
        sess->outcome = EyedropperOutcome::Cancelled;
        sess->finished = true;
        DestroyWindow(hwnd);
        return;
    }

    if (slotChanged) {
        sess->params.slotIndex = slot;
        if (sess->onSlotChanged) {
            sess->onSlotChanged(slot);
        }
        sess->UpdatePreviewAtCursor();
    }
}

LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* sess = reinterpret_cast<EyedropperSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        sess = reinterpret_cast<EyedropperSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(sess));
        return 0;
    }
    case WM_MOUSEACTIVATE:
        // アクティブ化を完全に抑止し、Windows 11 の全画面「応答不可 (🔔Z)」自動発動を防ぐ
        return MA_NOACTIVATE;

    case WM_SETCURSOR:
        if (sess) {
            sess->UpdateCursorShape();
        } else {
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        }
        return TRUE;

    case WM_MOUSEMOVE:
        if (sess && !sess->finished) {
            sess->UpdatePreviewAtCursor();
        }
        return 0;

    case kMsgEyedropperMove:
        if (sess && !sess->finished) {
            POINT pt{
                static_cast<LONG>(static_cast<intptr_t>(wParam)),
                static_cast<LONG>(static_cast<intptr_t>(lParam))
            };
            sess->UpdatePreviewAtPoint(pt);
        }
        return 0;

    case kMsgEyedropperWheel:
        if (sess) sess->lastDirectWheelTick = GetTickCount64();
        HandleEyedropperWheel(hwnd, sess, static_cast<int>(static_cast<intptr_t>(wParam)));
        return 0;

    case WM_MOUSEWHEEL:
    case WM_POINTERWHEEL:
        if (sess) sess->lastDirectWheelTick = GetTickCount64();
        HandleEyedropperWheel(hwnd, sess, GET_WHEEL_DELTA_WPARAM(wParam));
        return 0;

    case kMsgEyedropperTouchpadWheel:
        if (sess && !sess->finished) {
            const ULONGLONG nowTick = GetTickCount64();
            if (sess->lastDirectWheelTick == 0 || (nowTick - sess->lastDirectWheelTick) >= 100) {
                HandleEyedropperWheel(hwnd, sess, static_cast<int>(static_cast<intptr_t>(wParam)));
            }
        }
        return 0;

    case kMsgEyedropperLeftClick:
        if (sess && !sess->finished) {
            POINT pt{
                static_cast<LONG>(static_cast<intptr_t>(wParam)),
                static_cast<LONG>(static_cast<intptr_t>(lParam))
            };
            if (sess->IsPointInClockException(pt)) {
                // 時計領域をクリック -> 選択中パレットに既存色があればそのままコピー（空なら中止）
                if (sess->CurrentSlotHasColor()) {
                    sess->currentRgb = sess->CurrentSlotRgb();
                    sess->currentHex = sess->CurrentSlotHex();
                    sess->outcome = EyedropperOutcome::CopiedExistingSlot;
                } else {
                    sess->outcome = EyedropperOutcome::Cancelled;
                }
            } else {
                // 時計以外をクリック -> 新規ピクセル色を取得して選択パレットへ上書き
                sess->currentRgb = sess->SamplePixelAtScreen(pt.x, pt.y);
                sess->currentHex = FormatHexColor(sess->currentRgb);
                sess->outcome = EyedropperOutcome::PickedNewColor;
            }
            sess->finished = true;
            // 見た目は即座に消し、直後の LBUTTONUP を飲み込んでから安全に終了（最大 180ms 保険）
            ShowWindow(hwnd, SW_HIDE);
            if (sess->previewHwnd && IsWindow(sess->previewHwnd)) {
                ShowWindow(sess->previewHwnd, SW_HIDE);
            }
            SetTimer(hwnd, kCloseDelayTimerId, 180, nullptr);
        }
        return 0;

    case kMsgEyedropperCancel:
        if (sess && !sess->finished) {
            sess->outcome = EyedropperOutcome::Cancelled;
            sess->finished = true;
            ShowWindow(hwnd, SW_HIDE);
            if (sess->previewHwnd && IsWindow(sess->previewHwnd)) {
                ShowWindow(sess->previewHwnd, SW_HIDE);
            }
            if (g_eyeSwallowButtonUp.load() != 0) {
                SetTimer(hwnd, kCloseDelayTimerId, 180, nullptr);
            } else {
                DestroyWindow(hwnd);
            }
        }
        return 0;

    case WM_TIMER:
        if (wParam == kCloseDelayTimerId) {
            KillTimer(hwnd, kCloseDelayTimerId);
            DestroyWindow(hwnd);
            return 0;
        }
        break;

    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
        // 通常は低レベルマウスフック側で処理済み（念のため消費）
        return 0;

    case WM_CLOSE:
        KillTimer(hwnd, kCloseDelayTimerId);
        if (sess) {
            sess->finished = true;
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (sess && sess->previewHwnd && IsWindow(sess->previewHwnd)) {
            DestroyWindow(sess->previewHwnd);
            sess->previewHwnd = nullptr;
        }
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void RunEyedropperThread(
    HINSTANCE hInstance,
    EyedropperStartParams params,
    EyedropperTool::SlotChangedCallback onSlotChanged,
    EyedropperTool::ResultCallback onFinished) {
    WNDCLASSEXW ovWc{};
    ovWc.cbSize = sizeof(ovWc);
    ovWc.lpfnWndProc = OverlayWndProc;
    ovWc.hInstance = hInstance;
    ovWc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    ovWc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    ovWc.lpszClassName = kOverlayWndClass;
    RegisterClassExW(&ovWc);

    WNDCLASSEXW prWc{};
    prWc.cbSize = sizeof(prWc);
    prWc.style = CS_DROPSHADOW;
    prWc.lpfnWndProc = PreviewWndProc;
    prWc.hInstance = hInstance;
    prWc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    prWc.lpszClassName = kPreviewWndClass;
    RegisterClassExW(&prWc);

    EyedropperSession sess;
    sess.hInstance = hInstance;
    sess.params = std::move(params);
    sess.onSlotChanged = std::move(onSlotChanged);
    sess.CaptureDesktopSnapshot();

    POINT initPt{};
    GetCursorPos(&initPt);

    // 全画面オーバーレイを作らず、カーソル直下にだけ追従する 48x48px の極小透明ウィンドウを使うことで
    // Windows 11 のフルスクリーン自動「応答不可 (🔔Z)」発動を構造上 100% 回避する
    HWND overlay = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE,
        kOverlayWndClass,
        L"",
        WS_POPUP,
        initPt.x - kCursorCatcherSize / 2,
        initPt.y - kCursorCatcherSize / 2,
        kCursorCatcherSize,
        kCursorCatcherSize,
        nullptr,
        nullptr,
        hInstance,
        &sess);

    if (overlay) {
        sess.overlayHwnd = overlay;
        SetLayeredWindowAttributes(overlay, 0, 1, LWA_ALPHA);

        sess.previewHwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            kPreviewWndClass,
            L"",
            WS_POPUP,
            0, 0, 110, 34,
            nullptr,
            nullptr,
            hInstance,
            &sess);

        {
            std::lock_guard<std::mutex> lock(g_eyeMutex);
            g_eyeOverlayHwnd = overlay;
        }
        if (g_eyeCancelRequested.load()) {
            // 起動直後にキャンセルが要求された場合はフックやメッセージループに入らず破棄する
            DestroyWindow(overlay);
        } else {
            g_eyeHookFinished.store(false);
            g_eyeSwallowButtonUp.store(0);
            g_eyeHookTargetHwnd.store(overlay);

            HHOOK mouseHook = SetWindowsHookExW(WH_MOUSE_LL, EyedropperLowLevelMouseProc, hInstance, 0);
            HHOOK keyHook = SetWindowsHookExW(WH_KEYBOARD_LL, EyedropperLowLevelKeyboardProc, hInstance, 0);

            ShowWindow(overlay, SW_SHOWNOACTIVATE);
            sess.UpdatePreviewAtPoint(initPt);

            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }

            g_eyeHookTargetHwnd.store(nullptr);
            g_eyeHookFinished.store(false);
            g_eyeSwallowButtonUp.store(0);
            if (keyHook) UnhookWindowsHookEx(keyHook);
            if (mouseHook) UnhookWindowsHookEx(mouseHook);
        }

        {
            std::lock_guard<std::mutex> lock(g_eyeMutex);
            if (g_eyeOverlayHwnd == overlay) {
                g_eyeOverlayHwnd = nullptr;
            }
        }
    }

    if (sess.outcome == EyedropperOutcome::CopiedExistingSlot) {
        CopyUnicodeToClipboard(sess.currentHex);
        Logger::Info(L"パレットからカラーコードをコピーしました: " + sess.currentHex);
    } else if (sess.outcome == EyedropperOutcome::PickedNewColor) {
        if (sess.params.autoCopyOnPick) {
            CopyUnicodeToClipboard(sess.currentHex);
        }
        Logger::Info(L"画面スポイトで色を取得しパレットへ格納しました: " + sess.currentHex);
    }

    g_eyeActive.store(false);
    if (onFinished) {
        onFinished(
            sess.outcome,
            sess.params.slotIndex,
            (sess.outcome != EyedropperOutcome::Cancelled) ? sess.currentRgb : 0,
            (sess.outcome != EyedropperOutcome::Cancelled) ? sess.currentHex : L"");
    }
}

} // namespace

bool EyedropperTool::StartAsync(
    HINSTANCE hInstance,
    const EyedropperStartParams& params,
    SlotChangedCallback onSlotChanged,
    ResultCallback onFinished) {
    bool expected = false;
    if (!g_eyeActive.compare_exchange_strong(expected, true)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_eyeMutex);
    if (g_eyeThread.joinable()) {
        g_eyeThread.join();
    }
    g_eyeCancelRequested.store(false);
    g_eyeThread = std::thread(
        RunEyedropperThread,
        hInstance,
        params,
        std::move(onSlotChanged),
        std::move(onFinished));
    return true;
}

void EyedropperTool::CancelIfActive() {
    g_eyeCancelRequested.store(true);
    HWND target = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_eyeMutex);
        target = g_eyeOverlayHwnd;
    }
    if (target && IsWindow(target)) {
        PostMessageW(target, WM_CLOSE, 0, 0);
    }

    std::thread th;
    {
        std::lock_guard<std::mutex> lock(g_eyeMutex);
        if (g_eyeThread.joinable()) {
            th = std::move(g_eyeThread);
        }
    }
    if (th.joinable()) {
        th.join();
    }
    g_eyeActive.store(false);
}

void EyedropperTool::PostTouchpadWheel(int delta) {
    if (delta == 0 || !g_eyeActive.load() || g_eyeHookFinished.load()) {
        return;
    }
    HWND target = g_eyeHookTargetHwnd.load();
    if (target && IsWindow(target)) {
        PostMessageW(
            target,
            kMsgEyedropperTouchpadWheel,
            static_cast<WPARAM>(static_cast<intptr_t>(delta)),
            0);
    }
}

} // namespace uclock::loader
