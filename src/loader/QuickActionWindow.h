#pragma once

#include <windows.h>
#include <functional>
#include <string>

namespace uclock::loader {

// 時計書式・クイックアクション・バージョン情報を統合管理する設定 GUI
class QuickActionWindow {
public:
    // 設定ウィンドウを開く（既に開いていれば前面化して指定タブへ移動）
    // initialTab: 0=時計の書式, 1=全般, 2=タイマー, 3=定型テキスト, 4=ショートカット, 5=カフェイン, 6=スポイト, 7=ピン留め, 8=UClock について
    static void OpenOrActivate(
        HINSTANCE hInstance,
        const std::wstring& iniPath,
        std::function<void()> onConfigSaved,
        int initialTab = 1);

    // スポイトでカラーパレットが更新された際、開いている設定ウィンドウの表示をリアルタイム更新する
    static void NotifyPaletteUpdated();

    // 開いているウィンドウがあれば安全に閉じる
    static void CloseIfOpen();
};

} // namespace uclock::loader
