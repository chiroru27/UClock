#pragma once

#include <array>
#include <string>
#include <vector>
#include <windows.h>

namespace uclock {

// 定型テキスト（スニペット）スロット 1 件分の定義
struct SnippetSlot {
    std::wstring icon; // 表示アイコン（絵文字または 1〜2 文字）
    std::wstring text; // 定型文または日時フォーマット（改行は \n）
};

constexpr int kMinSnippetSlots = 1;
constexpr int kMaxSnippetSlots = 5;
constexpr int kColorPaletteSlots = 5;

// ポータブル設定ファイル (uclock.ini) の設定値構造体
struct UClockConfig {
    // [Format]
    std::wstring pattern = L"yyyy/mm/dd(ddd)\\nHH:nn:ss";
    std::wstring locale = L"ja";
    int updateIntervalMs = 500;

    // [Style]
    std::wstring fontFamily = L"Segoe UI Variable Small";
    double fontSize = 11.0;
    double lineHeight = 12.0;
    std::wstring fontWeight = L"Normal";
    double marginLeft = 0.0;
    double marginTop = 0.0;
    double marginRight = 0.0;
    double marginBottom = 0.0;
    bool relaxParentClip = true;
    bool reserveBadgeSpace = true; // ステータスバッジ用の余白を常に確保する（横揺れ防止）

    // [QuickAction]
    // DoubleClickAction: None / OpenSettings / CopySnippet / StartTimer / ExecuteShortcut / ToggleCaffeine / StartEyedropper / StartWindowPin
    std::wstring doubleClickAction = L"OpenSettings";
    bool doubleClickSuppressNotification = true; // ダブルクリック時の操作を優先（1回目のクリックをフックして220ms保留）
    int timerMinutes = 25;
    // WheelUpAction / WheelDownAction: None / Timer / Snippet / Shortcut / Caffeine / Eyedropper / WindowPin
    std::wstring wheelUpAction = L"None";
    std::wstring wheelDownAction = L"None";
    int wheelStepMinutes = 1;
    bool enableTimerNotification = true;
    bool confirmTimerCancel = false;
    bool snippetLoop = false; // 末尾から先頭へループするか（既定: false = 末尾で停止）
    std::vector<SnippetSlot> snippetSlots = {
        { L"\uE823", L"yyyy/mm/dd(ddd) HH:nn:ss" }
    };
    std::wstring shortcutKeys = L"Win+Tab";
    int chargeThreshold = 480;         // 4 ノッチ相当 (120 * 4、ショートカット・カフェイン共通)
    bool chargePreventRepeat = true;   // チャージ発火後、カーソルを外すまで連続発動を防止する
    std::wstring accentColorMode = L"System"; // System / Custom
    std::wstring accentColorHex = L"#0078D4"; // #RRGGBB 形式
    int caffeineMaxMinutes = 60; // 0=無制限(∞), 30, 60(既定1時間), 120, 180, 240, 300
    bool eyedropperAutoCopy = true; // スポイト取得時に自動でクリップボードへコピー
    bool eyedropperLoop = false;    // スポイトのパレット末尾から先頭へループする（既定: false = 末尾で停止）
    bool eyedropperShowMagnifier = false; // スポイト時に標準で拡大鏡を表示する（既定: false = Shift 押下中のみ表示）
    std::wstring eyedropperCopyFormat = L"Hex"; // スポイトのコピー書式 (Hex / HexLiteral / Rgb / Hsl / Hsv / CssModernRgb)
    bool windowPinAllowMultiple = false; // 複数ウィンドウの同時ピン留めを許可（OFF=1件まで / ON=最大3件）
    std::array<std::wstring, kColorPaletteSlots> colorPalette{}; // カラーパレット 5 色 (#RRGGBB または空)

    // コンテキストメニュー表示設定（チェック ON の機能のみ表示）
    bool menuShowSnippet = false;
    bool menuShowTimer = true;
    bool menuShowShortcut = false;
    bool menuShowCaffeine = false;
    bool menuShowEyedropper = false;
    bool menuShowWindowPin = false;

    // [Advanced]
    std::wstring targetElementName;
    bool enableLog = false;
    bool dumpVisualTree = false;
};

class ConfigManager {
public:
    // 指定モジュール（EXE または DLL）が置かれているディレクトリパスを取得
    static std::wstring GetModuleDirectory(HMODULE moduleHandle);

    // uclock.ini のフルパスを取得
    static std::wstring GetIniPath(HMODULE moduleHandle);

    // uclock.ini を読み込む（ファイルが無い場合はデフォルト値を返す）
    static UClockConfig Load(const std::wstring& iniPath);

    // uclock.ini を UTF-8 で保存する（既存 [Advanced] 項目も含めて出力）
    static bool Save(const std::wstring& iniPath, const UClockConfig& cfg);

    // uclock.ini が未存在の場合のみ、埋め込みリソース（または既定値）から自動生成する
    static bool EnsureDefaultIniExists(
        const std::wstring& iniPath,
        HMODULE moduleHandle,
        int resourceId);
};

} // namespace uclock
