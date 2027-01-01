#include "loader/WindowPinTool.h"
#include "loader/ScreenPickHelper.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace uclock::loader {

namespace {

constexpr wchar_t kPinTipClass[] = L"UClock_WindowPinTip_v2";

std::mutex g_pinMutex;
std::atomic<bool> g_pinActive{ false };
std::atomic<bool> g_pinCancelRequested{ false };
HWND g_pinCatcherHwnd = nullptr;
std::thread g_pinThread;

// UClock でピン留め ON にしたウィンドウの追跡リスト（閉じたときの赤ドット自動消灯用）
std::mutex g_trackedPinMutex;
std::vector<HWND> g_trackedPinnedWindows;

bool IsWindowCloaked(HWND hwnd) {
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        return cloaked != 0;
    }
    return false;
}

enum class WindowClassFilter {
    Normal,
    Skip,          // UWP CoreWindow や UClock 自身の補助窓（背後探索を継続）
    BlockExcluded, // タスクバーやデスクトップ（背後の誤選択を防ぐため探索打ち切り）
};

WindowClassFilter ClassifyWindowClass(HWND hwnd) {
    wchar_t cls[128]{};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0) {
        return WindowClassFilter::BlockExcluded;
    }
    if (_wcsicmp(cls, L"Shell_TrayWnd") == 0 ||
        _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
        _wcsicmp(cls, L"Progman") == 0 ||
        _wcsicmp(cls, L"WorkerW") == 0 ||
        _wcsicmp(cls, L"NotifyIconOverflowWindow") == 0 ||
        _wcsicmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0) {
        return WindowClassFilter::BlockExcluded;
    }
    if (_wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
        wcsncmp(cls, L"UClock_", 7) == 0) {
        return WindowClassFilter::Skip;
    }
    return WindowClassFilter::Normal;
}

bool IsExcludedWindowClass(HWND hwnd) {
    return ClassifyWindowClass(hwnd) != WindowClassFilter::Normal;
}

// 映像オーバーレイ・字幕/OSD・不可視ツール窓など、本体ウィンドウの上に重なる無題補助窓かを判定する
bool IsOverlayLikeWindow(HWND hwnd, LONG_PTR style, LONG_PTR exStyle) {
    const bool hasTitle = (GetWindowTextLengthW(hwnd) > 0);
    if (hasTitle) {
        return false;
    }
    const bool isTool = (exStyle & WS_EX_TOOLWINDOW) != 0;
    const bool isNoActivate = (exStyle & WS_EX_NOACTIVATE) != 0;
    const bool hasCaption = (style & WS_CAPTION) == WS_CAPTION;
    return isTool || isNoActivate || !hasCaption;
}

// オーナー (GW_OWNER) を持つ補助／オーバーレイ窓から、可視の本体トップレベルウィンドウへ辿る
HWND ResolveVisibleOwnerMainWindow(HWND hwnd) {
    HWND resolved = nullptr;
    HWND cur = hwnd;
    for (int depth = 0; depth < 16 && cur; ++depth) {
        HWND owner = GetWindow(cur, GW_OWNER);
        if (!owner || owner == cur || !IsWindow(owner)) {
            break;
        }
        cur = owner;
        if (IsWindowVisible(cur) && !IsIconic(cur) && !IsWindowCloaked(cur) && !IsExcludedWindowClass(cur)) {
            resolved = cur;
        }
    }
    return resolved;
}

struct EnumTargetContext {
    POINT pt{};
    DWORD selfPid = 0;
    HWND catcherHwnd = nullptr;
    HWND tipHwnd = nullptr;
    HWND found = nullptr;
    HWND fallbackOverlay = nullptr;
};

BOOL CALLBACK EnumTopLevelAtPointProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumTargetContext*>(lParam);
    if (!ctx || !hwnd) return TRUE;
    if (hwnd == ctx->catcherHwnd || hwnd == ctx->tipHwnd) return TRUE;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;

    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);

    // クリック透過ウィンドウや完全透明 (alpha == 0) のレイヤードオーバーレイを除外
    if ((exStyle & WS_EX_TRANSPARENT) != 0) {
        return TRUE;
    }
    if ((exStyle & WS_EX_LAYERED) != 0) {
        BYTE alpha = 255;
        DWORD flags = 0;
        if (GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) &&
            (flags & LWA_ALPHA) != 0 && alpha == 0) {
            return TRUE;
        }
    }
    if (IsWindowCloaked(hwnd)) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == ctx->selfPid) return TRUE;

    const WindowClassFilter clsFilter = ClassifyWindowClass(hwnd);
    if (clsFilter == WindowClassFilter::Skip) {
        return TRUE;
    }

    RECT rc{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
        if (!GetWindowRect(hwnd, &rc)) return TRUE;
    }
    if (rc.right <= rc.left || rc.bottom <= rc.top) return TRUE;
    if (!PtInRect(&rc, ctx->pt)) return TRUE;

    if (clsFilter == WindowClassFilter::BlockExcluded) {
        // タスクバーやデスクトップが最前面なら、その背後のウィンドウを誤選択しないようここで探索終了
        return FALSE;
    }

    // 映像表示・OSD 等の無題オーバーレイ窓に当たった場合は、オーナー本体への解決または背後探索を優先する
    if (IsOverlayLikeWindow(hwnd, style, exStyle)) {
        if (HWND ownerMain = ResolveVisibleOwnerMainWindow(hwnd)) {
            ctx->found = ownerMain;
            return FALSE;
        }
        if (!ctx->fallbackOverlay) {
            ctx->fallbackOverlay = hwnd;
        }
        return TRUE;
    }

    ctx->found = hwnd;
    return FALSE;
}

// Z オーダー順に可視トップレベルウィンドウを走査し、キャッチャー直下の対象ウィンドウを特定する
HWND FindPinnableWindowAtPoint(POINT pt, HWND catcherHwnd, HWND tipHwnd) {
    EnumTargetContext ctx;
    ctx.pt = pt;
    ctx.selfPid = GetCurrentProcessId();
    ctx.catcherHwnd = catcherHwnd;
    ctx.tipHwnd = tipHwnd;
    EnumWindows(EnumTopLevelAtPointProc, reinterpret_cast<LPARAM>(&ctx));

    HWND candidate = ctx.found ? ctx.found : ctx.fallbackOverlay;
    if (!candidate) {
        return nullptr;
    }
    HWND root = GetAncestor(candidate, GA_ROOT);
    if (root && IsWindow(root) && !IsExcludedWindowClass(root)) {
        return root;
    }
    return candidate;
}

bool IsWindowTopmost(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    return (exStyle & WS_EX_TOPMOST) != 0;
}

std::wstring GetWindowDisplayTitle(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return L"（無題のウィンドウ）";
    const int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return L"（無題のウィンドウ）";
    std::wstring title(static_cast<size_t>(len) + 1, L'\0');
    const int copied = GetWindowTextW(hwnd, title.data(), len + 1);
    title.resize(static_cast<size_t>((copied > 0) ? copied : 0));
    if (title.empty()) return L"（無題のウィンドウ）";
    if (title.size() > 34) {
        title = title.substr(0, 34) + L"\u2026";
    }
    return title;
}

bool EndsWithInsensitive(const std::wstring& s, const wchar_t* suffix) {
    const size_t sufLen = wcslen(suffix);
    if (s.size() < sufLen) return false;
    return _wcsicmp(s.c_str() + (s.size() - sufLen), suffix) == 0;
}

std::wstring QueryProcessExePath(DWORD pid) {
    if (pid == 0) return {};
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return {};
    wchar_t buf[MAX_PATH * 2]{};
    DWORD size = static_cast<DWORD>(std::size(buf));
    std::wstring path;
    if (QueryFullProcessImageNameW(hProc, 0, buf, &size) && size > 0) {
        path.assign(buf, size);
    }
    CloseHandle(hProc);
    return path;
}

struct FindChildPidCtx {
    DWORD parentPid = 0;
    DWORD childPid = 0;
};

BOOL CALLBACK FindDifferentChildPidProc(HWND child, LPARAM lParam) {
    auto* ctx = reinterpret_cast<FindChildPidCtx*>(lParam);
    if (!ctx || !child) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(child, &pid);
    if (pid != 0 && pid != ctx->parentPid) {
        ctx->childPid = pid;
        return FALSE;
    }
    return TRUE;
}

// 対象ウィンドウのアイコンを安全に取得する（outOwned == true の場合のみ DestroyIcon が必要）
HICON AcquireWindowIcon(HWND hwnd, bool& outOwned) {
    outOwned = false;
    if (!hwnd || !IsWindow(hwnd)) {
        return nullptr;
    }

    auto queryMsgIcon = [&](WPARAM iconType) -> HICON {
        DWORD_PTR res = 0;
        if (SendMessageTimeoutW(
                hwnd,
                WM_GETICON,
                iconType,
                0,
                SMTO_ABORTIFHUNG | SMTO_BLOCK,
                60,
                &res) != 0 &&
            res != 0) {
            return reinterpret_cast<HICON>(res);
        }
        return nullptr;
    };

    if (HICON h = queryMsgIcon(ICON_BIG)) return h;
    if (HICON h = queryMsgIcon(ICON_SMALL2)) return h;
    if (HICON h = queryMsgIcon(ICON_SMALL)) return h;

    if (ULONG_PTR clsIcon = GetClassLongPtrW(hwnd, GCLP_HICON)) {
        return reinterpret_cast<HICON>(clsIcon);
    }
    if (ULONG_PTR clsSmIcon = GetClassLongPtrW(hwnd, GCLP_HICONSM)) {
        return reinterpret_cast<HICON>(clsSmIcon);
    }

    // 実行ファイルからアイコンを取得（UWP の ApplicationFrameHost は配下実プロセスの EXE を優先）
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    std::wstring exePath = QueryProcessExePath(pid);
    if (EndsWithInsensitive(exePath, L"\\ApplicationFrameHost.exe")) {
        FindChildPidCtx ctx{ pid, 0 };
        EnumChildWindows(hwnd, FindDifferentChildPidProc, reinterpret_cast<LPARAM>(&ctx));
        if (ctx.childPid != 0) {
            const std::wstring childPath = QueryProcessExePath(ctx.childPid);
            if (!childPath.empty()) {
                exePath = childPath;
            }
        }
    }
    if (!exePath.empty()) {
        SHFILEINFOW sfi{};
        if (SHGetFileInfoW(exePath.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) != 0 &&
            sfi.hIcon) {
            outOwned = true;
            return sfi.hIcon;
        }
    }
    return nullptr;
}

int PruneTrackedPinnedLocked() {
    g_trackedPinnedWindows.erase(
        std::remove_if(
            g_trackedPinnedWindows.begin(),
            g_trackedPinnedWindows.end(),
            [](HWND h) {
                return !h || !IsWindow(h) || !IsWindowVisible(h) || !IsWindowTopmost(h);
            }),
        g_trackedPinnedWindows.end());
    return static_cast<int>(g_trackedPinnedWindows.size());
}

void RecordTrackedPinState(HWND target, bool pinnedNow) {
    std::lock_guard<std::mutex> lock(g_trackedPinMutex);
    auto it = std::find(g_trackedPinnedWindows.begin(), g_trackedPinnedWindows.end(), target);
    if (pinnedNow) {
        if (it == g_trackedPinnedWindows.end()) {
            g_trackedPinnedWindows.push_back(target);
        }
    } else {
        if (it != g_trackedPinnedWindows.end()) {
            g_trackedPinnedWindows.erase(it);
        }
    }
    PruneTrackedPinnedLocked();
}

struct PinTipSession {
    HWND tipHwnd = nullptr;
    HFONT titleFont = nullptr;
    HFONT subFont = nullptr;
    HFONT badgeFont = nullptr;
    HFONT glyphFont = nullptr;
    UINT tipDpi = 0;
    bool cachedIsLightTheme = false;
    bool themeInitialized = false;
    HWND lastHoverTarget = nullptr;
    bool lastHoverTopmost = false;
    bool layoutDirty = true;

    HICON hoverIcon = nullptr;
    bool ownsHoverIcon = false;

    std::wstring line1 = L"ピン留めするウィンドウをクリック";
    std::wstring badgeText;
    std::wstring hintText = L"右クリック / Esc で中止";
    bool hasTarget = false;
    bool targetTopmost = false;
    bool targetAtLimit = false;
    int limitCount = 1;
    bool multiLimitReached = false;

    int cachedW = 280;
    int cachedH = 54;
    int cachedBadgeW = 0;

    WindowPinOutcome outcome = WindowPinOutcome::Cancelled;

    ~PinTipSession() {
        ReleaseHoverIcon();
        DestroyFonts();
    }

    void ReleaseHoverIcon() {
        if (hoverIcon && ownsHoverIcon) {
            DestroyIcon(hoverIcon);
        }
        hoverIcon = nullptr;
        ownsHoverIcon = false;
    }

    void DestroyFonts() {
        if (titleFont) { DeleteObject(titleFont); titleFont = nullptr; }
        if (subFont) { DeleteObject(subFont); subFont = nullptr; }
        if (badgeFont) { DeleteObject(badgeFont); badgeFont = nullptr; }
        if (glyphFont) { DeleteObject(glyphFont); glyphFont = nullptr; }
    }

    void EnsureThemeCached() {
        if (!themeInitialized) {
            cachedIsLightTheme = IsSystemLightTheme();
            themeInitialized = true;
        }
    }

    void EnsureFonts(UINT dpi) {
        if (dpi == 0) dpi = 96;
        if (titleFont && tipDpi == dpi) return;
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

        tipDpi = dpi;
        layoutDirty = true;
    }

    void UpdateHover(POINT pt) {
        if (!tipHwnd || !IsWindow(tipHwnd)) return;

        HWND catcher = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_pinMutex);
            catcher = g_pinCatcherHwnd;
        }
        HWND target = FindPinnableWindowAtPoint(pt, catcher, tipHwnd);
        const bool topmost = target ? IsWindowTopmost(target) : false;
        const bool targetChanged = (target != lastHoverTarget || topmost != lastHoverTopmost);
        if (targetChanged) {
            const bool hwndChanged = (target != lastHoverTarget);
            lastHoverTarget = target;
            lastHoverTopmost = topmost;
            if (hwndChanged) {
                ReleaseHoverIcon();
                if (target) {
                    hoverIcon = AcquireWindowIcon(target, ownsHoverIcon);
                }
            }
            if (target) {
                hasTarget = true;
                targetTopmost = topmost;
                targetAtLimit = (!topmost && multiLimitReached);
                line1 = GetWindowDisplayTitle(target);
                if (topmost) {
                    badgeText = L"ピン留め中";
                    hintText = L"クリックで解除  ・  右クリックで中止";
                } else if (targetAtLimit) {
                    badgeText = L"上限 " + std::to_wstring(limitCount) + L"/" + std::to_wstring(limitCount);
                    hintText = L"解除のみ可能  ・  右クリックで中止";
                } else {
                    badgeText = L"未固定";
                    hintText = L"クリックで最前面に固定  ・  右クリックで中止";
                }
            } else {
                hasTarget = false;
                targetTopmost = false;
                targetAtLimit = false;
                line1 = L"ピン留めするウィンドウをクリック";
                badgeText.clear();
                hintText = L"タスクバー・デスクトップは対象外（Esc で中止）";
            }
            layoutDirty = true;
        }

        UINT dpi = GetDpiForWindow(tipHwnd);
        if (dpi == 0) dpi = 96;
        EnsureFonts(dpi);

        if (layoutDirty) {
            const int S = static_cast<int>(dpi);
            auto Sc = [S](int px) { return MulDiv(px, S, 96); };
            const int padX = Sc(12);
            const int iconBox = Sc(30);
            const int iconGap = Sc(10);
            int line1W = Sc(180);
            int line2W = Sc(180);
            cachedBadgeW = 0;

            HDC hdc = GetDC(tipHwnd);
            if (hdc) {
                HGDIOBJ oldF = titleFont ? SelectObject(hdc, titleFont) : nullptr;
                RECT r1{ 0, 0, 0, 0 };
                DrawTextW(hdc, line1.c_str(), static_cast<int>(line1.size()), &r1, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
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
                ReleaseDC(tipHwnd, hdc);
            }

            const int contentW = std::clamp(std::max(line1W, line2W), Sc(180), Sc(360));
            cachedW = padX + iconBox + iconGap + contentW + padX;
            cachedH = Sc(56);
            layoutDirty = false;
        }

        PositionFloatingTipNearPoint(tipHwnd, pt, cachedW, cachedH, dpi);
        if (targetChanged) {
            InvalidateRect(tipHwnd, nullptr, FALSE);
            UpdateWindow(tipHwnd);
        }
    }
};

LRESULT CALLBACK PinTipWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* sess = reinterpret_cast<PinTipSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        sess = reinterpret_cast<PinTipSession*>(cs->lpCreateParams);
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
                const int dpi = (sess->tipDpi > 0) ? static_cast<int>(sess->tipDpi) : 96;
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

                // 左側アイコンエリア（アプリアイコン取得済みなら実アイコン、なければピン記号を表示）
                if (sess->hoverIcon) {
                    const int iconSz = Sc(26);
                    const int ix = iconX + (iconBox - iconSz) / 2;
                    const int iy = iconY + (iconBox - iconSz) / 2;
                    DrawIconEx(memDc, ix, iy, sess->hoverIcon, iconSz, iconSz, 0, nullptr, DI_NORMAL);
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
                    const COLORREF glyphCol = sess->targetTopmost
                        ? RGB(235, 51, 100)
                        : (isLight ? RGB(88, 94, 104) : RGB(205, 208, 216));
                    SetTextColor(memDc, glyphCol);
                    DrawTextW(memDc, L"\uE718", 1, &glyphRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    if (oldG) SelectObject(memDc, oldG);
                }

                const int textX = iconX + iconBox + Sc(10);
                const int textRight = w - padX;
                const int row1Top = Sc(8);
                const int row1Bottom = Sc(28);
                const int row2Top = Sc(30);
                const int row2Bottom = h - Sc(8);

                SetBkMode(memDc, TRANSPARENT);

                // 1 行目: ウィンドウタイトル（SemiBold）
                HGDIOBJ oldF = sess->titleFont ? SelectObject(memDc, sess->titleFont) : nullptr;
                RECT r1{ textX, row1Top, textRight, row1Bottom };
                SetTextColor(memDc, titleCol);
                DrawTextW(memDc, sess->line1.c_str(), static_cast<int>(sess->line1.size()), &r1,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

                // 2 行目: 状態バッジピル ＋ 操作案内
                int hintX = textX;
                if (!sess->badgeText.empty() && sess->cachedBadgeW > 0) {
                    COLORREF pillBg = isLight ? RGB(236, 240, 246) : RGB(58, 60, 66);
                    COLORREF pillBd = isLight ? RGB(208, 214, 224) : RGB(92, 96, 106);
                    COLORREF pillFg = isLight ? RGB(60, 70, 86) : RGB(214, 218, 226);
                    if (sess->targetTopmost) {
                        pillBg = isLight ? RGB(253, 232, 238) : RGB(86, 30, 46);
                        pillBd = isLight ? RGB(235, 162, 184) : RGB(190, 58, 94);
                        pillFg = isLight ? RGB(200, 32, 78) : RGB(255, 152, 178);
                    } else if (sess->targetAtLimit) {
                        pillBg = isLight ? RGB(255, 242, 218) : RGB(84, 58, 22);
                        pillBd = isLight ? RGB(235, 194, 118) : RGB(192, 138, 48);
                        pillFg = isLight ? RGB(164, 90, 0) : RGB(255, 210, 120);
                    }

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

void RunPinThread(HINSTANCE hInstance, int maxPinnedCount, WindowPinTool::ResultCallback onFinished) {
    const int limitCount = std::clamp(maxPinnedCount, 1, 3);
    WNDCLASSEXW tWc{};
    tWc.cbSize = sizeof(tWc);
    tWc.style = CS_DROPSHADOW;
    tWc.lpfnWndProc = PinTipWndProc;
    tWc.hInstance = hInstance;
    tWc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    tWc.lpszClassName = kPinTipClass;
    RegisterClassExW(&tWc);

    PinTipSession sess;
    sess.limitCount = limitCount;
    sess.multiLimitReached = (limitCount > 1 && WindowPinTool::PruneAndCountPinnedWindows() >= limitCount);
    ScreenPickCallbacks callbacks;
    callbacks.onStart = [&sess, hInstance](POINT initPt) {
        sess.tipHwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            kPinTipClass,
            L"",
            WS_POPUP,
            0, 0, 260, 46,
            nullptr,
            nullptr,
            hInstance,
            &sess);
        sess.UpdateHover(initPt);
    };
    callbacks.onMove = [&sess](POINT pt) {
        sess.UpdateHover(pt);
    };
    callbacks.onLeftClick = [&sess, limitCount](POINT pt) {
        if (sess.tipHwnd && IsWindow(sess.tipHwnd)) {
            ShowWindow(sess.tipHwnd, SW_HIDE);
        }
        HWND catcher = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_pinMutex);
            catcher = g_pinCatcherHwnd;
        }
        HWND target = FindPinnableWindowAtPoint(pt, catcher, sess.tipHwnd);
        if (!target) {
            sess.outcome = WindowPinOutcome::Cancelled;
            return;
        }

        const bool wasTopmost = IsWindowTopmost(target);
        if (!wasTopmost && limitCount > 1 && WindowPinTool::PruneAndCountPinnedWindows() >= limitCount) {
            // 複数許可モードで上限（3 件）に達している場合は新規ピン留めを行わない
            sess.outcome = WindowPinOutcome::LimitReached;
            return;
        }
        const HWND insertAfter = wasTopmost ? HWND_NOTOPMOST : HWND_TOPMOST;
        const BOOL ok = SetWindowPos(
            target,
            insertAfter,
            0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        const bool nowTopmost = IsWindowTopmost(target);
        if (!ok || (nowTopmost == wasTopmost)) {
            sess.outcome = WindowPinOutcome::PermissionDenied;
            return;
        }

        RecordTrackedPinState(target, nowTopmost);
        if (nowTopmost && limitCount == 1) {
            // 単一モード時は既存のピン留めを自動解除して新しいウィンドウへ切り替える
            std::vector<HWND> toEvict;
            {
                std::lock_guard<std::mutex> lock(g_trackedPinMutex);
                PruneTrackedPinnedLocked();
                while (static_cast<int>(g_trackedPinnedWindows.size()) > 1) {
                    HWND oldest = g_trackedPinnedWindows.front();
                    if (oldest == target && g_trackedPinnedWindows.size() > 1) {
                        oldest = g_trackedPinnedWindows[1];
                        g_trackedPinnedWindows.erase(g_trackedPinnedWindows.begin() + 1);
                    } else {
                        g_trackedPinnedWindows.erase(g_trackedPinnedWindows.begin());
                    }
                    if (oldest && oldest != target) {
                        toEvict.push_back(oldest);
                    }
                }
            }
            for (HWND oldHwnd : toEvict) {
                if (IsWindow(oldHwnd) && IsWindowTopmost(oldHwnd)) {
                    SetWindowPos(
                        oldHwnd,
                        HWND_NOTOPMOST,
                        0, 0, 0, 0,
                        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                }
            }
        }
        sess.outcome = nowTopmost ? WindowPinOutcome::PinnedOn : WindowPinOutcome::PinnedOff;
    };
    callbacks.onCancel = [&sess]() {
        sess.outcome = WindowPinOutcome::Cancelled;
        if (sess.tipHwnd && IsWindow(sess.tipHwnd)) {
            ShowWindow(sess.tipHwnd, SW_HIDE);
        }
    };
    callbacks.onCleanup = [&sess]() {
        if (sess.tipHwnd && IsWindow(sess.tipHwnd)) {
            DestroyWindow(sess.tipHwnd);
            sess.tipHwnd = nullptr;
        }
    };

    RunScreenPickLoop(hInstance, callbacks, g_pinCancelRequested, g_pinMutex, g_pinCatcherHwnd);

    const int activeCount = WindowPinTool::PruneAndCountPinnedWindows();
    g_pinActive.store(false);
    if (onFinished) {
        onFinished(sess.outcome, activeCount);
    }
}

} // namespace

void WindowPinTool::StartAsync(HINSTANCE hInstance, int maxPinnedCount, ResultCallback onFinished) {
    bool expected = false;
    if (!g_pinActive.compare_exchange_strong(expected, true)) {
        return;
    }

    std::lock_guard<std::mutex> lock(g_pinMutex);
    if (g_pinThread.joinable()) {
        g_pinThread.join();
    }
    g_pinCancelRequested.store(false);
    g_pinThread = std::thread(RunPinThread, hInstance, maxPinnedCount, std::move(onFinished));
}

int WindowPinTool::PruneAndCountPinnedWindows() {
    std::lock_guard<std::mutex> lock(g_trackedPinMutex);
    return PruneTrackedPinnedLocked();
}

std::vector<PinnedWindowEntry> WindowPinTool::GetTrackedPinnedWindows() {
    std::vector<HWND> alive;
    {
        std::lock_guard<std::mutex> lock(g_trackedPinMutex);
        PruneTrackedPinnedLocked();
        alive = g_trackedPinnedWindows;
    }

    std::vector<PinnedWindowEntry> entries;
    entries.reserve(alive.size());
    for (HWND hwnd : alive) {
        if (!hwnd || !IsWindow(hwnd) || !IsWindowTopmost(hwnd)) {
            continue;
        }
        PinnedWindowEntry e;
        e.hwndValue = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
        e.title = GetWindowDisplayTitle(hwnd);
        if (e.title.size() > 24) {
            e.title = e.title.substr(0, 24) + L"\u2026";
        }
        entries.push_back(std::move(e));
    }
    return entries;
}

WindowPinOutcome WindowPinTool::UnpinWindowByHandle(uint64_t hwndValue, int& outRemainingCount) {
    if (hwndValue == 0) {
        // 追跡中の全ウィンドウのピン留めを解除
        std::vector<HWND> targets;
        {
            std::lock_guard<std::mutex> lock(g_trackedPinMutex);
            PruneTrackedPinnedLocked();
            targets = g_trackedPinnedWindows;
        }
        bool anyUnpinned = false;
        bool anyDenied = false;
        for (HWND hwnd : targets) {
            if (!hwnd || !IsWindow(hwnd) || !IsWindowTopmost(hwnd)) {
                RecordTrackedPinState(hwnd, false);
                continue;
            }
            const BOOL ok = SetWindowPos(
                hwnd,
                HWND_NOTOPMOST,
                0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            if (!ok || IsWindowTopmost(hwnd)) {
                anyDenied = true;
            } else {
                RecordTrackedPinState(hwnd, false);
                anyUnpinned = true;
            }
        }
        outRemainingCount = PruneAndCountPinnedWindows();
        if (anyUnpinned) return WindowPinOutcome::PinnedOff;
        if (anyDenied) return WindowPinOutcome::PermissionDenied;
        return WindowPinOutcome::Cancelled;
    }

    HWND target = reinterpret_cast<HWND>(static_cast<uintptr_t>(hwndValue));
    if (!target || !IsWindow(target)) {
        RecordTrackedPinState(target, false);
        outRemainingCount = PruneAndCountPinnedWindows();
        return WindowPinOutcome::Cancelled;
    }

    if (!IsWindowTopmost(target)) {
        RecordTrackedPinState(target, false);
        outRemainingCount = PruneAndCountPinnedWindows();
        return WindowPinOutcome::PinnedOff;
    }

    const BOOL ok = SetWindowPos(
        target,
        HWND_NOTOPMOST,
        0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (!ok || IsWindowTopmost(target)) {
        outRemainingCount = PruneAndCountPinnedWindows();
        return WindowPinOutcome::PermissionDenied;
    }

    RecordTrackedPinState(target, false);
    outRemainingCount = PruneAndCountPinnedWindows();
    return WindowPinOutcome::PinnedOff;
}

void WindowPinTool::CancelIfActive() {
    g_pinCancelRequested.store(true);
    HWND target = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_pinMutex);
        target = g_pinCatcherHwnd;
    }
    if (target && IsWindow(target)) {
        PostMessageW(target, WM_CLOSE, 0, 0);
    }

    std::thread th;
    {
        std::lock_guard<std::mutex> lock(g_pinMutex);
        if (g_pinThread.joinable()) {
            th = std::move(g_pinThread);
        }
    }
    if (th.joinable()) {
        th.join();
    }
    g_pinActive.store(false);
}

} // namespace uclock::loader
