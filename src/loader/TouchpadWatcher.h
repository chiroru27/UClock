#pragma once

#include <windows.h>
#include <functional>

namespace uclock::loader {

// 高精度タッチパッド (Precision Touchpad) の 2 本指縦スクロールを Raw Input で安全に監視する
class TouchpadWatcher {
public:
    static void Start(
        HINSTANCE hInstance,
        std::function<bool()> isClockHovered,
        std::function<void(int)> onWheelDelta);

    static void Stop();
};

} // namespace uclock::loader
