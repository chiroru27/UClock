#pragma once

#include <windows.h>
#include <string>
#include <vector>

namespace uclock::loader {

// キートップバッジの描画スタイル
struct ShortcutKeycapStyle {
    COLORREF bgColor = RGB(255, 255, 255);      // バッジ背景色
    COLORREF borderColor = RGB(0, 120, 212);    // バッジ枠線色
    COLORREF textColor = RGB(0, 90, 158);       // テキスト・アイコン色
    int heightPx = 30;                          // キートップ高さ
    int minWidthPx = 30;                        // 最小幅（正方形基準）
    int padXPx = 10;                            // 横余白
    int gapPx = 6;                              // キートップ間の隙間
    int radiusPx = 6;                           // 角丸半径
    float borderWidthPx = 1.25f;                // 枠線太さ（0 で枠線なし）
    bool centerHorizontally = false;            // true=中央揃え / false=左揃え
};

// GDI+ を用いてショートカットのキートップバッジ群を描画する共通ヘルパー
// （設定タブの表示と入力モーダルダイアログの両方で統一デザインを共有する）
void DrawShortcutKeycaps(
    HDC hdc,
    const RECT& bounds,
    const std::vector<std::wstring>& tokens,
    HFONT font,
    const ShortcutKeycapStyle& style);

// 実際にキーを押してショートカットを記録するモーダルダイアログ（PowerToys 風）
// 確定時は outShortcut に正規化済みショートカット文字列（例: "Win+Shift+S"）を格納して true を返す
bool ShowShortcutCaptureDialog(
    HWND ownerHwnd,
    HINSTANCE hInstance,
    COLORREF accentColor,
    const std::wstring& initialShortcut,
    std::wstring& outShortcut);

} // namespace uclock::loader
