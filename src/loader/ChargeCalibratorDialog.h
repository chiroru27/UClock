#pragma once

#include <windows.h>

namespace uclock::loader {

// チャージしきい値をホイール／タッチパッド操作で直感計測するモーダルダイアログを表示する
bool ShowChargeCalibratorDialog(
    HWND parentHwnd,
    HINSTANCE hInstance,
    COLORREF accentColor,
    int& outDelta);

} // namespace uclock::loader
