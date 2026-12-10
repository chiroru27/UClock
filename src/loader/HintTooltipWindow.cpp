#include "loader/HintTooltipWindow.h"

#include <dwmapi.h>
#include <algorithm>
#include <mutex>
#include <thread>

namespace uclock::loader {

namespace {

constexpr wchar_t kHintWndClass[] = L"UClock_FloatingHintWindow_v1";
constexpr UINT kMsgUpdateHint = WM_APP + 101;
constexpr UINT kMsgHideHint = WM_APP + 102;

struct HintRequest {
    std::wstring text;
    int anchorX = 0;
    int anchorY = 0;
    bool placeBelow = true;
};

std::mutex g_hintMutex;
HWND g_hintHwnd = nullptr;
HANDLE g_hintReadyEvent = nullptr;
std::thread g_hintThread;
HintRequest g_pendingReq;

// Windows 11 のシステムテーマがライトかダークか判定
bool IsSystemLightTheme() {
    DWORD value = 0;
    DWORD size = sizeof(value);
    const LSTATUS st = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"SystemUsesLightTheme",
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &size);
    return (st == ERROR_SUCCESS && value != 0);
}

struct HintWndState {
    std::wstring text;
    HFONT font = nullptr;
    UINT dpi = 96;
    bool isMultiLine = false;
    int padX = 10;
    int padY = 6;

    ~HintWndState() {
        if (font) DeleteObject(font);
    }

    void EnsureFont(UINT targetDpi) {
        if (targetDpi == 0) targetDpi = 96;
        if (font && dpi == targetDpi) return;
        if (font) {
            DeleteObject(font);
            font = nullptr;
        }
        dpi = targetDpi;

        NONCLIENTMETRICSW ncm{};
        ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
            ncm.lfMessageFont.lfHeight = -MulDiv(9, static_cast<int>(dpi), 72);
            font = CreateFontIndirectW(&ncm.lfMessageFont);
        } else {
            font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        }
    }
};

void ApplyPositionAndShow(HWND hwnd, HintWndState& state, const HintRequest& req) {
    if (req.text.empty()) {
        ShowWindow(hwnd, SW_HIDE);
        state.text.clear();
        return;
    }

    POINT anchorPt{ req.anchorX, req.anchorY };
    HMONITOR hMon = MonitorFromPoint(anchorPt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    UINT dpi = GetDpiForWindow(hwnd);
    if (dpi == 0) dpi = 96;
    state.EnsureFont(dpi);
    state.text = req.text;

    const int padX = MulDiv(10, static_cast<int>(dpi), 96);
    const int padY = MulDiv(6, static_cast<int>(dpi), 96);
    const int gapY = MulDiv(6, static_cast<int>(dpi), 96);
    const int edgeMargin = MulDiv(8, static_cast<int>(dpi), 96);
    const int maxTextW = MulDiv(360, static_cast<int>(dpi), 96);
    const int maxTextH = MulDiv(280, static_cast<int>(dpi), 96);

    state.padX = padX;
    state.padY = padY;

    const bool hasExplicitNewline = (state.text.find(L'\n') != std::wstring::npos);

    HDC hdc = GetDC(hwnd);
    RECT textRc{ 0, 0, maxTextW, 0 };
    bool isMultiLine = hasExplicitNewline;
    if (hdc) {
        HGDIOBJ oldFont = SelectObject(hdc, state.font);
        if (!hasExplicitNewline) {
            RECT singleRc{ 0, 0, 0, 0 };
            DrawTextW(
                hdc,
                state.text.c_str(),
                static_cast<int>(state.text.size()),
                &singleRc,
                DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
            if ((singleRc.right - singleRc.left) <= maxTextW) {
                textRc = singleRc;
                isMultiLine = false;
            } else {
                // 最大幅を超える長文は折り返して複数行表示
                textRc = RECT{ 0, 0, maxTextW, 0 };
                DrawTextW(
                    hdc,
                    state.text.c_str(),
                    static_cast<int>(state.text.size()),
                    &textRc,
                    DT_CALCRECT | DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX);
                isMultiLine = true;
            }
        } else {
            textRc = RECT{ 0, 0, maxTextW, 0 };
            DrawTextW(
                hdc,
                state.text.c_str(),
                static_cast<int>(state.text.size()),
                &textRc,
                DT_CALCRECT | DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX);
            isMultiLine = true;
        }
        SelectObject(hdc, oldFont);
        ReleaseDC(hwnd, hdc);
    }

    state.isMultiLine = isMultiLine;
    const int clampedTextW = std::clamp(static_cast<int>(textRc.right - textRc.left), 1, maxTextW);
    const int clampedTextH = std::clamp(static_cast<int>(textRc.bottom - textRc.top), 1, maxTextH);

    const int winW = clampedTextW + padX * 2;
    const int winH = clampedTextH + padY * 2;

    int posX = req.anchorX - winW / 2;
    if (posX + winW > mi.rcMonitor.right - edgeMargin) {
        posX = mi.rcMonitor.right - edgeMargin - winW;
    }
    if (posX < mi.rcMonitor.left + edgeMargin) {
        posX = mi.rcMonitor.left + edgeMargin;
    }

    int posY = req.placeBelow ? (req.anchorY + gapY) : (req.anchorY - winH - gapY);
    if (posY + winH > mi.rcMonitor.bottom - edgeMargin) {
        posY = mi.rcMonitor.bottom - edgeMargin - winH;
    }
    if (posY < mi.rcMonitor.top + edgeMargin) {
        posY = mi.rcMonitor.top + edgeMargin;
    }

    SetWindowPos(
        hwnd,
        HWND_TOPMOST,
        posX,
        posY,
        winW,
        winH,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(hwnd, nullptr, TRUE);
    UpdateWindow(hwnd);
}

LRESULT CALLBACK HintWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<HintWndState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        state = reinterpret_cast<HintWndState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));

        // Windows 11 ネイティブの角丸とドロップシャドウを適用
        const DWORD cornerPref = 3; // DWMWCP_ROUNDSMALL
        DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &cornerPref, sizeof(cornerPref));
        return 0;
    }

    case kMsgUpdateHint: {
        if (state) {
            HintRequest req;
            {
                std::lock_guard<std::mutex> lock(g_hintMutex);
                req = g_pendingReq;
            }
            ApplyPositionAndShow(hwnd, *state, req);
        }
        return 0;
    }

    case kMsgHideHint:
        if (state) {
            state->text.clear();
        }
        ShowWindow(hwnd, SW_HIDE);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        if (state && hdc) {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            const int w = rc.right - rc.left;
            const int h = rc.bottom - rc.top;

            if (w > 0 && h > 0) {
                // ダブルバッファ描画でスロット切替時のちらつきを防止
                HDC memDc = CreateCompatibleDC(hdc);
                HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
                HDC drawDc = (memDc && memBmp) ? memDc : hdc;
                HGDIOBJ oldBmp = (memDc && memBmp) ? SelectObject(memDc, memBmp) : nullptr;

                const bool isLight = IsSystemLightTheme();
                const COLORREF bgCol = isLight ? RGB(249, 249, 249) : RGB(44, 44, 44);
                const COLORREF borderCol = isLight ? RGB(210, 210, 210) : RGB(78, 78, 78);
                const COLORREF textCol = isLight ? RGB(26, 26, 26) : RGB(245, 245, 245);

                HBRUSH bgBrush = CreateSolidBrush(bgCol);
                FillRect(drawDc, &rc, bgBrush);
                DeleteObject(bgBrush);

                HBRUSH borderBrush = CreateSolidBrush(borderCol);
                FrameRect(drawDc, &rc, borderBrush);
                DeleteObject(borderBrush);

                HGDIOBJ oldFont = SelectObject(drawDc, state->font);
                SetTextColor(drawDc, textCol);
                SetBkMode(drawDc, TRANSPARENT);

                if (state->isMultiLine) {
                    RECT textRc = rc;
                    textRc.left += state->padX;
                    textRc.top += state->padY;
                    textRc.right -= state->padX;
                    textRc.bottom -= state->padY;
                    DrawTextW(
                        drawDc,
                        state->text.c_str(),
                        static_cast<int>(state->text.size()),
                        &textRc,
                        DT_LEFT | DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX | DT_END_ELLIPSIS);
                } else {
                    DrawTextW(
                        drawDc,
                        state->text.c_str(),
                        static_cast<int>(state->text.size()),
                        &rc,
                        DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                }
                SelectObject(drawDc, oldFont);

                if (memDc && memBmp) {
                    BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
                    SelectObject(memDc, oldBmp);
                }
                if (memBmp) DeleteObject(memBmp);
                if (memDc) DeleteDC(memDc);
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void EnsureHintThreadStarted(HINSTANCE hInstance) {
    if (g_hintHwnd && IsWindow(g_hintHwnd)) {
        return;
    }

    if (g_hintThread.joinable()) {
        g_hintThread.join();
    }

    g_hintReadyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_hintThread = std::thread([hInstance]() {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = HintWndProc;
        wc.hInstance = hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kHintWndClass;
        RegisterClassExW(&wc);

        HintWndState state;
        HWND hwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            kHintWndClass,
            L"",
            WS_POPUP,
            0, 0, 10, 10,
            nullptr,
            nullptr,
            hInstance,
            &state);

        {
            std::lock_guard<std::mutex> lock(g_hintMutex);
            g_hintHwnd = hwnd;
        }
        if (g_hintReadyEvent) {
            SetEvent(g_hintReadyEvent);
        }

        if (!hwnd) return;

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        {
            std::lock_guard<std::mutex> lock(g_hintMutex);
            if (g_hintHwnd == hwnd) {
                g_hintHwnd = nullptr;
            }
        }
    });

    if (g_hintReadyEvent) {
        WaitForSingleObject(g_hintReadyEvent, 2000);
        CloseHandle(g_hintReadyEvent);
        g_hintReadyEvent = nullptr;
    }
}

} // namespace

void HintTooltipWindow::Update(
    HINSTANCE hInstance,
    const std::wstring& text,
    int anchorX,
    int anchorY,
    bool placeBelow) {
    HWND target = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_hintMutex);
        g_pendingReq.text = text;
        g_pendingReq.anchorX = anchorX;
        g_pendingReq.anchorY = anchorY;
        g_pendingReq.placeBelow = placeBelow;

        if (text.empty()) {
            target = g_hintHwnd;
        } else {
            if (!g_hintHwnd || !IsWindow(g_hintHwnd)) {
                // ロック解放後にスレッド初期化するため一旦抜ける
            } else {
                target = g_hintHwnd;
            }
        }
    }

    if (!text.empty() && !target) {
        EnsureHintThreadStarted(hInstance);
        std::lock_guard<std::mutex> lock(g_hintMutex);
        target = g_hintHwnd;
    }

    if (target && IsWindow(target)) {
        PostMessageW(target, text.empty() ? kMsgHideHint : kMsgUpdateHint, 0, 0);
    }
}

void HintTooltipWindow::Hide() {
    HWND target = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_hintMutex);
        g_pendingReq.text.clear();
        target = g_hintHwnd;
    }
    if (target && IsWindow(target)) {
        PostMessageW(target, kMsgHideHint, 0, 0);
    }
}

void HintTooltipWindow::Shutdown() {
    HWND target = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_hintMutex);
        target = g_hintHwnd;
    }
    if (target && IsWindow(target)) {
        PostMessageW(target, WM_CLOSE, 0, 0);
    }

    std::thread th;
    {
        std::lock_guard<std::mutex> lock(g_hintMutex);
        if (g_hintThread.joinable()) {
            th = std::move(g_hintThread);
        }
    }
    if (th.joinable()) {
        th.join();
    }
}

} // namespace uclock::loader
