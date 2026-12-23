#include "loader/EyedropperTool.h"
#include "loader/ScreenPickHelper.h"
#include "common/Logger.h"

#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <objidl.h>
#include <wrl/client.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace Gdiplus {
using std::max;
using std::min;
}
#include <gdiplus.h>

#ifndef WM_POINTERWHEEL
#define WM_POINTERWHEEL 0x024E
#endif

namespace uclock::loader {

namespace {

constexpr wchar_t kOverlayWndClass[] = L"UClock_EyedropperCursorCatcher_v2";
constexpr wchar_t kPreviewWndClass[] = L"UClock_EyedropperPreview_v2";
constexpr wchar_t kLoupeWndClass[] = L"UClock_EyedropperLoupe_v1";
constexpr int kCursorCatcherSize = 240; // 高速移動でもカーソルが枠外へ飛び出さない余裕サイズ（全画面未満で応答不可は発動しない）
constexpr int kLoupeGridSize = 15;      // 中心ピクセルを明確にする奇数グリッド (15x15)
constexpr int kLoupeHalf = kLoupeGridSize / 2;
constexpr UINT_PTR kCloseDelayTimerId = 1;
constexpr double kLoupeShowAnimMs = 180.0; // 展開アニメーション時間
constexpr double kLoupeHideAnimMs = 150.0; // 収納アニメーション時間
constexpr UINT kMsgEyedropperMove = WM_APP + 1;
constexpr UINT kMsgEyedropperWheel = WM_APP + 2;
constexpr UINT kMsgEyedropperLeftClick = WM_APP + 3;
constexpr UINT kMsgEyedropperCancel = WM_APP + 4;
constexpr UINT kMsgEyedropperTouchpadWheel = WM_APP + 5;
constexpr UINT kMsgEyedropperShiftChanged = WM_APP + 6;

double EyedropperNowMs() {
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

// スポイトスレッド内でのみ GDI+ を有効化する RAII ガード
struct ScopedEyedropperGdiplus {
    ULONG_PTR token = 0;
    bool initialized = false;

    ScopedEyedropperGdiplus() {
        Gdiplus::GdiplusStartupInput input;
        initialized = (Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok);
    }
    ~ScopedEyedropperGdiplus() {
        if (initialized) {
            Gdiplus::GdiplusShutdown(token);
        }
    }
    ScopedEyedropperGdiplus(const ScopedEyedropperGdiplus&) = delete;
    ScopedEyedropperGdiplus& operator=(const ScopedEyedropperGdiplus&) = delete;
};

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
    if (nCode == HC_ACTION && lParam) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        HWND target = g_eyeHookTargetHwnd.load();
        if (kb && target) {
            const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
            const bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
            if (isDown && kb->vkCode == VK_ESCAPE) {
                if (!g_eyeHookFinished.exchange(true)) {
                    PostMessageW(target, kMsgEyedropperCancel, 0, 0);
                    return 1;
                }
            } else if ((isDown || isUp) &&
                       (kb->vkCode == VK_SHIFT || kb->vkCode == VK_LSHIFT || kb->vkCode == VK_RSHIFT)) {
                if (!g_eyeHookFinished.load()) {
                    PostMessageW(target, kMsgEyedropperShiftChanged, isDown ? 1 : 0, 0);
                }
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
    HWND loupeHwnd = nullptr;
    HDC loupeDibDc = nullptr;
    HBITMAP loupeDibBmp = nullptr;
    HGDIOBJ loupeOldBmp = nullptr;
    uint32_t* loupeDibBits = nullptr;
    int loupeDibSz = 0;

    HFONT titleFont = nullptr;
    HFONT subFont = nullptr;
    HFONT badgeFont = nullptr;
    HFONT glyphFont = nullptr;
    UINT previewDpi = 0;
    bool cachedIsLightTheme = false;
    bool themeInitialized = false;

    bool cursorInClockRect = false;
    bool previewHasColor = true;
    bool shiftHeld = false;
    // 全体の連続アニメーション進捗 [0.0, 1.0]
    double animVal = 0.0;
    double animStartVal = 0.0;
    double animTargetVal = 0.0;
    double animStartMs = 0.0;
    double animDurationMs = kLoupeShowAnimMs;
    double loupeP = 0.0;      // 拡大鏡の展開率 [0.0, 1.0]
    double chipShrinkP = 0.0; // チップ小窓スペースの縮小率 [0.0, 1.0]
    bool loupeAnimating = false;
    bool animInitialized = false;
    bool loupeIsShown = false;
    int lastPreviewW = 0;
    int lastPreviewH = 0;
    int lastSwatchAlphaByte = 255;
    int lastHintAnimByte = 0;
    POINT lastPt{};
    uint32_t currentRgb = 0;
    std::wstring currentHex = L"#000000";
    std::wstring titleLine = L"#000000";
    std::wstring badgeText = L"パレット 1";
    std::wstring hintText = L"クリックで取得";

    int cachedCompactW = 220;
    int cachedCompactH = 56;
    int cachedTipW = 190;
    int cachedTipH = 56;
    int cachedBadgeW = 0;
    int cachedHintPrefixW = 0;
    bool layoutDirty = true;
    int lastMeasuredSlot = -1;
    bool lastMeasuredInClock = false;
    bool lastMeasuredHasColor = false;
    bool lastMeasuredMagnifier = false;

    bool IsMagnifierVisible() const {
        return !cursorInClockRect && (params.showMagnifierByDefault || shiftHeld);
    }

    // 拡大鏡との入れ替わりがちらつかないよう、小窓の不透明度 [0.0, 1.0] を滑らかにクロスフェードさせる
    double SwatchAlpha() const {
        const double t = std::clamp(1.0 - loupeP / 0.22, 0.0, 1.0);
        return t * t * (3.0 - 2.0 * t);
    }

    EyedropperOutcome outcome = EyedropperOutcome::Cancelled;
    bool finished = false;

    void DestroyFonts() {
        if (titleFont) { DeleteObject(titleFont); titleFont = nullptr; }
        if (subFont) { DeleteObject(subFont); subFont = nullptr; }
        if (badgeFont) { DeleteObject(badgeFont); badgeFont = nullptr; }
        if (glyphFont) { DeleteObject(glyphFont); glyphFont = nullptr; }
    }

    void DestroyLoupeBuffer() {
        if (loupeDibDc && loupeOldBmp) SelectObject(loupeDibDc, loupeOldBmp);
        loupeOldBmp = nullptr;
        if (loupeDibBmp) { DeleteObject(loupeDibBmp); loupeDibBmp = nullptr; }
        if (loupeDibDc) { DeleteDC(loupeDibDc); loupeDibDc = nullptr; }
        loupeDibBits = nullptr;
        loupeDibSz = 0;
    }

    ~EyedropperSession() {
        DestroyFonts();
        DestroyLoupeBuffer();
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

    // IEEE 754 binary16 (half-float) を 32-bit float へ変換する
    static float HalfToFloat(uint16_t h) {
        const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
        const uint32_t exp = (h >> 10) & 0x1Fu;
        const uint32_t mant = h & 0x03FFu;
        uint32_t bits = 0;
        if (exp == 0) {
            if (mant == 0) {
                bits = sign;
            } else {
                const float v = static_cast<float>(mant) * (1.0f / 16777216.0f);
                return sign ? -v : v;
            }
        } else if (exp == 31) {
            bits = sign | 0x7F800000u | (mant << 13);
        } else {
            bits = sign | ((exp + 112u) << 23) | (mant << 13);
        }
        float out = 0.0f;
        std::memcpy(&out, &bits, sizeof(out));
        return out;
    }

    // 線形輝度 [0.0, 1.0] を標準 sRGB 8-bit [0, 255] へ高速変換する（IEC 61966-2-1、NaN 安全）
    static uint8_t LinearToSrgbByte(float lin) {
        if (!(lin > 0.0f)) return 0u;
        if (lin >= 1.0f) return 255u;
        if (lin <= 0.0031308f) {
            return static_cast<uint8_t>(std::clamp(std::lround(12.92f * lin * 255.0f), 0L, 255L));
        }
        static const std::array<uint8_t, 4097> kLut = []() {
            std::array<uint8_t, 4097> lut{};
            for (size_t i = 0; i < lut.size(); ++i) {
                const double x = static_cast<double>(i) / 4096.0;
                const double s = (x <= 0.0031308)
                    ? (12.92 * x)
                    : (1.055 * std::pow(x, 1.0 / 2.4) - 0.055);
                lut[i] = static_cast<uint8_t>(std::clamp(std::lround(s * 255.0), 0L, 255L));
            }
            return lut;
        }();
        const size_t idx = std::min<size_t>(4096u, static_cast<size_t>(lin * 4096.0f + 0.5f));
        return kLut[idx];
    }

    struct DisplayHdrEntry {
        std::wstring deviceName;
        bool hdrActive = false;
        float sdrScale = 1.0f;
    };

    // アクティブな全モニターの HDR 有効状態と SDR コンテンツ白輝度倍率を 1 回の QueryDisplayConfig でまとめて取得する
    static std::vector<DisplayHdrEntry> QueryAllMonitorHdrStates() {
        std::vector<DisplayHdrEntry> result;
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS ||
            pathCount == 0) {
            return result;
        }

        std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS) {
            return result;
        }

        result.reserve(pathCount);
        for (UINT32 i = 0; i < pathCount; ++i) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName{};
            srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            srcName.header.size = sizeof(srcName);
            srcName.header.adapterId = paths[i].sourceInfo.adapterId;
            srcName.header.id = paths[i].sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&srcName.header) != ERROR_SUCCESS ||
                srcName.viewGdiDeviceName[0] == L'\0') {
                continue;
            }

            DisplayHdrEntry entry;
            entry.deviceName = srcName.viewGdiDeviceName;

            DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO advColor{};
            advColor.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
            advColor.header.size = sizeof(advColor);
            advColor.header.adapterId = paths[i].targetInfo.adapterId;
            advColor.header.id = paths[i].targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&advColor.header) == ERROR_SUCCESS) {
                entry.hdrActive = (advColor.advancedColorEnabled != 0);
            }

            DISPLAYCONFIG_SDR_WHITE_LEVEL sdrWhite{};
            sdrWhite.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
            sdrWhite.header.size = sizeof(sdrWhite);
            sdrWhite.header.adapterId = paths[i].targetInfo.adapterId;
            sdrWhite.header.id = paths[i].targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&sdrWhite.header) == ERROR_SUCCESS && sdrWhite.SDRWhiteLevel > 0) {
                entry.sdrScale = std::clamp(static_cast<float>(sdrWhite.SDRWhiteLevel) / 1000.0f, 0.25f, 16.0f);
            }
            result.push_back(std::move(entry));
        }
        return result;
    }

    // Windows.Graphics.Capture (WGC) で全モニターの生フレーム（NDGlass 等の減光フィルター適用前）を取得する
    // DisplayHDR モニターでは 16-bit float (scRGB) を取得し SDRWhiteLevel で正規化して正確な sRGB へ復元する
    int CaptureOutputsViaWgc(uint32_t* dstPixels, std::vector<RECT>& outFallbackRects) const {
        using Microsoft::WRL::ComPtr;
        namespace wgc = winrt::Windows::Graphics::Capture;
        namespace wgd = winrt::Windows::Graphics::DirectX;
        namespace wgd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

        struct MonEntry {
            HMONITOR hMon = nullptr;
            RECT rc{};
            wchar_t deviceName[CCHDEVICENAME]{};
        };

        std::vector<MonEntry> monitors;
        EnumDisplayMonitors(
            nullptr,
            nullptr,
            [](HMONITOR hMon, HDC, LPRECT, LPARAM lParam) -> BOOL {
                auto* list = reinterpret_cast<std::vector<MonEntry>*>(lParam);
                MONITORINFOEXW mi{};
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(hMon, &mi)) {
                    MonEntry e;
                    e.hMon = hMon;
                    e.rc = mi.rcMonitor;
                    wcsncpy_s(e.deviceName, mi.szDevice, _TRUNCATE);
                    list->push_back(e);
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&monitors));

        if (monitors.empty()) {
            return 0;
        }

        const std::vector<DisplayHdrEntry> hdrStates = QueryAllMonitorHdrStates();
        auto findHdrState = [&](const wchar_t* devName, bool& outHdr, float& outScale) {
            outHdr = false;
            outScale = 1.0f;
            if (!devName || devName[0] == L'\0') return;
            for (const auto& st : hdrStates) {
                if (_wcsicmp(st.deviceName.c_str(), devName) == 0) {
                    outHdr = st.hdrActive;
                    outScale = st.sdrScale;
                    return;
                }
            }
        };

        // WGC の別スレッド FrameArrived コールバックから安全に参照するための共有待機状態
        struct WgcFrameWaitState {
            std::mutex mtx;
            HANDLE hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            wgc::Direct3D11CaptureFrame frame{ nullptr };
            bool closed = false;
            ~WgcFrameWaitState() {
                if (frame) {
                    try { frame.Close(); } catch (...) {}
                    frame = nullptr;
                }
                if (hEvent) {
                    CloseHandle(hEvent);
                    hEvent = nullptr;
                }
            }
        };

        // 例外発生時でも WinRT IClosable リソースを確実に閉じる RAII ガード
        auto makeClosableGuard = [](auto& obj) {
            struct Guard {
                decltype(obj)& ref;
                ~Guard() {
                    if (ref) {
                        try { ref.Close(); } catch (...) {}
                    }
                }
            };
            return Guard{ obj };
        };

        int capturedCount = 0;
        try {
            if (!wgc::GraphicsCaptureSession::IsSupported()) {
                return 0;
            }

            ComPtr<ID3D11Device> dev;
            ComPtr<ID3D11DeviceContext> ctx;
            D3D_FEATURE_LEVEL fl{};
            if (FAILED(D3D11CreateDevice(
                    nullptr,
                    D3D_DRIVER_TYPE_HARDWARE,
                    nullptr,
                    D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                    nullptr,
                    0,
                    D3D11_SDK_VERSION,
                    &dev,
                    &fl,
                    &ctx)) ||
                !dev || !ctx) {
                return 0;
            }

            ComPtr<IDXGIDevice> dxgiDev;
            if (FAILED(dev.As(&dxgiDev)) || !dxgiDev) {
                return 0;
            }

            winrt::com_ptr<IInspectable> inspectableDev;
            if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.Get(), inspectableDev.put())) || !inspectableDev) {
                return 0;
            }
            const auto d3dDevice = inspectableDev.as<wgd3d::IDirect3DDevice>();
            const auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();

            for (const auto& mon : monitors) {
                const RECT drc = mon.rc;
                const int mw = drc.right - drc.left;
                const int mh = drc.bottom - drc.top;
                if (mw <= 0 || mh <= 0) {
                    continue;
                }

                bool monCaptured = false;
                try {
                    bool hdrActive = false;
                    float sdrScale = 1.0f;
                    findHdrState(mon.deviceName, hdrActive, sdrScale);

                    wgc::GraphicsCaptureItem item{ nullptr };
                    if (SUCCEEDED(interop->CreateForMonitor(
                            mon.hMon,
                            winrt::guid_of<wgc::GraphicsCaptureItem>(),
                            winrt::put_abi(item))) &&
                        item) {
                        const auto pixFmt = hdrActive
                            ? wgd::DirectXPixelFormat::R16G16B16A16Float
                            : wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized;
                        auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
                            d3dDevice,
                            pixFmt,
                            1,
                            item.Size());
                        auto poolGuard = makeClosableGuard(pool);

                        auto session = pool.CreateCaptureSession(item);
                        auto sessionGuard = makeClosableGuard(session);
                        try { session.IsCursorCaptureEnabled(false); } catch (...) {}
                        try { session.IsBorderRequired(false); } catch (...) {}

                        auto waitState = std::make_shared<WgcFrameWaitState>();
                        const auto token = pool.FrameArrived(
                            [waitState](const wgc::Direct3D11CaptureFramePool& sender, const winrt::Windows::Foundation::IInspectable&) {
                                std::lock_guard<std::mutex> lock(waitState->mtx);
                                if (waitState->closed || waitState->frame) {
                                    return;
                                }
                                auto fr = sender.TryGetNextFrame();
                                if (fr) {
                                    waitState->frame = std::move(fr);
                                    if (waitState->hEvent) {
                                        SetEvent(waitState->hEvent);
                                    }
                                }
                            });

                        session.StartCapture();
                        if (waitState->hEvent) {
                            WaitForSingleObject(waitState->hEvent, 1500);
                        }
                        pool.FrameArrived(token);
                        session.Close();
                        session = nullptr;

                        wgc::Direct3D11CaptureFrame frameToRead{ nullptr };
                        {
                            std::lock_guard<std::mutex> lock(waitState->mtx);
                            waitState->closed = true;
                            frameToRead = std::move(waitState->frame);
                        }
                        auto frameGuard = makeClosableGuard(frameToRead);

                        if (frameToRead) {
                            const auto access = frameToRead.Surface().as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                            ComPtr<ID3D11Texture2D> tex;
                            if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&tex))) && tex) {
                                D3D11_TEXTURE2D_DESC td{};
                                tex->GetDesc(&td);
                                const bool isBgra =
                                    (td.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                     td.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
                                const bool isFp16 = (td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
                                if ((isBgra || isFp16) &&
                                    static_cast<int>(td.Width) == mw &&
                                    static_cast<int>(td.Height) == mh) {
                                    D3D11_TEXTURE2D_DESC sd = td;
                                    sd.Usage = D3D11_USAGE_STAGING;
                                    sd.BindFlags = 0;
                                    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                                    sd.MiscFlags = 0;
                                    ComPtr<ID3D11Texture2D> staging;
                                    if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &staging)) && staging) {
                                        ctx->CopyResource(staging.Get(), tex.Get());
                                        D3D11_MAPPED_SUBRESOURCE mapped{};
                                        if (SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
                                            const int dstX0 = drc.left - vx;
                                            const int dstY0 = drc.top - vy;
                                            const int copyX0 = std::max(0, dstX0);
                                            const int copyY0 = std::max(0, dstY0);
                                            const int copyX1 = std::min(vw, dstX0 + mw);
                                            const int copyY1 = std::min(vh, dstY0 + mh);
                                            const int copyW = copyX1 - copyX0;
                                            if (copyW > 0 && copyY1 > copyY0) {
                                                const int srcXOff = copyX0 - dstX0;
                                                const auto* srcBase = static_cast<const uint8_t*>(mapped.pData);
                                                if (isBgra) {
                                                    for (int y = copyY0; y < copyY1; ++y) {
                                                        const int srcY = y - dstY0;
                                                        const uint8_t* srcRow =
                                                            srcBase +
                                                            static_cast<size_t>(srcY) * static_cast<size_t>(mapped.RowPitch) +
                                                            static_cast<size_t>(srcXOff) * 4u;
                                                        uint32_t* dstRow =
                                                            dstPixels +
                                                            static_cast<size_t>(y) * static_cast<size_t>(vw) +
                                                            static_cast<size_t>(copyX0);
                                                        std::memcpy(dstRow, srcRow, static_cast<size_t>(copyW) * sizeof(uint32_t));
                                                    }
                                                } else {
                                                    // HDR scRGB (R16G16B16A16_FLOAT) -> SDRWhiteLevel 正規化 -> sRGB BGRA
                                                    const float invSdrScale = 1.0f / std::max(0.25f, sdrScale);
                                                    for (int y = copyY0; y < copyY1; ++y) {
                                                        const int srcY = y - dstY0;
                                                        const auto* srcRow = reinterpret_cast<const uint16_t*>(
                                                            srcBase +
                                                            static_cast<size_t>(srcY) * static_cast<size_t>(mapped.RowPitch) +
                                                            static_cast<size_t>(srcXOff) * 8u);
                                                        uint32_t* dstRow =
                                                            dstPixels +
                                                            static_cast<size_t>(y) * static_cast<size_t>(vw) +
                                                            static_cast<size_t>(copyX0);
                                                        for (int x = 0; x < copyW; ++x) {
                                                            const uint16_t* px = srcRow + static_cast<size_t>(x) * 4u;
                                                            const uint32_t r = LinearToSrgbByte(HalfToFloat(px[0]) * invSdrScale);
                                                            const uint32_t g = LinearToSrgbByte(HalfToFloat(px[1]) * invSdrScale);
                                                            const uint32_t b = LinearToSrgbByte(HalfToFloat(px[2]) * invSdrScale);
                                                            dstRow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
                                                        }
                                                    }
                                                }
                                                monCaptured = true;
                                                ++capturedCount;
                                            }
                                            ctx->Unmap(staging.Get(), 0);
                                        }
                                    }
                                }
                            }
                        }
                    }
                } catch (...) {
                }

                if (!monCaptured) {
                    outFallbackRects.push_back(drc);
                }
            }
        } catch (...) {
        }

        return capturedCount;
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
        auto* dstPixels = static_cast<uint32_t*>(rawBits);

        // 1. まず Windows.Graphics.Capture (WGC) でフィルター前の正確な生ピクセルを取得（NDGlass 減光＆HDR を完全攻略）
        std::vector<RECT> fallbackRects;
        const int wgcCaptured = CaptureOutputsViaWgc(dstPixels, fallbackRects);

        // 2. WGC 非対応環境や未取得モニターのみ従来の GDI BitBlt へ安全にフォールバックする
        if (wgcCaptured == 0) {
            BitBlt(snapDc, 0, 0, vw, vh, screenDc, vx, vy, SRCCOPY | CAPTUREBLT);
        } else if (!fallbackRects.empty()) {
            for (const RECT& rc : fallbackRects) {
                const int rw = rc.right - rc.left;
                const int rh = rc.bottom - rc.top;
                if (rw > 0 && rh > 0) {
                    BitBlt(snapDc, rc.left - vx, rc.top - vy, rw, rh, screenDc, rc.left, rc.top, SRCCOPY | CAPTUREBLT);
                }
            }
        }
        ReleaseDC(nullptr, screenDc);

        pixels = dstPixels;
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

    bool EnsureLoupeBuffer(int winSz) {
        if (winSz <= 0) return false;
        if (loupeDibDc && loupeDibBmp && loupeDibBits && loupeDibSz == winSz) {
            return true;
        }
        DestroyLoupeBuffer();
        HDC screenDc = GetDC(nullptr);
        if (!screenDc) return false;
        loupeDibDc = CreateCompatibleDC(screenDc);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = winSz;
        bmi.bmiHeader.biHeight = -winSz;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* rawBits = nullptr;
        loupeDibBmp = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &rawBits, nullptr, 0);
        ReleaseDC(nullptr, screenDc);
        if (!loupeDibDc || !loupeDibBmp || !rawBits) {
            DestroyLoupeBuffer();
            return false;
        }
        loupeOldBmp = SelectObject(loupeDibDc, loupeDibBmp);
        loupeDibBits = static_cast<uint32_t*>(rawBits);
        loupeDibSz = winSz;
        return true;
    }

    // 32bit 透過 ARGB の円形拡大鏡（細枠・グラデーション連動の色付き影・膨張アニメ）を描画
    void RenderAndPlaceCircularLoupe(
        int loupeX,
        int loupeY,
        UINT dpi,
        double animProgress) {
        if (!loupeHwnd || !IsWindow(loupeHwnd)) return;
        const double p = std::clamp(animProgress, 0.0, 1.0);
        // 滑らかな smoothstep フェードで小窓とクロスフェードさせ、表示／非表示のちらつきをなくす
        const double fadeT = std::clamp(p / 0.38, 0.0, 1.0);
        const double alphaP = fadeT * fadeT * (3.0 - 2.0 * fadeT);
        const BYTE masterAlpha = static_cast<BYTE>(std::clamp(std::lround(255.0 * alphaP), 0L, 255L));
        if (masterAlpha == 0) {
            if (loupeIsShown) {
                ShowWindow(loupeHwnd, SW_HIDE);
                loupeIsShown = false;
            }
            return;
        }

        const int S = static_cast<int>(dpi > 0 ? dpi : 96);
        auto Sc = [S](int px) { return MulDiv(px, S, 96); };

        const int cellPx = std::max(7, Sc(11));
        const int innerD = kLoupeGridSize * cellPx; // 15 * 11 = 165px (96DPI)
        const int ringPx = std::max(2, Sc(3));      // スリムな 3px 外枠
        const int shadowPad = std::max(5, Sc(6));   // 色付きシャドウ用の余白
        const int winSz = innerD + ringPx * 2 + shadowPad * 2;
        if (!EnsureLoupeBuffer(winSz)) return;

        std::memset(loupeDibBits, 0, static_cast<size_t>(winSz) * static_cast<size_t>(winSz) * sizeof(uint32_t));

        const float curScale = static_cast<float>(0.20 + 0.80 * p);
        const float centerF = static_cast<float>(winSz) * 0.5f;
        const float fullInnerR = static_cast<float>(innerD) * 0.5f;
        const float innerR = fullInnerR * curScale;
        const float outerR = (fullInnerR + static_cast<float>(ringPx)) * curScale;
        const float curCellF = static_cast<float>(cellPx) * curScale;
        const float shadowRange = std::max(4.0f, static_cast<float>(shadowPad) * curScale);
        const float maxDrawR = std::min(centerF - 0.5f, outerR + shadowRange);

        // 15x15 の周辺ピクセルをサンプリング
        uint32_t gridColors[kLoupeGridSize][kLoupeGridSize]{};
        for (int gy = 0; gy < kLoupeGridSize; ++gy) {
            const int sy = lastPt.y - kLoupeHalf + gy;
            for (int gx = 0; gx < kLoupeGridSize; ++gx) {
                const int sx = lastPt.x - kLoupeHalf + gx;
                if (pixels && vw > 0 && vh > 0 &&
                    sx >= vx && sx < vx + vw &&
                    sy >= vy && sy < vy + vh) {
                    gridColors[gy][gx] = pixels[
                        static_cast<size_t>(sy - vy) * static_cast<size_t>(vw) +
                        static_cast<size_t>(sx - vx)] & 0x00FFFFFFu;
                } else if (!pixels) {
                    gridColors[gy][gx] = SamplePixelAtScreen(sx, sy);
                } else {
                    gridColors[gy][gx] = 0x18181Cu; // 画面外パディング色
                }
            }
        }

        // 外周 360° に沿って拡大鏡内の近傍ピクセル色をサンプリングし、滑らかな連続グラデーション LUT を生成
        constexpr int kRingLutSize = 64;
        constexpr float kTwoPi = 6.28318530717958647692f;
        float lutR[kRingLutSize]{};
        float lutG[kRingLutSize]{};
        float lutB[kRingLutSize]{};
        for (int k = 0; k < kRingLutSize; ++k) {
            const float ang = (kTwoPi * static_cast<float>(k)) / static_cast<float>(kRingLutSize);
            const float ca = std::cos(ang);
            const float sa = std::sin(ang);
            float sumR = 0.0f, sumG = 0.0f, sumB = 0.0f;
            constexpr float sampleRadii[2] = { 5.4f, 6.4f };
            for (float sr : sampleRadii) {
                const int gx = std::clamp(static_cast<int>(std::floor(7.5f + ca * sr)), 0, kLoupeGridSize - 1);
                const int gy = std::clamp(static_cast<int>(std::floor(7.5f + sa * sr)), 0, kLoupeGridSize - 1);
                const uint32_t c = gridColors[gy][gx];
                sumR += static_cast<float>((c >> 16) & 0xFFu);
                sumG += static_cast<float>((c >> 8) & 0xFFu);
                sumB += static_cast<float>(c & 0xFFu);
            }
            lutR[k] = sumR * 0.5f;
            lutG[k] = sumG * 0.5f;
            lutB[k] = sumB * 0.5f;
        }
        // 円周方向へ 2 パス平滑化して色継ぎ目のない自然なグラデーションへ
        float tmpR[kRingLutSize]{}, tmpG[kRingLutSize]{}, tmpB[kRingLutSize]{};
        for (int pass = 0; pass < 2; ++pass) {
            for (int k = 0; k < kRingLutSize; ++k) {
                float sr = 0.0f, sg = 0.0f, sb = 0.0f;
                for (int off = -4; off <= 4; ++off) {
                    const int idx = (k + off + kRingLutSize) & (kRingLutSize - 1);
                    sr += lutR[idx];
                    sg += lutG[idx];
                    sb += lutB[idx];
                }
                tmpR[k] = sr / 9.0f;
                tmpG[k] = sg / 9.0f;
                tmpB[k] = sb / 9.0f;
            }
            std::memcpy(lutR, tmpR, sizeof(lutR));
            std::memcpy(lutG, tmpG, sizeof(lutG));
            std::memcpy(lutB, tmpB, sizeof(lutB));
        }

        auto sampleRingLut = [&](float dx, float dy, float& outR, float& outG, float& outB) {
            float ang = std::atan2(dy, dx);
            if (ang < 0.0f) ang += kTwoPi;
            const float fIdx = (ang / kTwoPi) * static_cast<float>(kRingLutSize);
            const int i0 = static_cast<int>(fIdx) & (kRingLutSize - 1);
            const int i1 = (i0 + 1) & (kRingLutSize - 1);
            const float frac = fIdx - std::floor(fIdx);
            outR = lutR[i0] + (lutR[i1] - lutR[i0]) * frac;
            outG = lutG[i0] + (lutG[i1] - lutG[i0]) * frac;
            outB = lutB[i0] + (lutB[i1] - lutB[i0]) * frac;
        };

        constexpr float kShadowMaxAlpha = 34.0f; // 最大不透明度 約 13.3% のやわらかな色付き影
        const int minP = std::max(0, static_cast<int>(std::floor(centerF - maxDrawR)) - 1);
        const int maxP = std::min(winSz - 1, static_cast<int>(std::ceil(centerF + maxDrawR)) + 1);

        for (int py = minP; py <= maxP; ++py) {
            const float dy = (static_cast<float>(py) + 0.5f) - centerF;
            const float dy2 = dy * dy;
            uint32_t* rowPtr = loupeDibBits + static_cast<size_t>(py) * static_cast<size_t>(winSz);

            for (int px = minP; px <= maxP; ++px) {
                const float dx = (static_cast<float>(px) + 0.5f) - centerF;
                const float dist2 = dx * dx + dy2;
                if (dist2 > maxDrawR * maxDrawR) {
                    continue;
                }
                const float dist = std::sqrt(dist2);

                // 内側拡大ピクセル色
                float inR = 0.0f, inG = 0.0f, inB = 0.0f;
                if (dist <= innerR + 0.75f) {
                    const float u = dx / curCellF + 7.5f;
                    const float v = dy / curCellF + 7.5f;
                    const int gx = std::clamp(static_cast<int>(std::floor(u)), 0, kLoupeGridSize - 1);
                    const int gy = std::clamp(static_cast<int>(std::floor(v)), 0, kLoupeGridSize - 1);
                    const uint32_t rgb = gridColors[gy][gx];
                    inR = static_cast<float>((rgb >> 16) & 0xFFu);
                    inG = static_cast<float>((rgb >> 8) & 0xFFu);
                    inB = static_cast<float>(rgb & 0xFFu);

                    const float fracX = (u - std::floor(u)) * curCellF;
                    const float fracY = (v - std::floor(v)) * curCellF;
                    if (fracX < 1.0f || fracY < 1.0f) {
                        const float luma = inR * 0.299f + inG * 0.587f + inB * 0.114f;
                        if (luma >= 128.0f) {
                            inR *= 0.87f;
                            inG *= 0.87f;
                            inB *= 0.87f;
                        } else {
                            inR += (255.0f - inR) * 0.15f;
                            inG += (255.0f - inG) * 0.15f;
                            inB += (255.0f - inB) * 0.15f;
                        }
                    }
                }

                if (dist <= innerR - 0.5f) {
                    const uint32_t r = static_cast<uint32_t>(std::clamp(std::lround(inR), 0L, 255L));
                    const uint32_t g = static_cast<uint32_t>(std::clamp(std::lround(inG), 0L, 255L));
                    const uint32_t b = static_cast<uint32_t>(std::clamp(std::lround(inB), 0L, 255L));
                    rowPtr[px] = 0xFF000000u | (r << 16) | (g << 8) | b;
                    continue;
                }

                // 外枠グラデーション色および連動する色付きアンビエントシャドウ色を算出
                float baseR = 0.0f, baseG = 0.0f, baseB = 0.0f;
                sampleRingLut(dx, dy, baseR, baseG, baseB);

                // 外枠の同色系を深めたアンビエントシャドウ色（白系は薄いクールグレー、有彩色は同系統の深い影）
                const float shR = baseR * 0.42f;
                const float shG = baseG * 0.42f;
                const float shB = baseB * 0.42f;

                float rgR = baseR, rgG = baseG, rgB = baseB;
                if (dist <= outerR + 0.75f) {
                    const float ringLuma = rgR * 0.299f + rgG * 0.587f + rgB * 0.114f;
                    if (ringLuma > 215.0f) {
                        rgR *= 0.92f;
                        rgG *= 0.93f;
                        rgB *= 0.95f;
                    } else if (ringLuma < 40.0f) {
                        rgR += 26.0f;
                        rgG += 26.0f;
                        rgB += 28.0f;
                    } else {
                        rgR = std::min(255.0f, rgR + (255.0f - rgR) * 0.18f);
                        rgG = std::min(255.0f, rgG + (255.0f - rgG) * 0.18f);
                        rgB = std::min(255.0f, rgB + (255.0f - rgB) * 0.18f);
                    }

                    if (dist >= outerR - 0.85f && dist <= outerR + 0.5f) {
                        rgR *= 0.90f;
                        rgG *= 0.90f;
                        rgB *= 0.91f;
                    }
                }

                if (dist < innerR + 0.5f) {
                    const float mixT = std::clamp(dist - (innerR - 0.5f), 0.0f, 1.0f);
                    const float rF = inR + (rgR - inR) * mixT;
                    const float gF = inG + (rgG - inG) * mixT;
                    const float bF = inB + (rgB - inB) * mixT;
                    const uint32_t r = static_cast<uint32_t>(std::clamp(std::lround(rF), 0L, 255L));
                    const uint32_t g = static_cast<uint32_t>(std::clamp(std::lround(gF), 0L, 255L));
                    const uint32_t b = static_cast<uint32_t>(std::clamp(std::lround(bF), 0L, 255L));
                    rowPtr[px] = 0xFF000000u | (r << 16) | (g << 8) | b;
                } else if (dist <= outerR - 0.5f) {
                    const uint32_t r = static_cast<uint32_t>(std::clamp(std::lround(rgR), 0L, 255L));
                    const uint32_t g = static_cast<uint32_t>(std::clamp(std::lround(rgG), 0L, 255L));
                    const uint32_t b = static_cast<uint32_t>(std::clamp(std::lround(rgB), 0L, 255L));
                    rowPtr[px] = 0xFF000000u | (r << 16) | (g << 8) | b;
                } else if (dist < outerR + 0.5f) {
                    // 外周アンチエイリアス境界（リング色と色付きシャドウを Porter-Duff 合成）
                    const float cov = std::clamp((outerR + 0.5f) - dist, 0.0f, 1.0f);
                    const float shA = kShadowMaxAlpha / 255.0f;
                    const float rem = 1.0f - cov;
                    const float outA = cov + shA * rem;
                    const float pmR = rgR * cov + shR * shA * rem;
                    const float pmG = rgG * cov + shG * shA * rem;
                    const float pmB = rgB * cov + shB * shA * rem;
                    const uint32_t a = static_cast<uint32_t>(std::clamp(std::lround(outA * 255.0f), 0L, 255L));
                    const uint32_t r = static_cast<uint32_t>(std::clamp(std::lround(pmR), 0L, 255L));
                    const uint32_t g = static_cast<uint32_t>(std::clamp(std::lround(pmG), 0L, 255L));
                    const uint32_t b = static_cast<uint32_t>(std::clamp(std::lround(pmB), 0L, 255L));
                    rowPtr[px] = (a << 24) | (r << 16) | (g << 8) | b;
                } else {
                    // 外枠グラデーションの色味を帯びたやわらかなソフトシャドウ（二次減衰）
                    const float t = std::clamp(1.0f - (dist - outerR) / shadowRange, 0.0f, 1.0f);
                    const float aF = (kShadowMaxAlpha / 255.0f) * t * t;
                    const uint32_t a = static_cast<uint32_t>(std::clamp(std::lround(aF * 255.0f), 0L, 255L));
                    const uint32_t r = static_cast<uint32_t>(std::clamp(std::lround(shR * aF), 0L, 255L));
                    const uint32_t g = static_cast<uint32_t>(std::clamp(std::lround(shG * aF), 0L, 255L));
                    const uint32_t b = static_cast<uint32_t>(std::clamp(std::lround(shB * aF), 0L, 255L));
                    rowPtr[px] = (a << 24) | (r << 16) | (g << 8) | b;
                }
            }
        }

        // 中央 1 ピクセルの赤いフォーカス枠を描画
        {
            Gdiplus::Graphics g(loupeDibDc);
            g.SetSmoothingMode(Gdiplus::SmoothingModeNone);
            const BYTE crR = static_cast<BYTE>((currentRgb >> 16) & 0xFFu);
            const BYTE crG = static_cast<BYTE>((currentRgb >> 8) & 0xFFu);
            const BYTE crB = static_cast<BYTE>(currentRgb & 0xFFu);
            const float cx = centerF - curCellF * 0.5f;
            const float cy = centerF - curCellF * 0.5f;
            const bool centerIsRed = (crR > 165u && crG < 110u && crB < 110u);
            if (centerIsRed) {
                Gdiplus::Pen innerWhite(Gdiplus::Color(235, 255, 255, 255), 1.0f);
                g.DrawRectangle(&innerWhite, cx + 1.0f, cy + 1.0f, curCellF - 2.0f, curCellF - 2.0f);
            }
            Gdiplus::Pen focusPen(Gdiplus::Color(255, 232, 68, 64), 1.8f);
            g.DrawRectangle(&focusPen, cx, cy, curCellF, curCellF);
        }

        HDC screenDc = GetDC(nullptr);
        if (screenDc) {
            POINT dstPt{ loupeX, loupeY };
            SIZE winSize{ winSz, winSz };
            POINT srcPt{ 0, 0 };
            BLENDFUNCTION bf{};
            bf.BlendOp = AC_SRC_OVER;
            bf.SourceConstantAlpha = masterAlpha;
            bf.AlphaFormat = AC_SRC_ALPHA;
            UpdateLayeredWindow(loupeHwnd, screenDc, &dstPt, &winSize, loupeDibDc, &srcPt, 0, &bf, ULW_ALPHA);
            ReleaseDC(nullptr, screenDc);
        }
        // 初回表示時のみ Z オーダーと可視化を行い、以降のフレームは UpdateLayeredWindow 一発で原子的に更新する
        if (!loupeIsShown) {
            SetWindowPos(loupeHwnd, HWND_TOPMOST, loupeX, loupeY, winSz, winSz, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            loupeIsShown = true;
        }
    }

    void StepLoupeAnimation() {
        if (loupeAnimating) {
            const double elapsed = EyedropperNowMs() - animStartMs;
            const double t = std::clamp(elapsed / std::max(1.0, animDurationMs), 0.0, 1.0);
            const double inv = 1.0 - t;
            const double eased = 1.0 - inv * inv * inv; // Ease-Out Cubic（バウンスなし）
            animVal = animStartVal + (animTargetVal - animStartVal) * eased;
            if (t >= 1.0) {
                animVal = animTargetVal;
                loupeAnimating = false;
            }
        }
        loupeP = std::clamp(animVal, 0.0, 1.0);
        // 拡大鏡とチップ幅の伸縮を最初から最後まで 1:1 で同時連動させる
        chipShrinkP = loupeP;
    }

    void UpdatePreviewAtPoint(POINT pt) {
        lastPt = pt;
        cursorInClockRect = IsPointInClockException(pt);

        // 240x240px の透明カーソル追従窓をカーソル中心へ移動（全画面判定を回避しつつ高速移動でも十字を維持）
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

        const bool showMagnifier = IsMagnifierVisible();
        const int slotNo = CurrentSlot() + 1;
        badgeText = L"パレット " + std::to_wstring(slotNo);
        if (cursorInClockRect) {
            if (CurrentSlotHasColor()) {
                previewHasColor = true;
                currentRgb = CurrentSlotRgb();
                currentHex = CurrentSlotHex();
                titleLine = FormatColorValue(currentRgb, params.copyFormat);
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
            titleLine = FormatColorValue(currentRgb, params.copyFormat);
            hintText = showMagnifier
                ? L"クリックで取得  ・  ホイールで切替"
                : L"クリックで取得  ・  Shiftで拡大";
        }

        if (slotNo != lastMeasuredSlot ||
            cursorInClockRect != lastMeasuredInClock ||
            previewHasColor != lastMeasuredHasColor ||
            showMagnifier != lastMeasuredMagnifier) {
            lastMeasuredSlot = slotNo;
            lastMeasuredInClock = cursorInClockRect;
            lastMeasuredHasColor = previewHasColor;
            lastMeasuredMagnifier = showMagnifier;
            layoutDirty = true;
        }

        if (!previewHwnd || !IsWindow(previewHwnd)) return;

        UINT dpi = GetDpiForWindow(previewHwnd);
        if (dpi == 0) dpi = 96;
        EnsurePreviewFont(dpi);

        const bool needsImmediatePaint = layoutDirty;
        if (layoutDirty) {
            const int S = static_cast<int>(dpi);
            auto Sc = [S](int px) { return MulDiv(px, S, 96); };
            int line1W = Sc(100);
            int line2W = Sc(160);
            cachedBadgeW = 0;

            HDC hdc = GetDC(previewHwnd);
            if (hdc) {
                HGDIOBJ oldF = titleFont ? SelectObject(hdc, titleFont) : nullptr;
                // 移動中の横幅ブレを防ぐため、選択中書式の代表最大幅文字列と実文字列の大きい方を採用する
                const std::wstring sampleTitle = previewHasColor
                    ? std::wstring(EyedropperColorFormatSampleWidthText(params.copyFormat))
                    : titleLine;
                RECT r1{ 0, 0, 0, 0 };
                DrawTextW(hdc, sampleTitle.c_str(), static_cast<int>(sampleTitle.size()), &r1, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
                RECT r1Cur{ 0, 0, 0, 0 };
                DrawTextW(hdc, titleLine.c_str(), static_cast<int>(titleLine.size()), &r1Cur, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
                line1W = std::max(r1.right - r1.left, r1Cur.right - r1Cur.left);

                int badgeTotalW = 0;
                if (!badgeText.empty()) {
                    if (badgeFont) SelectObject(hdc, badgeFont);
                    RECT rb{ 0, 0, 0, 0 };
                    DrawTextW(hdc, badgeText.c_str(), static_cast<int>(badgeText.size()), &rb, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
                    cachedBadgeW = (rb.right - rb.left) + Sc(12);
                    badgeTotalW = cachedBadgeW + Sc(7);
                }

                if (subFont) SelectObject(hdc, subFont);
                int hintW = 0;
                cachedHintPrefixW = 0;
                if (!cursorInClockRect) {
                    // 拡大鏡のオン／オフ切替時にヒント文字幅の差でチップ幅がブレないよう両方の最大幅を採用する
                    constexpr const wchar_t* kHintPrefix = L"クリックで取得  ・  ";
                    constexpr const wchar_t* kHintNormal = L"クリックで取得  ・  Shiftで拡大";
                    constexpr const wchar_t* kHintMagnify = L"クリックで取得  ・  ホイールで切替";
                    RECT rPref{ 0, 0, 0, 0 };
                    RECT r2a{ 0, 0, 0, 0 };
                    RECT r2b{ 0, 0, 0, 0 };
                    DrawTextW(hdc, kHintPrefix, -1, &rPref, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
                    DrawTextW(hdc, kHintNormal, -1, &r2a, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
                    DrawTextW(hdc, kHintMagnify, -1, &r2b, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
                    cachedHintPrefixW = rPref.right - rPref.left;
                    hintW = std::max(r2a.right - r2a.left, r2b.right - r2b.left);
                } else {
                    RECT r2{ 0, 0, 0, 0 };
                    DrawTextW(hdc, hintText.c_str(), static_cast<int>(hintText.size()), &r2, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
                    hintW = r2.right - r2.left;
                }
                line2W = badgeTotalW + hintW;

                if (oldF) SelectObject(hdc, oldF);
                ReleaseDC(previewHwnd, hdc);
            }

            const int padX = Sc(12);
            const int iconBox = Sc(30);
            const int iconGap = Sc(10);
            const int contentW = std::clamp(std::max(line1W, line2W), Sc(160), Sc(360));
            cachedCompactW = padX + iconBox + iconGap + contentW + padX;
            cachedCompactH = Sc(56);
            cachedTipW = padX + contentW + padX;
            cachedTipH = Sc(56);
            layoutDirty = false;
        }

        // 拡大鏡・チップの連動アニメーション状態を更新
        const double desiredTarget = showMagnifier ? 1.0 : 0.0;
        if (!animInitialized) {
            animInitialized = true;
            animVal = desiredTarget;
            animStartVal = desiredTarget;
            animTargetVal = desiredTarget;
            loupeAnimating = false;
        } else if (std::abs(animTargetVal - desiredTarget) > 0.5) {
            animStartVal = animVal;
            animTargetVal = desiredTarget;
            animStartMs = EyedropperNowMs();
            animDurationMs = showMagnifier ? kLoupeShowAnimMs : kLoupeHideAnimMs;
            loupeAnimating = true;
        }
        StepLoupeAnimation();

        const int S = static_cast<int>(dpi);
        auto Sc = [S](int px) { return MulDiv(px, S, 96); };
        const int cellPx = std::max(7, Sc(11));
        const int innerD = kLoupeGridSize * cellPx;
        const int ringPx = std::max(2, Sc(3));
        const int shadowPad = std::max(5, Sc(6));
        const int loupeSz = innerD + ringPx * 2 + shadowPad * 2;
        const int offset = Sc(18);
        const int edge = Sc(6);
        const int gap = Sc(4);

        HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(hMon, &mi);

        const int monL = static_cast<int>(mi.rcMonitor.left + edge);
        const int monR = static_cast<int>(mi.rcMonitor.right - edge);
        const int monT = static_cast<int>(mi.rcMonitor.top + edge);
        const int monB = static_cast<int>(mi.rcMonitor.bottom - edge);

        // チップの横位置を基準に固定し、Shift 切替時の横方向ズレを完全ゼロにする
        const bool flipLeft = (pt.x + offset + cachedCompactW > monR);
        int compactX = flipLeft ? (pt.x - cachedCompactW - offset) : (pt.x + offset);
        compactX = std::clamp(compactX, monL, std::max(monL, monR - cachedCompactW));
        const int tipX = flipLeft
            ? std::clamp((compactX + cachedCompactW) - cachedTipW, monL, std::max(monL, monR - cachedTipW))
            : compactX;

        const bool flipUp = (pt.y + offset + cachedCompactH > monB);
        int compactY = flipUp ? (pt.y - cachedCompactH - offset) : (pt.y + offset);
        compactY = std::clamp(compactY, monT, std::max(monT, monB - cachedCompactH));

        // 拡大鏡はチップの真上中央（元の小窓があった場所）へ配置し、チップは縦方向のみスライドさせる
        const int finalLoupeX = std::clamp(
            tipX + (cachedTipW - loupeSz) / 2,
            monL,
            std::max(monL, monR - loupeSz));

        const int totalH = loupeSz + gap + cachedTipH;
        int finalLoupeY = compactY;
        int finalTipY = compactY + loupeSz + gap;
        if (!flipUp && compactY + totalH <= monB) {
            // 通常: 元の小窓位置に拡大鏡が広がり、チップが真下へ滑らかにスライド
            finalLoupeY = compactY;
            finalTipY = finalLoupeY + loupeSz + gap;
        } else if (compactY + cachedCompactH - totalH >= monT) {
            // 画面下端付近: チップはその場に留まり、拡大鏡が真上へ広がる
            finalTipY = compactY + cachedCompactH - cachedTipH;
            finalLoupeY = finalTipY - gap - loupeSz;
        } else {
            finalLoupeY = std::clamp(compactY, monT, std::max(monT, monB - totalH));
            finalTipY = finalLoupeY + loupeSz + gap;
        }

        // チップの小窓スペース分だけを chipShrinkP で滑らかに伸縮（通常は左端固定、右端反転時は右端固定）
        const int fullSwatchSpace = Sc(30) + Sc(10);
        const int curSwatchSpace = static_cast<int>(std::lround(
            static_cast<double>(fullSwatchSpace) * (1.0 - chipShrinkP)));
        const int curTipW = cachedTipW + curSwatchSpace;
        const int curTipH = static_cast<int>(std::lround(
            static_cast<double>(cachedCompactH) + static_cast<double>(cachedTipH - cachedCompactH) * chipShrinkP));
        const int curTipX = flipLeft
            ? std::clamp((compactX + cachedCompactW) - curTipW, monL, std::max(monL, monR - curTipW))
            : compactX;
        const int curTipY = static_cast<int>(std::lround(
            static_cast<double>(compactY) + static_cast<double>(finalTipY - compactY) * loupeP));

        // 拡大鏡を手前（最前面）に置き、小窓位置から滑らかに膨らみ／吸い込まれる全過程を見せる
        const bool loupeVisible = (showMagnifier || loupeP > 0.005) && loupeHwnd && IsWindow(loupeHwnd);
        if (loupeVisible) {
            const int swatchCx = compactX + Sc(12) + Sc(15);
            const int swatchCy = compactY + cachedCompactH / 2;
            const int startLoupeX = swatchCx - loupeSz / 2;
            const int startLoupeY = swatchCy - loupeSz / 2;
            const int curLoupeX = static_cast<int>(std::lround(
                static_cast<double>(startLoupeX) + static_cast<double>(finalLoupeX - startLoupeX) * loupeP));
            const int curLoupeY = static_cast<int>(std::lround(
                static_cast<double>(startLoupeY) + static_cast<double>(finalLoupeY - startLoupeY) * loupeP));
            RenderAndPlaceCircularLoupe(curLoupeX, curLoupeY, dpi, loupeP);
            SetWindowPos(previewHwnd, loupeHwnd, curTipX, curTipY, curTipW, curTipH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        } else {
            if (loupeHwnd && IsWindow(loupeHwnd) && loupeIsShown) {
                ShowWindow(loupeHwnd, SW_HIDE);
                loupeIsShown = false;
            }
            SetWindowPos(previewHwnd, HWND_TOPMOST, curTipX, curTipY, curTipW, curTipH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }

        // 通常移動は非同期でチカチカを防ぎつつ、チップ寸法や小窓・ヒントのフェードが変わったフレームは即時再描画する
        const int curSwatchAlphaByte = static_cast<int>(std::lround(SwatchAlpha() * 255.0));
        const int curHintAnimByte = static_cast<int>(std::lround(loupeP * 255.0));
        const bool chipShapeChanged =
            (curTipW != lastPreviewW) ||
            (curTipH != lastPreviewH) ||
            (curSwatchAlphaByte != lastSwatchAlphaByte) ||
            (curHintAnimByte != lastHintAnimByte);
        lastPreviewW = curTipW;
        lastPreviewH = curTipH;
        lastSwatchAlphaByte = curSwatchAlphaByte;
        lastHintAnimByte = curHintAnimByte;

        InvalidateRect(previewHwnd, nullptr, FALSE);
        if (needsImmediatePaint || chipShapeChanged) {
            UpdateWindow(previewHwnd);
        }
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
                const int iconGap = Sc(10);
                const double sp = std::clamp(sess->chipShrinkP, 0.0, 1.0);
                const int curSwatchSpace = static_cast<int>(std::lround(
                    static_cast<double>(iconBox + iconGap) * (1.0 - sp)));
                const int textX = padX + curSwatchSpace;
                const int textRight = w - padX;
                const int row1Top = Sc(8);
                const int row1Bottom = Sc(28);
                const int row2Top = Sc(30);
                const int row2Bottom = h - Sc(8);

                auto BlendColor = [](COLORREF bg, COLORREF fg, double a) -> COLORREF {
                    const double ca = std::clamp(a, 0.0, 1.0);
                    const int r = static_cast<int>(std::lround(
                        static_cast<double>(GetRValue(bg)) + (static_cast<double>(GetRValue(fg)) - GetRValue(bg)) * ca));
                    const int g = static_cast<int>(std::lround(
                        static_cast<double>(GetGValue(bg)) + (static_cast<double>(GetGValue(fg)) - GetGValue(bg)) * ca));
                    const int b = static_cast<int>(std::lround(
                        static_cast<double>(GetBValue(bg)) + (static_cast<double>(GetBValue(fg)) - GetBValue(bg)) * ca));
                    return RGB(std::clamp(r, 0, 255), std::clamp(g, 0, 255), std::clamp(b, 0, 255));
                };

                const double swatchAlpha = sess->SwatchAlpha();
                if (swatchAlpha > 0.01) {
                    const int iconX = padX;
                    const int iconY = (h - iconBox) / 2;
                    // 角丸四角 -> 円へ滑らかにモーフィングしながら拡大鏡とクロスフェードする
                    const double morphT = std::clamp(sess->loupeP / 0.22, 0.0, 1.0);
                    const int cornerDiam = static_cast<int>(std::lround(
                        static_cast<double>(Sc(7)) + static_cast<double>(iconBox - Sc(7)) * morphT));

                    // 左側アイコンエリア（拡大鏡との切り替え時は背景色へ滑らかにフェード）
                    if (sess->previewHasColor) {
                        const COLORREF pickedCr = BlendColor(
                            bgCol,
                            RGB(
                                (sess->currentRgb >> 16) & 0xFF,
                                (sess->currentRgb >> 8) & 0xFF,
                                sess->currentRgb & 0xFF),
                            swatchAlpha);
                        const COLORREF swBorder = BlendColor(
                            bgCol,
                            isLight ? RGB(150, 154, 162) : RGB(195, 198, 206),
                            swatchAlpha);
                        HPEN swPen = CreatePen(PS_SOLID, 1, swBorder);
                        HBRUSH swBr = CreateSolidBrush(pickedCr);
                        HGDIOBJ oldPen = SelectObject(memDc, swPen);
                        HGDIOBJ oldBr = SelectObject(memDc, swBr);
                        RoundRect(memDc, iconX, iconY, iconX + iconBox, iconY + iconBox, cornerDiam, cornerDiam);
                        SelectObject(memDc, oldBr);
                        SelectObject(memDc, oldPen);
                        DeleteObject(swBr);
                        DeleteObject(swPen);
                    } else {
                        const COLORREF wellCr = BlendColor(bgCol, iconWellBg, swatchAlpha);
                        HBRUSH wellBr = CreateSolidBrush(wellCr);
                        HGDIOBJ oldPen = SelectObject(memDc, GetStockObject(NULL_PEN));
                        HGDIOBJ oldBr = SelectObject(memDc, wellBr);
                        RoundRect(memDc, iconX, iconY, iconX + iconBox, iconY + iconBox, cornerDiam, cornerDiam);
                        SelectObject(memDc, oldBr);
                        SelectObject(memDc, oldPen);
                        DeleteObject(wellBr);

                        RECT glyphRc{ iconX, iconY, iconX + iconBox, iconY + iconBox };
                        HGDIOBJ oldG = sess->glyphFont ? SelectObject(memDc, sess->glyphFont) : nullptr;
                        SetBkMode(memDc, TRANSPARENT);
                        SetTextColor(
                            memDc,
                            BlendColor(bgCol, isLight ? RGB(88, 94, 104) : RGB(205, 208, 216), swatchAlpha));
                        DrawTextW(memDc, L"\uEF3C", 1, &glyphRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                        if (oldG) SelectObject(memDc, oldG);
                    }
                }

                SetBkMode(memDc, TRANSPARENT);

                // 1 行目: 選択書式のカラーコード（拡大鏡表示時はテキストのみ）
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
                    if (!sess->cursorInClockRect && sess->cachedHintPrefixW > 0) {
                        // 共通の「クリックで取得  ・  」は固定し、末尾ラベルだけ滑らかにフェード切替する
                        constexpr const wchar_t* kHintPrefix = L"クリックで取得  ・  ";
                        RECT rPref{ hintX, row2Top, textRight, row2Bottom };
                        SetTextColor(memDc, hintCol);
                        DrawTextW(memDc, kHintPrefix, -1, &rPref,
                            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

                        const int tailX = hintX + sess->cachedHintPrefixW;
                        if (tailX < textRight) {
                            const double p = sess->loupeP;
                            const wchar_t* tailLabel = nullptr;
                            double tailAlpha = 0.0;
                            int yOff = 0;
                            if (p < 0.5) {
                                const double u = std::clamp(1.0 - p / 0.45, 0.0, 1.0);
                                tailAlpha = u * u * (3.0 - 2.0 * u);
                                tailLabel = L"Shiftで拡大";
                                yOff = static_cast<int>(std::lround(static_cast<double>(Sc(2)) * (1.0 - u)));
                            } else {
                                const double u = std::clamp((p - 0.55) / 0.45, 0.0, 1.0);
                                tailAlpha = u * u * (3.0 - 2.0 * u);
                                tailLabel = L"ホイールで切替";
                                yOff = -static_cast<int>(std::lround(static_cast<double>(Sc(2)) * (1.0 - u)));
                            }
                            if (tailLabel && tailAlpha > 0.02) {
                                RECT rTail{ tailX, row2Top + yOff, textRight, row2Bottom + yOff };
                                SetTextColor(memDc, BlendColor(bgCol, hintCol, tailAlpha));
                                DrawTextW(memDc, tailLabel, -1, &rTail,
                                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                            }
                        }
                    } else {
                        RECT r2{ hintX, row2Top, textRight, row2Bottom };
                        SetTextColor(memDc, hintCol);
                        DrawTextW(memDc, sess->hintText.c_str(), static_cast<int>(sess->hintText.size()), &r2,
                            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                    }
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
            // キューに溜まった古い移動メッセージを間引き、常に最新座標へ即追従する
            MSG nextMsg{};
            while (PeekMessageW(&nextMsg, hwnd, kMsgEyedropperMove, kMsgEyedropperMove, PM_REMOVE)) {
                pt.x = static_cast<LONG>(static_cast<intptr_t>(nextMsg.wParam));
                pt.y = static_cast<LONG>(static_cast<intptr_t>(nextMsg.lParam));
            }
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

    case kMsgEyedropperShiftChanged:
        if (sess && !sess->finished) {
            const bool newShift = (wParam != 0);
            // OS のキーリピート連打による無駄な再描画を防ぐ
            if (sess->shiftHeld != newShift) {
                sess->shiftHeld = newShift;
                sess->UpdatePreviewAtCursor();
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
            sess->loupeAnimating = false;
            // 見た目は即座に消し、直後の LBUTTONUP を飲み込んでから安全に終了（最大 180ms 保険）
            ShowWindow(hwnd, SW_HIDE);
            if (sess->previewHwnd && IsWindow(sess->previewHwnd)) {
                ShowWindow(sess->previewHwnd, SW_HIDE);
            }
            if (sess->loupeHwnd && IsWindow(sess->loupeHwnd)) {
                ShowWindow(sess->loupeHwnd, SW_HIDE);
                sess->loupeIsShown = false;
            }
            SetTimer(hwnd, kCloseDelayTimerId, 180, nullptr);
        }
        return 0;

    case kMsgEyedropperCancel:
        if (sess && !sess->finished) {
            sess->outcome = EyedropperOutcome::Cancelled;
            sess->finished = true;
            sess->loupeAnimating = false;
            ShowWindow(hwnd, SW_HIDE);
            if (sess->previewHwnd && IsWindow(sess->previewHwnd)) {
                ShowWindow(sess->previewHwnd, SW_HIDE);
            }
            if (sess->loupeHwnd && IsWindow(sess->loupeHwnd)) {
                ShowWindow(sess->loupeHwnd, SW_HIDE);
                sess->loupeIsShown = false;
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
            sess->loupeAnimating = false;
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (sess && sess->loupeHwnd && IsWindow(sess->loupeHwnd)) {
            DestroyWindow(sess->loupeHwnd);
            sess->loupeHwnd = nullptr;
        }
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
    struct ScopedWinrtMta {
        bool ok = false;
        ScopedWinrtMta() {
            try {
                winrt::init_apartment(winrt::apartment_type::multi_threaded);
                ok = true;
            } catch (...) {
            }
        }
        ~ScopedWinrtMta() {
            if (ok) {
                winrt::uninit_apartment();
            }
        }
    } winrtGuard;
    ScopedEyedropperGdiplus gdiplusGuard;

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
    prWc.style = CS_DROPSHADOW | CS_HREDRAW | CS_VREDRAW;
    prWc.lpfnWndProc = PreviewWndProc;
    prWc.hInstance = hInstance;
    prWc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    prWc.lpszClassName = kPreviewWndClass;
    RegisterClassExW(&prWc);

    WNDCLASSEXW lpWc{};
    lpWc.cbSize = sizeof(lpWc);
    lpWc.lpfnWndProc = DefWindowProcW;
    lpWc.hInstance = hInstance;
    lpWc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    lpWc.lpszClassName = kLoupeWndClass;
    RegisterClassExW(&lpWc);

    EyedropperSession sess;
    sess.hInstance = hInstance;
    sess.params = std::move(params);
    sess.onSlotChanged = std::move(onSlotChanged);
    sess.CaptureDesktopSnapshot();

    POINT initPt{};
    GetCursorPos(&initPt);

    // 全画面オーバーレイを作らず、カーソル直下にだけ追従する 240x240px の透明ウィンドウを使うことで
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

        sess.loupeHwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            kLoupeWndClass,
            L"",
            WS_POPUP,
            0, 0, 150, 150,
            nullptr,
            nullptr,
            hInstance,
            nullptr);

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
            sess.shiftHeld = ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
            sess.UpdatePreviewAtPoint(initPt);

            // アニメーション中のみ DwmFlush() で VSync 完全同期（144Hz 等で滑らかに描画）し、静止時は GetMessageW でゼロ負荷待機
            MSG msg{};
            bool running = true;
            while (running) {
                if (sess.loupeAnimating && !sess.finished) {
                    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                        if (msg.message == WM_QUIT) {
                            running = false;
                            break;
                        }
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                    if (!running) break;

                    if (sess.loupeAnimating && !sess.finished) {
                        if (FAILED(DwmFlush())) {
                            Sleep(7);
                        }
                        if (sess.loupeAnimating && !sess.finished) {
                            sess.UpdatePreviewAtPoint(sess.lastPt);
                        }
                    }
                } else {
                    const BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
                    if (gm <= 0) break;
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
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
        const std::wstring formattedCopy = FormatColorValue(sess.currentRgb, sess.params.copyFormat);
        CopyUnicodeToClipboard(formattedCopy);
        Logger::Info(L"パレットからカラーコードをコピーしました: " + formattedCopy);
    } else if (sess.outcome == EyedropperOutcome::PickedNewColor) {
        const std::wstring formattedCopy = FormatColorValue(sess.currentRgb, sess.params.copyFormat);
        if (sess.params.autoCopyOnPick) {
            CopyUnicodeToClipboard(formattedCopy);
        }
        Logger::Info(L"画面スポイトで色を取得しパレットへ格納しました: " + sess.currentHex + L" (copy=" + formattedCopy + L")");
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
