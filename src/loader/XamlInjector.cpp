#include "loader/XamlInjector.h"
#include "common/IpcProtocol.h"
#include "common/Logger.h"

#include <psapi.h>
#include <algorithm>
#include <cwctype>
#include <sstream>
#include <vector>

namespace uclock::loader {

namespace {

using PFN_InitializeXamlDiagnosticsEx = HRESULT(WINAPI*)(
    LPCWSTR endPointName,
    DWORD pid,
    LPCWSTR wszDllXamlDiagnostics,
    LPCWSTR wszTAPDllName,
    CLSID tapClsid,
    LPCWSTR wszInitializationData);

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return s;
}

std::wstring FormatHr(HRESULT hr) {
    std::wostringstream oss;
    oss << L"0x" << std::hex << std::uppercase << static_cast<unsigned long>(hr);
    return oss.str();
}

std::wstring GetSystemWindowsUiXamlPath() {
    wchar_t sysDir[MAX_PATH]{};
    const UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return L"Windows.UI.Xaml.dll";
    }
    return std::wstring(sysDir, len) + L"\\Windows.UI.Xaml.dll";
}

std::wstring ExtractFileNameLower(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    const std::wstring base = (pos == std::wstring::npos) ? path : path.substr(pos + 1);
    return ToLower(base);
}

} // namespace

DWORD XamlInjector::FindTaskbarExplorerPid() {
    HWND trayWnd = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!trayWnd) {
        return 0;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(trayWnd, &pid);
    return pid;
}

std::wstring XamlInjector::DetectXamlRuntimeDllPath(DWORD explorerPid) {
    HANDLE hProc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, explorerPid);
    if (!hProc) {
        Logger::Warn(L"explorer.exe のモジュール列挙権限を取得できませんでした。既定の Windows.UI.Xaml.dll を使用します。");
        return GetSystemWindowsUiXamlPath();
    }

    std::wstring detectedPath;
    std::vector<HMODULE> modules(1024);
    DWORD bytesNeeded = 0;

    if (EnumProcessModulesEx(
            hProc,
            modules.data(),
            static_cast<DWORD>(modules.size() * sizeof(HMODULE)),
            &bytesNeeded,
            LIST_MODULES_ALL)) {
        const size_t count = std::min<size_t>(modules.size(), bytesNeeded / sizeof(HMODULE));
        for (size_t i = 0; i < count; ++i) {
            wchar_t modPath[MAX_PATH]{};
            if (GetModuleFileNameExW(hProc, modules[i], modPath, MAX_PATH) > 0) {
                const std::wstring lower = ToLower(modPath);
                if (lower.ends_with(L"\\windows.ui.xaml.dll")) {
                    detectedPath = modPath;
                    break;
                }
            }
        }
    }

    CloseHandle(hProc);

    if (detectedPath.empty()) {
        detectedPath = GetSystemWindowsUiXamlPath();
        Logger::Info(L"XAML ランタイムは既定パスを使用します: " + detectedPath);
    } else {
        Logger::Info(L"explorer.exe 内の XAML ランタイムを検出: " + detectedPath);
    }

    return detectedPath;
}

LoadedCoreDllState XamlInjector::DetectLoadedCoreDllState(
    DWORD explorerPid,
    const std::wstring& targetCoreDllPath) {
    if (explorerPid == 0 || targetCoreDllPath.empty()) {
        return LoadedCoreDllState::None;
    }

    HANDLE hProc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, explorerPid);
    if (!hProc) {
        return LoadedCoreDllState::None;
    }

    const std::wstring targetBase = ExtractFileNameLower(targetCoreDllPath);
    bool sameFound = false;
    bool diffFound = false;
    std::wstring foundPath;
    std::vector<HMODULE> modules(1024);
    DWORD bytesNeeded = 0;

    if (EnumProcessModulesEx(
            hProc,
            modules.data(),
            static_cast<DWORD>(modules.size() * sizeof(HMODULE)),
            &bytesNeeded,
            LIST_MODULES_ALL)) {
        const size_t count = std::min<size_t>(modules.size(), bytesNeeded / sizeof(HMODULE));
        for (size_t i = 0; i < count; ++i) {
            wchar_t modPath[MAX_PATH]{};
            if (GetModuleFileNameExW(hProc, modules[i], modPath, MAX_PATH) > 0) {
                const std::wstring base = ExtractFileNameLower(modPath);
                if (base.starts_with(L"uclockcore") && base.ends_with(L".dll")) {
                    if (base != targetBase) {
                        diffFound = true;
                        foundPath = modPath;
                        break;
                    }
                    sameFound = true;
                    foundPath = modPath;
                }
            }
        }
    }

    CloseHandle(hProc);

    if (diffFound) {
        Logger::Info(
            L"explorer.exe (PID=" + std::to_wstring(explorerPid) +
            L") に別バージョンのコア DLL 残存を検出しました: " + foundPath);
        return LoadedCoreDllState::DifferentVersion;
    }
    if (sameFound) {
        Logger::Info(
            L"explorer.exe (PID=" + std::to_wstring(explorerPid) +
            L") に前回のコア DLL 残存を検出しました: " + foundPath);
        return LoadedCoreDllState::SameVersion;
    }
    return LoadedCoreDllState::None;
}

HRESULT XamlInjector::InjectTap(
    DWORD& explorerPid,
    const std::wstring& tapDllFullPath,
    int maxRetries) {
    if (explorerPid == 0) {
        Logger::Error(L"タスクバーを所有する explorer.exe の PID が見つかりません。");
        return E_INVALIDARG;
    }

    // TAP DLL の存在チェック
    const DWORD attrs = GetFileAttributesW(tapDllFullPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        Logger::Error(L"UClockCore.dll が見つかりません: " + tapDllFullPath);
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }

    const std::wstring xamlDiagDll = DetectXamlRuntimeDllPath(explorerPid);

    // ローカルプロセス側で Windows.UI.Xaml.dll から InitializeXamlDiagnosticsEx を解決
    HMODULE hXamlMod = LoadLibraryW(xamlDiagDll.c_str());
    if (!hXamlMod) {
        const DWORD err = GetLastError();
        Logger::Error(L"Windows.UI.Xaml.dll のロードに失敗しました: " + xamlDiagDll);
        return HRESULT_FROM_WIN32(err);
    }

    auto pfnInit = reinterpret_cast<PFN_InitializeXamlDiagnosticsEx>(
        GetProcAddress(hXamlMod, "InitializeXamlDiagnosticsEx"));
    if (!pfnInit) {
        const DWORD err = GetLastError();
        Logger::Error(L"InitializeXamlDiagnosticsEx エクスポートの取得に失敗しました。");
        FreeLibrary(hXamlMod);
        return HRESULT_FROM_WIN32(err);
    }

    HANDLE hReady = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, ipc::kReadyEventName);
    HANDLE hCleanupDone = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, ipc::kCleanupDoneEventName);

    constexpr int kMaxVisualDiagSlots = 2048;
    HRESULT hr = E_FAIL;
    HRESULT firstNonNotFoundHr = S_OK;
    bool attachedReady = false;

    for (int attempt = 1; attempt <= maxRetries && !attachedReady; ++attempt) {
        // リトライ中に explorer.exe が再起動して PID が変わった場合は最新 PID へ追従する
        if (attempt > 1) {
            const DWORD latestPid = FindTaskbarExplorerPid();
            if (latestPid == 0) {
                Sleep(1000);
                continue;
            }
            if (latestPid != explorerPid) {
                Logger::Info(
                    L"explorer.exe の PID 変化を検出しました: " +
                    std::to_wstring(explorerPid) + L" -> " + std::to_wstring(latestPid));
                explorerPid = latestPid;
            }
        }

        Logger::Info(
            L"XAML TAP 注入を試行中 (" + std::to_wstring(attempt) + L"/" +
            std::to_wstring(maxRetries) + L") PID=" + std::to_wstring(explorerPid));

        // Windows 側の仕様で VisualDiagConnectionN は explorer.exe 再起動まで再利用されず連番が進むため、
        // TranslucentTB 等との共存や複数回の通常再起動でも枯渇しないよう十分な上限まで探索する
        for (int connIdx = 1; connIdx <= kMaxVisualDiagSlots; ++connIdx) {
            const std::wstring endpoint = L"VisualDiagConnection" + std::to_wstring(connIdx);

            if (hReady) ResetEvent(hReady);
            if (hCleanupDone) ResetEvent(hCleanupDone);

            hr = pfnInit(
                endpoint.c_str(),
                explorerPid,
                xamlDiagDll.c_str(),
                tapDllFullPath.c_str(),
                ipc::kTapClsid,
                L"");

            if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) {
                continue;
            }

            if (FAILED(hr)) {
                if (SUCCEEDED(firstNonNotFoundHr)) {
                    firstNonNotFoundHr = hr;
                }
                Logger::Warn(endpoint + L" 注入失敗: hr=" + FormatHr(hr));
                continue;
            }

            Logger::Info(endpoint + L" への InitializeXamlDiagnosticsEx が成功しました。準備完了を待機します。");

            if (hReady && hCleanupDone) {
                HANDLE waitHandles[2] = { hReady, hCleanupDone };
                const DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, 5000);
                if (waitRes == WAIT_OBJECT_0) {
                    Logger::Info(endpoint + L" で UClockCore の接続準備が完了しました。");
                    attachedReady = true;
                    hr = S_OK;
                    break;
                }
                Logger::Warn(endpoint + L" では UClockCore の初期化が完了しませんでした。次のスロットを試行します。");
                hr = E_FAIL;
                if (SUCCEEDED(firstNonNotFoundHr)) {
                    firstNonNotFoundHr = hr;
                }
            } else {
                attachedReady = true;
                break;
            }
        }

        if (!attachedReady && attempt < maxRetries) {
            Sleep(1000);
        }
    }

    const HRESULT finalHr = attachedReady
        ? S_OK
        : (FAILED(firstNonNotFoundHr) ? firstNonNotFoundHr : (FAILED(hr) ? hr : E_FAIL));

    if (!attachedReady) {
        Logger::Error(
            L"すべての XAML エンドポイント (1.." + std::to_wstring(kMaxVisualDiagSlots) +
            L") で UClockCore.dll の接続に失敗しました: hr=" + FormatHr(finalHr) +
            L" / pid=" + std::to_wstring(explorerPid) +
            L" / xaml=" + xamlDiagDll +
            L" / dll=" + tapDllFullPath);
    }

    if (hCleanupDone) CloseHandle(hCleanupDone);
    if (hReady) CloseHandle(hReady);
    FreeLibrary(hXamlMod);
    return finalHr;
}

} // namespace uclock::loader
