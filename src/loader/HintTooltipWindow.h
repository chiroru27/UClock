#pragma once

#include <windows.h>
#include <string>

namespace uclock::loader {

// タスクバー時計の操作ヒントを表示する軽量 Win32 フローティングツールチップ
// XAML Island のクリップ制限を受けず、フォーカスも一切奪わずに表示する
class HintTooltipWindow {
public:
    // ヒントを表示・更新する（text が空なら非表示にする）
    static void Update(
        HINSTANCE hInstance,
        const std::wstring& text,
        int anchorX,
        int anchorY,
        bool placeBelow);

    // ヒントを非表示にする
    static void Hide();

    // 常駐ヒントスレッドとウィンドウを破棄する（終了時）
    static void Shutdown();
};

} // namespace uclock::loader
