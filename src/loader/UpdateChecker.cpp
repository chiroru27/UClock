#include "loader/UpdateChecker.h"

#include <commdlg.h>
#include <knownfolders.h>
#include <shlobj.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <iterator>
#include <vector>

namespace uclock::loader {

namespace {

struct WinHttpHandle {
    HINTERNET handle = nullptr;
    ~WinHttpHandle() {
        if (handle) {
            WinHttpCloseHandle(handle);
        }
    }
    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET h) : handle(h) {}
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
};

// Cancel() による別スレッドからの即時中断と二重クローズ防止を両立するリクエストハンドルガード
struct CancellableRequestHandle {
    HINTERNET handle = nullptr;
    UpdateCancelContext* cancelCtx = nullptr;

    CancellableRequestHandle(HINTERNET h, UpdateCancelContext* ctx) : cancelCtx(ctx) {
        if (!h) {
            return;
        }
        if (cancelCtx) {
            if (cancelCtx->AttachRequest(h)) {
                handle = h;
            }
        } else {
            handle = h;
        }
    }

    ~CancellableRequestHandle() {
        if (!handle) {
            return;
        }
        if (cancelCtx) {
            cancelCtx->CloseAttachedRequest(handle);
        } else {
            WinHttpCloseHandle(handle);
        }
        handle = nullptr;
    }

    CancellableRequestHandle(const CancellableRequestHandle&) = delete;
    CancellableRequestHandle& operator=(const CancellableRequestHandle&) = delete;
};

bool EndsWithWideCaseInsensitive(const std::wstring& s, const wchar_t* suffix) {
    const size_t sufLen = std::wcslen(suffix);
    if (s.size() < sufLen) return false;
    return _wcsicmp(s.c_str() + (s.size() - sufLen), suffix) == 0;
}

bool StartsWithWideCaseInsensitive(const std::wstring& s, const wchar_t* prefix) {
    const size_t preLen = std::wcslen(prefix);
    if (s.size() < preLen) return false;
    return _wcsnicmp(s.c_str(), prefix, preLen) == 0;
}

// GitHub の公式リリースページ URL（HTTPS + github.com + 本リポジトリ配下）かを検証する
bool IsAllowedGitHubReleaseUrl(const std::wstring& url) {
    if (url.empty()) {
        return false;
    }
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256]{};
    wchar_t pathBuf[2048]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc) ||
        uc.nScheme != INTERNET_SCHEME_HTTPS) {
        return false;
    }
    if (_wcsicmp(hostBuf, L"github.com") != 0) {
        return false;
    }
    const std::wstring path(pathBuf);
    return StartsWithWideCaseInsensitive(path, L"/chiroru27/UClock/") ||
           _wcsicmp(path.c_str(), L"/chiroru27/UClock") == 0;
}

// ダウンロード先ホストが GitHub 公式ドメイン（github.com または *.githubusercontent.com）かを検証する
bool IsAllowedGitHubDownloadHost(const std::wstring& host) {
    if (host.empty()) {
        return false;
    }
    if (_wcsicmp(host.c_str(), L"github.com") == 0) {
        return true;
    }
    constexpr wchar_t kSuffix[] = L".githubusercontent.com";
    return host.size() > (std::size(kSuffix) - 1) &&
           EndsWithWideCaseInsensitive(host, kSuffix);
}

bool IsAllowedGitHubDownloadUrl(const std::wstring& url) {
    if (url.empty()) {
        return false;
    }
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256]{};
    wchar_t pathBuf[2048]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc) ||
        uc.nScheme != INTERNET_SCHEME_HTTPS) {
        return false;
    }
    return IsAllowedGitHubDownloadHost(hostBuf);
}

std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

// JSON 文字列リテラル（先頭 '"' の直後から終了 '"' まで）を読み取る
bool ParseJsonStringAt(const std::string& json, size_t quotePos, std::string& outVal, size_t& outNextPos) {
    if (quotePos >= json.size() || json[quotePos] != '"') {
        return false;
    }
    std::string result;
    size_t i = quotePos + 1;
    while (i < json.size()) {
        const char ch = json[i++];
        if (ch == '"') {
            outVal = std::move(result);
            outNextPos = i;
            return true;
        }
        if (ch == '\\' && i < json.size()) {
            const char esc = json[i++];
            switch (esc) {
            case '"':  result.push_back('"');  break;
            case '\\': result.push_back('\\'); break;
            case '/':  result.push_back('/');  break;
            case 'b':  result.push_back('\b'); break;
            case 'f':  result.push_back('\f'); break;
            case 'n':  result.push_back('\n'); break;
            case 'r':  result.push_back('\r'); break;
            case 't':  result.push_back('\t'); break;
            case 'u':
                // \uXXXX は簡易スキップ（URL・タグ名には基本 ASCII のみ）
                if (i + 4 <= json.size()) {
                    i += 4;
                }
                break;
            default:
                result.push_back(esc);
                break;
            }
        } else {
            result.push_back(ch);
        }
    }
    return false;
}

// JSON の指定範囲からキーに対応する文字列値を抽出する
bool ExtractJsonStringField(
    const std::string& json,
    size_t startPos,
    size_t endPos,
    const char* key,
    std::string& outVal,
    size_t* outAfterPos = nullptr) {
    const std::string pattern = std::string("\"") + key + "\"";
    const size_t limit = std::min(endPos, json.size());
    size_t pos = startPos;
    while (pos < limit) {
        pos = json.find(pattern, pos);
        if (pos == std::string::npos || pos >= limit) {
            return false;
        }
        size_t p = pos + pattern.size();
        while (p < limit && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) {
            ++p;
        }
        if (p < limit && json[p] == ':') {
            ++p;
            while (p < limit && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) {
                ++p;
            }
            size_t nextPos = p;
            if (p < limit && json[p] == '"' && ParseJsonStringAt(json, p, outVal, nextPos)) {
                if (outAfterPos) *outAfterPos = nextPos;
                return true;
            }
        }
        pos += pattern.size();
    }
    return false;
}

// "v1.2.1" / "1.2.1" のようなバージョン文字列を [major, minor, patch] へ分解する
std::array<int, 3> ParseSemVer(const std::wstring& text) {
    std::array<int, 3> ver{ 0, 0, 0 };
    size_t idx = 0;
    while (idx < text.size() && !std::iswdigit(text[idx])) {
        ++idx;
    }
    for (int part = 0; part < 3 && idx < text.size(); ++part) {
        int val = 0;
        bool hasDigit = false;
        while (idx < text.size() && std::iswdigit(text[idx])) {
            val = val * 10 + (text[idx] - L'0');
            ++idx;
            hasDigit = true;
        }
        if (!hasDigit) break;
        ver[static_cast<size_t>(part)] = val;
        if (idx < text.size() && text[idx] == L'.') {
            ++idx;
        } else {
            break;
        }
    }
    return ver;
}

bool IsNewerVersion(const std::wstring& latest, const std::wstring& current) {
    const auto l = ParseSemVer(latest);
    const auto c = ParseSemVer(current);
    for (size_t i = 0; i < 3; ++i) {
        if (l[i] != c[i]) {
            return l[i] > c[i];
        }
    }
    return false;
}

bool EndsWithCaseInsensitive(const std::string& s, const char* suffix) {
    const size_t sufLen = std::strlen(suffix);
    if (s.size() < sufLen) return false;
    return _stricmp(s.c_str() + (s.size() - sufLen), suffix) == 0;
}

HINTERNET OpenWinHttpSession() {
    const std::wstring ua = std::wstring(L"UClock/") + kAppVersion;
    HINTERNET h = WinHttpOpen(
        ua.c_str(),
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (!h) {
        h = WinHttpOpen(
            ua.c_str(),
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
    }
    if (h) {
        WinHttpSetTimeouts(h, 5000, 8000, 8000, 12000);
    }
    return h;
}

} // namespace

void UpdateCancelContext::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_.store(false);
    activeRequest_ = nullptr;
}

void UpdateCancelContext::Cancel() {
    HINTERNET toClose = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_.store(true);
        toClose = static_cast<HINTERNET>(activeRequest_);
        activeRequest_ = nullptr;
    }
    if (toClose) {
        WinHttpCloseHandle(toClose);
    }
}

bool UpdateCancelContext::AttachRequest(void* hRequest) {
    if (!hRequest) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!cancelled_.load()) {
            activeRequest_ = hRequest;
            return true;
        }
    }
    // 登録時点で既にキャンセル要求が来ていた場合は即座に閉じる
    WinHttpCloseHandle(static_cast<HINTERNET>(hRequest));
    return false;
}

void UpdateCancelContext::CloseAttachedRequest(void* hRequest) {
    if (!hRequest) {
        return;
    }
    HINTERNET toClose = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (activeRequest_ == hRequest) {
            toClose = static_cast<HINTERNET>(activeRequest_);
            activeRequest_ = nullptr;
        }
    }
    if (toClose) {
        WinHttpCloseHandle(toClose);
    }
}

UpdateCheckResult CheckLatestReleaseSync(
    const std::wstring& currentVersion,
    UpdateCancelContext* cancelCtx) {
    UpdateCheckResult res;
    res.releaseUrl = kReleasesUrl;

    if (cancelCtx && cancelCtx->IsCancelled()) {
        res.errorMessage = L"確認を中止しました。";
        return res;
    }

    WinHttpHandle hSession(OpenWinHttpSession());
    if (!hSession.handle) {
        res.errorMessage = L"HTTP セッションの初期化に失敗しました。";
        return res;
    }

    WinHttpHandle hConnect(WinHttpConnect(
        hSession.handle,
        L"api.github.com",
        INTERNET_DEFAULT_HTTPS_PORT,
        0));
    if (!hConnect.handle) {
        res.errorMessage = L"GitHub サーバーへ接続できませんでした。";
        return res;
    }

    CancellableRequestHandle hRequest(
        WinHttpOpenRequest(
            hConnect.handle,
            L"GET",
            L"/repos/chiroru27/UClock/releases/latest",
            nullptr,
            WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            WINHTTP_FLAG_SECURE),
        cancelCtx);
    if (!hRequest.handle) {
        res.errorMessage = (cancelCtx && cancelCtx->IsCancelled())
            ? L"確認を中止しました。"
            : L"リクエストの作成に失敗しました。";
        return res;
    }

    const wchar_t* headers =
        L"Accept: application/vnd.github+json\r\n"
        L"X-GitHub-Api-Version: 2022-11-28\r\n";
    if (!WinHttpSendRequest(
            hRequest.handle,
            headers,
            static_cast<DWORD>(-1L),
            WINHTTP_NO_REQUEST_DATA,
            0,
            0,
            0) ||
        !WinHttpReceiveResponse(hRequest.handle, nullptr)) {
        res.errorMessage = (cancelCtx && cancelCtx->IsCancelled())
            ? L"確認を中止しました。"
            : L"通信に失敗しました（ネットワーク接続をご確認ください）。";
        return res;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    if (!WinHttpQueryHeaders(
            hRequest.handle,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &statusCode,
            &statusSize,
            WINHTTP_NO_HEADER_INDEX) ||
        statusCode != 200) {
        if (cancelCtx && cancelCtx->IsCancelled()) {
            res.errorMessage = L"確認を中止しました。";
        } else if (statusCode == 404) {
            res.errorMessage = L"公開リリースがまだ見つかりませんでした（HTTP 404）。";
        } else {
            res.errorMessage = L"GitHub から最新情報を取得できませんでした（HTTP " + std::to_wstring(statusCode) + L"）。";
        }
        return res;
    }

    std::string body;
    constexpr size_t kMaxBodyBytes = 256 * 1024;
    for (;;) {
        if (cancelCtx && cancelCtx->IsCancelled()) {
            res.errorMessage = L"確認を中止しました。";
            return res;
        }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hRequest.handle, &avail) || avail == 0) {
            break;
        }
        const size_t toRead = std::min<size_t>(avail, 16384);
        if (body.size() + toRead > kMaxBodyBytes) {
            break;
        }
        const size_t prevSize = body.size();
        body.resize(prevSize + toRead);
        DWORD readBytes = 0;
        if (!WinHttpReadData(hRequest.handle, body.data() + prevSize, static_cast<DWORD>(toRead), &readBytes) || readBytes == 0) {
            body.resize(prevSize);
            break;
        }
        body.resize(prevSize + readBytes);
    }

    if (cancelCtx && cancelCtx->IsCancelled()) {
        res.errorMessage = L"確認を中止しました。";
        return res;
    }

    std::string tagUtf8;
    if (!ExtractJsonStringField(body, 0, body.size(), "tag_name", tagUtf8) || tagUtf8.empty()) {
        res.errorMessage = L"リリース情報の解析に失敗しました。";
        return res;
    }
    res.latestTag = Utf8ToWide(tagUtf8);

    std::string htmlUrlUtf8;
    if (ExtractJsonStringField(body, 0, body.size(), "html_url", htmlUrlUtf8) && !htmlUrlUtf8.empty()) {
        const std::wstring candidateUrl = Utf8ToWide(htmlUrlUtf8);
        if (IsAllowedGitHubReleaseUrl(candidateUrl)) {
            res.releaseUrl = candidateUrl;
        }
    }

    // "assets" 配列から .zip アセットのファイル名と直接ダウンロード URL を取得
    const size_t assetsPos = body.find("\"assets\"");
    if (assetsPos != std::string::npos) {
        size_t scanPos = assetsPos;
        while (scanPos < body.size()) {
            std::string assetNameUtf8;
            size_t afterName = scanPos;
            if (!ExtractJsonStringField(body, scanPos, body.size(), "name", assetNameUtf8, &afterName)) {
                break;
            }
            std::string dlUrlUtf8;
            size_t afterUrl = afterName;
            if (ExtractJsonStringField(body, afterName, body.size(), "browser_download_url", dlUrlUtf8, &afterUrl)) {
                const std::wstring candidateDl = Utf8ToWide(dlUrlUtf8);
                if (EndsWithCaseInsensitive(assetNameUtf8, ".zip") && IsAllowedGitHubDownloadUrl(candidateDl)) {
                    res.assetName = Utf8ToWide(assetNameUtf8);
                    res.assetDownloadUrl = candidateDl;
                    break;
                }
                scanPos = afterUrl;
            } else {
                break;
            }
        }
    }

    res.hasUpdate = IsNewerVersion(res.latestTag, currentVersion);
    res.success = true;
    return res;
}

bool DownloadFileWithProgressSync(
    const std::wstring& url,
    const std::wstring& destPath,
    UpdateCancelContext& cancelCtx,
    std::function<void(int percent, uint64_t receivedBytes, uint64_t totalBytes)> onProgress,
    std::wstring& outError) {
    outError.clear();
    if (url.empty() || destPath.empty()) {
        outError = L"ダウンロード先が指定されていません。";
        return false;
    }

    if (cancelCtx.IsCancelled()) {
        outError = L"ダウンロードを中止しました。";
        return false;
    }

    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256]{};
    wchar_t pathBuf[2048]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc) ||
        uc.nScheme != INTERNET_SCHEME_HTTPS ||
        !IsAllowedGitHubDownloadHost(hostBuf)) {
        outError = L"安全な GitHub HTTPS ダウンロード URL ではありません。";
        return false;
    }

    WinHttpHandle hSession(OpenWinHttpSession());
    if (!hSession.handle) {
        outError = L"HTTP セッションの初期化に失敗しました。";
        return false;
    }

    // ダウンロード時は受信タイムアウトを長めに設定
    WinHttpSetTimeouts(hSession.handle, 5000, 10000, 10000, 30000);

    WinHttpHandle hConnect(WinHttpConnect(hSession.handle, hostBuf, uc.nPort, 0));
    if (!hConnect.handle) {
        outError = L"ダウンロードサーバーへ接続できませんでした。";
        return false;
    }

    CancellableRequestHandle hRequest(
        WinHttpOpenRequest(
            hConnect.handle,
            L"GET",
            pathBuf,
            nullptr,
            WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            WINHTTP_FLAG_SECURE),
        &cancelCtx);
    if (!hRequest.handle) {
        outError = cancelCtx.IsCancelled()
            ? L"ダウンロードを中止しました。"
            : L"ダウンロードリクエストの作成に失敗しました。";
        return false;
    }

    // GitHub Releases の 302 リダイレクト先へ自動追従する（HTTPS -> HTTP のダウングレードは拒否）
    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(hRequest.handle, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

    if (!WinHttpSendRequest(
            hRequest.handle,
            WINHTTP_NO_ADDITIONAL_HEADERS,
            0,
            WINHTTP_NO_REQUEST_DATA,
            0,
            0,
            0) ||
        !WinHttpReceiveResponse(hRequest.handle, nullptr)) {
        outError = cancelCtx.IsCancelled()
            ? L"ダウンロードを中止しました。"
            : L"ダウンロードの開始に失敗しました（ネットワーク接続をご確認ください）。";
        return false;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    if (!WinHttpQueryHeaders(
            hRequest.handle,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &statusCode,
            &statusSize,
            WINHTTP_NO_HEADER_INDEX) ||
        statusCode != 200) {
        outError = cancelCtx.IsCancelled()
            ? L"ダウンロードを中止しました。"
            : (L"ファイルの取得に失敗しました（HTTP " + std::to_wstring(statusCode) + L"）。");
        return false;
    }

    uint64_t totalBytes = 0;
    wchar_t lenBuf[64]{};
    DWORD lenBufSize = sizeof(lenBuf);
    if (WinHttpQueryHeaders(
            hRequest.handle,
            WINHTTP_QUERY_CONTENT_LENGTH,
            WINHTTP_HEADER_NAME_BY_INDEX,
            lenBuf,
            &lenBufSize,
            WINHTTP_NO_HEADER_INDEX)) {
        try {
            totalBytes = std::stoull(lenBuf);
        } catch (...) {
            totalBytes = 0;
        }
    }

    constexpr uint64_t kMaxDownloadBytes = 64ULL * 1024ULL * 1024ULL; // 64MB 上限
    if (totalBytes > kMaxDownloadBytes) {
        outError = L"ダウンロード対象のサイズが想定上限を超えています。";
        return false;
    }

    // 途中失敗で壊れたファイルが残らないよう一時ファイル (.part) へ保存する
    const std::wstring partPath = destPath + L".part";
    HANDLE hFile = CreateFileW(
        partPath.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        outError = L"保存先ファイルを作成できませんでした（書き込み権限をご確認ください）。";
        return false;
    }

    std::vector<BYTE> buffer(16384);
    uint64_t receivedBytes = 0;
    int lastPercent = -1;
    bool ok = true;

    for (;;) {
        if (cancelCtx.IsCancelled()) {
            ok = false;
            outError = L"ダウンロードを中止しました。";
            break;
        }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hRequest.handle, &avail)) {
            ok = false;
            outError = cancelCtx.IsCancelled()
                ? L"ダウンロードを中止しました。"
                : L"ダウンロード中に通信エラーが発生しました。";
            break;
        }
        if (avail == 0) {
            break;
        }
        const DWORD toRead = static_cast<DWORD>(std::min<size_t>(avail, buffer.size()));
        DWORD readBytes = 0;
        if (!WinHttpReadData(hRequest.handle, buffer.data(), toRead, &readBytes)) {
            ok = false;
            outError = cancelCtx.IsCancelled()
                ? L"ダウンロードを中止しました。"
                : L"データの読み取りに失敗しました。";
            break;
        }
        if (readBytes == 0) {
            break;
        }
        DWORD written = 0;
        if (!WriteFile(hFile, buffer.data(), readBytes, &written, nullptr) || written != readBytes) {
            ok = false;
            outError = L"ファイルへの書き込みに失敗しました。";
            break;
        }
        receivedBytes += written;
        if (receivedBytes > kMaxDownloadBytes) {
            ok = false;
            outError = L"ダウンロードサイズが上限を超えたため中止しました。";
            break;
        }
        if (onProgress) {
            const int pct = (totalBytes > 0)
                ? static_cast<int>(std::min<uint64_t>(100, (receivedBytes * 100) / totalBytes))
                : -1;
            if (pct != lastPercent || pct < 0) {
                lastPercent = pct;
                onProgress(pct, receivedBytes, totalBytes);
            }
        }
    }

    CloseHandle(hFile);

    if (ok && receivedBytes == 0) {
        ok = false;
        outError = L"ダウンロードされたファイルが空でした。";
    }

    if (!ok) {
        DeleteFileW(partPath.c_str());
        return false;
    }

    if (!MoveFileExW(partPath.c_str(), destPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(partPath.c_str());
        outError = L"保存先ファイルへの置き換えに失敗しました。";
        return false;
    }

    return true;
}

bool PromptSaveZipPath(
    HWND ownerHwnd,
    const std::wstring& defaultFileName,
    std::wstring& outPath) {
    outPath.clear();

    std::wstring initDir;
    PWSTR knownDownloads = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &knownDownloads)) && knownDownloads) {
        initDir = knownDownloads;
        CoTaskMemFree(knownDownloads);
    }

    wchar_t fileBuf[MAX_PATH]{};
    const std::wstring defName = defaultFileName.empty() ? L"UClock-win-x64.zip" : defaultFileName;
    wcsncpy_s(fileBuf, defName.c_str(), _TRUNCATE);

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = ownerHwnd;
    ofn.lpstrFilter = L"ZIP アーカイブ (*.zip)\0*.zip\0すべてのファイル (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(fileBuf));
    ofn.lpstrInitialDir = initDir.empty() ? nullptr : initDir.c_str();
    ofn.lpstrDefExt = L"zip";
    ofn.lpstrTitle = L"最新版の保存先を選択";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (!GetSaveFileNameW(&ofn)) {
        return false;
    }

    outPath = fileBuf;
    return !outPath.empty();
}

} // namespace uclock::loader
