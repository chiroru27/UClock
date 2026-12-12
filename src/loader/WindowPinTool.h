#pragma once

#include <windows.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace uclock::loader {

enum class WindowPinOutcome : int32_t {
    Cancelled = 0,
    PinnedOn = 1,
    PinnedOff = 2,
    PermissionDenied = 3,
    LimitReached = 4,
};

struct PinnedWindowEntry {
    uint64_t hwndValue = 0;
    std::wstring title;
};

// 画面上の任意ウィンドウをクリックで選び、常に最前面 (WS_EX_TOPMOST) をトグルするツール
class WindowPinTool {
public:
    using ResultCallback = std::function<void(WindowPinOutcome outcome, int activePinnedCount)>;

    // 非同期で画面ピックモードを開始する（既に稼働中なら無視）
    // maxPinnedCount: 同時ピン留め上限（1=単一、3=複数許可時）
    static void StartAsync(HINSTANCE hInstance, int maxPinnedCount, ResultCallback onFinished);

    // 現在 UClock がピン留め管理しているウィンドウの生存・最前面状態を再集計する
    // ウィンドウが閉じられたり他アプリで解除された場合はリストから自動除去する
    static int PruneAndCountPinnedWindows();

    // 現在ピン留め中の生存ウィンドウ一覧（HWND と表示名）を取得する
    static std::vector<PinnedWindowEntry> GetTrackedPinnedWindows();

    // 指定した HWND のピン留めを解除する（hwndValue == 0 の場合は全件解除）
    static WindowPinOutcome UnpinWindowByHandle(uint64_t hwndValue, int& outRemainingCount);

    // ピック待機中であれば安全にキャンセルしてスレッドを終了する
    static void CancelIfActive();
};

} // namespace uclock::loader
