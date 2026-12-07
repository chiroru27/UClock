#pragma once

#include <windows.h>
#include <functional>
#include <string>

namespace uclock::core {

// 右クリック時に表示する軽量 Win32 ポップアップメニューのコールバック群
struct ContextMenuCallbacks {
    bool isStartupEnabled = false;
    std::function<void()> onOpenSettings;
    std::function<void()> onOpenConfig;
    std::function<void()> onReloadConfig;
    std::function<void()> onCopyDateTime;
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
