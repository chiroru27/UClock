#include "common/StartupManager.h"
#include "common/Logger.h"

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

namespace uclock {

namespace {

std::wstring GetParentDirectory(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return {};
    }
    return path.substr(0, pos);
}

std::wstring NormalizeFullPath(const std::wstring& path) {
    if (path.empty()) return {};
    const DWORD needed = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (needed == 0) return path;
    std::wstring buf(needed, L'\0');
    const DWORD len = GetFullPathNameW(path.c_str(), needed, buf.data(), nullptr);
    if (len == 0 || len >= needed) return path;
    buf.resize(len);
    return buf;
}

bool ResolveShortcutTargetPath(const std::wstring& lnkPath, std::wstring& outTargetPath) {
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool needCoUninit = (coHr == S_OK || coHr == S_FALSE);
    if (FAILED(coHr) && coHr != RPC_E_CHANGED_MODE) {
        return false;
    }

    bool ok = false;
    IShellLinkW* shellLink = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shellLink))) &&
        shellLink) {
        IPersistFile* persistFile = nullptr;
        if (SUCCEEDED(shellLink->QueryInterface(IID_PPV_ARGS(&persistFile))) && persistFile) {
            if (SUCCEEDED(persistFile->Load(lnkPath.c_str(), STGM_READ))) {
                wchar_t targetBuf[MAX_PATH]{};
                if (SUCCEEDED(shellLink->GetPath(targetBuf, MAX_PATH, nullptr, SLGP_RAWPATH)) &&
                    targetBuf[0] != L'\0') {
                    outTargetPath = targetBuf;
                    ok = true;
                }
            }
            persistFile->Release();
        }
        shellLink->Release();
    }

    if (needCoUninit) {
        CoUninitialize();
    }
    return ok;
}

} // namespace

std::wstring StartupManager::GetShortcutPath() {
    PWSTR startupDir = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_Startup, 0, nullptr, &startupDir);
    if (FAILED(hr) || !startupDir) {
        return {};
    }
    std::wstring path(startupDir);
    CoTaskMemFree(startupDir);

    if (!path.empty() && path.back() != L'\\') {
        path.push_back(L'\\');
    }
    path += L"UClock.lnk";
    return path;
}

bool StartupManager::IsEnabled(const std::wstring& expectedExePath) {
    const std::wstring lnkPath = GetShortcutPath();
    if (lnkPath.empty()) {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(lnkPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }

    if (expectedExePath.empty()) {
        return true;
    }

    // フォルダ移動後に古い場所を指すショートカットが残っている場合は未登録扱いとする
    std::wstring targetPath;
    if (!ResolveShortcutTargetPath(lnkPath, targetPath)) {
        return false;
    }
    const std::wstring normTarget = NormalizeFullPath(targetPath);
    const std::wstring normExpected = NormalizeFullPath(expectedExePath);
    return (_wcsicmp(normTarget.c_str(), normExpected.c_str()) == 0);
}

bool StartupManager::SetEnabled(const std::wstring& exeFullPath, bool enable) {
    const std::wstring lnkPath = GetShortcutPath();
    if (lnkPath.empty()) {
        Logger::Error(L"スタートアップフォルダのパス取得に失敗しました。");
        return false;
    }

    if (!enable) {
        if (!IsEnabled()) {
            return true;
        }
        if (DeleteFileW(lnkPath.c_str())) {
            Logger::Info(L"スタートアップ登録を解除しました: " + lnkPath);
            return true;
        }
        Logger::Error(L"スタートアップショートカットの削除に失敗しました: " + lnkPath);
        return false;
    }

    if (exeFullPath.empty()) {
        return false;
    }

    // 既存スレッドが MTA / STA どちらで初期化済みでも安全に動作するよう考慮
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool needCoUninit = (coHr == S_OK || coHr == S_FALSE);
    if (FAILED(coHr) && coHr != RPC_E_CHANGED_MODE) {
        Logger::Error(L"スタートアップ登録の COM 初期化に失敗しました。");
        return false;
    }

    bool succeeded = false;
    IShellLinkW* shellLink = nullptr;
    HRESULT hr = CoCreateInstance(
        CLSID_ShellLink,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&shellLink));

    if (SUCCEEDED(hr) && shellLink) {
        shellLink->SetPath(exeFullPath.c_str());
        shellLink->SetIconLocation(exeFullPath.c_str(), 0);

        const std::wstring workDir = GetParentDirectory(exeFullPath);
        if (!workDir.empty()) {
            shellLink->SetWorkingDirectory(workDir.c_str());
        }
        shellLink->SetDescription(L"UClock - Windows 11 カスタムタスクバー時計");

        IPersistFile* persistFile = nullptr;
        hr = shellLink->QueryInterface(IID_PPV_ARGS(&persistFile));
        if (SUCCEEDED(hr) && persistFile) {
            hr = persistFile->Save(lnkPath.c_str(), TRUE);
            succeeded = SUCCEEDED(hr);
            persistFile->Release();
        }
        shellLink->Release();
    }

    if (needCoUninit) {
        CoUninitialize();
    }

    if (succeeded) {
        Logger::Info(L"スタートアップへ登録しました: " + lnkPath);
    } else {
        Logger::Error(L"スタートアップショートカットの作成に失敗しました: " + lnkPath);
    }
    return succeeded;
}

} // namespace uclock
