#pragma once

#include <string>

namespace uclock {

// シンプルなファイル＆デバッガ出力ロガー
class Logger {
public:
    // ログ出力先の初期化（dll/exe と同階層の uclock.log）
    static void Initialize(const std::wstring& logFilePath, bool enabled);
    static void SetEnabled(bool enabled);

    static void Info(const std::wstring& message);
    static void Warn(const std::wstring& message);
    static void Error(const std::wstring& message);

private:
    static void Write(const wchar_t* level, const std::wstring& message);
};

} // namespace uclock
