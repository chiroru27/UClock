#pragma once

#include <windows.h>
#include <functional>
#include <string>

namespace uclock::loader {

// クイックアクション（スクロール操作・ポモドーロ・時刻コピー・ダブルクリック動作）を設定する GUI
class QuickActionWindow {
public:
    // クイックアクション設定ウィンドウを開く（既に開いていれば前面へアクティブ化）
    static void OpenOrActivate(
        HINSTANCE hInstance,
        const std::wstring& iniPath,
        std::function<void()> onConfigSaved);

    // スポイトでカラーパレットが更新された際、開いている設定ウィンドウの表示をリアルタイム更新する
    static void NotifyPaletteUpdated();

    // 開いているウィンドウがあれば安全に閉じる
    static void CloseIfOpen();
};

} // namespace uclock::loader
