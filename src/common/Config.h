#pragma once

#include <string>
#include <windows.h>

namespace uclock {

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
