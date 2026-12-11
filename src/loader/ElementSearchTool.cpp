#include "loader/ElementSearchTool.h"
#include "loader/ScreenPickHelper.h"

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace uclock::loader {

namespace {

constexpr wchar_t kSearchTipClass[] = L"UClock_ElementSearchTip_v1";

std::mutex g_searchMutex;
std::atomic<bool> g_searchActive{ false };
std::atomic<bool> g_searchCancelRequested{ false };
HWND g_searchHwnd = nullptr;
std::thread g_searchThread;

struct SearchTipSession {
    HWND tipHwnd = nullptr;
    HFONT tipFont = nullptr;
    bool ownsTipFont = false;
    UINT tipDpi = 96;
    int cachedTextW = 0;
    UINT cachedMeasureDpi = 0;
    bool cachedIsLightTheme = false;
    bool themeInitialized = false;
    bool picked = false;
    POINT pickedPt{};
    std::wstring label = L"時計エリアをクリックして要素名を調べる（右クリック / Esc で中止）";

    ~SearchTipSession() {
        if (tipFont && ownsTipFont) {
            DeleteObject(tipFont);
        }
    }

    void EnsureThemeCached() {
        if (!themeInitialized) {
            cachedIsLightTheme = IsSystemLightTheme();
            themeInitialized = true;
        }
    }

    void EnsureTipFont(UINT dpi) {
        if (dpi == 0) dpi = 96;
        if (tipFont && tipDpi == dpi) return;
        if (tipFont && ownsTipFont) {
            DeleteObject(tipFont);
        }
        tipFont = CreatePickTipFont(dpi, true, ownsTipFont);
        tipDpi = dpi;
        cachedMeasureDpi = 0;
    }

    void UpdateTipPosition(POINT pt) {
        if (!tipHwnd || !IsWindow(tipHwnd)) return;

        UINT dpi = GetDpiForWindow(tipHwnd);
        if (dpi == 0) dpi = 96;
        EnsureTipFont(dpi);

        const int pad = MulDiv(10, static_cast<int>(dpi), 96);
        const int h = MulDiv(34, static_cast<int>(dpi), 96);
        const bool dpiChanged = (cachedMeasureDpi != dpi || cachedTextW <= 0);
        if (dpiChanged) {
            int measuredW = MulDiv(260, static_cast<int>(dpi), 96);
            HDC hdc = GetDC(tipHwnd);
            if (hdc) {
                HGDIOBJ oldF = SelectObject(hdc, tipFont);
                RECT trc{ 0, 0, 0, 0 };
                DrawTextW(hdc, label.c_str(), static_cast<int>(label.size()), &trc,
                    DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
                measuredW = trc.right - trc.left;
                SelectObject(hdc, oldF);
                ReleaseDC(tipHwnd, hdc);
            }
            cachedTextW = measuredW;
            cachedMeasureDpi = dpi;
        }

        const int w = cachedTextW + pad * 2;
        PositionFloatingTipNearPoint(tipHwnd, pt, w, h, dpi);
        if (dpiChanged) {
            InvalidateRect(tipHwnd, nullptr, FALSE);
            UpdateWindow(tipHwnd);
        }
    }
};

LRESULT CALLBACK SearchTipWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* sess = reinterpret_cast<SearchTipSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        sess = reinterpret_cast<SearchTipSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(sess));
        ApplyRoundedTipCorners(hwnd);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        if (sess && hdc) {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            sess->EnsureThemeCached();
            const bool isLight = sess->cachedIsLightTheme;
            const COLORREF bgCol = isLight ? RGB(249, 249, 249) : RGB(38, 38, 38);
            const COLORREF borderCol = isLight ? RGB(190, 190, 190) : RGB(90, 90, 90);
            const COLORREF textCol = isLight ? RGB(26, 26, 26) : RGB(245, 245, 245);

            HBRUSH bgBr = CreateSolidBrush(bgCol);
            FillRect(hdc, &rc, bgBr);
            DeleteObject(bgBr);

            HBRUSH bdBr = CreateSolidBrush(borderCol);
            FrameRect(hdc, &rc, bdBr);
            DeleteObject(bdBr);

            HGDIOBJ oldF = sess->tipFont ? SelectObject(hdc, sess->tipFont) : nullptr;
            SetTextColor(hdc, textCol);
            SetBkMode(hdc, TRANSPARENT);
            DrawTextW(hdc, sess->label.c_str(), static_cast<int>(sess->label.size()), &rc,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            if (oldF) SelectObject(hdc, oldF);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void RunSearchThread(HINSTANCE hInstance, ElementSearchTool::PickCallback onFinished) {
    WNDCLASSEXW tWc{};
    tWc.cbSize = sizeof(tWc);
    tWc.lpfnWndProc = SearchTipWndProc;
    tWc.hInstance = hInstance;
    tWc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    tWc.lpszClassName = kSearchTipClass;
    RegisterClassExW(&tWc);

    SearchTipSession sess;
    ScreenPickCallbacks callbacks;
    callbacks.onStart = [&sess, hInstance](POINT initPt) {
        sess.tipHwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            kSearchTipClass,
            L"",
            WS_POPUP,
            0, 0, 260, 34,
            nullptr,
            nullptr,
            hInstance,
            &sess);
        sess.UpdateTipPosition(initPt);
    };
    callbacks.onMove = [&sess](POINT pt) {
        sess.UpdateTipPosition(pt);
    };
    callbacks.onLeftClick = [&sess](POINT pt) {
        sess.picked = true;
        sess.pickedPt = pt;
        if (sess.tipHwnd && IsWindow(sess.tipHwnd)) {
            ShowWindow(sess.tipHwnd, SW_HIDE);
        }
    };
    callbacks.onCancel = [&sess]() {
        sess.picked = false;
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

    RunScreenPickLoop(hInstance, callbacks, g_searchCancelRequested, g_searchMutex, g_searchHwnd);

    g_searchActive.store(false);
    if (onFinished) {
        onFinished(sess.picked, sess.pickedPt);
    }
}

} // namespace

void ElementSearchTool::StartAsync(HINSTANCE hInstance, PickCallback onFinished) {
    bool expected = false;
    if (!g_searchActive.compare_exchange_strong(expected, true)) {
        return;
    }

    std::lock_guard<std::mutex> lock(g_searchMutex);
    if (g_searchThread.joinable()) {
        g_searchThread.join();
    }
    g_searchCancelRequested.store(false);
    g_searchThread = std::thread(RunSearchThread, hInstance, std::move(onFinished));
}

void ElementSearchTool::CancelIfActive() {
    g_searchCancelRequested.store(true);
    HWND target = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_searchMutex);
        target = g_searchHwnd;
    }
    if (target && IsWindow(target)) {
        PostMessageW(target, WM_CLOSE, 0, 0);
    }

    std::thread th;
    {
        std::lock_guard<std::mutex> lock(g_searchMutex);
        if (g_searchThread.joinable()) {
            th = std::move(g_searchThread);
        }
    }
    if (th.joinable()) {
        th.join();
    }
    g_searchActive.store(false);
}

} // namespace uclock::loader
