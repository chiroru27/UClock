#include "common/Logger.h"

#include <windows.h>
#include <cwchar>
#include <fstream>
#include <mutex>
#include <sstream>
#include <iomanip>

namespace uclock {

namespace {
std::mutex g_logMutex;
std::wstring g_logPath;
bool g_logEnabled = false;
constexpr ULONGLONG kMaxLogFileBytes = 1024ULL * 1024ULL; // 1MB 上限

// ログファイルが上限サイズを超えていれば切り詰めて肥大化を防止
void TrimLogIfOversized(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        return;
    }
    const ULONGLONG size =
        (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | static_cast<ULONGLONG>(fad.nFileSizeLow);
    if (size >= kMaxLogFileBytes) {
        std::ofstream trunc(path, std::ios::binary | std::ios::trunc);
    }
}

// UTF-16 -> UTF-8 変換（ログファイルの文字化け防止）
std::string WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    int sizeNeeded = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (sizeNeeded <= 0) return {};
    std::string utf8(static_cast<size_t>(sizeNeeded), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), utf8.data(), sizeNeeded, nullptr, nullptr);
    return utf8;
}
} // namespace

void Logger::Initialize(const std::wstring& logFilePath, bool enabled) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logPath = logFilePath;
    g_logEnabled = enabled;
    if (g_logEnabled && !g_logPath.empty()) {
        TrimLogIfOversized(g_logPath);
    }
}

void Logger::SetEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logEnabled = enabled;
}

void Logger::Info(const std::wstring& message) {
    Write(L"INFO", message);
}

void Logger::Warn(const std::wstring& message) {
    Write(L"WARN", message);
}

void Logger::Error(const std::wstring& message) {
    Write(L"ERROR", message);
}

void Logger::Write(const wchar_t* level, const std::wstring& message) {
    std::lock_guard<std::mutex> lock(g_logMutex);

    SYSTEMTIME st{};
    GetLocalTime(&st);

    std::wostringstream oss;
    oss << L"["
        << std::setfill(L'0')
        << std::setw(4) << st.wYear << L"-"
        << std::setw(2) << st.wMonth << L"-"
        << std::setw(2) << st.wDay << L" "
        << std::setw(2) << st.wHour << L":"
        << std::setw(2) << st.wMinute << L":"
        << std::setw(2) << st.wSecond << L"."
        << std::setw(3) << st.wMilliseconds
        << L"] [" << level << L"] [PID:" << GetCurrentProcessId()
        << L" TID:" << GetCurrentThreadId() << L"] "
        << message << L"\n";

    const std::wstring line = oss.str();

    // デバッガ（DebugView 等）には常に出力
    OutputDebugStringW(line.c_str());

    // 重大エラー（ERROR）は EnableLog=0 でもトラブル調査用に uclock.log へ必ず出力する
    const bool isError = (level && std::wcscmp(level, L"ERROR") == 0);
    if ((!g_logEnabled && !isError) || g_logPath.empty()) {
        return;
    }

    try {
        if (!g_logEnabled && isError) {
            TrimLogIfOversized(g_logPath);
        }
        std::ofstream ofs(g_logPath, std::ios::binary | std::ios::app);
        if (ofs.is_open()) {
            const std::string utf8 = WideToUtf8(line);
            ofs.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
        }
    } catch (...) {
        // ログ出力失敗でホストプロセスを絶対に落とさない
    }
}

} // namespace uclock
