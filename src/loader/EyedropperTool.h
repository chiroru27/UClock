#pragma once

#include "common/ColorFormat.h"

#include <windows.h>
#include <array>
#include <cstdint>
#include <functional>
#include <string>

namespace uclock::loader {

constexpr int kEyedropperPaletteCount = 5;

enum class EyedropperOutcome {
    Cancelled = 0,
    PickedNewColor = 1,     // 時計以外をクリック -> 新規取得して選択パレットへ上書き
    CopiedExistingSlot = 2, // 時計領域をクリック -> 選択パレットの既存色をそのままコピー
};

struct EyedropperStartParams {
    int slotIndex = 0;         // 0..4（初期選択スロット）
    bool autoCopyOnPick = true;
    bool loopPalette = false;  // パレット 5 からさらに回したときにパレット 1 へループする
    bool showMagnifierByDefault = false; // 標準で拡大鏡を表示する（OFF 時は Shift 押下中のみ表示）
    EyedropperColorFormat copyFormat = EyedropperColorFormat::Hex; // クリップボードコピー＆表示書式
    int wheelEnterDir = 0;     // +1=上スクロール開始, -1=下スクロール開始, 0=その他
    bool hasClockRect = false;
    RECT clockRect{};          // スクリーン物理座標の時計領域（例外エリア）
    std::array<bool, kEyedropperPaletteCount> paletteHasColor{};
    std::array<uint32_t, kEyedropperPaletteCount> paletteRgb{};
    std::array<std::wstring, kEyedropperPaletteCount> paletteHex{};
};

// 画面上の任意ピクセルから色を取得するスポイトツール（高DPI・マルチモニター対応）
// 起動中もホイールでパレット 1〜5 を切替可能（スロット1から逆戻しでキャンセル）。
// 時計領域をクリックした場合は選択中パレットの既存色をコピー、それ以外は新規色を取得する。
class EyedropperTool {
public:
    using SlotChangedCallback = std::function<void(int newSlotIndex)>;
    using ResultCallback = std::function<void(
        EyedropperOutcome outcome,
        int slotIndex,
        uint32_t rgb24,
        const std::wstring& hexText)>;

    // スポイトモードを非同期スレッドで開始する（すでに実行中なら false を返し何もしない）
    static bool StartAsync(
        HINSTANCE hInstance,
        const EyedropperStartParams& params,
        SlotChangedCallback onSlotChanged,
        ResultCallback onFinished);

    // 実行中のスポイトがあれば安全にキャンセルして終了を待つ
    static void CancelIfActive();

    // ローダー側タッチパッド監視からの 2 本指スクロール delta を稼働中スポイトへ転送する
    static void PostTouchpadWheel(int delta);
};

} // namespace uclock::loader
