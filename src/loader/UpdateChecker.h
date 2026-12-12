#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace uclock::loader {

constexpr wchar_t kAppVersion[] = L"1.2.1";
constexpr wchar_t kRepoUrl[] = L"https://github.com/chiroru27/UClock";
constexpr wchar_t kReleasesUrl[] = L"https://github.com/chiroru27/UClock/releases";

struct UpdateCheckResult {
    bool success = false;
    bool hasUpdate = false;
    std::wstring latestTag;
    std::wstring releaseUrl;
    std::wstring assetName;
    std::wstring assetDownloadUrl;
    std::wstring errorMessage;
};

// GitHub Releases API から最新リリース情報を同期取得し、現在バージョンと比較する
UpdateCheckResult CheckLatestReleaseSync(const std::wstring& currentVersion = kAppVersion);

// 指定 HTTPS URL のファイルを一時ファイル経由で安全にダウンロードする
bool DownloadFileWithProgressSync(
    const std::wstring& url,
    const std::wstring& destPath,
    const std::atomic<bool>& cancelFlag,
    std::function<void(int percent, uint64_t receivedBytes, uint64_t totalBytes)> onProgress,
    std::wstring& outError);

// Windows 標準の「名前を付けて保存」ダイアログで ZIP 保存先を選択させる
bool PromptSaveZipPath(
    HWND ownerHwnd,
    const std::wstring& defaultFileName,
    std::wstring& outPath);

} // namespace uclock::loader
