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

HRESULT XamlInjector::InjectTap(
    DWORD explorerPid,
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

    HRESULT hr = E_FAIL;
    for (int attempt = 1; attempt <= maxRetries; ++attempt) {
        Logger::Info(
            L"XAML TAP 注入を試行中 (" + std::to_wstring(attempt) + L"/" +
            std::to_wstring(maxRetries) + L") PID=" + std::to_wstring(explorerPid));

        hr = pfnInit(
            ipc::kXamlDiagEndpoint,
            explorerPid,
            xamlDiagDll.c_str(),
            tapDllFullPath.c_str(),
            ipc::kTapClsid,
            L"");

        if (SUCCEEDED(hr)) {
            Logger::Info(L"InitializeXamlDiagnosticsEx が成功しました。");
            break;
        }

        Logger::Warn(L"InitializeXamlDiagnosticsEx 失敗: hr=" + FormatHr(hr));
        if (attempt < maxRetries) {
            Sleep(1000);
        }
    }

    FreeLibrary(hXamlMod);
    return hr;
}

} // namespace uclock::loader
