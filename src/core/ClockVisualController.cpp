#include "core/ClockVisualController.h"
#include "core/ContextMenuHandler.h"
#include "common/ClockFormatter.h"
#include "common/IpcProtocol.h"
#include "common/Logger.h"
#include "common/StartupManager.h"

#include <shellapi.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <limits>
#include <string_view>
#include <unordered_set>

namespace uclock::core {

namespace {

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
};

WheelActionKind ParseWheelActionKind(const std::wstring& s) {
    if (_wcsicmp(s.c_str(), L"Timer") == 0) return WheelActionKind::Timer;
    if (_wcsicmp(s.c_str(), L"Snippet") == 0) return WheelActionKind::Snippet;
    if (_wcsicmp(s.c_str(), L"Shortcut") == 0) return WheelActionKind::Shortcut;
    if (_wcsicmp(s.c_str(), L"Caffeine") == 0) return WheelActionKind::Caffeine;
    if (_wcsicmp(s.c_str(), L"Eyedropper") == 0) return WheelActionKind::Eyedropper;
    return WheelActionKind::None;
}

bool IsFluentIconGlyphString(const std::wstring& s) {
    if (s.empty()) return false;
    const wchar_t ch = s[0];
    return (ch >= 0xE000 && ch <= 0xF8FF);
}

winrt::Windows::UI::Color GetSystemAccentColorSafe() {
    try {
        winrt::Windows::UI::ViewManagement::UISettings uiSettings;
        return uiSettings.GetColorValue(winrt::Windows::UI::ViewManagement::UIColorType::Accent);
    } catch (...) {
        return winrt::Windows::UI::Color{ 255, 0, 120, 212 };
    }
}

winrt::Windows::UI::Color GetEffectiveAccentColor(const UClockConfig& cfg) {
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
double MeasureTaskbarHeightDips() {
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

controls::FontIcon MakeFluentMenuIcon(const wchar_t* glyph) {
    controls::FontIcon icon;
    icon.FontFamily(media::FontFamily(L"Segoe Fluent Icons"));
    icon.Glyph(glyph);
    return icon;
}

controls::FontIcon MakeColoredDotMenuIcon(uint32_t rgb24) {
    controls::FontIcon icon;
    icon.FontFamily(media::FontFamily(L"Segoe Fluent Icons"));
    icon.Glyph(L"\uEA3B"); // StatusCircleInner（登録色で塗った丸ドット）
    const uint8_t r = static_cast<uint8_t>((rgb24 >> 16) & 0xFF);
    const uint8_t g = static_cast<uint8_t>((rgb24 >> 8) & 0xFF);
    const uint8_t b = static_cast<uint8_t>(rgb24 & 0xFF);
    icon.Foreground(media::SolidColorBrush(winrt::Windows::UI::Color{ 255, r, g, b }));
    return icon;
}

std::wstring FormatSnippetMenuLabel(int index, const std::wstring& expanded) {
    std::wstring singleLine;
    singleLine.reserve(expanded.size());
    for (wchar_t ch : expanded) {
        if (ch == L'\r') continue;
        if (ch == L'\n' || ch == L'\t') {
            if (!singleLine.empty() && singleLine.back() != L' ') {
                singleLine.push_back(L' ');
            }
        } else {
            singleLine.push_back(ch);
        }
    }
    if (singleLine.empty()) {
        singleLine = L"（空）";
    } else if (singleLine.size() > 28) {
        singleLine = singleLine.substr(0, 28) + L"\u2026";
    }
    return std::to_wstring(index + 1) + L". " + singleLine;
}

bool ContainsCaseInsensitive(const std::wstring& haystack, const wchar_t* needle) {
    if (!needle || needle[0] == L'\0') return false;
    std::wstring h = haystack;
    std::wstring n = needle;
    std::transform(h.begin(), h.end(), h.begin(), ::towlower);
    std::transform(n.begin(), n.end(), n.begin(), ::towlower);
    return h.find(n) != std::wstring::npos;
}

winrt::Windows::UI::Text::FontWeight ParseFontWeight(const std::wstring& name) {
    using winrt::Windows::UI::Text::FontWeights;
    if (_wcsicmp(name.c_str(), L"Bold") == 0) return FontWeights::Bold();
    if (_wcsicmp(name.c_str(), L"SemiBold") == 0) return FontWeights::SemiBold();
    if (_wcsicmp(name.c_str(), L"Medium") == 0) return FontWeights::Medium();
    if (_wcsicmp(name.c_str(), L"Light") == 0) return FontWeights::Light();
    return FontWeights::Normal();
}

// FrameworkElement の水平 Padding (Left + Right) を安全に取得する
double GetHorizontalPadding(const xaml::FrameworkElement& fe) {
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

struct UiPointSearchState {
    HANDLE hDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ElementSearchResult result;
    ~UiPointSearchState() {
        if (hDone) {
            CloseHandle(hDone);
            hDone = nullptr;
        }
    }
};

struct TrayWindowInfo {
    RECT trayRect{};
    UINT dpi = 96;
    std::vector<RECT> bridgeRects;
};

struct BridgeEnumContext {
    std::vector<RECT>* outBridgeRects = nullptr;
};

BOOL CALLBACK EnumTrayBridgeChildProc(HWND child, LPARAM lParam) {
    auto* ctx = reinterpret_cast<BridgeEnumContext*>(lParam);
    if (!ctx || !ctx->outBridgeRects) {
        return FALSE;
    }
    wchar_t clsName[256]{};
    if (GetClassNameW(child, clsName, static_cast<int>(std::size(clsName))) > 0) {
        if (ContainsCaseInsensitive(clsName, L"DesktopWindowContentBridge")) {
            RECT rc{};
            if (GetWindowRect(child, &rc) && (rc.right > rc.left) && (rc.bottom > rc.top)) {
                ctx->outBridgeRects->push_back(rc);
            }
        }
    }
    return TRUE;
}

std::vector<TrayWindowInfo> CollectTaskbarWindowInfos() {
    std::vector<TrayWindowInfo> infos;
    auto collectOneTray = [&](HWND hTray) {
        if (!hTray || !IsWindow(hTray)) return;
        TrayWindowInfo info;
        if (!GetWindowRect(hTray, &info.trayRect)) {
            return;
        }
        info.dpi = GetDpiForWindow(hTray);
        if (info.dpi == 0) info.dpi = 96;
        BridgeEnumContext ctx{ &info.bridgeRects };
        EnumChildWindows(hTray, EnumTrayBridgeChildProc, reinterpret_cast<LPARAM>(&ctx));
        infos.push_back(std::move(info));
    };

    collectOneTray(FindWindowW(L"Shell_TrayWnd", nullptr));
    HWND secTray = nullptr;
    while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        collectOneTray(secTray);
    }
    return infos;
}

bool IsGenericXamlLayoutType(const std::wstring& typeName) {
    return ContainsCaseInsensitive(typeName, L"TextBlock") ||
           ContainsCaseInsensitive(typeName, L"StackPanel") ||
           ContainsCaseInsensitive(typeName, L"Grid") ||
           ContainsCaseInsensitive(typeName, L"Border") ||
           ContainsCaseInsensitive(typeName, L"ContentPresenter") ||
           ContainsCaseInsensitive(typeName, L"Rectangle") ||
           ContainsCaseInsensitive(typeName, L"Canvas") ||
           ContainsCaseInsensitive(typeName, L"Viewbox");
}

// 現在のローカル時刻（24時間制・12時間制、および直前1分）の候補文字列と一致するか判定
bool TextLooksLikeCurrentClockTime(const std::wstring& text) {
    if (text.empty() || text.size() > 64) {
        return false;
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);

    auto checkTime = [&](int h24, int minute) -> bool {
        const int h12 = (h24 % 12 == 0) ? 12 : (h24 % 12);
        wchar_t b1[16]{}, b2[16]{}, b3[16]{}, b4[16]{};
        swprintf_s(b1, L"%02d:%02d", h24, minute);
        swprintf_s(b2, L"%d:%02d", h24, minute);
        swprintf_s(b3, L"%02d:%02d", h12, minute);
        swprintf_s(b4, L"%d:%02d", h12, minute);
        return text.find(b1) != std::wstring::npos ||
               text.find(b2) != std::wstring::npos ||
               text.find(b3) != std::wstring::npos ||
               text.find(b4) != std::wstring::npos;
    };

    if (checkTime(st.wHour, st.wMinute)) {
        return true;
    }
    // 分切り替わり直後のレースを防ぐため直前 1 分も許容
    int prevMin = static_cast<int>(st.wMinute) - 1;
    int prevHour = static_cast<int>(st.wHour);
    if (prevMin < 0) {
        prevMin = 59;
        prevHour = (prevHour + 23) % 24;
    }
    return checkTime(prevHour, prevMin);
}

// 親要素のクラス名がタスクバー全体ルートに達していないか確認する安全境界
bool IsStopParentBoundary(const xaml::DependencyObject& obj) {
    const std::wstring cls = winrt::get_class_name(obj).c_str();
    if (ContainsCaseInsensitive(cls, L"TaskbarFrame") ||
        ContainsCaseInsensitive(cls, L"SystemTrayFrame") ||
        ContainsCaseInsensitive(cls, L"DesktopWindowXamlSource")) {
        return true;
    }
    return false;
}

// 同一スレッド WH_MOUSE フックからコントローラへアクセスするための安全な弱参照スロット
std::mutex g_mouseHookSlotMutex;
std::weak_ptr<ClockVisualController> g_mouseHookController;

std::wstring FormatRemainingMmSs(int totalSeconds) {
    if (totalSeconds < 0) totalSeconds = 0;
    const int mins = totalSeconds / 60;
    const int secs = totalSeconds % 60;
    wchar_t buf[32]{};
    swprintf_s(buf, L"%02d:%02d", mins, secs);
    return buf;
}

// 共有メモリにヒントテキストと表示アンカー座標を書き込んでローダーへ通知する
void SendHintToLoader(const std::wstring& hintText) {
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

    HANDLE hMap = OpenFileMappingW(FILE_MAP_WRITE, FALSE, ipc::kSharedActionStateMapName);
    if (hMap) {
        void* view = MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, sizeof(ipc::SharedActionState));
        if (view) {
            auto* st = reinterpret_cast<ipc::SharedActionState*>(view);
            st->hintAnchorX = anchorX;
            st->hintAnchorY = anchorY;
            st->hintPlaceBelow = placeBelow;
            wcsncpy_s(st->hintText, hintText.c_str(), _TRUNCATE);
            UnmapViewOfFile(view);
        }
        CloseHandle(hMap);
    }

    HANDLE hEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kUpdateHintEventName);
    if (hEvt) {
        SetEvent(hEvt);
        CloseHandle(hEvt);
    }
}

// 共有メモリにタイマー状態（分数・残り秒）を書き込んでローダーへイベント通知する
void NotifyLoaderWithSharedState(int finishedMinutes, int remainingSeconds, const wchar_t* eventName) {
    HANDLE hMap = OpenFileMappingW(FILE_MAP_WRITE, FALSE, ipc::kSharedActionStateMapName);
    if (hMap) {
        void* view = MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, sizeof(ipc::SharedActionState));
        if (view) {
            auto* st = reinterpret_cast<ipc::SharedActionState*>(view);
            st->finishedMinutes = finishedMinutes;
            st->remainingSeconds = remainingSeconds;
            UnmapViewOfFile(view);
        }
        CloseHandle(hMap);
    }

    HANDLE hEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, eventName);
    if (hEvt) {
        SetEvent(hEvt);
        CloseHandle(hEvt);
    }
}

// 共有メモリにショートカット文字列を書き込んでローダー側 SendInput 実行を依頼する
void SendExecuteShortcutToLoader(const std::wstring& shortcutKeys) {
    if (shortcutKeys.empty()) return;

    HANDLE hMap = OpenFileMappingW(FILE_MAP_WRITE, FALSE, ipc::kSharedActionStateMapName);
    if (hMap) {
        void* view = MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, sizeof(ipc::SharedActionState));
        if (view) {
            auto* st = reinterpret_cast<ipc::SharedActionState*>(view);
            wcsncpy_s(st->shortcutKeys, shortcutKeys.c_str(), _TRUNCATE);
            UnmapViewOfFile(view);
        }
        CloseHandle(hMap);
    }

    HANDLE hEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kExecuteShortcutEventName);
    if (hEvt) {
        SetEvent(hEvt);
        CloseHandle(hEvt);
    }
}

// カフェイン・モード（スリープ／画面消灯抑止）状態をローダーへ通知
void SendCaffeineStateToLoader(bool enabled) {
    HANDLE hMap = OpenFileMappingW(FILE_MAP_WRITE, FALSE, ipc::kSharedActionStateMapName);
    if (hMap) {
        void* view = MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, sizeof(ipc::SharedActionState));
        if (view) {
            auto* st = reinterpret_cast<ipc::SharedActionState*>(view);
            st->caffeineEnabled = enabled ? 1 : 0;
            UnmapViewOfFile(view);
        }
        CloseHandle(hMap);
    }

    HANDLE hEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kSetCaffeineStateEventName);
    if (hEvt) {
        SetEvent(hEvt);
        CloseHandle(hEvt);
    }
}

// カーソル位置を含むタスクバーから時計領域の物理スクリーン矩形を推定する
bool EstimateClockScreenRectAtCursor(double slotW, RECT& outRc) {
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
void SendClockHoverStateToLoader(bool hovered, const RECT* optClockRect = nullptr) {
    HANDLE hMap = OpenFileMappingW(FILE_MAP_WRITE, FALSE, ipc::kSharedActionStateMapName);
    if (!hMap) return;
    void* view = MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, sizeof(ipc::SharedActionState));
    if (view) {
        auto* st = reinterpret_cast<ipc::SharedActionState*>(view);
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
        UnmapViewOfFile(view);
    }
    CloseHandle(hMap);
}

bool TryParseHexColorRgb(const std::wstring& hexText, uint32_t& outRgb24) {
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

winrt::Windows::UI::Color Rgb24ToWinRtColor(uint32_t rgb24) {
    return winrt::Windows::UI::Color{
        255,
        static_cast<uint8_t>((rgb24 >> 16) & 0xFF),
        static_cast<uint8_t>((rgb24 >> 8) & 0xFF),
        static_cast<uint8_t>(rgb24 & 0xFF)
    };
}

std::wstring FormatCaffeineRemaining(int totalSeconds) {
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
void SendStartEyedropperToLoader(
    int slotIndex,
    bool autoCopy,
    bool loopPalette,
    int wheelEnterDir,
    bool hasClockRect,
    const RECT& clockRect,
    const std::array<std::wstring, kColorPaletteSlots>& palette) {
    HANDLE hMap = OpenFileMappingW(FILE_MAP_WRITE, FALSE, ipc::kSharedActionStateMapName);
    if (hMap) {
        void* view = MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, sizeof(ipc::SharedActionState));
        if (view) {
            auto* st = reinterpret_cast<ipc::SharedActionState*>(view);
            st->eyedropperSlotIndex = std::clamp(slotIndex, 0, kColorPaletteSlots - 1);
            st->eyedropperAutoCopy = autoCopy ? 1 : 0;
            st->eyedropperLoop = loopPalette ? 1 : 0;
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
            UnmapViewOfFile(view);
        }
        CloseHandle(hMap);
    }

    HANDLE hEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kStartEyedropperEventName);
    if (hEvt) {
        SetEvent(hEvt);
        CloseHandle(hEvt);
    }
}

} // namespace

ClockVisualController::ClockVisualController(HMODULE dllModule, const UClockConfig& initialConfig)
    : m_dllModule(dllModule)
    , m_iniPath(ConfigManager::GetIniPath(dllModule))
    , m_config(initialConfig) {}

ClockVisualController::~ClockVisualController() {
    ShutdownAndRestore();
}

bool ClockVisualController::IsCandidateClockElement(
    const std::wstring& typeName,
    const std::wstring& elementName) const {
    UClockConfig cfg;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cfg = m_config;
    }

    // uclock.ini で要素名が明示指定されている場合はそれを最優先
    if (!cfg.targetElementName.empty()) {
        return (elementName == cfg.targetElementName || ContainsCaseInsensitive(typeName, cfg.targetElementName.c_str()));
    }

    // Windows 11 (22H2〜26H2) タスクバー時計の代表的な XAML 要素名・型名
    if (elementName == L"TimeInnerTextBlock" ||
        elementName == L"DateInnerTextBlock" ||
        elementName == L"ClockButton" ||
        elementName == L"ClockSystemTrayButton") {
        return true;
    }

    if (ContainsCaseInsensitive(typeName, L"DateTimeIconContent") ||
        ContainsCaseInsensitive(typeName, L"ClockSystemTray")) {
        return true;
    }

    return false;
}

void ClockVisualController::RecordObservedSeed(const xaml::FrameworkElement& fe) {
    if (m_shuttingDown.load() || !fe) {
        return;
    }

    try {
        auto disp = fe.Dispatcher();
        if (!disp) {
            return;
        }
        void* dispKey = winrt::get_abi(disp);
        void* elemKey = winrt::get_abi(fe);

        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_observedSeeds.size() >= 24) {
            return;
        }
        for (const auto& existing : m_observedSeeds) {
            if (existing.elementKey == elemKey) {
                return;
            }
        }

        ObservedXamlSeed seed;
        seed.dispatcher = disp;
        seed.element = fe;
        seed.dispatcherKey = dispKey;
        seed.elementKey = elemKey;
        m_observedSeeds.push_back(std::move(seed));
    } catch (...) {
    }
}

void ClockVisualController::OnElementAdded(
    IXamlDiagnostics* diag,
    InstanceHandle handle,
    const wchar_t* typeName,
    const wchar_t* elementName) {
    if (m_shuttingDown.load() || !diag) {
        return;
    }

    const std::wstring typeStr = typeName ? typeName : L"";
    const std::wstring nameStr = elementName ? elementName : L"";

    bool dumpTree = false;
    bool needSeed = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        dumpTree = m_config.dumpVisualTree;
        const size_t seedCount = m_observedSeeds.size();
        if (seedCount < 24) {
            needSeed =
                ContainsCaseInsensitive(typeStr, L"SystemTrayFrame") ||
                ContainsCaseInsensitive(typeStr, L"SystemTray") ||
                ContainsCaseInsensitive(typeStr, L"TaskbarFrame") ||
                ContainsCaseInsensitive(typeStr, L"Clock") ||
                ContainsCaseInsensitive(typeStr, L"DateTime") ||
                (seedCount < 4 && ContainsCaseInsensitive(typeStr, L"TextBlock"));
        }
    }

    if (dumpTree) {
        // 26H2 要素調査用ダンプ（時計・トレイ・TextBlock 関連を抽出ログ出力）
        if (ContainsCaseInsensitive(typeStr, L"Clock") ||
            ContainsCaseInsensitive(typeStr, L"DateTime") ||
            ContainsCaseInsensitive(typeStr, L"SystemTray") ||
            ContainsCaseInsensitive(typeStr, L"TextBlock") ||
            ContainsCaseInsensitive(nameStr, L"Clock") ||
            ContainsCaseInsensitive(nameStr, L"Time") ||
            ContainsCaseInsensitive(nameStr, L"Date")) {
            Logger::Info(L"[VisualTree] Type=" + typeStr + L" Name=" + nameStr);
        }
    }

    const bool isCandidate = IsCandidateClockElement(typeStr, nameStr);
    if (!isCandidate && !needSeed) {
        return;
    }

    winrt::com_ptr<IInspectable> rawObj;
    if (FAILED(diag->GetIInspectableFromHandle(handle, rawObj.put())) || !rawObj) {
        return;
    }

    auto fe = rawObj.try_as<xaml::FrameworkElement>();
    if (!fe) {
        return;
    }

    RecordObservedSeed(fe);

    if (!isCandidate) {
        return;
    }

    auto dispatcher = fe.Dispatcher();
    if (!dispatcher) {
        return;
    }

    auto weakSelf = weak_from_this();
    if (dispatcher.HasThreadAccess()) {
        TryAttachElementOnUiThread(fe, handle);
    } else {
        // UI スレッド上で安全にアタッチ処理を行う
        winrt::weak_ref<xaml::FrameworkElement> weakFe = fe;
        dispatcher.RunAsync(coreui::CoreDispatcherPriority::Normal, [weakSelf, weakFe, handle]() {
            if (auto self = weakSelf.lock()) {
                if (auto strongFe = weakFe.get()) {
                    self->TryAttachElementOnUiThread(strongFe, handle);
                }
            }
        });
    }
}

void ClockVisualController::OnElementRemoved(InstanceHandle handle) {
    if (handle == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_bindings.erase(
        std::remove_if(m_bindings.begin(), m_bindings.end(), [handle](const std::shared_ptr<ClockBinding>& b) {
            return b && b->sourceHandle == handle;
        }),
        m_bindings.end());
}

bool ClockVisualController::HasBindings() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return !m_bindings.empty();
}

void ClockVisualController::ScanSubtreeForClockOnUiThread(
    const xaml::DependencyObject& node,
    bool dumpTree) {
    if (m_shuttingDown.load() || !node) {
        return;
    }

    try {
        const std::wstring typeStr = winrt::get_class_name(node).c_str();
        std::wstring nameStr;
        auto fe = node.try_as<xaml::FrameworkElement>();
        if (fe) {
            nameStr = fe.Name().c_str();
        }

        if (dumpTree) {
            if (ContainsCaseInsensitive(typeStr, L"Clock") ||
                ContainsCaseInsensitive(typeStr, L"DateTime") ||
                ContainsCaseInsensitive(typeStr, L"SystemTray") ||
                ContainsCaseInsensitive(typeStr, L"TextBlock") ||
                ContainsCaseInsensitive(nameStr, L"Clock") ||
                ContainsCaseInsensitive(nameStr, L"Time") ||
                ContainsCaseInsensitive(nameStr, L"Date")) {
                Logger::Info(L"[FallbackTree] Type=" + typeStr + L" Name=" + nameStr);
            }
        }

        if (fe && IsCandidateClockElement(typeStr, nameStr)) {
            TryAttachElementOnUiThread(fe, 0);
        }

        const int32_t count = media::VisualTreeHelper::GetChildrenCount(node);
        for (int32_t i = 0; i < count; ++i) {
            auto child = media::VisualTreeHelper::GetChild(node, i);
            ScanSubtreeForClockOnUiThread(child, dumpTree);
        }
    } catch (...) {
    }
}

void ClockVisualController::ScanSubtreeByCurrentTimeOnUiThread(
    const xaml::DependencyObject& node) {
    if (m_shuttingDown.load() || !node) {
        return;
    }

    try {
        if (auto tb = node.try_as<controls::TextBlock>()) {
            const std::wstring text = tb.Text().c_str();
            if (TextLooksLikeCurrentClockTime(text)) {
                const std::wstring nameStr = tb.Name().c_str();
                Logger::Info(
                    L"時刻テキスト自動検出により時計候補を発見しました: Name=" +
                    (nameStr.empty() ? L"(無名)" : nameStr) + L", Text=" + text);
                TryAttachElementOnUiThread(tb, 0);
                return;
            }
        }

        const int32_t count = media::VisualTreeHelper::GetChildrenCount(node);
        for (int32_t i = 0; i < count; ++i) {
            auto child = media::VisualTreeHelper::GetChild(node, i);
            ScanSubtreeByCurrentTimeOnUiThread(child);
        }
    } catch (...) {
    }
}

bool ClockVisualController::AttachViaDiagnosticsFallback(IXamlDiagnostics* diag) {
    if (m_shuttingDown.load()) {
        return false;
    }

    struct DispatcherGroup {
        coreui::CoreDispatcher dispatcher{ nullptr };
        void* dispatcherKey = nullptr;
        std::vector<winrt::weak_ref<xaml::FrameworkElement>> weakFes;
        std::vector<winrt::weak_ref<controls::TextBlock>> weakTbs;
    };

    std::vector<DispatcherGroup> groups;
    auto getOrAddGroup = [&](const coreui::CoreDispatcher& disp) -> DispatcherGroup* {
        if (!disp) return nullptr;
        void* dispKey = winrt::get_abi(disp);
        for (auto& g : groups) {
            if (g.dispatcherKey == dispKey) {
                return &g;
            }
        }
        DispatcherGroup g;
        g.dispatcher = disp;
        g.dispatcherKey = dispKey;
        groups.push_back(std::move(g));
        return &groups.back();
    };

    // 1. まず既に観測済みの XAML シードおよびバインディングから安全に Dispatcher・ルート候補を収集
    bool dumpTree = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        dumpTree = m_config.dumpVisualTree;
        for (const auto& seed : m_observedSeeds) {
            if (seed.dispatcher && seed.element) {
                if (auto* grp = getOrAddGroup(seed.dispatcher)) {
                    grp->weakFes.push_back(seed.element);
                }
            }
        }
        for (const auto& b : m_bindings) {
            if (b && b->dispatcher) {
                if (auto* grp = getOrAddGroup(b->dispatcher)) {
                    if (b->primaryTextBlock) {
                        grp->weakTbs.push_back(b->primaryTextBlock);
                    }
                }
            }
        }
    }

    // 2. 観測済みグループが空のときのみ、最後の補助として GetDispatcher を試行（GetUiLayer / HitTest は使用しない）
    if (groups.empty() && diag) {
        try {
            winrt::com_ptr<IInspectable> dispObj;
            if (SUCCEEDED(diag->GetDispatcher(dispObj.put())) && dispObj) {
                if (auto diagDispatcher = dispObj.try_as<coreui::CoreDispatcher>()) {
                    getOrAddGroup(diagDispatcher);
                }
            }
        } catch (...) {
        }
    }

    if (groups.empty()) {
        Logger::Warn(L"フォールバック探索: CoreDispatcher を取得できませんでした。");
        return false;
    }

    for (const auto& group : groups) {
        if (m_shuttingDown.load() || !group.dispatcher) {
            continue;
        }

        auto weakFes = group.weakFes;
        auto weakTbs = group.weakTbs;
        auto runScan = [this, weakFes, weakTbs, dumpTree]() {
            try {
                auto scanSeedsWith = [&](auto&& scanFn) {
                    std::unordered_set<void*> scannedRoots;
                    auto climbAndScan = [&](const xaml::DependencyObject& startObj) {
                        if (!startObj) return;
                        try {
                            if (auto fe = startObj.try_as<xaml::FrameworkElement>()) {
                                if (auto xr = fe.XamlRoot()) {
                                    if (auto content = xr.Content()) {
                                        void* xrKey = winrt::get_abi(content);
                                        if (scannedRoots.insert(xrKey).second) {
                                            scanFn(content);
                                        }
                                        return;
                                    }
                                }
                            }
                        } catch (...) {
                        }

                        xaml::DependencyObject root = startObj;
                        for (int guard = 0; guard < 64; ++guard) {
                            auto parent = media::VisualTreeHelper::GetParent(root);
                            if (!parent) break;
                            root = parent;
                        }
                        void* rootKey = winrt::get_abi(root);
                        if (scannedRoots.insert(rootKey).second) {
                            scanFn(root);
                        }
                    };

                    for (const auto& w : weakFes) {
                        if (w) {
                            if (auto s = w.get()) climbAndScan(s);
                        }
                    }
                    for (const auto& w : weakTbs) {
                        if (w) {
                            if (auto s = w.get()) climbAndScan(s);
                        }
                    }
                };

                // 第 1 パス: 既知要素名・TargetElementName で探索
                scanSeedsWith([this, dumpTree](const xaml::DependencyObject& root) {
                    ScanSubtreeForClockOnUiThread(root, dumpTree);
                });

                // 第 2 パス: OS アップデート等で要素名が変わり 1 件もヒットしなかった場合、
                // 現在時刻文字列を表示している TextBlock を自動検出する
                if (!HasBindings()) {
                    Logger::Info(L"既知の要素名で時計が見つからなかったため、現在時刻テキスト一致による自動検出を実行します。");
                    scanSeedsWith([this](const xaml::DependencyObject& root) {
                        ScanSubtreeByCurrentTimeOnUiThread(root);
                    });
                }
            } catch (const winrt::hresult_error& e) {
                Logger::Warn(L"フォールバック探索中に WinRT 例外: " + std::wstring(e.message().c_str()));
            } catch (...) {
            }
        };

        if (group.dispatcher.HasThreadAccess()) {
            runScan();
        } else {
            auto sync = std::make_shared<UiSyncState>();
            if (!sync->hDone) {
                continue;
            }
            try {
                auto selfStrong = shared_from_this();
                group.dispatcher.RunAsync(coreui::CoreDispatcherPriority::Normal, [selfStrong, runScan, sync]() {
                    runScan();
                    if (sync->hDone) {
                        SetEvent(sync->hDone);
                    }
                });
                WaitForSingleObject(sync->hDone, 4000);
            } catch (...) {
            }
        }
    }

    return HasBindings();
}

bool ClockVisualController::SearchClockElementAtPoint(
    IXamlDiagnostics* /*diag*/,
    POINT screenPt,
    ElementSearchResult& outResult) {
    outResult = {};
    if (m_shuttingDown.load()) {
        return false;
    }

    Logger::Info(
        L"時計エリア要素調査を開始: pt=(" +
        std::to_wstring(screenPt.x) + L", " + std::to_wstring(screenPt.y) + L")");

    // 1. Win32 API でタスクバーと各 DesktopWindowContentBridge のスクリーン矩形を収集（スレッドセーフ）
    const std::vector<TrayWindowInfo> trayInfos = CollectTaskbarWindowInfos();

    // 2. XAML UI スレッド用の CoreDispatcher とシード要素群を収集（IXamlDiagnostics の各APIは一切呼ばない）
    struct DispatcherGroup {
        coreui::CoreDispatcher dispatcher{ nullptr };
        void* dispatcherKey = nullptr;
        std::vector<winrt::weak_ref<xaml::FrameworkElement>> weakFes;
        std::vector<winrt::weak_ref<controls::TextBlock>> weakTbs;
    };

    std::vector<DispatcherGroup> groups;
    auto getOrAddGroup = [&](const coreui::CoreDispatcher& disp) -> DispatcherGroup* {
        if (!disp) return nullptr;
        void* dispKey = winrt::get_abi(disp);
        for (auto& g : groups) {
            if (g.dispatcherKey == dispKey) {
                return &g;
            }
        }
        DispatcherGroup g;
        g.dispatcher = disp;
        g.dispatcherKey = dispKey;
        groups.push_back(std::move(g));
        return &groups.back();
    };

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& b : m_bindings) {
            if (b && b->dispatcher) {
                if (auto* grp = getOrAddGroup(b->dispatcher)) {
                    if (b->primaryTextBlock) {
                        grp->weakTbs.push_back(b->primaryTextBlock);
                    }
                }
            }
        }
        for (const auto& seed : m_observedSeeds) {
            if (seed.dispatcher && seed.element) {
                if (auto* grp = getOrAddGroup(seed.dispatcher)) {
                    grp->weakFes.push_back(seed.element);
                }
            }
        }
    }

    if (groups.empty()) {
        Logger::Warn(L"時計エリア要素調査: 観測済み Dispatcher が見つかりませんでした。");
        return false;
    }

    struct HitCandidate {
        xaml::FrameworkElement fe{ nullptr };
        double area = 0.0;
        int depth = 0;
    };

    // 3. 各 CoreDispatcher の UI スレッド上で安全にビジュアルツリーを走査してクリック位置を特定する
    for (const auto& group : groups) {
        if (m_shuttingDown.load() || !group.dispatcher) {
            continue;
        }

        auto state = std::make_shared<UiPointSearchState>();
        if (!state->hDone) {
            continue;
        }

        auto weakFes = group.weakFes;
        auto weakTbs = group.weakTbs;
        auto selfStrong = shared_from_this();

        auto inspectOnUi = [selfStrong, state, weakFes, weakTbs, trayInfos, screenPt]() {
            try {
                // 3-1. シード要素群から公式の XamlRoot コンテンツ（不可時のみ親ルート）を重複排除して集める
                std::vector<xaml::FrameworkElement> roots;
                std::unordered_set<void*> seenRoots;
                auto addRootCandidate = [&](const xaml::DependencyObject& obj) {
                    if (!obj) return;
                    try {
                        if (auto fe = obj.try_as<xaml::FrameworkElement>()) {
                            if (auto xr = fe.XamlRoot()) {
                                if (auto content = xr.Content()) {
                                    if (auto xrFe = content.try_as<xaml::FrameworkElement>()) {
                                        void* key = winrt::get_abi(xrFe);
                                        if (seenRoots.insert(key).second) {
                                            roots.push_back(xrFe);
                                        }
                                        return;
                                    }
                                }
                            }
                        }
                    } catch (...) {
                    }

                    xaml::DependencyObject cur = obj;
                    for (int guard = 0; guard < 64; ++guard) {
                        auto p = media::VisualTreeHelper::GetParent(cur);
                        if (!p) break;
                        cur = p;
                    }
                    if (auto rootFe = cur.try_as<xaml::FrameworkElement>()) {
                        void* key = winrt::get_abi(rootFe);
                        if (seenRoots.insert(key).second) {
                            roots.push_back(rootFe);
                        }
                    }
                };

                for (const auto& w : weakFes) {
                    if (w) {
                        if (auto s = w.get()) addRootCandidate(s);
                    }
                }
                for (const auto& w : weakTbs) {
                    if (w) {
                        if (auto s = w.get()) addRootCandidate(s);
                    }
                }

                // 3-2. 各ルートを物理矩形 (DesktopWindowContentBridge) と対応付けてクリック位置の要素を収集
                std::vector<HitCandidate> allHits;
                for (const auto& rootFe : roots) {
                    if (!rootFe) continue;

                    double scale = 1.0;
                    double rootW = rootFe.ActualWidth();
                    double rootH = rootFe.ActualHeight();
                    try {
                        if (auto xr = rootFe.XamlRoot()) {
                            const double xrScale = xr.RasterizationScale();
                            if (xrScale > 0.1) scale = xrScale;
                            const auto sz = xr.Size();
                            if (sz.Width > 0.0f && sz.Height > 0.0f) {
                                rootW = sz.Width;
                                rootH = sz.Height;
                            }
                        }
                    } catch (...) {
                    }

                    const int expectedPxW = static_cast<int>(std::round(rootW * scale));
                    const int expectedPxH = static_cast<int>(std::round(rootH * scale));

                    bool hasOrigin = false;
                    RECT matchedRect{};
                    int bestSizeDiff = (std::numeric_limits<int>::max)();
                    UINT fallbackDpi = 96;

                    // まず DesktopWindowContentBridge の子矩形から、クリック点を含みかつサイズが一致するものを優先
                    for (const auto& info : trayInfos) {
                        for (const RECT& brc : info.bridgeRects) {
                            if (!PtInRect(&brc, screenPt)) continue;
                            const int bw = brc.right - brc.left;
                            const int bh = brc.bottom - brc.top;
                            const int diff = std::abs(bw - expectedPxW) + std::abs(bh - expectedPxH);
                            if (expectedPxW > 0 && expectedPxH > 0) {
                                if (!hasOrigin || diff < bestSizeDiff) {
                                    hasOrigin = true;
                                    matchedRect = brc;
                                    bestSizeDiff = diff;
                                    fallbackDpi = info.dpi;
                                }
                            } else if (!hasOrigin) {
                                hasOrigin = true;
                                matchedRect = brc;
                                fallbackDpi = info.dpi;
                            }
                        }
                    }

                    // DesktopWindowContentBridge が見つからなければタスクバー本体の矩形でフォールバック
                    if (!hasOrigin) {
                        for (const auto& info : trayInfos) {
                            if (PtInRect(&info.trayRect, screenPt)) {
                                hasOrigin = true;
                                matchedRect = info.trayRect;
                                fallbackDpi = info.dpi;
                                break;
                            }
                        }
                    }

                    if (!hasOrigin) {
                        continue;
                    }

                    if (scale == 1.0 && fallbackDpi != 96 && fallbackDpi > 0) {
                        try {
                            if (!rootFe.XamlRoot()) {
                                scale = static_cast<double>(fallbackDpi) / 96.0;
                            }
                        } catch (...) {
                        }
                    }

                    const double dipX = static_cast<double>(screenPt.x - matchedRect.left) / scale;
                    const double dipY = static_cast<double>(screenPt.y - matchedRect.top) / scale;

                    auto collectHits = [&](auto&& selfRef, const xaml::DependencyObject& node, int depth) -> void {
                        if (!node) return;
                        try {
                            if (auto fe = node.try_as<xaml::FrameworkElement>()) {
                                if (fe.Visibility() != xaml::Visibility::Visible) {
                                    return;
                                }
                                const double w = fe.ActualWidth();
                                const double h = fe.ActualHeight();
                                if (w > 0.0 && h > 0.0) {
                                    auto gt = fe.TransformToVisual(nullptr);
                                    if (gt) {
                                        const auto tl = gt.TransformPoint(winrt::Windows::Foundation::Point{ 0.0f, 0.0f });
                                        if (dipX >= tl.X - 2.0 && dipX <= tl.X + w + 2.0 &&
                                            dipY >= tl.Y - 2.0 && dipY <= tl.Y + h + 2.0) {
                                            allHits.push_back(HitCandidate{ fe, w * h, depth });
                                        }
                                    }
                                }
                            }

                            const int32_t count = media::VisualTreeHelper::GetChildrenCount(node);
                            for (int32_t i = 0; i < count; ++i) {
                                auto child = media::VisualTreeHelper::GetChild(node, i);
                                selfRef(selfRef, child, depth + 1);
                            }
                        } catch (...) {
                        }
                    };

                    collectHits(collectHits, rootFe, 0);
                }

                if (allHits.empty()) {
                    return;
                }

                // 3-3. 最も時計として適切な要素を選出（UClock 接続済み・未接続の両方に対応）
                controls::TextBlock bestTb{ nullptr };
                double bestTbArea = (std::numeric_limits<double>::max)();
                bool bestTbIsTime = false;

                auto considerNamedTb = [&](const controls::TextBlock& tb, double area) {
                    if (!tb) return;
                    const std::wstring nm = tb.Name().c_str();
                    if (nm.empty()) return;
                    const std::wstring txt = tb.Text().c_str();
                    const bool isTime = TextLooksLikeCurrentClockTime(txt);
                    if (!bestTb ||
                        (isTime && !bestTbIsTime) ||
                        (isTime == bestTbIsTime && area < bestTbArea)) {
                        bestTb = tb;
                        bestTbArea = area;
                        bestTbIsTime = isTime;
                    }
                };

                // (a) 直接ヒットした名前付き TextBlock を最優先
                for (const auto& hc : allHits) {
                    if (auto tb = hc.fe.try_as<controls::TextBlock>()) {
                        considerNamedTb(tb, hc.area);
                    }
                }

                // (b) UClock が挿入した無名アイコン/TextBlock 等の上をクリックした場合は親コンテナ内の名前付き TextBlock を探す
                if (!bestTb) {
                    for (const auto& hc : allHits) {
                        if (!hc.fe.try_as<controls::TextBlock>()) continue;
                        xaml::DependencyObject cur = media::VisualTreeHelper::GetParent(hc.fe);
                        for (int up = 0; up < 4 && cur; ++up) {
                            if (IsStopParentBoundary(cur)) break;
                            std::vector<controls::TextBlock> siblingTbs;
                            selfStrong->CollectTextBlocks(cur, siblingTbs);
                            for (const auto& stb : siblingTbs) {
                                const double sArea = stb.ActualWidth() * stb.ActualHeight();
                                considerNamedTb(stb, sArea > 0.0 ? sArea : 1e9);
                            }
                            if (bestTb) break;
                            cur = media::VisualTreeHelper::GetParent(cur);
                        }
                        if (bestTb) break;
                    }
                }

                // (c) 名前付き TextBlock が見つからなかった場合、無名 TextBlock または最小面積の FrameworkElement 配下から探す
                xaml::FrameworkElement bestFe{ nullptr };
                if (!bestTb) {
                    double minFeArea = (std::numeric_limits<double>::max)();
                    for (const auto& hc : allHits) {
                        if (auto tb = hc.fe.try_as<controls::TextBlock>()) {
                            const std::wstring txt = tb.Text().c_str();
                            const bool isTime = TextLooksLikeCurrentClockTime(txt);
                            if (!bestTb ||
                                (isTime && !bestTbIsTime) ||
                                (isTime == bestTbIsTime && !txt.empty() && std::wstring(bestTb.Text().c_str()).empty()) ||
                                (isTime == bestTbIsTime && hc.area < bestTbArea)) {
                                bestTb = tb;
                                bestTbArea = hc.area;
                                bestTbIsTime = isTime;
                            }
                        }
                        if (hc.area < minFeArea) {
                            minFeArea = hc.area;
                            bestFe = hc.fe;
                        }
                    }

                    if (!bestTb && bestFe) {
                        std::vector<controls::TextBlock> childrenTbs;
                        selfStrong->CollectTextBlocks(bestFe, childrenTbs);
                        for (const auto& ctb : childrenTbs) {
                            const std::wstring nm = ctb.Name().c_str();
                            const std::wstring txt = ctb.Text().c_str();
                            const bool isTime = TextLooksLikeCurrentClockTime(txt);
                            const bool hasName = !nm.empty();
                            const bool curHasName = bestTb && !std::wstring(bestTb.Name().c_str()).empty();
                            if (!bestTb ||
                                (hasName && !curHasName) ||
                                (hasName == curHasName && isTime && !bestTbIsTime) ||
                                (hasName == curHasName && isTime == bestTbIsTime && !txt.empty() && std::wstring(bestTb.Text().c_str()).empty())) {
                                bestTb = ctb;
                                bestTbIsTime = isTime;
                            }
                        }
                    }
                }

                if (!bestTb && !bestFe) {
                    return;
                }

                ElementSearchResult localRes;
                xaml::DependencyObject baseNode = bestTb
                    ? bestTb.as<xaml::DependencyObject>()
                    : bestFe.as<xaml::DependencyObject>();
                if (bestTb) {
                    localRes.sampleText = bestTb.Text().c_str();
                    localRes.elementName = bestTb.Name().c_str();
                    localRes.elementType = winrt::get_class_name(bestTb).c_str();
                } else if (bestFe) {
                    localRes.elementName = bestFe.Name().c_str();
                    localRes.elementType = winrt::get_class_name(bestFe).c_str();
                }

                // TargetElementName に最適な識別子を選出（要素名優先 -> 親の要素名 -> 親の固有型名）
                if (!localRes.elementName.empty()) {
                    localRes.targetValue = localRes.elementName;
                } else {
                    xaml::DependencyObject cur = baseNode;
                    std::wstring fallbackUniqueType;
                    for (int depth = 0; depth < 8 && cur; ++depth) {
                        if (IsStopParentBoundary(cur)) break;
                        if (auto fe = cur.try_as<xaml::FrameworkElement>()) {
                            const std::wstring nm = fe.Name().c_str();
                            if (!nm.empty()) {
                                localRes.targetValue = nm;
                                if (localRes.elementName.empty()) {
                                    localRes.elementName = nm;
                                }
                                break;
                            }
                        }
                        const std::wstring ty = winrt::get_class_name(cur).c_str();
                        if (fallbackUniqueType.empty() && !ty.empty() && !IsGenericXamlLayoutType(ty)) {
                            fallbackUniqueType = ty;
                        }
                        cur = media::VisualTreeHelper::GetParent(cur);
                    }
                    if (localRes.targetValue.empty() && !fallbackUniqueType.empty()) {
                        const size_t dotPos = fallbackUniqueType.find_last_of(L'.');
                        localRes.targetValue = (dotPos != std::wstring::npos)
                            ? fallbackUniqueType.substr(dotPos + 1)
                            : fallbackUniqueType;
                    }
                }

                localRes.found = !localRes.targetValue.empty();
                state->result = std::move(localRes);
            } catch (...) {
            }
        };

        if (group.dispatcher.HasThreadAccess()) {
            inspectOnUi();
        } else {
            try {
                group.dispatcher.RunAsync(coreui::CoreDispatcherPriority::Normal, [inspectOnUi, state]() {
                    inspectOnUi();
                    if (state->hDone) {
                        SetEvent(state->hDone);
                    }
                });
                WaitForSingleObject(state->hDone, 3000);
            } catch (...) {
            }
        }

        if (state->result.found) {
            Logger::Info(
                L"時計エリア要素調査完了: target=" + state->result.targetValue +
                L", type=" + state->result.elementType);
            outResult = std::move(state->result);
            return true;
        }
    }

    Logger::Info(L"時計エリア要素調査: 該当する要素が見つかりませんでした。");
    return false;
}

void ClockVisualController::CollectTextBlocks(
    const xaml::DependencyObject& root,
    std::vector<controls::TextBlock>& outBlocks) const {
    if (!root) return;

    if (auto tb = root.try_as<controls::TextBlock>()) {
        outBlocks.push_back(tb);
        return;
    }

    const int32_t count = media::VisualTreeHelper::GetChildrenCount(root);
    for (int32_t i = 0; i < count; ++i) {
        auto child = media::VisualTreeHelper::GetChild(root, i);
        CollectTextBlocks(child, outBlocks);
    }
}

void ClockVisualController::TryAttachElementOnUiThread(
    const xaml::FrameworkElement& element,
    InstanceHandle handle) {
    if (m_shuttingDown.load() || !element) {
        return;
    }

    try {
        // 1. 検出要素（またはその親の DateTimeIconContent）から時計用 TextBlock 群を収集
        xaml::DependencyObject searchRoot = element;
        if (element.try_as<controls::TextBlock>()) {
            // TextBlock 単体でヒットした場合は1〜2階層上の親コンテナを探し、
            // 時刻と日付の2つの TextBlock をまとめて扱えるようにする
            auto parent1 = media::VisualTreeHelper::GetParent(element);
            if (parent1 && !IsStopParentBoundary(parent1)) {
                searchRoot = parent1;
                auto parent2 = media::VisualTreeHelper::GetParent(parent1);
                if (parent2 && !IsStopParentBoundary(parent2)) {
                    const std::wstring p2Cls = winrt::get_class_name(parent2).c_str();
                    if (ContainsCaseInsensitive(p2Cls, L"DateTimeIconContent") ||
                        ContainsCaseInsensitive(p2Cls, L"StackPanel") ||
                        ContainsCaseInsensitive(p2Cls, L"Grid")) {
                        searchRoot = parent2;
                    }
                }
            }
        }

        std::vector<controls::TextBlock> blocks;
        CollectTextBlocks(searchRoot, blocks);
        if (blocks.empty()) {
            return;
        }

        // メイン描画に使う TextBlock を決定（TimeInnerTextBlock があれば優先）
        controls::TextBlock primary = blocks.front();
        for (const auto& tb : blocks) {
            if (tb.Name() == L"TimeInnerTextBlock") {
                primary = tb;
                break;
            }
        }

        void* primaryKey = winrt::get_abi(primary);
        UClockConfig cfg;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (const auto& existing : m_bindings) {
                if (existing && existing->primaryAbiKey == primaryKey) {
                    return; // すでにアタッチ済み
                }
            }
            cfg = m_config;
        }

        auto binding = std::make_shared<ClockBinding>();
        binding->sourceHandle = handle;
        binding->primaryAbiKey = primaryKey;
        binding->primaryTextBlock = primary;
        binding->dispatcher = primary.Dispatcher();

        // 元のプロパティを退避（終了時の原状回復用）
        binding->origText = primary.Text();
        binding->origFontFamily = primary.FontFamily();
        binding->origFontSize = primary.FontSize();
        binding->origLineHeight = primary.LineHeight();
        binding->origMinWidth = primary.MinWidth();
        binding->origOpacity = primary.Opacity();
        binding->origLineStacking = primary.LineStackingStrategy();
        binding->origFontWeight = primary.FontWeight();
        binding->origTextTrimming = primary.TextTrimming();
        binding->origTextWrapping = primary.TextWrapping();
        binding->origTextAlignment = primary.TextAlignment();
        binding->origVerticalAlignment = primary.VerticalAlignment();
        binding->origMargin = primary.Margin();

        // 日付専用の2つ目 TextBlock（DateInnerTextBlock 等）があれば一時非表示にして元状態を保存
        for (const auto& tb : blocks) {
            if (winrt::get_abi(tb) == primaryKey) continue;
            HiddenSecondaryBlock sec;
            sec.textBlock = tb;
            sec.originalVisibility = tb.Visibility();
            tb.Visibility(xaml::Visibility::Collapsed);
            binding->hiddenSecondaryBlocks.push_back(std::move(sec));
        }

        // 細いタスクバーでの見切れ防止: 親コンテナの最大高さ・上下余白制限を最大4階層まで緩和
        xaml::UIElement clickTarget = primary;
        if (auto rootUi = searchRoot.try_as<xaml::UIElement>()) {
            clickTarget = rootUi;
        }

        xaml::DependencyObject cur = media::VisualTreeHelper::GetParent(primary);
        for (int depth = 0; depth < 4 && cur; ++depth) {
            if (IsStopParentBoundary(cur)) {
                break;
            }

            if (auto fe = cur.try_as<xaml::FrameworkElement>()) {
                // 右クリックの当たり判定を広くするため、時計領域のボタン/コンテナをイベントターゲットにする
                const std::wstring clsName = winrt::get_class_name(fe).c_str();
                if (ContainsCaseInsensitive(clsName, L"DateTimeIconContent") ||
                    ContainsCaseInsensitive(clsName, L"Button")) {
                    clickTarget = fe;
                }

                // 親コンテナの元スタイルは常に退避しておき、設定変更時に即時 ON/OFF 切替できるようにする
                SavedContainerStyle saved;
                saved.element = fe;
                saved.maxHeight = fe.MaxHeight();
                saved.minHeight = fe.MinHeight();
                saved.margin = fe.Margin();
                saved.verticalAlignment = fe.VerticalAlignment();
                if (auto ctrl = cur.try_as<controls::Control>()) {
                    saved.hasControlPadding = true;
                    saved.padding = ctrl.Padding();
                }
                binding->relaxedContainers.push_back(std::move(saved));
            }
            cur = media::VisualTreeHelper::GetParent(cur);
        }

        binding->eventTarget = clickTarget;

        // タイマー稼働・調整中に左へ縦中央配置するシンプル線画ストップウォッチアイコンを構築
        // （Windows 11 標準 Segoe Fluent Icons の \uE916 でタスクバー純正アイコンと統一）
        if (auto parentObj = media::VisualTreeHelper::GetParent(primary)) {
            if (auto hostPanel = parentObj.try_as<controls::StackPanel>()) {
                try {
                    binding->hostStackPanel = hostPanel;
                    binding->origPanelOrientation = hostPanel.Orientation();
                    binding->origPanelHorizontalAlignment = hostPanel.HorizontalAlignment();
                    hostPanel.Orientation(controls::Orientation::Horizontal);
                    hostPanel.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    binding->changedPanelOrientation = true;

                    // StackPanel の直上コンテナを固定幅スロットとして使い、
                    // 中の StackPanel を中央配置することで全状態の横揺れを 0px に抑える
                    if (auto slotParent = media::VisualTreeHelper::GetParent(hostPanel)) {
                        if (!IsStopParentBoundary(slotParent)) {
                            if (auto slotFe = slotParent.try_as<xaml::FrameworkElement>()) {
                                binding->slotWidthContainer = slotFe;
                                binding->origSlotMinWidth = slotFe.MinWidth();
                            }
                        }
                    }

                    // 左側既存スペースにポモドーロアイコン・カフェインドット・スポイト色ドットを共存させる Grid
                    controls::Grid leftBadgeHost;
                    leftBadgeHost.VerticalAlignment(xaml::VerticalAlignment::Center);
                    leftBadgeHost.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    leftBadgeHost.Margin(xaml::Thickness{ 0.0, 0.0, 5.0, 0.0 });
                    leftBadgeHost.Visibility(xaml::Visibility::Collapsed);

                    controls::TextBlock badge;
                    badge.FontFamily(media::FontFamily(L"Segoe Fluent Icons"));
                    badge.IsColorFontEnabled(false);
                    badge.Text(L"\uE916");
                    badge.VerticalAlignment(xaml::VerticalAlignment::Center);
                    badge.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    badge.Visibility(xaml::Visibility::Collapsed);
                    if (auto fg = primary.Foreground()) {
                        badge.Foreground(fg);
                    }
                    const double badgeSize = (cfg.fontSize > 0.0) ? std::clamp(cfg.fontSize + 1.5, 11.0, 18.0) : 13.0;
                    badge.FontSize(badgeSize);
                    leftBadgeHost.Children().Append(badge);

                    // カフェイン常時インジケーター（#FF8C00 の直径 5px 円形ドット＋視認性用の極細白枠）
                    shapes::Ellipse cafDot;
                    cafDot.Width(5.5);
                    cafDot.Height(5.5);
                    cafDot.Fill(media::SolidColorBrush(winrt::Windows::UI::Color{ 255, 255, 140, 0 }));
                    cafDot.Stroke(media::SolidColorBrush(winrt::Windows::UI::Color{ 220, 255, 255, 255 }));
                    cafDot.StrokeThickness(0.8);
                    cafDot.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    cafDot.VerticalAlignment(xaml::VerticalAlignment::Center);
                    cafDot.Visibility(xaml::Visibility::Collapsed);
                    leftBadgeHost.Children().Append(cafDot);

                    // スポイト取得色プレビュードット
                    shapes::Ellipse eyeDot;
                    eyeDot.Width(10.0);
                    eyeDot.Height(10.0);
                    eyeDot.Stroke(media::SolidColorBrush(winrt::Windows::UI::Colors::White()));
                    eyeDot.StrokeThickness(1.1);
                    eyeDot.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    eyeDot.VerticalAlignment(xaml::VerticalAlignment::Center);
                    eyeDot.Visibility(xaml::Visibility::Collapsed);
                    leftBadgeHost.Children().Append(eyeDot);

                    hostPanel.Children().InsertAt(0, leftBadgeHost);
                    binding->leftBadgeHost = leftBadgeHost;
                    binding->timerBadgeBlock = badge;
                    binding->caffeineDot = cafDot;
                    binding->pickedColorDot = eyeDot;

                    // 定型テキストスロット用の 2 段 XAML コンテナ（上段60%: モノクロアイコン / 下段40%: ドット）
                    controls::Grid snippetGrid;
                    snippetGrid.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    snippetGrid.VerticalAlignment(xaml::VerticalAlignment::Center);
                    snippetGrid.Visibility(xaml::Visibility::Collapsed);

                    controls::RowDefinition rowTop;
                    rowTop.Height(xaml::GridLength{ 60.0, xaml::GridUnitType::Star });
                    controls::RowDefinition rowBottom;
                    rowBottom.Height(xaml::GridLength{ 40.0, xaml::GridUnitType::Star });
                    snippetGrid.RowDefinitions().Append(rowTop);
                    snippetGrid.RowDefinitions().Append(rowBottom);

                    controls::TextBlock snippetIcon;
                    snippetIcon.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    snippetIcon.VerticalAlignment(xaml::VerticalAlignment::Center);
                    snippetIcon.TextAlignment(xaml::TextAlignment::Center);
                    snippetIcon.FontFamily(media::FontFamily(L"Segoe Fluent Icons"));
                    snippetIcon.IsColorFontEnabled(false);
                    snippetIcon.FontSize(14.0);
                    snippetIcon.LineStackingStrategy(xaml::LineStackingStrategy::MaxHeight);
                    snippetIcon.LineHeight(0.0);
                    if (auto fg = primary.Foreground()) {
                        snippetIcon.Foreground(fg);
                    }
                    controls::Grid::SetRow(snippetIcon, 0);
                    snippetGrid.Children().Append(snippetIcon);

                    // 絵の具パレット選択時に上段へ大きく表示する色玉（白枠付き）
                    shapes::Ellipse paletteOrb;
                    paletteOrb.Width(13.0);
                    paletteOrb.Height(13.0);
                    paletteOrb.Stroke(media::SolidColorBrush(winrt::Windows::UI::Colors::White()));
                    paletteOrb.StrokeThickness(1.3);
                    paletteOrb.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    paletteOrb.VerticalAlignment(xaml::VerticalAlignment::Center);
                    paletteOrb.Visibility(xaml::Visibility::Collapsed);
                    controls::Grid::SetRow(paletteOrb, 0);
                    snippetGrid.Children().Append(paletteOrb);
                    binding->paletteColorOrb = paletteOrb;

                    controls::StackPanel dotsPanel;
                    dotsPanel.Orientation(controls::Orientation::Horizontal);
                    dotsPanel.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    dotsPanel.VerticalAlignment(xaml::VerticalAlignment::Center);
                    dotsPanel.Margin(xaml::Thickness{ 0.0, 0.0, 0.0, 1.0 });
                    for (int di = 0; di < kMaxSnippetSlots; ++di) {
                        shapes::Ellipse dot;
                        dot.Width(5.5);
                        dot.Height(5.5);
                        dot.Margin(xaml::Thickness{ 2.0, 0.0, 2.0, 0.0 });
                        dot.StrokeThickness(1.1);
                        dot.Visibility(xaml::Visibility::Collapsed);
                        dotsPanel.Children().Append(dot);
                        binding->snippetDots[static_cast<size_t>(di)] = dot;
                    }
                    controls::Grid::SetRow(dotsPanel, 1);
                    snippetGrid.Children().Append(dotsPanel);

                    hostPanel.Children().Append(snippetGrid);
                    binding->snippetPanel = snippetGrid;
                    binding->snippetIconBlock = snippetIcon;

                    // 共通チャージ／スポイト待機用のモノクロアイコン（ScaleTransform を強参照保持して 60fps 駆動）
                    binding->normalTaskbarHeight = MeasureTaskbarHeightDips();
                    controls::TextBlock chargeIcon;
                    chargeIcon.FontFamily(media::FontFamily(L"Segoe Fluent Icons"));
                    chargeIcon.IsColorFontEnabled(false);
                    chargeIcon.Text(L"\uE945"); // LightningBolt（ショートカット用既定）
                    chargeIcon.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    chargeIcon.VerticalAlignment(xaml::VerticalAlignment::Center);
                    chargeIcon.TextAlignment(xaml::TextAlignment::Center);
                    chargeIcon.LineStackingStrategy(xaml::LineStackingStrategy::MaxHeight);
                    chargeIcon.LineHeight(0.0);
                    chargeIcon.FontSize(std::clamp(binding->normalTaskbarHeight * 0.86, 20.0, 40.0));
                    chargeIcon.RenderTransformOrigin(winrt::Windows::Foundation::Point{ 0.5f, 0.5f });
                    media::ScaleTransform chargeScale;
                    chargeScale.ScaleX(0.38);
                    chargeScale.ScaleY(0.38);
                    chargeIcon.RenderTransform(chargeScale);
                    chargeIcon.Visibility(xaml::Visibility::Collapsed);
                    if (auto fg = primary.Foreground()) {
                        chargeIcon.Foreground(fg);
                    }
                    hostPanel.Children().Append(chargeIcon);
                    binding->chargeIconBlock = chargeIcon;
                    binding->chargeIconScaleTransform = chargeScale;
                } catch (...) {
                    binding->changedPanelOrientation = false;
                }
            }
        }

        // スタイルとカスタム書式を初回適用
        ApplyStyleAndText(*binding, cfg);

        // OS 側が毎分テキストを上書きした際も即座にカスタム書式へ戻すプロパティ変更監視
        auto weakSelf = weak_from_this();
        std::weak_ptr<ClockBinding> weakBinding = binding;
        binding->textChangedCallbackToken = primary.RegisterPropertyChangedCallback(
            controls::TextBlock::TextProperty(),
            [weakSelf, weakBinding](const xaml::DependencyObject&, const xaml::DependencyProperty&) {
                auto self = weakSelf.lock();
                auto b = weakBinding.lock();
                if (!self || !b || self->m_shuttingDown.load() || b->isApplyingText) {
                    return;
                }
                UClockConfig latestCfg;
                {
                    std::lock_guard<std::mutex> lock(self->m_mutex);
                    latestCfg = self->m_config;
                }
                self->UpdateClockTextOnly(*b, latestCfg);
            });

        // 右クリックイベントをフック（handledEventsToo=true で確実に取得し純正メニューを抑制）
        binding->rightTappedHandler = input::RightTappedEventHandler(
            [weakSelf, weakBinding](
                const winrt::Windows::Foundation::IInspectable&,
                const input::RightTappedRoutedEventArgs& args) {
                auto self = weakSelf.lock();
                auto b = weakBinding.lock();
                if (!self || !b || self->m_shuttingDown.load()) {
                    return;
                }
                args.Handled(true);

                POINT cursorPt{};
                GetCursorPos(&cursorPt);

                winrt::Windows::Foundation::Point localPos{};
                bool hasLocalPos = false;
                if (auto targetEl = b->eventTarget.get()) {
                    try {
                        localPos = args.GetPosition(targetEl);
                        hasLocalPos = true;
                    } catch (...) {
                    }
                }

                // RightTapped 完了直後に Windows 11 純正 XAML MenuFlyout を表示
                auto disp = b->dispatcher;
                if (disp) {
                    disp.RunAsync(coreui::CoreDispatcherPriority::Low, [weakSelf, weakBinding, cursorPt, localPos, hasLocalPos]() {
                        auto s = weakSelf.lock();
                        auto bindingObj = weakBinding.lock();
                        if (s && bindingObj) {
                            s->ShowContextMenuOnUiThread(bindingObj, cursorPt, localPos, hasLocalPos);
                        }
                    });
                }
            });

        clickTarget.AddHandler(
            xaml::UIElement::RightTappedEvent(),
            winrt::box_value(binding->rightTappedHandler),
            true);

        // ホイールスクロール（上：タイマー調整／残り時間、下：時刻コピー）
        binding->pointerWheelHandler = input::PointerEventHandler(
            [weakSelf](
                const winrt::Windows::Foundation::IInspectable&,
                const input::PointerRoutedEventArgs& args) {
                auto self = weakSelf.lock();
                if (!self || self->m_shuttingDown.load()) return;

                UClockConfig latestCfg;
                {
                    std::lock_guard<std::mutex> lock(self->m_mutex);
                    latestCfg = self->m_config;
                }
                const bool upEnabled = ParseWheelActionKind(latestCfg.wheelUpAction) != WheelActionKind::None;
                const bool downEnabled = ParseWheelActionKind(latestCfg.wheelDownAction) != WheelActionKind::None;
                if (!upEnabled && !downEnabled) return;

                try {
                    const int delta = args.GetCurrentPoint(nullptr).Properties().MouseWheelDelta();
                    if (delta != 0) {
                        args.Handled(true);
                        {
                            std::lock_guard<std::mutex> lock(self->m_mutex);
                            self->m_qa.lastXamlWheelTime = std::chrono::steady_clock::now();
                        }
                        self->HandleWheelInput(delta, latestCfg);
                    }
                } catch (...) {
                }
            });

        clickTarget.AddHandler(
            xaml::UIElement::PointerWheelChangedEvent(),
            winrt::box_value(binding->pointerWheelHandler),
            true);

        // カーソルが時計上に入ったことを記録（終了点滅中のクリック対象を時計のみに限定するため）
        binding->pointerEnteredHandler = input::PointerEventHandler(
            [weakSelf](
                const winrt::Windows::Foundation::IInspectable&,
                const input::PointerRoutedEventArgs&) {
                auto self = weakSelf.lock();
                if (!self || self->m_shuttingDown.load()) return;
                self->HandlePointerEntered();
            });

        clickTarget.AddHandler(
            xaml::UIElement::PointerEnteredEvent(),
            winrt::box_value(binding->pointerEnteredHandler),
            true);

        // カーソルが時計から離れたら調整・選択モードをキャンセルして原点へ戻す
        binding->pointerExitedHandler = input::PointerEventHandler(
            [weakSelf](
                const winrt::Windows::Foundation::IInspectable&,
                const input::PointerRoutedEventArgs&) {
                auto self = weakSelf.lock();
                if (!self || self->m_shuttingDown.load()) return;
                self->HandlePointerExited();
            });

        clickTarget.AddHandler(
            xaml::UIElement::PointerExitedEvent(),
            winrt::box_value(binding->pointerExitedHandler),
            true);

        // ダイヤル操作中・残り時間確認中・終了点滅中の左クリックを Win32 レベルで遮断するため
        // この UI スレッド限定の軽量 WH_MOUSE フックを登録する（通常表示時は即素通し）
        {
            std::lock_guard<std::mutex> hookLock(g_mouseHookSlotMutex);
            g_mouseHookController = weak_from_this();
        }
        binding->mouseHook = SetWindowsHookExW(
            WH_MOUSE,
            &ClockVisualController::UiThreadMouseHookProc,
            nullptr,
            GetCurrentThreadId());

        // 通常表示時のダブルクリック既定アクション
        binding->doubleTappedHandler = input::DoubleTappedEventHandler(
            [weakSelf](
                const winrt::Windows::Foundation::IInspectable&,
                const input::DoubleTappedRoutedEventArgs& args) {
                auto self = weakSelf.lock();
                if (!self || self->m_shuttingDown.load()) return;

                UClockConfig latestCfg;
                {
                    std::lock_guard<std::mutex> lock(self->m_mutex);
                    latestCfg = self->m_config;
                }
                self->HandleDoubleTapped(latestCfg);
                (void)args;
            });

        clickTarget.AddHandler(
            xaml::UIElement::DoubleTappedEvent(),
            winrt::box_value(binding->doubleTappedHandler),
            true);

        // 秒単位更新＆タイマー・点滅監視用の DispatcherTimer を開始（通常待機は省電力間隔）
        xaml::DispatcherTimer timer;
        const int initialTickMs = std::clamp(cfg.updateIntervalMs, 100, 1000);
        binding->currentTickIntervalMs = initialTickMs;
        timer.Interval(std::chrono::milliseconds(initialTickMs));
        binding->timerTickToken = timer.Tick(
            [weakSelf, weakBinding](
                const winrt::Windows::Foundation::IInspectable&,
                const winrt::Windows::Foundation::IInspectable&) {
                auto self = weakSelf.lock();
                auto b = weakBinding.lock();
                if (!self || !b || self->m_shuttingDown.load()) {
                    return;
                }
                UClockConfig latestCfg;
                {
                    std::lock_guard<std::mutex> lock(self->m_mutex);
                    latestCfg = self->m_config;
                }
                self->UpdateClockTextOnly(*b, latestCfg);
            });
        timer.Start();
        binding->timer = timer;

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_bindings.push_back(binding);
        }

        Logger::Info(
            L"タスクバー時計へアタッチ完了: TextBlockName=" +
            std::wstring(primary.Name().c_str()) +
            L" (補助ブロック数=" + std::to_wstring(binding->hiddenSecondaryBlocks.size()) +
            L", クリップ緩和親数=" + std::to_wstring(binding->relaxedContainers.size()) + L")");
    } catch (const winrt::hresult_error& e) {
        Logger::Error(L"時計アタッチ中に WinRT 例外: " + std::wstring(e.message().c_str()));
    } catch (...) {
        Logger::Error(L"時計アタッチ中に不明な例外が発生しました。");
    }
}

void ClockVisualController::ApplyStyleAndText(ClockBinding& binding, const UClockConfig& cfg) {
    auto tb = binding.primaryTextBlock.get();
    if (!tb) return;

    if (!cfg.fontFamily.empty()) {
        tb.FontFamily(media::FontFamily(winrt::hstring(cfg.fontFamily)));
    } else if (binding.origFontFamily) {
        tb.FontFamily(binding.origFontFamily);
    }
    if (cfg.fontSize > 0.0) {
        tb.FontSize(cfg.fontSize);
    } else {
        tb.FontSize(binding.origFontSize);
    }
    if (auto badge = binding.timerBadgeBlock.get()) {
        const double badgeSize = (cfg.fontSize > 0.0) ? std::clamp(cfg.fontSize + 1.5, 11.0, 18.0) : 13.0;
        badge.FontSize(badgeSize);
    }
    if (cfg.lineHeight > 0.0) {
        tb.LineStackingStrategy(xaml::LineStackingStrategy::BlockLineHeight);
        tb.LineHeight(cfg.lineHeight);
    } else {
        tb.LineStackingStrategy(binding.origLineStacking);
        tb.LineHeight(binding.origLineHeight);
    }
    tb.FontWeight(ParseFontWeight(cfg.fontWeight));
    tb.TextTrimming(xaml::TextTrimming::None);
    tb.TextWrapping(xaml::TextWrapping::NoWrap);
    tb.TextAlignment(xaml::TextAlignment::Center);
    tb.VerticalAlignment(xaml::VerticalAlignment::Center);
    tb.Margin(xaml::Thickness{ cfg.marginLeft, cfg.marginTop, cfg.marginRight, cfg.marginBottom });

    // 親コンテナのクリップ緩和を設定値に応じて即時適用または原状回復
    if (cfg.relaxParentClip && !binding.parentClipApplied) {
        for (const auto& saved : binding.relaxedContainers) {
            if (auto fe = saved.element.get()) {
                fe.MaxHeight(std::numeric_limits<double>::infinity());
                fe.MinHeight(0.0);
                auto newMargin = saved.margin;
                newMargin.Top = 0.0;
                newMargin.Bottom = 0.0;
                fe.Margin(newMargin);
                fe.VerticalAlignment(xaml::VerticalAlignment::Center);
                if (saved.hasControlPadding) {
                    if (auto ctrl = fe.try_as<controls::Control>()) {
                        auto newPad = saved.padding;
                        newPad.Top = 0.0;
                        newPad.Bottom = 0.0;
                        ctrl.Padding(newPad);
                    }
                }
            }
        }
        binding.parentClipApplied = true;
    } else if (!cfg.relaxParentClip && binding.parentClipApplied) {
        for (auto it = binding.relaxedContainers.rbegin(); it != binding.relaxedContainers.rend(); ++it) {
            if (auto fe = it->element.get()) {
                fe.MaxHeight(it->maxHeight);
                fe.MinHeight(it->minHeight);
                fe.Margin(it->margin);
                fe.VerticalAlignment(it->verticalAlignment);
                if (it->hasControlPadding) {
                    if (auto ctrl = fe.try_as<controls::Control>()) {
                        ctrl.Padding(it->padding);
                    }
                }
            }
        }
        binding.parentClipApplied = false;
    }

    if (auto badge = binding.timerBadgeBlock.get()) {
        const double badgeSize = (cfg.fontSize > 0.0) ? std::clamp(cfg.fontSize + 1.5, 11.0, 18.0) : 13.0;
        badge.FontSize(badgeSize);
        if (auto fg = tb.Foreground()) {
            badge.Foreground(fg);
        }
    }

    // 書式やフォント変更時は通常時計の基準幅をリセットして次の確定フレームで再計測する
    binding.normalClockWidth = 0.0;
    binding.fixedSlotWidth = 0.0;
    binding.wasSteadyNormalClock = false;
    if (auto slotFe = binding.slotWidthContainer.get()) {
        slotFe.MinWidth(binding.origSlotMinWidth);
    }

    UpdateClockTextOnly(binding, cfg);
}

void ClockVisualController::UpdateClockTextOnly(ClockBinding& binding, const UClockConfig& cfg) {
    auto tb = binding.primaryTextBlock.get();
    if (!tb) return;

    const auto now = std::chrono::steady_clock::now();
    bool fireFinishedNotification = false;
    bool fireCaffeineAutoOff = false;
    int finishedMinutesForToast = 0;

    std::wstring displayText;
    std::wstring hintText;
    bool showLeftBadge = false;
    bool showCaffeineDot = false;
    bool showPickedColorDot = false;
    uint32_t pickedDotRgb = 0;
    bool showSnippetOverlay = false;
    bool showPaletteOverlay = false;
    bool showChargeOverlay = false;
    bool suppressNativeTip = false;
    bool isTemporaryMode = false;
    bool useLargeSingleLineFont = false;
    int desiredTickMs = std::clamp(cfg.updateIntervalMs, 100, 1000);
    double targetOpacity = binding.origOpacity;

    // スニペット・パレット・チャージオーバーレイ用のスナップショット値
    int snippetIdx = 0;
    int snippetCount = 1;
    std::wstring snippetIconText = L"\uE823";
    bool snippetFlashing = false;
    int paletteIdx = 0;
    double chargeRatio = 0.0;
    bool chargeBursting = false;
    double chargeBurstProgress = 0.0;
    ChargeKind overlayChargeKind = ChargeKind::Shortcut;
    bool burstCaffeineOn = false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);

        // 0. カフェイン最大時間の満了チェック（自動解除）
        if (m_qa.caffeineEnabled && m_qa.caffeineHasDeadline && now >= m_qa.caffeineEndTime) {
            m_qa.caffeineEnabled = false;
            m_qa.caffeineHasDeadline = false;
            fireCaffeineAutoOff = true;
        }

        // 0.5 チャージバースト演出の時間満了をモードに関わらず必ずチェックし、永続ロックを防止
        if (m_qa.chargeBurstActive) {
            constexpr double kBurstDurationMs = 320.0;
            const double elapsedMs = static_cast<double>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - m_qa.chargeBurstStartTime).count());
            if (elapsedMs >= kBurstDurationMs) {
                m_qa.chargeBurstActive = false;
                if (m_qa.dialMode == DialMode::ChargeAction) {
                    m_qa.dialMode = DialMode::Origin;
                    m_qa.chargeDelta = 0;
                }
            }
        }

        // 1. カウントダウン満了チェック
        if (m_qa.timerRunning && now >= m_qa.timerEndTime) {
            m_qa.timerRunning = false;
            m_qa.dialMode = DialMode::Origin;
            m_qa.dialMinutes = 0;
            m_qa.timerFinishedBlink = true;
            m_qa.blinkStartTime = now;
            m_qa.feedbackText.clear();
            m_qa.feedbackHasColorDot = false;
            if (cfg.enableTimerNotification) {
                fireFinishedNotification = true;
                finishedMinutesForToast = m_qa.timerTotalMinutes;
            }
        }

        // 2. 終了フェード点滅（CSS の ease-in-out のように 5 回ゆっくり滑らかに呼吸点滅）
        if (m_qa.timerFinishedBlink) {
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - m_qa.blinkStartTime).count();
            constexpr double kCycleMs = 1200.0;
            constexpr int kBlinkCount = 5;
            constexpr double kPi = 3.14159265358979323846;

            if (elapsedMs >= static_cast<long long>(kCycleMs * kBlinkCount)) {
                m_qa.timerFinishedBlink = false;
            } else {
                const double phase = std::fmod(static_cast<double>(elapsedMs), kCycleMs) / kCycleMs;
                const double wave = 0.5 + 0.5 * std::cos(phase * 2.0 * kPi);
                targetOpacity = 0.12 + 0.88 * wave;
                displayText = L"タイマー終了";
                isTemporaryMode = true;
                desiredTickMs = std::min(desiredTickMs, 33);
            }
        }

        // 3. フィードバック一時表示（コピー完了・停止完了・スポイト取得色）
        if (displayText.empty() && !m_qa.feedbackText.empty()) {
            if (now < m_qa.feedbackUntil) {
                displayText = m_qa.feedbackText;
                isTemporaryMode = true;
                desiredTickMs = std::min(desiredTickMs, 250);
                if (m_qa.feedbackHasColorDot) {
                    showPickedColorDot = true;
                    pickedDotRgb = m_qa.feedbackColorRgb;
                }
            } else {
                m_qa.feedbackText.clear();
                m_qa.feedbackHasColorDot = false;
            }
        }

        // 4. スクロールダイヤル表示（タイマー / 定型テキスト / 共通チャージ / 画面スポイト）
        if (displayText.empty()) {
            if (m_qa.dialMode == DialMode::SelectTimer) {
                displayText = std::to_wstring(m_qa.dialMinutes) + L"分";
                hintText = L"クリックでタイマー開始";
                showLeftBadge = true;
                isTemporaryMode = true;
                useLargeSingleLineFont = true;
                desiredTickMs = std::min(desiredTickMs, 250);
            } else if (m_qa.dialMode == DialMode::InspectRemaining && m_qa.timerRunning) {
                const auto remainSec = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::seconds>(m_qa.timerEndTime - now).count());
                displayText = FormatRemainingMmSs(remainSec + 1);
                hintText = L"ダブルクリックでタイマーを停止";
                showLeftBadge = true;
                isTemporaryMode = true;
                useLargeSingleLineFont = true;
                desiredTickMs = std::min(desiredTickMs, 250);
            } else if (m_qa.dialMode == DialMode::SelectSnippet) {
                showSnippetOverlay = true;
                isTemporaryMode = true;
                desiredTickMs = std::min(desiredTickMs, 250);

                snippetCount = std::clamp(
                    static_cast<int>(cfg.snippetSlots.size()),
                    kMinSnippetSlots,
                    kMaxSnippetSlots);
                if (m_qa.snippetIndex >= snippetCount) {
                    m_qa.snippetIndex = snippetCount - 1;
                }
                if (m_qa.snippetIndex < 0) {
                    m_qa.snippetIndex = 0;
                }
                snippetIdx = m_qa.snippetIndex;

                std::wstring rawSlotText;
                if (!cfg.snippetSlots.empty()) {
                    const auto& slot = cfg.snippetSlots[static_cast<size_t>(snippetIdx)];
                    snippetIconText = slot.icon.empty() ? L"\uE8C8" : slot.icon;
                    rawSlotText = slot.text;
                }

                if (now < m_qa.snippetFlashUntil) {
                    snippetFlashing = true;
                    desiredTickMs = std::min(desiredTickMs, 33);
                }
                if (now < m_qa.snippetCopiedHintUntil) {
                    hintText = L"コピー完了";
                } else {
                    const std::wstring effective = rawSlotText.empty() ? cfg.pattern : rawSlotText;
                    hintText = ClockFormatter::FormatSnippetNow(effective, cfg.locale);
                    if (hintText.empty()) {
                        hintText = L"（空のパターン）";
                    }
                }
            } else if (m_qa.dialMode == DialMode::ChargeAction) {
                // チャージ操作中はアイコン自体で表現するためフローティングツールチップは出さない
                showChargeOverlay = true;
                isTemporaryMode = true;
                overlayChargeKind = m_qa.chargeBurstActive ? m_qa.burstChargeKind : m_qa.activeChargeKind;
                burstCaffeineOn = m_qa.burstCaffeineTurnedOn;

                const int threshold = std::clamp(cfg.chargeThreshold, 60, 2400);
                chargeRatio = std::clamp(
                    static_cast<double>(m_qa.chargeDelta) / static_cast<double>(threshold),
                    0.0,
                    1.0);

                if (m_qa.chargeBurstActive) {
                    constexpr double kBurstDurationMs = 320.0;
                    const double elapsedMs = static_cast<double>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            now - m_qa.chargeBurstStartTime).count());
                    if (elapsedMs < kBurstDurationMs) {
                        chargeBursting = true;
                        chargeBurstProgress = std::clamp(elapsedMs / kBurstDurationMs, 0.0, 1.0);
                        desiredTickMs = std::min(desiredTickMs, 16); // 約 60fps で滑らかバースト演出
                    } else {
                        // 場外バースト完了 -> 通常時計へ戻す（誤爆防止ロックは PointerExited まで継続）
                        m_qa.chargeBurstActive = false;
                        showChargeOverlay = false;
                        isTemporaryMode = false;
                        m_qa.dialMode = DialMode::Origin;
                        m_qa.chargeDelta = 0;
                        showLeftBadge = m_qa.timerRunning;
                        showCaffeineDot = m_qa.caffeineEnabled;
                    }
                } else if (m_qa.chargeLockedUntilExit) {
                    showChargeOverlay = false;
                    isTemporaryMode = false;
                    m_qa.dialMode = DialMode::Origin;
                    m_qa.chargeDelta = 0;
                    showLeftBadge = m_qa.timerRunning;
                    showCaffeineDot = m_qa.caffeineEnabled;
                } else {
                    desiredTickMs = std::min(desiredTickMs, 16); // チャージ中も 60fps で滑らか補間
                }
            } else if (m_qa.dialMode == DialMode::SelectEyedropper) {
                showPaletteOverlay = true;
                isTemporaryMode = true;
                paletteIdx = std::clamp(m_qa.paletteIndex, 0, kColorPaletteSlots - 1);
                // スポイトオーバーレイ稼働中はローダー側のカーソル追従ライブプレビューを使用するため二重表示を防ぐ
                hintText.clear();
            } else {
                // 通常時計表示（タイマー稼働中は⏱、カフェイン有効中はオレンジドットを左スペースへ配置）
                showLeftBadge = m_qa.timerRunning;
                showCaffeineDot = m_qa.caffeineEnabled;
                if (m_qa.timerRunning) {
                    desiredTickMs = std::min(desiredTickMs, 250);
                }

                // カフェイン有効中に通常時計へホバーした場合はスリープ抑止ステータス付きヒントを表示
                if (m_qa.caffeineEnabled && m_qa.pointerOverClock && m_qa.hoverStartTime.time_since_epoch().count() > 0) {
                    desiredTickMs = std::min(desiredTickMs, 250);
                    const auto hoverMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now - m_qa.hoverStartTime).count();
                    if (hoverMs >= 380) {
                        suppressNativeTip = true;
                        std::wstring status = L"スリープ抑止中（カフェイン有効";
                        if (m_qa.caffeineHasDeadline) {
                            const int remainSec = static_cast<int>(
                                std::chrono::duration_cast<std::chrono::seconds>(m_qa.caffeineEndTime - now).count());
                            status += L"・残り " + FormatCaffeineRemaining(remainSec);
                        }
                        status += L"）";
                        hintText = ClockFormatter::FormatNow(L"yyyy年m月d日 (ddd)", cfg.locale) + L"\n" + status;
                    }
                }
            }
        }
    }

    if (fireCaffeineAutoOff) {
        SendCaffeineStateToLoader(false);
        Logger::Info(L"カフェイン最大時間到達により自動解除しました。");
    }
    if (fireFinishedNotification) {
        NotifyLoaderWithSharedState(finishedMinutesForToast, 0, ipc::kTimerFinishedEventName);
    }

    // ダイヤル操作中・一時表示中・カフェインホバー中は Windows 標準の日付ツールチップを即座に抑止・クローズ
    SetNativeToolTipsSuppressed(binding, isTemporaryMode || suppressNativeTip);

    // ローダー側の Win32 モダンヒントウィンドウを更新
    SyncHintTooltip(hintText);

    // 状態に応じてタイマー間隔を自動調整（チャージ/バースト時は 60fps=16ms、点滅時は 30fps=33ms、通常時は省電力）
    if (binding.timer && binding.currentTickIntervalMs != desiredTickMs) {
        binding.currentTickIntervalMs = desiredTickMs;
        binding.timer.Interval(std::chrono::milliseconds(desiredTickMs));
    }

    if (displayText.empty()) {
        displayText = ClockFormatter::FormatNow(cfg.pattern, cfg.locale);
    }

    // 1行タイマー表示中はフォントをひと回り大きく、2行通常表示へ戻ったら設定値へ復元
    if (binding.largeTimerFontActive != useLargeSingleLineFont) {
        binding.largeTimerFontActive = useLargeSingleLineFont;
        const double baseSize = (cfg.fontSize > 0.0) ? cfg.fontSize : binding.origFontSize;
        if (useLargeSingleLineFont) {
            tb.FontSize(baseSize + 2.5);
            tb.LineStackingStrategy(xaml::LineStackingStrategy::MaxHeight);
            tb.LineHeight(0.0);
        } else {
            tb.FontSize(baseSize);
            if (cfg.lineHeight > 0.0) {
                tb.LineStackingStrategy(xaml::LineStackingStrategy::BlockLineHeight);
                tb.LineHeight(cfg.lineHeight);
            } else {
                tb.LineStackingStrategy(binding.origLineStacking);
                tb.LineHeight(binding.origLineHeight);
            }
        }
    }

    // オーバーレイ表示（スニペット2段 / 絵の具パレット2段 / チャージ拡大）とメインテキストの可視状態を切り替え
    const bool showTwoRowOverlay = (showSnippetOverlay || showPaletteOverlay);
    const bool useOverlay = (showTwoRowOverlay || showChargeOverlay);
    const auto primaryVis = useOverlay ? xaml::Visibility::Collapsed : xaml::Visibility::Visible;
    if (tb.Visibility() != primaryVis) {
        tb.Visibility(primaryVis);
    }

    // タスクバー基準高さは通常時計表示中のみ 5 秒間隔でキャッシュ更新し、毎 Tick の Win32 呼び出しを削減する
    if (!useOverlay && !isTemporaryMode) {
        const auto sinceHeightCheck = std::chrono::duration_cast<std::chrono::seconds>(
            now - binding.lastTaskbarHeightCheck).count();
        if (binding.lastTaskbarHeightCheck.time_since_epoch().count() == 0 || sinceHeightCheck >= 5) {
            binding.normalTaskbarHeight = MeasureTaskbarHeightDips();
            binding.lastTaskbarHeightCheck = now;
        }
    }
    const double slotAvailHeight = std::clamp(binding.normalTaskbarHeight, 24.0, 72.0);

    // 1. 2 段パネル（定型テキスト または カラーパレット 5 色）
    if (auto snippetGrid = binding.snippetPanel.get()) {
        const auto sVis = showTwoRowOverlay ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
        if (snippetGrid.Visibility() != sVis) {
            snippetGrid.Visibility(sVis);
        }
        if (showTwoRowOverlay) {
            const double panelH = std::clamp(slotAvailHeight * 0.94, 26.0, 44.0);
            snippetGrid.Height(panelH);
            media::SolidColorBrush accentBrush(GetEffectiveAccentColor(cfg));
            media::SolidColorBrush whiteBrush(winrt::Windows::UI::Colors::White());
            media::SolidColorBrush transparentBrush(winrt::Windows::UI::Colors::Transparent());

            if (showPaletteOverlay) {
                // 絵の具パレットモード: 登録色があれば上段に大きな色玉、未登録ならスポイトアイコン \uEF3C
                uint32_t selRgb = 0;
                const bool hasSelColor = TryParseHexColorRgb(
                    cfg.colorPalette[static_cast<size_t>(paletteIdx)], selRgb);

                if (auto orb = binding.paletteColorOrb.get()) {
                    orb.Visibility(hasSelColor ? xaml::Visibility::Visible : xaml::Visibility::Collapsed);
                    if (hasSelColor) {
                        const double orbSz = std::clamp(panelH * 0.44, 11.0, 17.0);
                        orb.Width(orbSz);
                        orb.Height(orbSz);
                        orb.Fill(media::SolidColorBrush(Rgb24ToWinRtColor(selRgb)));
                        orb.Stroke(whiteBrush);
                        orb.StrokeThickness(1.3);
                    }
                }
                if (auto iconTb = binding.snippetIconBlock.get()) {
                    iconTb.Visibility(hasSelColor ? xaml::Visibility::Collapsed : xaml::Visibility::Visible);
                    if (!hasSelColor) {
                        iconTb.IsColorFontEnabled(false);
                        iconTb.FontFamily(media::FontFamily(L"Segoe Fluent Icons"));
                        iconTb.FontSize(std::clamp(panelH * 0.46, 11.0, 20.0));
                        iconTb.Text(L"\uEF3C"); // Eyedropper
                        if (auto fg = tb.Foreground()) {
                            iconTb.Foreground(fg);
                        }
                        iconTb.Opacity(1.0);
                    }
                }

                // 下段: パレット 5 色それぞれの実際の色を丸ドットで並べる
                const double dotSize = std::clamp(panelH * 0.18, 5.0, 6.5);
                for (int di = 0; di < kColorPaletteSlots; ++di) {
                    if (auto dot = binding.snippetDots[static_cast<size_t>(di)].get()) {
                        dot.Visibility(xaml::Visibility::Visible);
                        const bool isSelected = (di == paletteIdx);
                        const double curDotSz = isSelected ? (dotSize + 1.4) : dotSize;
                        dot.Width(curDotSz);
                        dot.Height(curDotSz);

                        uint32_t slotRgb = 0;
                        const bool slotHasCol = TryParseHexColorRgb(
                            cfg.colorPalette[static_cast<size_t>(di)], slotRgb);
                        if (slotHasCol) {
                            dot.Fill(media::SolidColorBrush(Rgb24ToWinRtColor(slotRgb)));
                            dot.Stroke(whiteBrush);
                            dot.StrokeThickness(isSelected ? 1.5 : 0.8);
                            dot.Opacity(isSelected ? 1.0 : 0.85);
                        } else {
                            dot.Fill(transparentBrush);
                            dot.Stroke(whiteBrush);
                            dot.StrokeThickness(isSelected ? 1.4 : 0.9);
                            dot.Opacity(isSelected ? 1.0 : 0.50);
                        }
                    }
                }
            } else {
                // 定型テキストスロットモード
                if (auto orb = binding.paletteColorOrb.get()) {
                    orb.Visibility(xaml::Visibility::Collapsed);
                }
                if (auto iconTb = binding.snippetIconBlock.get()) {
                    iconTb.Visibility(xaml::Visibility::Visible);
                    const bool isFluentGlyph = IsFluentIconGlyphString(snippetIconText);
                    iconTb.IsColorFontEnabled(false);
                    if (isFluentGlyph) {
                        iconTb.FontFamily(media::FontFamily(L"Segoe Fluent Icons"));
                    } else {
                        iconTb.FontFamily(tb.FontFamily());
                    }
                    const double iconFontSz = std::clamp(
                        panelH * (isFluentGlyph ? 0.46 : 0.40),
                        11.0,
                        20.0);
                    if (std::abs(iconTb.FontSize() - iconFontSz) > 0.25) {
                        iconTb.FontSize(iconFontSz);
                    }
                    if (std::wstring_view(iconTb.Text()) != snippetIconText) {
                        iconTb.Text(winrt::hstring(snippetIconText));
                    }
                    if (snippetFlashing) {
                        iconTb.Foreground(accentBrush);
                        iconTb.Opacity(0.55);
                    } else {
                        if (auto fg = tb.Foreground()) {
                            iconTb.Foreground(fg);
                        }
                        iconTb.Opacity(1.0);
                    }
                }

                const double dotSize = std::clamp(panelH * 0.18, 5.0, 6.5);
                for (int di = 0; di < kMaxSnippetSlots; ++di) {
                    if (auto dot = binding.snippetDots[static_cast<size_t>(di)].get()) {
                        const bool visible = (di < snippetCount);
                        const auto dVis = visible ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
                        if (dot.Visibility() != dVis) {
                            dot.Visibility(dVis);
                        }
                        if (!visible) continue;

                        const bool isSelected = (di == snippetIdx);
                        const double curDotSz = (isSelected && snippetFlashing) ? (dotSize + 1.5) : dotSize;
                        dot.Width(curDotSz);
                        dot.Height(curDotSz);

                        if (isSelected) {
                            dot.Fill(accentBrush);
                            dot.Stroke(whiteBrush);
                            dot.StrokeThickness(1.2);
                            dot.Opacity(1.0);
                        } else {
                            dot.Fill(transparentBrush);
                            dot.Stroke(whiteBrush);
                            dot.StrokeThickness(1.0);
                            dot.Opacity(0.68);
                        }
                    }
                }
            }
        }
    }

    // 2. 共通チャージ（ショートカット \uE945 / カフェイン \uEC32）モノクロアイコン
    if (auto chargeTb = binding.chargeIconBlock.get()) {
        const auto cVis = showChargeOverlay ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
        if (chargeTb.Visibility() != cVis) {
            chargeTb.Visibility(cVis);
        }
        if (showChargeOverlay) {
            const double maxIconSize = std::clamp(slotAvailHeight * 0.86, 20.0, 40.0);
            if (std::abs(chargeTb.FontSize() - maxIconSize) > 0.5) {
                chargeTb.FontSize(maxIconSize);
            }

            const wchar_t* chargeGlyph = (overlayChargeKind == ChargeKind::Caffeine)
                ? L"\uEC32"  // Cafe (モノクロ線画コーヒーカップ)
                : L"\uE945"; // LightningBolt (コンテキストメニューのショートカットアイコンと統一)
            if (std::wstring_view(chargeTb.Text()) != chargeGlyph) {
                chargeTb.Text(chargeGlyph);
            }

            constexpr double kMinScale = 0.38;
            if (!binding.chargeOverlayWasVisible) {
                binding.chargeOverlayWasVisible = true;
                binding.displayedChargeScale = kMinScale;
                binding.hasCachedBurstAccent = false;
            }

            double finalScale = binding.displayedChargeScale;
            if (chargeBursting) {
                const double t = chargeBurstProgress;
                const double easeOut = 1.0 - std::pow(1.0 - t, 3.0);
                finalScale = 1.0 + 2.2 * easeOut;
                const double burstOpacity = (t < 0.18) ? 1.0 : std::max(0.0, 1.0 - (t - 0.18) / 0.82);

                if (!binding.hasCachedBurstAccent) {
                    binding.cachedBurstAccent = GetEffectiveAccentColor(cfg);
                    binding.hasCachedBurstAccent = true;
                }
                winrt::Windows::UI::Color burstCol = binding.cachedBurstAccent;
                if (overlayChargeKind == ChargeKind::Caffeine) {
                    burstCol = burstCaffeineOn
                        ? winrt::Windows::UI::Color{ 255, 255, 140, 0 }
                        : winrt::Windows::UI::Color{ 255, 175, 175, 175 };
                }
                chargeTb.Foreground(media::SolidColorBrush(burstCol));
                chargeTb.Opacity(burstOpacity);
            } else {
                const double targetScale = kMinScale + (1.0 - kMinScale) * chargeRatio;
                const double diff = targetScale - binding.displayedChargeScale;
                if (std::abs(diff) < 0.004) {
                    binding.displayedChargeScale = targetScale;
                } else {
                    binding.displayedChargeScale += diff * 0.28;
                }
                finalScale = binding.displayedChargeScale;
                if (auto fg = tb.Foreground()) {
                    chargeTb.Foreground(fg);
                }
                const double norm = std::clamp((finalScale - kMinScale) / (1.0 - kMinScale), 0.0, 1.0);
                chargeTb.Opacity(0.55 + 0.45 * norm);
            }

            if (binding.chargeIconScaleTransform) {
                binding.chargeIconScaleTransform.ScaleX(finalScale);
                binding.chargeIconScaleTransform.ScaleY(finalScale);
            }
        } else {
            binding.chargeOverlayWasVisible = false;
            binding.displayedChargeScale = 0.38;
        }
    }

    // 左側既存スペース内のバッジ表示（ポモドーロ⏱ / カフェインオレンジドット / スポイト色ドット）
    const bool anyLeftBadge = !useOverlay && (showLeftBadge || showCaffeineDot || showPickedColorDot);
    if (auto leftHost = binding.leftBadgeHost.get()) {
        const auto hVis = anyLeftBadge ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
        if (leftHost.Visibility() != hVis) {
            leftHost.Visibility(hVis);
        }
    }
    if (auto badge = binding.timerBadgeBlock.get()) {
        const auto targetVis = (showLeftBadge && !useOverlay && !showPickedColorDot)
            ? xaml::Visibility::Visible
            : xaml::Visibility::Collapsed;
        if (badge.Visibility() != targetVis) {
            badge.Visibility(targetVis);
        }
        if (std::abs(badge.Opacity() - targetOpacity) > 0.005) {
            badge.Opacity(targetOpacity);
        }
    }
    if (auto cafDot = binding.caffeineDot.get()) {
        const bool vis = (showCaffeineDot && !useOverlay && !showPickedColorDot);
        const auto cVis = vis ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
        if (cafDot.Visibility() != cVis) {
            cafDot.Visibility(cVis);
        }
        if (vis) {
            if (showLeftBadge) {
                // ポモドーロ稼働中と重なった場合は、既存スペース内で⏱アイコンの右上隅に小さく添える
                cafDot.Width(4.5);
                cafDot.Height(4.5);
                cafDot.HorizontalAlignment(xaml::HorizontalAlignment::Right);
                cafDot.VerticalAlignment(xaml::VerticalAlignment::Top);
                cafDot.Margin(xaml::Thickness{ 0.0, -1.0, -2.0, 0.0 });
            } else {
                // カフェイン単独時は左側の上下中央に直径 5.5px のオレンジドットを配置
                cafDot.Width(5.5);
                cafDot.Height(5.5);
                cafDot.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                cafDot.VerticalAlignment(xaml::VerticalAlignment::Center);
                cafDot.Margin(xaml::Thickness{ 0.0, 0.0, 0.0, 0.0 });
            }
        }
    }
    if (auto eyeDot = binding.pickedColorDot.get()) {
        const bool vis = (showPickedColorDot && !useOverlay);
        const auto eVis = vis ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
        if (eyeDot.Visibility() != eVis) {
            eyeDot.Visibility(eVis);
        }
        if (vis) {
            const uint8_t r = static_cast<uint8_t>((pickedDotRgb >> 16) & 0xFF);
            const uint8_t g = static_cast<uint8_t>((pickedDotRgb >> 8) & 0xFF);
            const uint8_t b = static_cast<uint8_t>(pickedDotRgb & 0xFF);
            eyeDot.Fill(media::SolidColorBrush(winrt::Windows::UI::Color{ 255, r, g, b }));
        }
    }

    if (useOverlay) {
        binding.wasSteadyNormalClock = false;
        if (auto slotFe = binding.slotWidthContainer.get()) {
            if (binding.fixedSlotWidth > 20.0 && std::abs(slotFe.MinWidth() - binding.fixedSlotWidth) > 0.5) {
                slotFe.MinWidth(binding.fixedSlotWidth);
            }
        }
        return;
    }

    // 余裕を持った固定幅（下限 68px、時計幅 + アイコン幅 + 左右マージン）を親スロットに設定し、
    // 中の StackPanel を中央配置することで通常・タイマー稼働中・ダイヤル・コピーのすべてで横揺れを抑える
    const bool textAlreadyMatches = (std::wstring_view(tb.Text()) == displayText);
    const bool isSteadyNormalNow = (!isTemporaryMode && !binding.largeTimerFontActive);

    if (auto slotFe = binding.slotWidthContainer.get()) {
        // テキスト自体は常に自然幅のまま保ち、中央配置された StackPanel の幅として正確計測できるようにする
        if (tb.MinWidth() != binding.origMinWidth) {
            tb.MinWidth(binding.origMinWidth);
        }
        if (isSteadyNormalNow) {
            if (binding.wasSteadyNormalClock && textAlreadyMatches) {
                const double currentW = tb.ActualWidth();
                if (currentW > 20.0) {
                    binding.normalClockWidth = currentW;
                    const double badgeSize = (cfg.fontSize > 0.0) ? std::clamp(cfg.fontSize + 1.5, 11.0, 18.0) : 13.0;
                    const double badgeReserveWidth = badgeSize + 5.0; // ストップウォッチアイコン実幅 + 右マージン 5px
                    const double userSideMargin = std::max(0.0, cfg.marginLeft) + std::max(0.0, cfg.marginRight);
                    const double slotPaddingH = GetHorizontalPadding(slotFe);
                    double hostMarginH = 0.0;
                    if (auto hostPanel = binding.hostStackPanel.get()) {
                        const auto hm = hostPanel.Margin();
                        hostMarginH = std::max(0.0, hm.Left) + std::max(0.0, hm.Right);
                    }
                    constexpr double kSidePaddingWidth = 4.0;   // 数字幅の微小揺れ吸収＋左右ゆとり
                    constexpr double kMinSlotWidthFloor = 68.0; // 短い書式でも 5 ドット／タイマーが崩れない下限幅
                    const double targetSlotW = std::max(
                        kMinSlotWidthFloor + slotPaddingH + hostMarginH,
                        binding.normalClockWidth + badgeReserveWidth + userSideMargin + slotPaddingH + hostMarginH + kSidePaddingWidth);
                    if (std::abs(binding.fixedSlotWidth - targetSlotW) > 0.5) {
                        binding.fixedSlotWidth = targetSlotW;
                        slotFe.MinWidth(targetSlotW);
                    }
                }
            }
            binding.wasSteadyNormalClock = textAlreadyMatches;
        } else {
            binding.wasSteadyNormalClock = false;
            if (binding.fixedSlotWidth > 20.0 && std::abs(slotFe.MinWidth() - binding.fixedSlotWidth) > 0.5) {
                slotFe.MinWidth(binding.fixedSlotWidth);
            }
        }
    } else {
        // 親スロットが取得できなかった環境向けのフォールバック（TextBlock 自体の MinWidth で維持）
        if (isSteadyNormalNow && !showLeftBadge) {
            if (tb.MinWidth() != binding.origMinWidth) {
                tb.MinWidth(binding.origMinWidth);
            }
            if (binding.wasSteadyNormalClock && textAlreadyMatches) {
                const double currentW = tb.ActualWidth();
                if (currentW > 20.0) {
                    binding.normalClockWidth = currentW;
                    const double badgeSize = (cfg.fontSize > 0.0) ? std::clamp(cfg.fontSize + 1.5, 11.0, 18.0) : 13.0;
                    binding.fixedSlotWidth = std::max(68.0, currentW + badgeSize + 9.0);
                }
            }
            binding.wasSteadyNormalClock = textAlreadyMatches;
        } else {
            binding.wasSteadyNormalClock = false;
            if (isTemporaryMode && binding.fixedSlotWidth > 20.0) {
                const double badgeReserve = showLeftBadge ? 18.0 : 0.0;
                const double targetMinW = std::max(0.0, binding.fixedSlotWidth - badgeReserve);
                if (std::abs(tb.MinWidth() - targetMinW) > 0.5) {
                    tb.MinWidth(targetMinW);
                }
            }
        }
    }

    // 透明度（フェード点滅）を反映
    if (std::abs(tb.Opacity() - targetOpacity) > 0.005) {
        tb.Opacity(targetOpacity);
    }

    if (textAlreadyMatches) {
        return;
    }

    binding.isApplyingText = true;
    tb.Text(winrt::hstring(displayText));
    binding.isApplyingText = false;
}

void ClockVisualController::SetNativeToolTipsSuppressed(ClockBinding& binding, bool suppress) {
    try {
        if (suppress) {
            if (!binding.nativeToolTipsSuppressed) {
                std::unordered_set<void*> visited;
                auto inspectAndSuppress = [&](const xaml::DependencyObject& startObj) {
                    xaml::DependencyObject cur = startObj;
                    for (int depth = 0; depth < 14 && cur; ++depth) {
                        if (IsStopParentBoundary(cur)) {
                            break;
                        }
                        void* key = winrt::get_abi(cur);
                        if (visited.insert(key).second) {
                            auto tip = controls::ToolTipService::GetToolTip(cur);
                            if (tip) {
                                if (auto tt = tip.try_as<controls::ToolTip>()) {
                                    tt.IsOpen(false);
                                }
                                ClockBinding::SuppressedNativeToolTip saved;
                                saved.element = cur;
                                saved.originalToolTip = tip;
                                binding.suppressedNativeToolTips.push_back(std::move(saved));
                                controls::ToolTipService::SetToolTip(cur, nullptr);
                            }
                        }
                        cur = media::VisualTreeHelper::GetParent(cur);
                    }
                };

                if (auto primary = binding.primaryTextBlock.get()) {
                    inspectAndSuppress(primary);
                }
                if (auto target = binding.eventTarget.get()) {
                    inspectAndSuppress(target);
                }
                binding.nativeToolTipsSuppressed = true;
            }

            // すでに開いていた標準 ToolTip ポップアップがあれば即座に閉じる
            if (auto primary = binding.primaryTextBlock.get()) {
                if (auto xamlRoot = primary.XamlRoot()) {
                    auto popups = media::VisualTreeHelper::GetOpenPopupsForXamlRoot(xamlRoot);
                    for (const auto& popup : popups) {
                        if (auto child = popup.Child()) {
                            if (auto tt = child.try_as<controls::ToolTip>()) {
                                tt.IsOpen(false);
                                popup.IsOpen(false);
                            }
                        }
                    }
                }
            }
        } else if (binding.nativeToolTipsSuppressed) {
            for (const auto& saved : binding.suppressedNativeToolTips) {
                if (auto el = saved.element.get()) {
                    if (saved.originalToolTip) {
                        controls::ToolTipService::SetToolTip(el, saved.originalToolTip);
                    }
                }
            }
            binding.suppressedNativeToolTips.clear();
            binding.nativeToolTipsSuppressed = false;
        }
    } catch (...) {
    }
}

void ClockVisualController::SyncHintTooltip(const std::wstring& hintText) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_qa.lastSentHintText != hintText) {
            m_qa.lastSentHintText = hintText;
            changed = true;
        }
    }
    if (changed) {
        SendHintToLoader(hintText);
    }
}

void ClockVisualController::RefreshAllBindingsOnUiThread() {
    UClockConfig cfg;
    std::vector<std::shared_ptr<ClockBinding>> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cfg = m_config;
        snapshot = m_bindings;
    }

    auto weakSelf = weak_from_this();
    for (const auto& binding : snapshot) {
        if (!binding || !binding->dispatcher) continue;
        if (binding->dispatcher.HasThreadAccess()) {
            UpdateClockTextOnly(*binding, cfg);
        } else {
            binding->dispatcher.RunAsync(coreui::CoreDispatcherPriority::Normal, [weakSelf, binding, cfg]() {
                if (auto self = weakSelf.lock()) {
                    if (!self->m_shuttingDown.load()) {
                        self->UpdateClockTextOnly(*binding, cfg);
                    }
                }
            });
        }
    }
}

void ClockVisualController::PerformCopySnippet(const UClockConfig& cfg, int slotIndex, bool showClockFeedback) {
    std::wstring rawText;
    if (!cfg.snippetSlots.empty()) {
        const int clamped = std::clamp(slotIndex, 0, static_cast<int>(cfg.snippetSlots.size()) - 1);
        rawText = cfg.snippetSlots[static_cast<size_t>(clamped)].text;
    }
    if (rawText.empty()) {
        rawText = cfg.pattern;
    }

    const std::wstring expanded = ClockFormatter::FormatSnippetNow(rawText, cfg.locale);
    ContextMenuHandler::CopyTextToClipboard(expanded);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto now = std::chrono::steady_clock::now();
        if (showClockFeedback) {
            m_qa.dialMode = DialMode::Origin;
            m_qa.dialMinutes = 0;
            m_qa.feedbackText = L"コピー完了";
            m_qa.feedbackHasColorDot = false;
            m_qa.feedbackUntil = now + std::chrono::milliseconds(1300);
        } else {
            m_qa.snippetFlashUntil = now + std::chrono::milliseconds(420);
            m_qa.snippetCopiedHintUntil = now + std::chrono::milliseconds(1000);
        }
    }
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::StartPomodoroTimer(int minutes) {
    minutes = std::clamp(minutes, 1, 180);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.timerRunning = true;
        m_qa.timerTotalMinutes = minutes;
        m_qa.timerEndTime = std::chrono::steady_clock::now() + std::chrono::minutes(minutes);
        m_qa.timerFinishedBlink = false;
        m_qa.dialMode = DialMode::Origin;
        m_qa.dialMinutes = 0;
        m_qa.feedbackText.clear();
        m_qa.lastInspectClickTick = 0;
    }
    Logger::Info(L"タイマー開始: " + std::to_wstring(minutes) + L"分");
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::CancelPomodoroTimer(bool showFeedback) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.timerRunning = false;
        m_qa.timerTotalMinutes = 0;
        m_qa.timerFinishedBlink = false;
        m_qa.dialMode = DialMode::Origin;
        m_qa.dialMinutes = 0;
        m_qa.lastInspectClickTick = 0;
        if (showFeedback) {
            m_qa.feedbackText = L"タイマー停止";
            m_qa.feedbackHasColorDot = false;
            m_qa.feedbackUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(1300);
        } else {
            m_qa.feedbackText.clear();
            m_qa.feedbackHasColorDot = false;
        }
    }
    Logger::Info(L"タイマーを停止しました。");
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::SetCaffeineEnabled(bool enabled) {
    SetCaffeineEnabledWithDuration(enabled, -1);
}

void ClockVisualController::SetCaffeineEnabledWithDuration(bool enabled, int overrideMaxMinutes) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.caffeineEnabled = enabled;
        const int maxMins = (overrideMaxMinutes >= 0) ? overrideMaxMinutes : m_config.caffeineMaxMinutes;
        if (enabled && maxMins > 0) {
            m_qa.caffeineHasDeadline = true;
            m_qa.caffeineEndTime = std::chrono::steady_clock::now() +
                std::chrono::minutes(maxMins);
        } else {
            m_qa.caffeineHasDeadline = false;
        }
    }
    SendCaffeineStateToLoader(enabled);
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::CopyPaletteColor(int slotIndex) {
    std::wstring hexText;
    uint32_t rgb24 = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const int clamped = std::clamp(slotIndex, 0, kColorPaletteSlots - 1);
        hexText = m_config.colorPalette[static_cast<size_t>(clamped)];
    }
    if (hexText.empty() || !TryParseHexColorRgb(hexText, rgb24)) {
        return;
    }
    ContextMenuHandler::CopyTextToClipboard(hexText);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.dialMode = DialMode::Origin;
        m_qa.feedbackText = hexText;
        m_qa.feedbackHasColorDot = true;
        m_qa.feedbackColorRgb = rgb24;
        m_qa.feedbackUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(1600);
    }
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::RequestStartEyedropper(int slotIndex, bool hasClockException, int wheelEnterDir) {
    UClockConfig cfg;
    double slotW = 100.0;
    const int targetSlot = std::clamp(slotIndex, 0, kColorPaletteSlots - 1);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cfg = m_config;
        m_qa.dialMode = DialMode::SelectEyedropper;
        m_qa.paletteIndex = targetSlot;
        m_qa.eyedropperOverlayActive = true;
        m_qa.wheelDeltaAccum = 0;
        if (!m_bindings.empty() && m_bindings.front() && m_bindings.front()->fixedSlotWidth > 20.0) {
            slotW = m_bindings.front()->fixedSlotWidth;
        }
    }

    // 時計クリック例外判定用の物理スクリーン矩形を算出
    RECT clockRc{};
    const bool validClockRc = hasClockException && EstimateClockScreenRectAtCursor(slotW, clockRc);

    SyncHintTooltip(L"");
    RefreshAllBindingsOnUiThread();
    SendStartEyedropperToLoader(
        targetSlot,
        cfg.eyedropperAutoCopy,
        cfg.eyedropperLoop,
        wheelEnterDir,
        validClockRc,
        clockRc,
        cfg.colorPalette);
}

void ClockVisualController::NotifyEyedropperSlotChanged(int slotIndex) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_qa.eyedropperOverlayActive) {
            return;
        }
        m_qa.dialMode = DialMode::SelectEyedropper;
        m_qa.paletteIndex = std::clamp(slotIndex, 0, kColorPaletteSlots - 1);
    }
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::NotifyEyedropperResult(int resultMode, int slotIndex, uint32_t rgb24, const std::wstring& hexText) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.eyedropperOverlayActive = false;
        m_qa.dialMode = DialMode::Origin;
        m_qa.wheelDeltaAccum = 0;
        if (resultMode == 0 && m_qa.dialDirection != 0) {
            // パレット1から逆戻しキャンセルした余韻で反対方向アクションへ突き抜けるのを防止
            m_qa.originStopBlockedDir = -m_qa.dialDirection;
            m_qa.originStopUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
        }
        if (resultMode != 0 && !hexText.empty()) {
            if (resultMode == 1) {
                const int idx = std::clamp(slotIndex, 0, kColorPaletteSlots - 1);
                m_config.colorPalette[static_cast<size_t>(idx)] = hexText;
            }
            m_qa.feedbackText = hexText;
            m_qa.feedbackHasColorDot = true;
            m_qa.feedbackColorRgb = rgb24;
            m_qa.feedbackUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(1600);
        }
    }
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::RequestConfirmOrCancelTimer(const UClockConfig& cfg) {
    int remainSec = 0;
    bool running = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        running = m_qa.timerRunning;
        if (running) {
            remainSec = static_cast<int>(
                std::chrono::duration_cast<std::chrono::seconds>(
                    m_qa.timerEndTime - std::chrono::steady_clock::now()).count()) + 1;
            if (remainSec < 0) remainSec = 0;
        }
        m_qa.dialMode = DialMode::Origin;
        m_qa.lastInspectClickTick = 0;
    }

    if (!running) {
        RefreshAllBindingsOnUiThread();
        return;
    }

    if (cfg.confirmTimerCancel) {
        // explorer.exe をブロックしないようローダー側で確認ダイアログを表示
        RefreshAllBindingsOnUiThread();
        NotifyLoaderWithSharedState(0, remainSec, ipc::kConfirmCancelTimerEventName);
    } else {
        CancelPomodoroTimer(true);
    }
}

void ClockVisualController::HandleWheelInput(int delta, const UClockConfig& cfg) {
    if (delta == 0) return;

    const WheelActionKind upAct = ParseWheelActionKind(cfg.wheelUpAction);
    const WheelActionKind downAct = ParseWheelActionKind(cfg.wheelDownAction);
    const int step = std::clamp(cfg.wheelStepMinutes, 1, 60);
    const int threshold = std::clamp(cfg.chargeThreshold, 60, 2400);
    const int slotCount = std::clamp(
        static_cast<int>(cfg.snippetSlots.size()),
        kMinSnippetSlots,
        kMaxSnippetSlots);
    const int dir = (delta > 0) ? 1 : -1;
    const int absDelta = std::abs(delta);
    auto accumulateWithReverseReset = [](int& accum, int signedDelta) {
        if (signedDelta == 0) return;
        if ((accum > 0 && signedDelta < 0) || (accum < 0 && signedDelta > 0)) {
            accum = 0;
        }
        accum += signedDelta;
    };

    std::wstring shortcutToFire;
    bool caffeineStateChanged = false;
    bool newCaffeineState = false;
    bool startEyedropperNow = false;
    int startEyedropperDir = 0;

    auto tryTriggerCharge = [&](ChargeKind kind) {
        m_qa.chargeDelta = threshold;
        m_qa.chargeLockedUntilExit = cfg.chargePreventRepeat;
        m_qa.chargeLockedDir = cfg.chargePreventRepeat ? m_qa.dialDirection : 0;
        m_qa.chargeBurstActive = true;
        m_qa.burstChargeKind = kind;
        m_qa.chargeBurstStartTime = std::chrono::steady_clock::now();
        if (kind == ChargeKind::Shortcut) {
            shortcutToFire = cfg.shortcutKeys;
        } else if (kind == ChargeKind::Caffeine) {
            m_qa.caffeineEnabled = !m_qa.caffeineEnabled;
            m_qa.burstCaffeineTurnedOn = m_qa.caffeineEnabled;
            if (m_qa.caffeineEnabled && cfg.caffeineMaxMinutes > 0) {
                m_qa.caffeineHasDeadline = true;
                m_qa.caffeineEndTime = std::chrono::steady_clock::now() +
                    std::chrono::minutes(cfg.caffeineMaxMinutes);
            } else {
                m_qa.caffeineHasDeadline = false;
            }
            caffeineStateChanged = true;
            newCaffeineState = m_qa.caffeineEnabled;
        }
    };

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.pointerOverClock = true;
        m_qa.timerFinishedBlink = false;
        m_qa.feedbackText.clear();
        m_qa.feedbackHasColorDot = false;

        bool blockedAtOrigin = false;
        auto enterOriginWithStopper = [&](int blockDir) {
            m_qa.dialMode = DialMode::Origin;
            m_qa.wheelDeltaAccum = 0;
            m_qa.originStopBlockedDir = blockDir;
            m_qa.originStopUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
        };

        const bool chargeDirLocked =
            cfg.chargePreventRepeat &&
            m_qa.chargeLockedUntilExit &&
            (m_qa.chargeLockedDir == 0 || m_qa.chargeLockedDir == dir);

        if (m_qa.dialMode == DialMode::Origin) {
            const auto now = std::chrono::steady_clock::now();
            if (m_qa.originStopBlockedDir != 0) {
                if (dir == m_qa.originStopBlockedDir && now < m_qa.originStopUntil) {
                    // 連続スワイプの余韻が続いている間は原点でピタッと止め続ける（スライディング延長）
                    m_qa.originStopUntil = now + std::chrono::milliseconds(260);
                    m_qa.wheelDeltaAccum = 0;
                    blockedAtOrigin = true;
                } else {
                    m_qa.originStopBlockedDir = 0;
                }
            }

            if (!blockedAtOrigin) {
                const WheelActionKind target = (dir > 0) ? upAct : downAct;
                if (target == WheelActionKind::Shortcut || target == WheelActionKind::Caffeine) {
                    // チャージ式は細かい delta（高精度タッチパッド含む）をそのまま累積する
                    m_qa.wheelDeltaAccum = 0;
                    if (!m_qa.chargeBurstActive && !chargeDirLocked) {
                        const ChargeKind kind = (target == WheelActionKind::Caffeine)
                            ? ChargeKind::Caffeine
                            : ChargeKind::Shortcut;
                        m_qa.dialDirection = dir;
                        m_qa.dialMode = DialMode::ChargeAction;
                        m_qa.activeChargeKind = kind;
                        m_qa.chargeDelta = absDelta;
                        if (m_qa.chargeDelta >= threshold) {
                            tryTriggerCharge(kind);
                        }
                    }
                } else if (target != WheelActionKind::None) {
                    // ステップ式（タイマー・定型テキスト・スポイト）は累積絶対値 120 で 1 ピッチ確定（余りは保持）
                    accumulateWithReverseReset(m_qa.wheelDeltaAccum, delta);
                    if (std::abs(m_qa.wheelDeltaAccum) >= 120) {
                        const int rem = std::abs(m_qa.wheelDeltaAccum) - 120;
                        if (target == WheelActionKind::Timer) {
                            m_qa.dialDirection = dir;
                            if (m_qa.timerRunning) {
                                m_qa.wheelDeltaAccum = 0;
                                m_qa.dialMode = DialMode::InspectRemaining;
                                m_qa.lastInspectClickTick = 0;
                            } else {
                                m_qa.dialMode = DialMode::SelectTimer;
                                m_qa.dialMinutes = step;
                                m_qa.wheelDeltaAccum = rem;
                                while (m_qa.wheelDeltaAccum >= 120) {
                                    m_qa.wheelDeltaAccum -= 120;
                                    m_qa.dialMinutes = std::min(180, m_qa.dialMinutes + step);
                                }
                            }
                        } else if (target == WheelActionKind::Snippet) {
                            m_qa.dialDirection = dir;
                            m_qa.dialMode = DialMode::SelectSnippet;
                            m_qa.snippetIndex = 0;
                            m_qa.snippetCopiedHintUntil = {};
                            m_qa.wheelDeltaAccum = rem;
                            while (m_qa.wheelDeltaAccum >= 120) {
                                m_qa.wheelDeltaAccum -= 120;
                                if (m_qa.snippetIndex + 1 < slotCount) {
                                    ++m_qa.snippetIndex;
                                } else if (cfg.snippetLoop && slotCount > 1) {
                                    m_qa.snippetIndex = 0;
                                }
                            }
                        } else if (target == WheelActionKind::Eyedropper) {
                            // スポイト方向へスクロールした瞬間に自動で抽出モード（オーバーレイ）を開始する
                            m_qa.dialDirection = dir;
                            m_qa.wheelDeltaAccum = 0;
                            m_qa.dialMode = DialMode::SelectEyedropper;
                            m_qa.paletteIndex = 0;
                            startEyedropperNow = true;
                            startEyedropperDir = dir;
                        }
                    }
                } else {
                    m_qa.wheelDeltaAccum = 0;
                }
            }
        } else if (m_qa.dialMode == DialMode::SelectTimer) {
            const int signedDelta = (dir == m_qa.dialDirection) ? absDelta : -absDelta;
            accumulateWithReverseReset(m_qa.wheelDeltaAccum, signedDelta);
            while (m_qa.wheelDeltaAccum >= 120) {
                m_qa.wheelDeltaAccum -= 120;
                m_qa.dialMinutes = std::min(180, m_qa.dialMinutes + step);
            }
            while (m_qa.wheelDeltaAccum <= -120) {
                m_qa.wheelDeltaAccum += 120;
                if (m_qa.dialMinutes > step) {
                    m_qa.dialMinutes -= step;
                } else {
                    m_qa.dialMinutes = 0;
                    enterOriginWithStopper(dir);
                    break;
                }
            }
        } else if (m_qa.dialMode == DialMode::InspectRemaining) {
            if (dir != m_qa.dialDirection) {
                accumulateWithReverseReset(m_qa.wheelDeltaAccum, -absDelta);
                if (m_qa.wheelDeltaAccum <= -120) {
                    m_qa.lastInspectClickTick = 0;
                    enterOriginWithStopper(dir);
                }
            } else {
                m_qa.wheelDeltaAccum = 0;
            }
        } else if (m_qa.dialMode == DialMode::SelectSnippet) {
            const int signedDelta = (dir == m_qa.dialDirection) ? absDelta : -absDelta;
            accumulateWithReverseReset(m_qa.wheelDeltaAccum, signedDelta);
            while (m_qa.wheelDeltaAccum >= 120) {
                m_qa.wheelDeltaAccum -= 120;
                m_qa.snippetCopiedHintUntil = {};
                if (m_qa.snippetIndex + 1 < slotCount) {
                    ++m_qa.snippetIndex;
                } else if (cfg.snippetLoop && slotCount > 1) {
                    m_qa.snippetIndex = 0;
                }
            }
            while (m_qa.wheelDeltaAccum <= -120) {
                m_qa.wheelDeltaAccum += 120;
                m_qa.snippetCopiedHintUntil = {};
                if (m_qa.snippetIndex > 0) {
                    --m_qa.snippetIndex;
                } else {
                    enterOriginWithStopper(dir);
                    break;
                }
            }
        } else if (m_qa.dialMode == DialMode::ChargeAction) {
            if (!m_qa.chargeBurstActive && !chargeDirLocked) {
                const bool sameDir = (dir == m_qa.dialDirection);
                m_qa.chargeDelta += sameDir ? absDelta : -absDelta;
                if (m_qa.chargeDelta <= 0) {
                    m_qa.chargeDelta = 0;
                    m_qa.activeChargeKind = ChargeKind::None;
                    enterOriginWithStopper(dir);
                } else if (m_qa.chargeDelta >= threshold) {
                    tryTriggerCharge(m_qa.activeChargeKind);
                }
            }
        } else if (m_qa.dialMode == DialMode::SelectEyedropper) {
            // 稼働中のパレット切替・逆戻しキャンセルはローダー側スポイトフックで処理する
        }

        if (blockedAtOrigin) {
            return;
        }
    }

    if (startEyedropperNow) {
        RequestStartEyedropper(0, true, startEyedropperDir);
        return;
    }
    if (!shortcutToFire.empty()) {
        SendExecuteShortcutToLoader(shortcutToFire);
    }
    if (caffeineStateChanged) {
        SendCaffeineStateToLoader(newCaffeineState);
    }
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::HandlePointerEntered() {
    bool shouldWakeTick = false;
    double slotW = 100.0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.pointerOverClock = true;
        m_qa.hoverStartTime = std::chrono::steady_clock::now();
        shouldWakeTick = m_qa.caffeineEnabled;
        if (!m_bindings.empty() && m_bindings.front() && m_bindings.front()->fixedSlotWidth > 20.0) {
            slotW = m_bindings.front()->fixedSlotWidth;
        }
    }
    RECT hoverRc{};
    const bool validRc = EstimateClockScreenRectAtCursor(slotW, hoverRc);
    SendClockHoverStateToLoader(true, validRc ? &hoverRc : nullptr);
    if (shouldWakeTick) {
        RefreshAllBindingsOnUiThread();
    }
}

void ClockVisualController::HandlePointerExited() {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.pointerOverClock = false;
        m_qa.hoverStartTime = {};
        // カーソル離脱でチャージ発火ロックを解除し、通常時計へ自動復帰
        // ※ スポイトオーバーレイ稼働中はパレット表示を維持するため Origin へ戻さない
        m_qa.chargeLockedUntilExit = false;
        m_qa.chargeLockedDir = 0;
        m_qa.chargeBurstActive = false;
        m_qa.chargeDelta = 0;
        m_qa.activeChargeKind = ChargeKind::None;
        m_qa.wheelDeltaAccum = 0;
        m_qa.pendingTouchpadDelta = 0;
        m_qa.originStopBlockedDir = 0;
        m_qa.originStopUntil = {};
        if (!m_qa.eyedropperOverlayActive && (m_qa.dialMode != DialMode::Origin || m_qa.caffeineEnabled)) {
            m_qa.dialMode = DialMode::Origin;
            m_qa.dialMinutes = 0;
            m_qa.lastInspectClickTick = 0;
            m_qa.snippetCopiedHintUntil = {};
            changed = true;
        }
    }
    SendClockHoverStateToLoader(false);
    if (changed) {
        RefreshAllBindingsOnUiThread();
    }
}

LRESULT CALLBACK ClockVisualController::UiThreadMouseHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION) {
        if (wParam == WM_LBUTTONDOWN || wParam == WM_LBUTTONDBLCLK || wParam == WM_LBUTTONUP) {
            std::shared_ptr<ClockVisualController> controller;
            {
                std::lock_guard<std::mutex> lock(g_mouseHookSlotMutex);
                controller = g_mouseHookController.lock();
            }
            if (controller) {
                if (wParam == WM_LBUTTONDOWN || wParam == WM_LBUTTONDBLCLK) {
                    if (controller->TryConsumeLeftMouseDown()) {
                        // ボタンへ渡る前に Win32 レベルで左クリックを完全遮断（通知センター抑止）
                        return 1;
                    }
                } else if (wParam == WM_LBUTTONUP) {
                    if (controller->TryConsumeLeftMouseUp()) {
                        return 1;
                    }
                }
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

void ClockVisualController::NotifyTouchpadWheel(int delta) {
    if (m_shuttingDown.load() || delta == 0) {
        return;
    }

    coreui::CoreDispatcher disp{ nullptr };
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_qa.eyedropperOverlayActive) {
            return;
        }
        // XAML PointerWheelChanged が直近 100ms 以内に処理済みなら二重発火を防止する
        const auto now = std::chrono::steady_clock::now();
        if (m_qa.lastXamlWheelTime.time_since_epoch().count() != 0 &&
            (now - m_qa.lastXamlWheelTime) < std::chrono::milliseconds(100)) {
            return;
        }

        // 高頻度 120Hz パケットを UI スレッドキューへ溢れさせないよう 1 本の RunAsync へ合体する
        m_qa.pendingTouchpadDelta += delta;
        if (m_qa.touchpadDispatchPending) {
            return;
        }
        for (const auto& b : m_bindings) {
            if (b && b->dispatcher) {
                disp = b->dispatcher;
                break;
            }
        }
        if (!disp) {
            m_qa.pendingTouchpadDelta = 0;
            return;
        }
        m_qa.touchpadDispatchPending = true;
    }

    auto weakSelf = weak_from_this();
    try {
        disp.RunAsync(coreui::CoreDispatcherPriority::Normal, [weakSelf]() {
            auto self = weakSelf.lock();
            if (!self) return;

            int batchedDelta = 0;
            bool eyedropperActive = false;
            {
                std::lock_guard<std::mutex> lock(self->m_mutex);
                batchedDelta = self->m_qa.pendingTouchpadDelta;
                self->m_qa.pendingTouchpadDelta = 0;
                self->m_qa.touchpadDispatchPending = false;
                eyedropperActive = self->m_qa.eyedropperOverlayActive;
            }
            if (!eyedropperActive && batchedDelta != 0) {
                self->TryHandleUiThreadMouseWheel(batchedDelta);
            }
        });
    } catch (...) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.touchpadDispatchPending = false;
        m_qa.pendingTouchpadDelta = 0;
    }
}

bool ClockVisualController::TryHandleUiThreadMouseWheel(int delta) {
    if (m_shuttingDown.load() || delta == 0) {
        return false;
    }

    DialMode dialMode = DialMode::Origin;
    UClockConfig latestCfg;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        dialMode = m_qa.dialMode;
        latestCfg = m_config;
    }

    const bool upEnabled = ParseWheelActionKind(latestCfg.wheelUpAction) != WheelActionKind::None;
    const bool downEnabled = ParseWheelActionKind(latestCfg.wheelDownAction) != WheelActionKind::None;
    if (!upEnabled && !downEnabled && dialMode == DialMode::Origin) {
        return false;
    }

    HandleWheelInput(delta, latestCfg);
    return true;
}

bool ClockVisualController::TryConsumeLeftMouseDown() {
    UClockConfig cfg;
    DialMode mode = DialMode::Origin;
    int minutesToStart = 0;
    int snippetIdxToCopy = 0;
    bool wasBlinking = false;
    bool inspectDoubleClicked = false;
    coreui::CoreDispatcher disp{ nullptr };

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cfg = m_config;
        if (!m_bindings.empty() && m_bindings.front()) {
            disp = m_bindings.front()->dispatcher;
        }

        if (m_qa.timerFinishedBlink && m_qa.pointerOverClock) {
            m_qa.timerFinishedBlink = false;
            m_qa.suppressNextLeftUp = true;
            wasBlinking = true;
        } else {
            mode = m_qa.dialMode;
            if (mode == DialMode::SelectTimer) {
                minutesToStart = m_qa.dialMinutes;
                m_qa.suppressNextLeftUp = true;
            } else if (mode == DialMode::SelectSnippet) {
                snippetIdxToCopy = m_qa.snippetIndex;
                m_qa.suppressNextLeftUp = true;
            } else if (mode == DialMode::ChargeAction) {
                // チャージ中の左クリックはキャンセルして原点へ戻す（通知センター抑止）
                m_qa.dialMode = DialMode::Origin;
                m_qa.chargeDelta = 0;
                m_qa.activeChargeKind = ChargeKind::None;
                m_qa.suppressNextLeftUp = true;
            } else if (mode == DialMode::SelectEyedropper) {
                // スポイト稼働中の割り込みクリックは通知センター誤起動を抑止するのみ
                m_qa.suppressNextLeftUp = true;
            } else if (mode == DialMode::InspectRemaining) {
                m_qa.suppressNextLeftUp = true;
                const ULONGLONG nowTick = GetTickCount64();
                const ULONGLONG dblMs = static_cast<ULONGLONG>(GetDoubleClickTime());
                if (m_qa.lastInspectClickTick != 0 && (nowTick - m_qa.lastInspectClickTick) <= dblMs) {
                    m_qa.lastInspectClickTick = 0;
                    inspectDoubleClicked = true;
                } else {
                    m_qa.lastInspectClickTick = nowTick;
                }
            }
        }
    }

    if (!wasBlinking && mode == DialMode::Origin) {
        return false;
    }

    // フック内から直接重い処理を行わず、同じ UI スレッドへ非同期ディスパッチして即座にクリックを遮断
    auto weakSelf = weak_from_this();
    auto executeAction = [weakSelf, cfg, mode, minutesToStart, snippetIdxToCopy, wasBlinking, inspectDoubleClicked]() {
        auto self = weakSelf.lock();
        if (!self || self->m_shuttingDown.load()) return;

        if (wasBlinking) {
            self->RefreshAllBindingsOnUiThread();
            return;
        }
        if (mode == DialMode::SelectTimer && minutesToStart > 0) {
            self->StartPomodoroTimer(minutesToStart);
            return;
        }
        if (mode == DialMode::SelectSnippet) {
            self->PerformCopySnippet(cfg, snippetIdxToCopy);
            return;
        }
        if (mode == DialMode::ChargeAction) {
            self->RefreshAllBindingsOnUiThread();
            return;
        }
        if (mode == DialMode::SelectEyedropper) {
            return;
        }
        if (mode == DialMode::InspectRemaining && inspectDoubleClicked) {
            self->RequestConfirmOrCancelTimer(cfg);
        }
    };

    if (disp) {
        try {
            disp.RunAsync(coreui::CoreDispatcherPriority::High, executeAction);
        } catch (...) {
            executeAction();
        }
    } else {
        executeAction();
    }

    return true;
}

bool ClockVisualController::TryConsumeLeftMouseUp() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_qa.suppressNextLeftUp) {
        m_qa.suppressNextLeftUp = false;
        return true;
    }
    return false;
}

void ClockVisualController::HandleDoubleTapped(const UClockConfig& cfg) {
    DialMode mode = DialMode::Origin;
    bool curCaffeine = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        mode = m_qa.dialMode;
        curCaffeine = m_qa.caffeineEnabled;
    }
    // ダイヤル操作中・残り時間表示中はマウスフック側で処理済み
    if (mode != DialMode::Origin) {
        return;
    }

    if (_wcsicmp(cfg.doubleClickAction.c_str(), L"CopySnippet") == 0) {
        PerformCopySnippet(cfg, 0, true);
    } else if (_wcsicmp(cfg.doubleClickAction.c_str(), L"StartTimer") == 0) {
        StartPomodoroTimer(cfg.timerMinutes);
    } else if (_wcsicmp(cfg.doubleClickAction.c_str(), L"ExecuteShortcut") == 0) {
        SendExecuteShortcutToLoader(cfg.shortcutKeys);
    } else if (_wcsicmp(cfg.doubleClickAction.c_str(), L"ToggleCaffeine") == 0) {
        SetCaffeineEnabled(!curCaffeine);
    } else if (_wcsicmp(cfg.doubleClickAction.c_str(), L"StartEyedropper") == 0) {
        // ダブルクリック起動時は空きスロット優先、すべて埋まっていればスロット1(0)へ格納
        int slotIdx = 0;
        for (int i = 0; i < kColorPaletteSlots; ++i) {
            if (cfg.colorPalette[static_cast<size_t>(i)].empty()) {
                slotIdx = i;
                break;
            }
        }
        RequestStartEyedropper(slotIdx, true, 0);
    }
}

void ClockVisualController::RequestCancelTimer() {
    CancelPomodoroTimer(true);
}

void ClockVisualController::ShowContextMenuOnUiThread(
    const std::shared_ptr<ClockBinding>& binding,
    POINT cursorPt,
    winrt::Windows::Foundation::Point localPos,
    bool hasLocalPos) {
    if (!binding || m_shuttingDown.load()) {
        return;
    }

    // ダイヤル選択中やヒント表示中に右クリックされた場合はヒントを閉じて通常表示へ戻す
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_qa.dialMode != DialMode::Origin) {
            m_qa.dialMode = DialMode::Origin;
            m_qa.dialMinutes = 0;
            m_qa.lastInspectClickTick = 0;
        }
    }
    SyncHintTooltip(L"");

    const std::wstring loaderExePath = ConfigManager::GetModuleDirectory(m_dllModule) + L"\\UClock.exe";

    UClockConfig cfgSnap;
    bool timerActive = false;
    bool caffeineActive = false;
    int defaultPomMinutes = 25;
    std::wstring stopLabel;
    std::wstring caffeineDisableLabel = L"カフェインを解除";
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cfgSnap = m_config;
        defaultPomMinutes = m_config.timerMinutes;
        caffeineActive = m_qa.caffeineEnabled;
        const auto nowTp = std::chrono::steady_clock::now();
        if (caffeineActive && m_qa.caffeineHasDeadline) {
            const int remainSec = static_cast<int>(
                std::chrono::duration_cast<std::chrono::seconds>(m_qa.caffeineEndTime - nowTp).count());
            caffeineDisableLabel = L"カフェインを解除（残り " + FormatCaffeineRemaining(remainSec) + L"）";
        }
        if (m_qa.timerRunning) {
            timerActive = true;
            const int remainSec = static_cast<int>(
                std::chrono::duration_cast<std::chrono::seconds>(m_qa.timerEndTime - nowTp).count()) + 1;
            stopLabel = L"タイマーを停止（残り " + FormatRemainingMmSs(remainSec) + L"）";
        } else if (m_qa.timerFinishedBlink) {
            timerActive = true;
            stopLabel = L"タイマー通知を停止";
        }
    }

    ContextMenuCallbacks cbs;
    cbs.isStartupEnabled = StartupManager::IsEnabled(loaderExePath);
    cbs.isTimerActive = timerActive;
    cbs.isCaffeineEnabled = caffeineActive;
    cbs.showSnippet = cfgSnap.menuShowSnippet;
    cbs.showTimer = cfgSnap.menuShowTimer;
    cbs.showShortcut = cfgSnap.menuShowShortcut;
    cbs.showCaffeine = cfgSnap.menuShowCaffeine;
    cbs.showEyedropper = cfgSnap.menuShowEyedropper;
    cbs.defaultTimerMinutes = defaultPomMinutes;
    cbs.timerStopLabel = std::move(stopLabel);
    cbs.shortcutLabel = L"ショートカット (" + cfgSnap.shortcutKeys + L")";
    cbs.caffeineDisableLabel = std::move(caffeineDisableLabel);

    // 定型テキストサブメニュー項目を構築（1〜5パターン）
    {
        const int snipCount = std::clamp(
            static_cast<int>(cfgSnap.snippetSlots.size()),
            kMinSnippetSlots,
            kMaxSnippetSlots);
        cbs.snippetItems.reserve(static_cast<size_t>(snipCount));
        for (int i = 0; i < snipCount; ++i) {
            const auto& slot = cfgSnap.snippetSlots[static_cast<size_t>(i)];
            const std::wstring raw = slot.text.empty() ? cfgSnap.pattern : slot.text;
            const std::wstring expanded = ClockFormatter::FormatSnippetNow(raw, cfgSnap.locale);
            ContextMenuSnippetEntry entry;
            entry.iconGlyph = IsFluentIconGlyphString(slot.icon) ? slot.icon : L"\uE8C8";
            entry.label = FormatSnippetMenuLabel(i, expanded);
            cbs.snippetItems.push_back(std::move(entry));
        }
    }

    // スポイトサブメニュー用のカラーパレット 5 色を構築
    for (int i = 0; i < kColorPaletteSlots; ++i) {
        ContextMenuPaletteEntry pe;
        uint32_t rgb = 0;
        const std::wstring& hex = cfgSnap.colorPalette[static_cast<size_t>(i)];
        if (TryParseHexColorRgb(hex, rgb)) {
            pe.hasColor = true;
            pe.rgb24 = rgb;
            pe.hexText = hex;
        }
        cbs.paletteItems[static_cast<size_t>(i)] = std::move(pe);
    }

    cbs.onStartTimer = [weakSelf = weak_from_this()](int minutes) {
        if (auto self = weakSelf.lock()) {
            self->StartPomodoroTimer(minutes);
        }
    };
    cbs.onExecuteShortcut = [keys = cfgSnap.shortcutKeys]() {
        SendExecuteShortcutToLoader(keys);
    };
    cbs.onEnableCaffeineWithMinutes = [weakSelf = weak_from_this()](int mins) {
        if (auto self = weakSelf.lock()) {
            self->SetCaffeineEnabledWithDuration(true, mins);
        }
    };
    cbs.onDisableCaffeine = [weakSelf = weak_from_this()]() {
        if (auto self = weakSelf.lock()) {
            self->SetCaffeineEnabledWithDuration(false, 0);
        }
    };
    cbs.onExtractColorToSlot1 = [weakSelf = weak_from_this()]() {
        if (auto self = weakSelf.lock()) {
            // メニュー先頭の「色を抽出」は常にパレット 1 (index 0) へ上書き
            self->RequestStartEyedropper(0, false, 0);
        }
    };
    cbs.onCopyPaletteColor = [weakSelf = weak_from_this()](int slotIdx) {
        if (auto self = weakSelf.lock()) {
            self->CopyPaletteColor(slotIdx);
        }
    };
    cbs.onOpenSettings = [iniPath = m_iniPath]() {
        // 常駐ローダー (UClock.exe) 側で安全に設定 GUI ウィンドウを開く
        HANDLE hOpenSettings = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kOpenSettingsEventName);
        if (hOpenSettings) {
            SetEvent(hOpenSettings);
            CloseHandle(hOpenSettings);
        } else {
            // ローダー不在時はフォールバックとして uclock.ini を開く
            ShellExecuteW(nullptr, L"open", iniPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    };
    cbs.onOpenQuickAction = [iniPath = m_iniPath]() {
        HANDLE hOpenQuick = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kOpenQuickActionEventName);
        if (hOpenQuick) {
            SetEvent(hOpenQuick);
            CloseHandle(hOpenQuick);
        } else {
            ShellExecuteW(nullptr, L"open", iniPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    };
    cbs.onStopTimer = [weakSelf = weak_from_this()]() {
        if (auto self = weakSelf.lock()) {
            self->CancelPomodoroTimer(true);
        }
    };
    cbs.onOpenConfig = [iniPath = m_iniPath]() {
        ShellExecuteW(nullptr, L"open", iniPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    };
    cbs.onReloadConfig = [weakSelf = weak_from_this()]() {
        if (auto self = weakSelf.lock()) {
            self->RequestReloadConfig();
        }
    };
    cbs.onSearchClockElement = []() {
        HANDLE hEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kStartElementSearchEventName);
        if (hEvt) {
            SetEvent(hEvt);
            CloseHandle(hEvt);
        }
    };
    cbs.onCopySnippet = [weakSelf = weak_from_this()](int slotIdx) {
        if (auto self = weakSelf.lock()) {
            UClockConfig cfg;
            {
                std::lock_guard<std::mutex> lock(self->m_mutex);
                cfg = self->m_config;
            }
            self->PerformCopySnippet(cfg, slotIdx, true);
        }
    };
    cbs.onToggleStartup = [loaderExePath](bool enable) {
        StartupManager::SetEnabled(loaderExePath, enable);
    };
    cbs.onExit = [weakSelf = weak_from_this()]() {
        if (auto self = weakSelf.lock()) {
            self->RequestShutdown();
        }
    };
    cbs.onExitAndRestartExplorer = [weakSelf = weak_from_this()]() {
        // ローダー側へ「終了＋エクスプローラー再起動」を通知
        HANDLE hRestart = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kShutdownRestartExplorerEventName);
        if (hRestart) {
            SetEvent(hRestart);
            CloseHandle(hRestart);
        } else if (auto self = weakSelf.lock()) {
            // ローダー不在時は通常終了へフォールバック
            self->RequestShutdown();
        }
    };

    // Windows 11 純正の XAML MenuFlyout を構築して表示（万一失敗時は Win32 メニューへフォールバック）
    try {
        xaml::DependencyObject placementTarget = binding->eventTarget.get();
        if (!placementTarget) {
            placementTarget = binding->primaryTextBlock.get();
        }
        if (!placementTarget) {
            ContextMenuHandler::Show(cursorPt, cbs);
            return;
        }

        // 既存メニューが開いていれば閉じる
        if (binding->menuShiftWatchTimer) {
            binding->menuShiftWatchTimer.Stop();
            binding->menuShiftWatchTimer = nullptr;
        }
        if (binding->activeMenuFlyout) {
            binding->activeMenuFlyout.Hide();
            binding->activeMenuFlyout = nullptr;
        }

        controls::MenuFlyout flyout;
        flyout.ShouldConstrainToRootBounds(false);

        auto items = flyout.Items();

        // 1. 時計書式の設定...
        controls::MenuFlyoutItem settingsItem;
        settingsItem.Text(L"時計書式の設定...");
        settingsItem.Icon(MakeFluentMenuIcon(L"\uE823")); // Clock
        settingsItem.Click([cb = cbs.onOpenSettings](const auto&, const auto&) {
            if (cb) cb();
        });
        items.Append(settingsItem);

        // 2. クイックアクションの設定...
        controls::MenuFlyoutItem quickActionItem;
        quickActionItem.Text(L"クイックアクションの設定...");
        quickActionItem.Icon(MakeFluentMenuIcon(L"\uE713")); // Settings (歯車)
        quickActionItem.Click([cb = cbs.onOpenQuickAction](const auto&, const auto&) {
            if (cb) cb();
        });
        items.Append(quickActionItem);

        // 3. Shift キー押下中のみ表示する上級者向け項目
        const bool initialShift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        const auto initialAdvVis = initialShift ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;

        controls::MenuFlyoutSeparator advSep;
        advSep.Visibility(initialAdvVis);
        items.Append(advSep);

        controls::MenuFlyoutItem openConfigItem;
        openConfigItem.Text(L"設定ファイルを開く (uclock.ini)");
        openConfigItem.Icon(MakeFluentMenuIcon(L"\uE8E5")); // OpenFile
        openConfigItem.Visibility(initialAdvVis);
        openConfigItem.Click([cb = cbs.onOpenConfig](const auto&, const auto&) {
            if (cb) cb();
        });
        items.Append(openConfigItem);

        controls::MenuFlyoutItem reloadConfigItem;
        reloadConfigItem.Text(L"設定を再読み込み");
        reloadConfigItem.Icon(MakeFluentMenuIcon(L"\uE72C")); // Refresh
        reloadConfigItem.Visibility(initialAdvVis);
        reloadConfigItem.Click([cb = cbs.onReloadConfig](const auto&, const auto&) {
            if (cb) cb();
        });
        items.Append(reloadConfigItem);

        controls::MenuFlyoutItem searchElementItem;
        searchElementItem.Text(L"時計エリアの要素名を調べる");
        searchElementItem.Icon(MakeFluentMenuIcon(L"\uE721")); // Search
        searchElementItem.Visibility(initialAdvVis);
        searchElementItem.Click([cb = cbs.onSearchClockElement](const auto&, const auto&) {
            if (cb) cb();
        });
        items.Append(searchElementItem);

        const bool hasAnyActionItem =
            cbs.showSnippet ||
            cbs.showTimer ||
            cbs.isTimerActive ||
            cbs.showShortcut ||
            cbs.showCaffeine ||
            cbs.showEyedropper;

        if (hasAnyActionItem) {
            items.Append(controls::MenuFlyoutSeparator());
        }

        // 4. 定型テキスト（サブメニューでパターン 1〜5 を選択コピー）
        if (cbs.showSnippet) {
            controls::MenuFlyoutSubItem snippetSub;
            snippetSub.Text(L"定型テキスト");
            snippetSub.Icon(MakeFluentMenuIcon(L"\uE8C8")); // Copy
            for (size_t i = 0; i < cbs.snippetItems.size(); ++i) {
                const auto& entry = cbs.snippetItems[i];
                controls::MenuFlyoutItem sItem;
                sItem.Text(entry.label);
                sItem.Icon(MakeFluentMenuIcon(entry.iconGlyph.c_str()));
                const int targetIdx = static_cast<int>(i);
                sItem.Click([cb = cbs.onCopySnippet, targetIdx](const auto&, const auto&) {
                    if (cb) cb(targetIdx);
                });
                snippetSub.Items().Append(sItem);
            }
            items.Append(snippetSub);
        }

        // 5. タイマー（ネイティブサブメニュー：稼働中は先頭に停止項目＋区切り線を表示）
        if (cbs.showTimer || cbs.isTimerActive) {
            controls::MenuFlyoutSubItem timerSubItem;
            timerSubItem.Text(cbs.isTimerActive ? L"タイマー（稼働中）" : L"タイマー");
            timerSubItem.Icon(MakeFluentMenuIcon(L"\uE916")); // Stopwatch

            if (cbs.isTimerActive) {
                controls::MenuFlyoutItem stopItem;
                stopItem.Text(cbs.timerStopLabel.empty() ? L"タイマーを停止" : cbs.timerStopLabel);
                stopItem.Icon(MakeFluentMenuIcon(L"\uE71A")); // Stop
                stopItem.Click([cb = cbs.onStopTimer](const auto&, const auto&) {
                    if (cb) cb();
                });
                timerSubItem.Items().Append(stopItem);
                timerSubItem.Items().Append(controls::MenuFlyoutSeparator());
            }

            constexpr int kPresets[] = { 1, 3, 5, 10, 15, 25 };
            bool defaultInPresets = false;
            for (int mins : kPresets) {
                if (mins == cbs.defaultTimerMinutes) {
                    defaultInPresets = true;
                    break;
                }
            }
            if (!defaultInPresets && cbs.defaultTimerMinutes >= 1 && cbs.defaultTimerMinutes <= 180) {
                controls::MenuFlyoutItem defItem;
                defItem.Text(L"既定 (" + std::to_wstring(cbs.defaultTimerMinutes) + L"分)");
                const int targetMins = cbs.defaultTimerMinutes;
                defItem.Click([cb = cbs.onStartTimer, targetMins](const auto&, const auto&) {
                    if (cb) cb(targetMins);
                });
                timerSubItem.Items().Append(defItem);
                timerSubItem.Items().Append(controls::MenuFlyoutSeparator());
            }
            for (int mins : kPresets) {
                controls::MenuFlyoutItem presetItem;
                presetItem.Text(std::to_wstring(mins) + L"分");
                presetItem.Click([cb = cbs.onStartTimer, mins](const auto&, const auto&) {
                    if (cb) cb(mins);
                });
                timerSubItem.Items().Append(presetItem);
            }
            items.Append(timerSubItem);
        }

        // 6.3 ショートカット（チェック ON 時のみ表示）
        if (cbs.showShortcut) {
            controls::MenuFlyoutItem scItem;
            scItem.Text(cbs.shortcutLabel.empty() ? L"ショートカット" : cbs.shortcutLabel);
            scItem.Icon(MakeFluentMenuIcon(L"\uE945")); // Quick/Shortcut
            scItem.Click([cb = cbs.onExecuteShortcut](const auto&, const auto&) {
                if (cb) cb();
            });
            items.Append(scItem);
        }

        // 6.5 カフェイン（サブメニュー：有効中は解除＋時間指定プリセット）
        if (cbs.showCaffeine) {
            controls::MenuFlyoutSubItem cafSub;
            cafSub.Text(cbs.isCaffeineEnabled ? L"カフェイン（有効中）" : L"カフェイン");
            cafSub.Icon(MakeFluentMenuIcon(L"\uEC32")); // Cafe (コーヒーカップ)

            if (cbs.isCaffeineEnabled) {
                controls::MenuFlyoutItem disItem;
                disItem.Text(cbs.caffeineDisableLabel.empty() ? L"カフェインを解除" : cbs.caffeineDisableLabel);
                disItem.Icon(MakeFluentMenuIcon(L"\uE71A")); // Stop
                disItem.Click([cb = cbs.onDisableCaffeine](const auto&, const auto&) {
                    if (cb) cb();
                });
                cafSub.Items().Append(disItem);
                cafSub.Items().Append(controls::MenuFlyoutSeparator());
            }

            struct CafOpt { int minutes; const wchar_t* label; };
            constexpr CafOpt kCafOpts[] = {
                { 0,   L"無制限 (∞)" },
                { 30,  L"30分" },
                { 60,  L"1時間" },
                { 120, L"2時間" },
                { 180, L"3時間" },
                { 240, L"4時間" },
                { 300, L"5時間" },
            };
            for (const auto& opt : kCafOpts) {
                controls::MenuFlyoutItem durItem;
                durItem.Text(opt.label);
                const int mins = opt.minutes;
                durItem.Click([cb = cbs.onEnableCaffeineWithMinutes, mins](const auto&, const auto&) {
                    if (cb) cb(mins);
                });
                cafSub.Items().Append(durItem);
            }
            items.Append(cafSub);
        }

        // 6.6 スポイト（サブメニュー：先頭に「色を抽出」→パレット1上書き、下にパレット 1〜5 コピー）
        if (cbs.showEyedropper) {
            controls::MenuFlyoutSubItem eyeSub;
            eyeSub.Text(L"スポイト");
            eyeSub.Icon(MakeFluentMenuIcon(L"\uEF3C")); // Eyedropper

            controls::MenuFlyoutItem extractItem;
            extractItem.Text(L"色を抽出");
            extractItem.Icon(MakeFluentMenuIcon(L"\uEF3C"));
            extractItem.Click([cb = cbs.onExtractColorToSlot1](const auto&, const auto&) {
                if (cb) cb();
            });
            eyeSub.Items().Append(extractItem);
            eyeSub.Items().Append(controls::MenuFlyoutSeparator());

            for (size_t i = 0; i < cbs.paletteItems.size(); ++i) {
                const auto& p = cbs.paletteItems[i];
                controls::MenuFlyoutItem palItem;
                if (p.hasColor && !p.hexText.empty()) {
                    palItem.Text(L"パレット " + std::to_wstring(i + 1) + L": " + p.hexText);
                    palItem.Icon(MakeColoredDotMenuIcon(p.rgb24));
                    const int targetSlot = static_cast<int>(i);
                    palItem.Click([cb = cbs.onCopyPaletteColor, targetSlot](const auto&, const auto&) {
                        if (cb) cb(targetSlot);
                    });
                } else {
                    palItem.Text(L"パレット " + std::to_wstring(i + 1) + L": 未登録");
                    palItem.Icon(MakeFluentMenuIcon(L"\uEA3A")); // StatusCircleRing
                    palItem.IsEnabled(false);
                }
                eyeSub.Items().Append(palItem);
            }
            items.Append(eyeSub);
        }

        items.Append(controls::MenuFlyoutSeparator());

        // 7. スタートアップ登録（純正チェックマーク付き ToggleMenuFlyoutItem）
        controls::ToggleMenuFlyoutItem startupItem;
        startupItem.Text(L"Windows 起動時に自動起動");
        startupItem.IsChecked(cbs.isStartupEnabled);
        startupItem.Click([cb = cbs.onToggleStartup, startupItem](const auto&, const auto&) {
            if (cb) cb(startupItem.IsChecked());
        });
        items.Append(startupItem);

        // 8. 終了（Shift 押下時はエクスプローラー再起動付き終了へリアルタイム切替）
        controls::MenuFlyoutItem exitItem;
        auto applyShiftMode = [advSep, openConfigItem, reloadConfigItem, searchElementItem, exitItem](bool shiftDown) {
            const auto vis = shiftDown ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
            advSep.Visibility(vis);
            openConfigItem.Visibility(vis);
            reloadConfigItem.Visibility(vis);
            searchElementItem.Visibility(vis);
            if (shiftDown) {
                exitItem.Text(L"UClock 終了＋エクスプローラー再起動");
                exitItem.Icon(MakeFluentMenuIcon(L"\uE777")); // UpdateRestore / Restart
            } else {
                exitItem.Text(L"UClock を終了（標準時計に戻す）");
                exitItem.Icon(MakeFluentMenuIcon(L"\uE7E8")); // PowerButton
            }
        };
        applyShiftMode(initialShift);

        auto shiftState = std::make_shared<bool>(initialShift);
        exitItem.Click([onExit = cbs.onExit, onRestart = cbs.onExitAndRestartExplorer, shiftState](const auto&, const auto&) {
            const bool shiftNow = *shiftState || ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
            if (shiftNow) {
                if (onRestart) onRestart();
            } else {
                if (onExit) onExit();
            }
        });
        items.Append(exitItem);

        // メニュー表示中に Shift キーの押下・離上を監視してその場で項目を出し入れする
        xaml::DispatcherTimer shiftTimer;
        shiftTimer.Interval(std::chrono::milliseconds(60));
        shiftTimer.Tick([shiftState, applyShiftMode](const auto&, const auto&) {
            const bool shiftNow = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            if (shiftNow != *shiftState) {
                *shiftState = shiftNow;
                try {
                    applyShiftMode(shiftNow);
                } catch (...) {
                }
            }
        });

        std::weak_ptr<ClockBinding> weakBinding = binding;
        flyout.Closed([weakBinding](const auto&, const auto&) {
            if (auto b = weakBinding.lock()) {
                if (b->menuShiftWatchTimer) {
                    b->menuShiftWatchTimer.Stop();
                    b->menuShiftWatchTimer = nullptr;
                }
                b->activeMenuFlyout = nullptr;
            }
        });

        binding->activeMenuFlyout = flyout;
        binding->menuShiftWatchTimer = shiftTimer;
        shiftTimer.Start();

        primitives::FlyoutShowOptions options;
        options.Placement(primitives::FlyoutPlacementMode::Auto);
        if (hasLocalPos) {
            options.Position(localPos);
        }
        flyout.ShowAt(placementTarget, options);
        return;
    } catch (const winrt::hresult_error& ex) {
        Logger::Warn(L"XAML MenuFlyout 表示に失敗したため Win32 メニューへフォールバックします: " +
            std::wstring(ex.message().c_str()));
    } catch (...) {
        Logger::Warn(L"XAML MenuFlyout 表示中に例外が発生したため Win32 メニューへフォールバックします。");
    }

    if (binding->menuShiftWatchTimer) {
        binding->menuShiftWatchTimer.Stop();
        binding->menuShiftWatchTimer = nullptr;
    }
    binding->activeMenuFlyout = nullptr;
    ContextMenuHandler::Show(cursorPt, cbs);
}

void ClockVisualController::RequestReloadConfig() {
    UClockConfig newCfg = ConfigManager::Load(m_iniPath);
    Logger::SetEnabled(newCfg.enableLog);
    Logger::Info(L"uclock.ini を再読み込みしました。");

    std::vector<std::shared_ptr<ClockBinding>> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_config = newCfg;
        snapshot = m_bindings;
    }

    auto weakSelf = weak_from_this();
    for (const auto& binding : snapshot) {
        if (!binding || !binding->dispatcher) continue;
        binding->dispatcher.RunAsync(coreui::CoreDispatcherPriority::Normal, [weakSelf, binding, newCfg]() {
            auto self = weakSelf.lock();
            if (!self || self->m_shuttingDown.load()) return;
            try {
                binding->lastTaskbarHeightCheck = {};
                binding->hasCachedBurstAccent = false;
                if (binding->timer) {
                    const int tickMs = std::clamp(newCfg.updateIntervalMs, 100, 1000);
                    binding->currentTickIntervalMs = tickMs;
                    binding->timer.Interval(std::chrono::milliseconds(tickMs));
                }
                self->ApplyStyleAndText(*binding, newCfg);
            } catch (...) {
            }
        });
    }
}

void ClockVisualController::RequestShutdown() {
    HANDLE hShutdown = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kShutdownEventName);
    if (hShutdown) {
        SetEvent(hShutdown);
        CloseHandle(hShutdown);
    } else {
        // ローダー不在時でも直接復元して終了できるようにする
        ShutdownAndRestore();
    }
}

void ClockVisualController::RestoreBindingOnUiThread(ClockBinding& binding) {
    try {
        // 1. タイマー停止＆開いているコンテキストメニューを安全に閉じる
        if (binding.menuShiftWatchTimer) {
            binding.menuShiftWatchTimer.Stop();
            binding.menuShiftWatchTimer = nullptr;
        }
        if (binding.activeMenuFlyout) {
            binding.activeMenuFlyout.Hide();
            binding.activeMenuFlyout = nullptr;
        }
        if (binding.timer) {
            binding.timer.Stop();
            binding.timer.Tick(binding.timerTickToken);
            binding.timer = nullptr;
        }

        // 2. イベントハンドラと同一スレッドマウスフックをすべて解除
        if (binding.mouseHook) {
            UnhookWindowsHookEx(binding.mouseHook);
            binding.mouseHook = nullptr;
        }
        if (auto target = binding.eventTarget.get()) {
            if (binding.rightTappedHandler) {
                target.RemoveHandler(
                    xaml::UIElement::RightTappedEvent(),
                    winrt::box_value(binding.rightTappedHandler));
            }
            if (binding.pointerWheelHandler) {
                target.RemoveHandler(
                    xaml::UIElement::PointerWheelChangedEvent(),
                    winrt::box_value(binding.pointerWheelHandler));
            }
            if (binding.pointerEnteredHandler) {
                target.RemoveHandler(
                    xaml::UIElement::PointerEnteredEvent(),
                    winrt::box_value(binding.pointerEnteredHandler));
            }
            if (binding.pointerExitedHandler) {
                target.RemoveHandler(
                    xaml::UIElement::PointerExitedEvent(),
                    winrt::box_value(binding.pointerExitedHandler));
            }
            if (binding.doubleTappedHandler) {
                target.RemoveHandler(
                    xaml::UIElement::DoubleTappedEvent(),
                    winrt::box_value(binding.doubleTappedHandler));
            }
        }
        binding.rightTappedHandler = nullptr;
        binding.pointerWheelHandler = nullptr;
        binding.pointerEnteredHandler = nullptr;
        binding.pointerExitedHandler = nullptr;
        binding.doubleTappedHandler = nullptr;

        // 2.4 フローティングヒントウィンドウを非表示にし、退避していた標準ツールチップを復元
        SetNativeToolTipsSuppressed(binding, false);
        SyncHintTooltip(L"");

        // 2.5 左側タイマーアイコンの撤去と親 StackPanel・固定幅スロットを原状回復
        if (auto slotFe = binding.slotWidthContainer.get()) {
            slotFe.MinWidth(binding.origSlotMinWidth);
        }
        binding.slotWidthContainer = nullptr;
        binding.fixedSlotWidth = 0.0;

        if (auto hostPanel = binding.hostStackPanel.get()) {
            auto removeChildIfPresent = [&](const xaml::UIElement& el) {
                if (!el) return;
                uint32_t idx = 0;
                if (hostPanel.Children().IndexOf(el, idx)) {
                    hostPanel.Children().RemoveAt(idx);
                }
            };
            removeChildIfPresent(binding.leftBadgeHost.get());
            removeChildIfPresent(binding.snippetPanel.get());
            removeChildIfPresent(binding.chargeIconBlock.get());

            if (binding.changedPanelOrientation) {
                hostPanel.Orientation(binding.origPanelOrientation);
                hostPanel.HorizontalAlignment(binding.origPanelHorizontalAlignment);
                binding.changedPanelOrientation = false;
            }
        }
        binding.leftBadgeHost = nullptr;
        binding.timerBadgeBlock = nullptr;
        binding.caffeineDot = nullptr;
        binding.pickedColorDot = nullptr;
        binding.snippetPanel = nullptr;
        binding.snippetIconBlock = nullptr;
        binding.paletteColorOrb = nullptr;
        for (auto& dot : binding.snippetDots) {
            dot = nullptr;
        }
        binding.chargeIconBlock = nullptr;
        binding.chargeIconScaleTransform = nullptr;
        binding.hostStackPanel = nullptr;

        // 3. メイン TextBlock のプロパティ監視解除＆原状回復
        if (auto tb = binding.primaryTextBlock.get()) {
            tb.Visibility(xaml::Visibility::Visible);
            if (binding.textChangedCallbackToken != 0) {
                tb.UnregisterPropertyChangedCallback(
                    controls::TextBlock::TextProperty(),
                    binding.textChangedCallbackToken);
                binding.textChangedCallbackToken = 0;
            }

            binding.isApplyingText = true;
            if (binding.origFontFamily) {
                tb.FontFamily(binding.origFontFamily);
            }
            tb.FontSize(binding.origFontSize);
            tb.LineStackingStrategy(binding.origLineStacking);
            tb.LineHeight(binding.origLineHeight);
            tb.MinWidth(binding.origMinWidth);
            tb.Opacity(binding.origOpacity);
            tb.FontWeight(binding.origFontWeight);
            tb.TextTrimming(binding.origTextTrimming);
            tb.TextWrapping(binding.origTextWrapping);
            tb.TextAlignment(binding.origTextAlignment);
            tb.VerticalAlignment(binding.origVerticalAlignment);
            tb.Margin(binding.origMargin);
            tb.Text(binding.origText);
            binding.isApplyingText = false;
        }

        // 4. 非表示にしていた補助 TextBlock を復元
        for (const auto& sec : binding.hiddenSecondaryBlocks) {
            if (auto tb = sec.textBlock.get()) {
                tb.Visibility(sec.originalVisibility);
            }
        }
        binding.hiddenSecondaryBlocks.clear();

        // 5. 親コンテナのスタイルを適用済みの場合のみ逆順に復元
        if (binding.parentClipApplied) {
            for (auto it = binding.relaxedContainers.rbegin(); it != binding.relaxedContainers.rend(); ++it) {
                if (auto fe = it->element.get()) {
                    fe.MaxHeight(it->maxHeight);
                    fe.MinHeight(it->minHeight);
                    fe.Margin(it->margin);
                    fe.VerticalAlignment(it->verticalAlignment);
                    if (it->hasControlPadding) {
                        if (auto ctrl = fe.try_as<controls::Control>()) {
                            ctrl.Padding(it->padding);
                        }
                    }
                }
            }
            binding.parentClipApplied = false;
        }
        binding.relaxedContainers.clear();
    } catch (...) {
        // 復元中の例外は飲み込み explorer.exe の安定性を最優先
    }
}

void ClockVisualController::ShutdownAndRestore() {
    bool expected = false;
    if (!m_shuttingDown.compare_exchange_strong(expected, true)) {
        return;
    }

    std::vector<std::shared_ptr<ClockBinding>> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        snapshot.swap(m_bindings);
        m_observedSeeds.clear();
        m_qa.pendingTouchpadDelta = 0;
        m_qa.touchpadDispatchPending = false;
        m_qa.chargeBurstActive = false;
        m_qa.chargeLockedUntilExit = false;
        m_qa.chargeLockedDir = 0;
        m_qa.originStopBlockedDir = 0;
        m_qa.originStopUntil = {};
    }
    SendClockHoverStateToLoader(false);

    for (const auto& binding : snapshot) {
        if (!binding || !binding->dispatcher) continue;

        if (binding->dispatcher.HasThreadAccess()) {
            RestoreBindingOnUiThread(*binding);
        } else {
            auto sync = std::make_shared<UiSyncState>();
            if (!sync->hDone) {
                continue;
            }
            try {
                auto selfStrong = shared_from_this();
                binding->dispatcher.RunAsync(
                    coreui::CoreDispatcherPriority::High,
                    [selfStrong, binding, sync]() {
                        selfStrong->RestoreBindingOnUiThread(*binding);
                        if (sync->hDone) {
                            SetEvent(sync->hDone);
                        }
                    });
                WaitForSingleObject(sync->hDone, 3000);
            } catch (...) {
            }
        }
    }
}

} // namespace uclock::core
