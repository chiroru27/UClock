#pragma once

#include <windows.h>
#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace uclock::core {

struct ContextMenuSnippetEntry {
    std::wstring iconGlyph; // Segoe Fluent Icons グリフ等
    std::wstring label;     // サブメニュー表示用の展開済み1行プレビュー
};

struct ContextMenuPaletteEntry {
    bool hasColor = false;
    uint32_t rgb24 = 0;
    std::wstring hexText;   // "#RRGGBB" または空
};

struct ContextMenuPinnedWindowEntry {
    uint64_t hwndValue = 0;
    std::wstring title;
};

// 右クリック時に表示するコンテキストメニューのデータおよびコールバック群
struct ContextMenuCallbacks {
    bool isStartupEnabled = false;
    bool isTimerActive = false;
    bool isCaffeineEnabled = false;
    bool showSnippet = true;
    bool showTimer = true;
    bool showShortcut = false;
    bool showCaffeine = false;
    bool showEyedropper = false;
    bool showWindowPin = false;
    bool allowMultipleWindowPin = false;
    int defaultTimerMinutes = 25;
    std::wstring timerStopLabel;
    std::wstring shortcutLabel;
    std::wstring caffeineDisableLabel;
    std::vector<ContextMenuSnippetEntry> snippetItems;
    std::array<ContextMenuPaletteEntry, 5> paletteItems{};
    std::vector<ContextMenuPinnedWindowEntry> pinnedWindows;

    std::function<void()> onOpenSettings;
    std::function<void()> onOpenQuickAction;
    std::function<void(int)> onStartTimer;
    std::function<void()> onStopTimer;
    std::function<void()> onExecuteShortcut;
    std::function<void(int)> onEnableCaffeineWithMinutes; // 0=無制限, >0=指定分数
    std::function<void()> onDisableCaffeine;
    std::function<void()> onExtractColorToSlot1;
    std::function<void(int)> onCopyPaletteColor;
    std::function<void()> onStartWindowPin;
    std::function<void(uint64_t)> onUnpinWindow; // 0=すべて解除, 非0=指定 HWND を解除
    std::function<void()> onOpenConfig;
    std::function<void()> onReloadConfig;
    std::function<void()> onSearchClockElement;
    std::function<void(int)> onCopySnippet;
    std::function<void(bool)> onToggleStartup;
    std::function<void()> onExit;
    std::function<void()> onExitAndRestartExplorer;
};

class ContextMenuHandler {
public:
    // 指定スクリーン座標（通常は GetCursorPos）に UClock メニューを表示して選択を実行
    static void Show(POINT screenPt, const ContextMenuCallbacks& callbacks);

    // 文字列をクリップボードへコピーするユーティリティ
    static void CopyTextToClipboard(const std::wstring& text);
};

} // namespace uclock::core
