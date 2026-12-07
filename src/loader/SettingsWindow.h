#pragma once

#include <windows.h>
#include <functional>
#include <string>

namespace uclock::loader {

// タスクバー時計の書式・スタイルを編集する軽量 Win32 設定ウィンドウ
// explorer.exe をブロックしないよう、常駐ローダー (UClock.exe) プロセス側で表示する
class SettingsWindow {
public:
    // 設定ウィンドウを開く（すでに開いている場合は前面へアクティブ化）
    static void OpenOrActivate(
        HINSTANCE hInstance,
        const std::wstring& iniPath,
        std::function<void()> onConfigSaved);

    // 開いている設定ウィンドウがあれば安全に閉じる
    static void CloseIfOpen();
};

} // namespace uclock::loader
