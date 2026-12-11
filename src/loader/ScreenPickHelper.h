#pragma once

#include <windows.h>
#include <atomic>
#include <functional>
#include <mutex>

namespace uclock::loader {

// Windows のシステムテーマがライトモードか判定する
bool IsSystemLightTheme();

// DPI に応じたピッカーヒント用フォントを生成する（outOwnsFont=true の場合は呼び出し側で DeleteObject）
HFONT CreatePickTipFont(UINT dpi, bool semiBold, bool& outOwnsFont);

// フローティングチップウィンドウへ Windows 11 風の小丸角を適用する
void ApplyRoundedTipCorners(HWND hwnd);

// カーソル座標付近へフローティングチップをマルチモニター端で折り返しながら配置する
void PositionFloatingTipNearPoint(HWND tipHwnd, POINT pt, int width, int height, UINT dpi);

struct ScreenPickCallbacks {
    std::function<void(POINT initPt)> onStart;
    std::function<void(POINT pt)> onMove;
    std::function<void(POINT pt)> onLeftClick;
    std::function<void()> onCancel;
    std::function<void()> onCleanup;
};

// 48x48px 透明追従ウィンドウ＋低レベルフックで画面上のクリック待機ループを実行する
bool RunScreenPickLoop(
    HINSTANCE hInstance,
    const ScreenPickCallbacks& callbacks,
    std::atomic<bool>& cancelRequested,
    std::mutex& hwndMutex,
    HWND& activeCatcherHwnd);

} // namespace uclock::loader
