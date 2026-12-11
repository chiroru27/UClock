#pragma once

#include <windows.h>
#include <functional>

namespace uclock::loader {

// タスクバーの時計エリアをクリックしてスクリーン座標を取得する軽量ピッカーツール
// 全画面オーバーレイを作らず 48x48px 追従窓＋低レベルフックで動作するため、
// Windows 11 の自動「応答不可」発動やタスクバー通知センターの誤起動を完全に防ぐ。
class ElementSearchTool {
public:
    // picked=true のとき screenPt にクリック座標が入る。false は右クリック / Esc による中止。
    using PickCallback = std::function<void(bool picked, POINT screenPt)>;

    // 非同期スレッドで要素名調査のクリック待機を開始する（既に実行中なら何もしない）
    static void StartAsync(HINSTANCE hInstance, PickCallback onFinished);

    // 実行中であれば安全にキャンセルして終了を待つ
    static void CancelIfActive();
};

} // namespace uclock::loader
