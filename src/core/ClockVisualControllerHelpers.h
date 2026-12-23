#pragma once

#include "core/ClockVisualController.h"
#include "common/IpcProtocol.h"
#include "common/Logger.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <iterator>
#include <string_view>

namespace uclock::core::detail {

namespace xaml = winrt::Windows::UI::Xaml;
namespace controls = winrt::Windows::UI::Xaml::Controls;
namespace primitives = winrt::Windows::UI::Xaml::Controls::Primitives;
namespace input = winrt::Windows::UI::Xaml::Input;
namespace media = winrt::Windows::UI::Xaml::Media;
namespace shapes = winrt::Windows::UI::Xaml::Shapes;
namespace coreui = winrt::Windows::UI::Core;

enum class WheelActionKind {
    None,
    Timer,
    Snippet,
    Shortcut,
    Caffeine,
    Eyedropper,
    WindowPin,
};

inline WheelActionKind ParseWheelActionKind(const std::wstring& s) {
    if (_wcsicmp(s.c_str(), L"Timer") == 0) return WheelActionKind::Timer;
    if (_wcsicmp(s.c_str(), L"Snippet") == 0) return WheelActionKind::Snippet;
    if (_wcsicmp(s.c_str(), L"Shortcut") == 0) return WheelActionKind::Shortcut;
    if (_wcsicmp(s.c_str(), L"Caffeine") == 0) return WheelActionKind::Caffeine;
    if (_wcsicmp(s.c_str(), L"Eyedropper") == 0) return WheelActionKind::Eyedropper;
    if (_wcsicmp(s.c_str(), L"WindowPin") == 0) return WheelActionKind::WindowPin;
    return WheelActionKind::None;
}

inline bool IsFluentIconGlyphString(const std::wstring& s) {
    if (s.empty()) return false;
    const wchar_t ch = s[0];
    return (ch >= 0xE000 && ch <= 0xF8FF);
}

inline winrt::Windows::UI::Color GetSystemAccentColorSafe() {
    try {
        winrt::Windows::UI::ViewManagement::UISettings uiSettings;
        return uiSettings.GetColorValue(winrt::Windows::UI::ViewManagement::UIColorType::Accent);
    } catch (...) {
        return winrt::Windows::UI::Color{ 255, 0, 120, 212 };
    }
}

inline winrt::Windows::UI::Color GetEffectiveAccentColor(const UClockConfig& cfg) {
    if (_wcsicmp(cfg.accentColorMode.c_str(), L"Custom") == 0) {
        std::wstring hex = cfg.accentColorHex;
        if (!hex.empty() && hex.front() == L'#') {
            hex.erase(hex.begin());
        }
        if (hex.size() == 6) {
            try {
                const unsigned long rgb = std::stoul(hex, nullptr, 16);
                const uint8_t r = static_cast<uint8_t>((rgb >> 16) & 0xFF);
                const uint8_t g = static_cast<uint8_t>((rgb >> 8) & 0xFF);
                const uint8_t b = static_cast<uint8_t>(rgb & 0xFF);
                return winrt::Windows::UI::Color{ 255, r, g, b };
            } catch (...) {
            }
        }
    }
    return GetSystemAccentColorSafe();
}

// タスクバー実寸高さ（XAML DIPs 換算）を安定取得する（チャージ中の縮小による発振を完全防止）
inline double MeasureTaskbarHeightDips() {
    HWND hTray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (hTray) {
        RECT rc{};
        if (GetWindowRect(hTray, &rc)) {
            const int pxH = rc.bottom - rc.top;
            UINT dpi = GetDpiForWindow(hTray);
            if (dpi == 0) dpi = 96;
            const double dipH = static_cast<double>(pxH) * 96.0 / static_cast<double>(dpi);
            if (dipH >= 24.0 && dipH <= 72.0) {
                return dipH;
            }
        }
    }
    return 32.0;
}

inline bool ContainsCaseInsensitive(const std::wstring& haystack, const wchar_t* needle) {
    if (!needle || needle[0] == L'\0') return false;
    std::wstring h = haystack;
    std::wstring n = needle;
    std::transform(h.begin(), h.end(), h.begin(), ::towlower);
    std::transform(n.begin(), n.end(), n.begin(), ::towlower);
    return h.find(n) != std::wstring::npos;
}

inline winrt::Windows::UI::Text::FontWeight ParseFontWeight(const std::wstring& name) {
    using winrt::Windows::UI::Text::FontWeights;
    if (_wcsicmp(name.c_str(), L"Bold") == 0) return FontWeights::Bold();
    if (_wcsicmp(name.c_str(), L"SemiBold") == 0) return FontWeights::SemiBold();
    if (_wcsicmp(name.c_str(), L"Medium") == 0) return FontWeights::Medium();
    if (_wcsicmp(name.c_str(), L"Light") == 0) return FontWeights::Light();
    return FontWeights::Normal();
}

// FrameworkElement の水平 Padding (Left + Right) を安全に取得する
inline double GetHorizontalPadding(const xaml::FrameworkElement& fe) {
    if (!fe) return 0.0;
    try {
        if (auto b = fe.try_as<controls::Border>()) {
            const auto p = b.Padding();
            return std::max(0.0, p.Left) + std::max(0.0, p.Right);
        }
        if (auto g = fe.try_as<controls::Grid>()) {
            const auto p = g.Padding();
            return std::max(0.0, p.Left) + std::max(0.0, p.Right);
        }
        if (auto sp = fe.try_as<controls::StackPanel>()) {
            const auto p = sp.Padding();
            return std::max(0.0, p.Left) + std::max(0.0, p.Right);
        }
        if (auto c = fe.try_as<controls::Control>()) {
            const auto p = c.Padding();
            return std::max(0.0, p.Left) + std::max(0.0, p.Right);
        }
        if (auto cp = fe.try_as<controls::ContentPresenter>()) {
            const auto p = cp.Padding();
            return std::max(0.0, p.Left) + std::max(0.0, p.Right);
        }
    } catch (...) {
    }
    return 0.0;
}

// UI スレッド待機用ハンドル管理（タイムアウト時もダングリング参照を起こさない）
struct UiSyncState {
    HANDLE hDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~UiSyncState() {
        if (hDone) {
            CloseHandle(hDone);
            hDone = nullptr;
        }
    }
};

// 親要素のクラス名がタスクバー全体ルートに達していないか確認する安全境界
inline bool IsStopParentBoundary(const xaml::DependencyObject& obj) {
    const std::wstring cls = winrt::get_class_name(obj).c_str();
    if (ContainsCaseInsensitive(cls, L"TaskbarFrame") ||
        ContainsCaseInsensitive(cls, L"SystemTrayFrame") ||
        ContainsCaseInsensitive(cls, L"DesktopWindowXamlSource")) {
        return true;
    }
    return false;
}

// 同一スレッド WH_MOUSE フックからコントローラへアクセスするための安全な弱参照スロット
inline std::mutex g_mouseHookSlotMutex;
inline std::weak_ptr<ClockVisualController> g_mouseHookController;

inline std::wstring FormatRemainingMmSs(int totalSeconds) {
    if (totalSeconds < 0) totalSeconds = 0;
    const int mins = totalSeconds / 60;
    const int secs = totalSeconds % 60;
    wchar_t buf[32]{};
    swprintf_s(buf, L"%02d:%02d", mins, secs);
    return buf;
}

// 共有メモリへの書き込みボイラープレートを共通化するヘルパー
template <typename Fn>
inline bool WithSharedActionStateWrite(Fn&& fn) {
    HANDLE hMap = OpenFileMappingW(FILE_MAP_WRITE, FALSE, ipc::kSharedActionStateMapName);
    if (!hMap) {
        return false;
    }
    bool mapped = false;
    void* view = MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, sizeof(ipc::SharedActionState));
    if (view) {
        fn(reinterpret_cast<ipc::SharedActionState*>(view));
        UnmapViewOfFile(view);
        mapped = true;
    }
    CloseHandle(hMap);
    return mapped;
}

// 共有メモリにヒントテキストと表示アンカー座標を書き込んでローダーへ通知する
inline void SendHintToLoader(const std::wstring& hintText) {
    POINT cursorPt{};
    GetCursorPos(&cursorPt);

    int anchorX = cursorPt.x;
    int anchorY = cursorPt.y;
    int placeBelow = 1;

    HWND trayWnd = FindWindowW(L"Shell_TrayWnd", nullptr);
    RECT trayRc{};
    if (trayWnd && GetWindowRect(trayWnd, &trayRc)) {
        HMONITOR hMon = MonitorFromPoint(cursorPt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (hMon && GetMonitorInfoW(hMon, &mi)) {
            const int trayMidY = (trayRc.top + trayRc.bottom) / 2;
            const int monMidY = (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2;
            if (trayMidY < monMidY) {
                // 上配置タスクバー：タスクバー下端の下へ表示
                placeBelow = 1;
                anchorY = trayRc.bottom;
            } else {
                // 下配置タスクバー：タスクバー上端の上へ表示
                placeBelow = 0;
                anchorY = trayRc.top;
            }
        }
    }

    WithSharedActionStateWrite([&](ipc::SharedActionState* st) {
        st->hintAnchorX = anchorX;
        st->hintAnchorY = anchorY;
        st->hintPlaceBelow = placeBelow;
        wcsncpy_s(st->hintText, hintText.c_str(), _TRUNCATE);
    });

    HANDLE hEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kUpdateHintEventName);
    if (hEvt) {
        SetEvent(hEvt);
        CloseHandle(hEvt);
    }
}

// 共有メモリにタイマー状態（分数・残り秒）を書き込んでローダーへコマンド通知する
inline void NotifyLoaderWithSharedState(int finishedMinutes, int remainingSeconds, ipc::LoaderCommandKind cmd) {
    WithSharedActionStateWrite([&](ipc::SharedActionState* st) {
        st->finishedMinutes = finishedMinutes;
        st->remainingSeconds = remainingSeconds;
        ipc::EnqueueCommandToView(st, cmd);
    });

    ipc::SignalLoaderCommandEvent();
}

// 共有メモリにショートカット文字列を書き込んでローダー側 SendInput 実行を依頼する
inline void SendExecuteShortcutToLoader(const std::wstring& shortcutKeys) {
    if (shortcutKeys.empty()) return;

    WithSharedActionStateWrite([&](ipc::SharedActionState* st) {
        wcsncpy_s(st->shortcutKeys, shortcutKeys.c_str(), _TRUNCATE);
        ipc::EnqueueCommandToView(st, ipc::LoaderCommandKind::ExecuteShortcut);
    });

    ipc::SignalLoaderCommandEvent();
}

// カフェイン・モード（スリープ／画面消灯抑止）状態をローダーへ通知
inline void SendCaffeineStateToLoader(bool enabled) {
    WithSharedActionStateWrite([&](ipc::SharedActionState* st) {
        st->caffeineEnabled = enabled ? 1 : 0;
        ipc::EnqueueCommandToView(st, ipc::LoaderCommandKind::SetCaffeineState);
    });

    ipc::SignalLoaderCommandEvent();
}

// ローダー側へ時計エリア要素名調査の開始を依頼する
inline void SendStartElementSearchToLoader() {
    ipc::SendLoaderCommand(ipc::LoaderCommandKind::StartElementSearch);
}

// カーソル位置を含むタスクバーから時計領域の物理スクリーン矩形を推定する
inline bool EstimateClockScreenRectAtCursor(double slotW, RECT& outRc) {
    outRc = {};
    POINT pt{};
    if (!GetCursorPos(&pt)) {
        return false;
    }

    HWND targetTray = nullptr;
    RECT targetTrayRc{};
    auto checkTray = [&](HWND hTray) {
        if (!hTray || !IsWindow(hTray)) return false;
        RECT rc{};
        if (GetWindowRect(hTray, &rc) && PtInRect(&rc, pt)) {
            targetTray = hTray;
            targetTrayRc = rc;
            return true;
        }
        return false;
    };

    if (!checkTray(FindWindowW(L"Shell_TrayWnd", nullptr))) {
        HWND secTray = nullptr;
        while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
            if (checkTray(secTray)) break;
        }
    }
    if (!targetTray) {
        targetTray = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (!targetTray || !GetWindowRect(targetTray, &targetTrayRc)) {
            return false;
        }
    }

    UINT dpi = GetDpiForWindow(targetTray);
    if (dpi == 0) dpi = 96;
    const double effectiveW = (slotW > 20.0) ? slotW : 100.0;
    const int halfW = std::max(36, static_cast<int>(std::round(effectiveW * 0.60 * dpi / 96.0)));
    outRc.left = std::max(targetTrayRc.left, pt.x - halfW);
    outRc.right = std::min(targetTrayRc.right, pt.x + halfW);
    outRc.top = targetTrayRc.top;
    outRc.bottom = targetTrayRc.bottom;
    return (outRc.right > outRc.left && outRc.bottom > outRc.top);
}

// 時計エリア上のカーソルホバー状態・時計矩形を共有メモリへ通知（ローダー側タッチパッド監視の省電力判定用）
inline void SendClockHoverStateToLoader(bool hovered, const RECT* optClockRect = nullptr) {
    WithSharedActionStateWrite([&](ipc::SharedActionState* st) {
        InterlockedExchange(reinterpret_cast<volatile LONG*>(&st->clockHoverActive), hovered ? 1 : 0);
        if (optClockRect && optClockRect->right > optClockRect->left && optClockRect->bottom > optClockRect->top) {
            st->hoverClockLeft = optClockRect->left;
            st->hoverClockTop = optClockRect->top;
            st->hoverClockRight = optClockRect->right;
            st->hoverClockBottom = optClockRect->bottom;
        }
        if (!hovered) {
            InterlockedExchange(reinterpret_cast<volatile LONG*>(&st->touchpadWheelDelta), 0);
        }
    });
}

inline bool TryParseHexColorRgb(const std::wstring& hexText, uint32_t& outRgb24) {
    std::wstring s = hexText;
    if (!s.empty() && s.front() == L'#') {
        s.erase(s.begin());
    }
    if (s.size() != 6) return false;
    try {
        size_t pos = 0;
        const unsigned long rgb = std::stoul(s, &pos, 16);
        if (pos != 6) return false;
        outRgb24 = static_cast<uint32_t>(rgb & 0x00FFFFFFu);
        return true;
    } catch (...) {
        return false;
    }
}

inline winrt::Windows::UI::Color Rgb24ToWinRtColor(uint32_t rgb24) {
    return winrt::Windows::UI::Color{
        255,
        static_cast<uint8_t>((rgb24 >> 16) & 0xFF),
        static_cast<uint8_t>((rgb24 >> 8) & 0xFF),
        static_cast<uint8_t>(rgb24 & 0xFF)
    };
}

inline std::wstring FormatCaffeineRemaining(int totalSeconds) {
    if (totalSeconds < 0) totalSeconds = 0;
    const int totalMins = (totalSeconds + 59) / 60;
    const int hours = totalMins / 60;
    const int mins = totalMins % 60;
    wchar_t buf[32]{};
    if (hours > 0) {
        swprintf_s(buf, L"%d:%02d", hours, mins);
    } else {
        swprintf_s(buf, L"%d分", std::max(1, mins));
    }
    return buf;
}

// 画面スポイト（カラーピッカー）の開始を全 5 パレット情報＆時計領域例外矩形付きでローダーへ通知
inline void SendStartEyedropperToLoader(
    int slotIndex,
    bool autoCopy,
    bool loopPalette,
    bool showMagnifier,
    int32_t copyFormat,
    int wheelEnterDir,
    bool hasClockRect,
    const RECT& clockRect,
    const std::array<std::wstring, kColorPaletteSlots>& palette) {
    WithSharedActionStateWrite([&](ipc::SharedActionState* st) {
        st->eyedropperSlotIndex = std::clamp(slotIndex, 0, kColorPaletteSlots - 1);
        st->eyedropperAutoCopy = autoCopy ? 1 : 0;
        st->eyedropperLoop = loopPalette ? 1 : 0;
        st->eyedropperShowMagnifier = showMagnifier ? 1 : 0;
        st->eyedropperCopyFormat = copyFormat;
        st->eyedropperWheelEnterDir = wheelEnterDir;
        if (hasClockRect) {
            st->clockRectLeft = clockRect.left;
            st->clockRectTop = clockRect.top;
            st->clockRectRight = clockRect.right;
            st->clockRectBottom = clockRect.bottom;
        } else {
            st->clockRectLeft = 0;
            st->clockRectTop = 0;
            st->clockRectRight = 0;
            st->clockRectBottom = 0;
        }
        for (int i = 0; i < kColorPaletteSlots; ++i) {
            uint32_t rgb = 0;
            const std::wstring& hex = palette[static_cast<size_t>(i)];
            const bool hasCol = TryParseHexColorRgb(hex, rgb);
            st->paletteHasColor[i] = hasCol ? 1 : 0;
            st->paletteRgb[i] = hasCol ? rgb : 0;
            wcsncpy_s(st->paletteHex[i], hasCol ? hex.c_str() : L"", _TRUNCATE);
        }
        ipc::EnqueueCommandToView(st, ipc::LoaderCommandKind::StartEyedropper);
    });

    ipc::SignalLoaderCommandEvent();
}

// ウィンドウ最前面ピン留めの対象選択モード開始をローダーへ通知
inline void SendStartWindowPinToLoader() {
    ipc::SendLoaderCommand(ipc::LoaderCommandKind::StartWindowPin);
}

} // namespace uclock::core::detail
