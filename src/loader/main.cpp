#include "common/Config.h"
#include "common/IpcProtocol.h"
#include "common/Logger.h"
#include "loader/ElementSearchTool.h"
#include "loader/EyedropperTool.h"
#include "loader/HintTooltipWindow.h"
#include "loader/QuickActionWindow.h"
#include "loader/ResourceIds.h"
#include "loader/SettingsWindow.h"
#include "loader/ShortcutExecutor.h"
#include "loader/TouchpadWatcher.h"
#include "loader/WindowPinTool.h"
#include "loader/XamlInjector.h"

#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <exdisp.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {

// 既存インスタンスへイベントを送って安全終了させる
int SendShutdownSignal() {
    HANDLE hShutdown = OpenEventW(EVENT_MODIFY_STATE, FALSE, uclock::ipc::kShutdownEventName);
    if (!hShutdown) {
        return 0;
    }

    HANDLE hDone = OpenEventW(SYNCHRONIZE, FALSE, uclock::ipc::kCleanupDoneEventName);
    SetEvent(hShutdown);
    CloseHandle(hShutdown);

    if (hDone) {
        // コアDLL側の原状回復完了を最大5秒待機
        WaitForSingleObject(hDone, 5000);
        CloseHandle(hDone);
    }
    return 0;
}

// 既存インスタンスへ設定再読み込みを通知する
int SendReloadSignal() {
    HANDLE hReload = OpenEventW(EVENT_MODIFY_STATE, FALSE, uclock::ipc::kReloadConfigEventName);
    if (hReload) {
        SetEvent(hReload);
        CloseHandle(hReload);
    }
    return 0;
}

// 既存インスタンスへ設定ウィンドウ表示を通知する
int SendOpenSettingsSignal() {
    HANDLE hOpenSettings = OpenEventW(EVENT_MODIFY_STATE, FALSE, uclock::ipc::kOpenSettingsEventName);
    if (hOpenSettings) {
        SetEvent(hOpenSettings);
        CloseHandle(hOpenSettings);
    }
    return 0;
}

// 既存インスタンスへクイックアクション設定ウィンドウ表示を通知する
int SendOpenQuickActionSignal() {
    HANDLE hOpen = OpenEventW(EVENT_MODIFY_STATE, FALSE, uclock::ipc::kOpenQuickActionEventName);
    if (hOpen) {
        SetEvent(hOpen);
        CloseHandle(hOpen);
    }
    return 0;
}

// 既存インスタンスへ時計エリア要素名調査の開始を通知する
bool SendStartElementSearchSignal() {
    return uclock::ipc::SendLoaderCommand(uclock::ipc::LoaderCommandKind::StartElementSearch);
}

std::atomic<bool> g_cancelConfirmOpen{ false };

// 共有メモリから最新のタイマー・ヒント状態を読み取る
uclock::ipc::SharedActionState ReadSharedActionState(HANDLE hMap) {
    uclock::ipc::SharedActionState st{};
    if (!hMap) return st;
    void* view = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sizeof(uclock::ipc::SharedActionState));
    if (view) {
        st = *reinterpret_cast<const uclock::ipc::SharedActionState*>(view);
        st.hintText[std::size(st.hintText) - 1] = L'\0';
        st.shortcutKeys[std::size(st.shortcutKeys) - 1] = L'\0';
        st.pickedColorHex[std::size(st.pickedColorHex) - 1] = L'\0';
        for (int i = 0; i < 5; ++i) {
            st.paletteHex[i][std::size(st.paletteHex[i]) - 1] = L'\0';
        }
        st.searchTargetValue[std::size(st.searchTargetValue) - 1] = L'\0';
        st.searchElementName[std::size(st.searchElementName) - 1] = L'\0';
        st.searchElementType[std::size(st.searchElementType) - 1] = L'\0';
        st.searchSampleText[std::size(st.searchSampleText) - 1] = L'\0';
        for (int i = 0; i < uclock::ipc::kMaxTrackedPinnedWindows; ++i) {
            st.pinnedTitles[i][std::size(st.pinnedTitles[i]) - 1] = L'\0';
        }
        st.appBaseDir[std::size(st.appBaseDir) - 1] = L'\0';
        UnmapViewOfFile(view);
    }
    return st;
}

// Windows 11 通知センターへ「◯分タイマー終了」をネイティブ通知する（常駐トレイアイコンを残さない）
void ShowTimerFinishedToastAsync(HINSTANCE hInstance, int finishedMinutes) {
    std::thread([hInstance, finishedMinutes]() {
        constexpr wchar_t kToastWndClass[] = L"UClock_ToastHostWindow_v1";
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = hInstance;
        wc.lpszClassName = kToastWndClass;
        RegisterClassExW(&wc);

        HWND hwnd = CreateWindowExW(
            0, kToastWndClass, L"", WS_OVERLAPPED,
            0, 0, 0, 0, nullptr, nullptr, hInstance, nullptr);
        if (!hwnd) {
            return;
        }

        HICON hSmallIcon = static_cast<HICON>(LoadImageW(
            hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
        HICON hBigIcon = static_cast<HICON>(LoadImageW(
            hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
            GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));

        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 101;
        nid.uFlags = NIF_ICON | NIF_TIP | NIF_INFO;
        nid.hIcon = hSmallIcon ? hSmallIcon : hBigIcon;
        nid.hBalloonIcon = hBigIcon ? hBigIcon : hSmallIcon;
        nid.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON;

        wcsncpy_s(nid.szTip, L"UClock", _TRUNCATE);
        wcsncpy_s(nid.szInfoTitle, L"UClock", _TRUNCATE);

        std::wstring msg = (finishedMinutes > 0)
            ? (std::to_wstring(finishedMinutes) + L"分タイマーが終了しました。")
            : L"タイマーが終了しました。";
        wcsncpy_s(nid.szInfo, msg.c_str(), _TRUNCATE);

        if (Shell_NotifyIconW(NIM_ADD, &nid)) {
            // 通知センターへ確実に渡ったあと一時アイコンを撤去
            Sleep(8000);
            Shell_NotifyIconW(NIM_DELETE, &nid);
        }

        if (hSmallIcon) DestroyIcon(hSmallIcon);
        if (hBigIcon) DestroyIcon(hBigIcon);
        DestroyWindow(hwnd);
    }).detach();
}

// タイマーキャンセル確認ダイアログをローダー側で安全に表示する
void ShowCancelConfirmDialogAsync(int remainingSeconds, HANDLE hCancelTimerEvent) {
    bool expected = false;
    if (!g_cancelConfirmOpen.compare_exchange_strong(expected, true)) {
        return;
    }

    std::thread([remainingSeconds, hCancelTimerEvent]() {
        const int mins = (remainingSeconds > 0) ? (remainingSeconds / 60) : 0;
        const int secs = (remainingSeconds > 0) ? (remainingSeconds % 60) : 0;
        wchar_t timeBuf[32]{};
        swprintf_s(timeBuf, L"%02d:%02d", mins, secs);

        const std::wstring text =
            L"実行中のタイマー（残り " + std::wstring(timeBuf) + L"）を停止しますか？";
        const int res = MessageBoxW(
            nullptr,
            text.c_str(),
            L"UClock - タイマーの停止",
            MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND);

        if (res == IDYES && hCancelTimerEvent) {
            SetEvent(hCancelTimerEvent);
        }
        g_cancelConfirmOpen.store(false);
    }).detach();
}

// 既存インスタンスへ「終了＋エクスプローラー再起動」を通知する
int SendShutdownAndRestartExplorerSignal() {
    HANDLE hRestart = OpenEventW(EVENT_MODIFY_STATE, FALSE, uclock::ipc::kShutdownRestartExplorerEventName);
    if (hRestart) {
        SetEvent(hRestart);
        CloseHandle(hRestart);
    }
    return 0;
}

// エクスプローラー再起動後に復元するためのフォルダ情報（PIDL は CoTaskMemFree で自動解放）
struct SavedExplorerFolder {
    PIDLIST_ABSOLUTE pidl = nullptr;
    int showCmd = SW_SHOWNORMAL;

    SavedExplorerFolder() = default;
    SavedExplorerFolder(const SavedExplorerFolder&) = delete;
    SavedExplorerFolder& operator=(const SavedExplorerFolder&) = delete;
    SavedExplorerFolder(SavedExplorerFolder&& other) noexcept
        : pidl(other.pidl), showCmd(other.showCmd) {
        other.pidl = nullptr;
    }
    SavedExplorerFolder& operator=(SavedExplorerFolder&& other) noexcept {
        if (this != &other) {
            if (pidl) CoTaskMemFree(pidl);
            pidl = other.pidl;
            showCmd = other.showCmd;
            other.pidl = nullptr;
        }
        return *this;
    }
    ~SavedExplorerFolder() {
        if (pidl) {
            CoTaskMemFree(pidl);
            pidl = nullptr;
        }
    }
};

// 現在開いているエクスプローラーのフォルダウィンドウ一覧を STA スレッドで安全に取得する
std::vector<SavedExplorerFolder> CaptureOpenExplorerFolders() {
    std::vector<SavedExplorerFolder> folders;
    std::thread staThread([&folders]() {
        const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (FAILED(coHr)) {
            return;
        }

        Microsoft::WRL::ComPtr<IShellWindows> shellWindows;
        if (SUCCEEDED(CoCreateInstance(
                CLSID_ShellWindows,
                nullptr,
                CLSCTX_LOCAL_SERVER,
                IID_PPV_ARGS(&shellWindows))) &&
            shellWindows) {
            long count = 0;
            if (SUCCEEDED(shellWindows->get_Count(&count)) && count > 0) {
                for (long i = 0; i < count; ++i) {
                    VARIANT vIndex{};
                    vIndex.vt = VT_I4;
                    vIndex.lVal = i;
                    Microsoft::WRL::ComPtr<IDispatch> disp;
                    if (FAILED(shellWindows->Item(vIndex, &disp)) || !disp) {
                        continue;
                    }
                    Microsoft::WRL::ComPtr<IWebBrowserApp> webApp;
                    if (FAILED(disp.As(&webApp)) || !webApp) {
                        continue;
                    }
                    Microsoft::WRL::ComPtr<IServiceProvider> sp;
                    if (FAILED(webApp.As(&sp)) || !sp) {
                        continue;
                    }
                    Microsoft::WRL::ComPtr<IShellBrowser> browser;
                    if (FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) || !browser) {
                        continue;
                    }
                    Microsoft::WRL::ComPtr<IShellView> view;
                    if (FAILED(browser->QueryActiveShellView(&view)) || !view) {
                        continue;
                    }
                    Microsoft::WRL::ComPtr<IFolderView> folderView;
                    if (FAILED(view.As(&folderView)) || !folderView) {
                        continue;
                    }
                    Microsoft::WRL::ComPtr<IPersistFolder2> persistFolder;
                    if (FAILED(folderView->GetFolder(IID_PPV_ARGS(&persistFolder))) || !persistFolder) {
                        continue;
                    }
                    PIDLIST_ABSOLUTE pidl = nullptr;
                    if (FAILED(persistFolder->GetCurFolder(&pidl)) || !pidl) {
                        continue;
                    }

                    SavedExplorerFolder entry;
                    entry.pidl = pidl;
                    SHANDLE_PTR rawHwnd = 0;
                    if (SUCCEEDED(webApp->get_HWND(&rawHwnd)) && rawHwnd != 0) {
                        WINDOWPLACEMENT wp{};
                        wp.length = sizeof(wp);
                        if (GetWindowPlacement(reinterpret_cast<HWND>(rawHwnd), &wp)) {
                            entry.showCmd = (wp.showCmd == SW_SHOWMAXIMIZED)
                                ? SW_SHOWMAXIMIZED
                                : SW_SHOWNORMAL;
                        }
                    }
                    folders.push_back(std::move(entry));
                }
            }
        }

        CoUninitialize();
    });
    if (staThread.joinable()) {
        staThread.join();
    }
    return folders;
}

// 控えておいたフォルダウィンドウ一覧をエクスプローラー再起動後に開き直す
void RestoreOpenExplorerFolders(const std::vector<SavedExplorerFolder>& folders) {
    if (folders.empty()) {
        return;
    }
    std::thread staThread([&folders]() {
        const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (FAILED(coHr)) {
            return;
        }
        for (const auto& entry : folders) {
            if (!entry.pidl) continue;
            SHELLEXECUTEINFOW sei{};
            sei.cbSize = sizeof(sei);
            sei.fMask = SEE_MASK_IDLIST;
            sei.lpVerb = L"open";
            sei.lpIDList = entry.pidl;
            sei.nShow = entry.showCmd;
            ShellExecuteExW(&sei);
            Sleep(120);
        }
        CoUninitialize();
    });
    if (staThread.joinable()) {
        staThread.join();
    }
}

// エクスプローラー再起動確認ダイアログの共通実装（フォルダ再表示チェック・詳細折りたたみ対応）
bool PromptRestartExplorerDialog(
    const wchar_t* windowTitle,
    const wchar_t* mainInstruction,
    const wchar_t* content,
    const wchar_t* confirmButtonText,
    size_t openFolderCount,
    bool& outRestoreFolders,
    const wchar_t* expandedInfo = nullptr) {
    outRestoreFolders = (openFolderCount > 0);

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    const std::wstring verifyText = (openFolderCount > 0)
        ? (L"開いていたフォルダを再表示する（" + std::to_wstring(openFolderCount) + L" 件）")
        : L"";

    TASKDIALOG_BUTTON buttons[2] = {
        { IDYES, confirmButtonText },
        { IDCANCEL, L"キャンセル" },
    };

    TASKDIALOGCONFIG cfg{};
    cfg.cbSize = sizeof(cfg);
    cfg.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    if (openFolderCount > 0) {
        cfg.dwFlags |= TDF_VERIFICATION_FLAG_CHECKED;
        cfg.pszVerificationText = verifyText.c_str();
    }
    if (expandedInfo && expandedInfo[0] != L'\0') {
        cfg.pszExpandedInformation = expandedInfo;
        cfg.pszCollapsedControlText = L"詳細を表示";
        cfg.pszExpandedControlText = L"詳細を隠す";
    }
    cfg.pszWindowTitle = windowTitle;
    cfg.pszMainIcon = TD_INFORMATION_ICON;
    cfg.pszMainInstruction = mainInstruction;
    cfg.pszContent = content;
    cfg.cButtons = 2;
    cfg.pButtons = buttons;
    cfg.nDefaultButton = IDYES;

    int clickedBtn = IDCANCEL;
    BOOL verified = (openFolderCount > 0) ? TRUE : FALSE;
    const HRESULT hr = TaskDialogIndirect(&cfg, &clickedBtn, nullptr, &verified);
    if (SUCCEEDED(hr)) {
        outRestoreFolders = (openFolderCount > 0) && (verified != FALSE);
        return clickedBtn == IDYES;
    }

    // 万が一 TaskDialogIndirect が使えない場合のフォールバック
    const std::wstring fallbackMsg = std::wstring(mainInstruction) + L"\n" + content;
    const int res = MessageBoxW(
        nullptr,
        fallbackMsg.c_str(),
        windowTitle,
        MB_YESNO | MB_ICONINFORMATION | MB_TOPMOST);
    outRestoreFolders = (openFolderCount > 0);
    return res == IDYES;
}

// 更新版 DLL 適用前のエクスプローラー再起動確認ダイアログ
bool PromptRestartExplorerForUpdate(size_t openFolderCount, bool& outRestoreFolders) {
    return PromptRestartExplorerDialog(
        L"モジュールのアップデートが見つかりました。",
        L"UClockのアップデートを適用しますか？",
        L"更新の適用にはエクスプローラの再起動が必要です。",
        L"再起動して適用",
        openFolderCount,
        outRestoreFolders);
}

// 休止中コアが不在または応答しなかった場合の安全フォールバック用エクスプローラー再起動確認ダイアログ
bool PromptRestartExplorerForReload(size_t openFolderCount, bool& outRestoreFolders) {
    return PromptRestartExplorerDialog(
        L"UClock の起動確認",
        L"エクスプローラを再起動して UClock を起動しますか？",
        L"前回の終了後、エクスプローラが再起動されていません。\n"
        L"Windows の仕様上、同じセッションで UClock を再起動する際は、タスクバーへ安全に再接続するためエクスプローラの再起動が必要です。",
        L"再起動して起動",
        openFolderCount,
        outRestoreFolders,
        L"UClock は通常終了時にすべての処理とフックを停止して標準状態へ戻りますが、"
        L"Windows の仕様上、一度タスクバーへ読み込まれた拡張機能はエクスプローラ再起動までメモリから解放されません。"
        L"そのまま再接続するとエクスプローラが不安定になる場合があるため、事前にエクスプローラを再起動してから接続します。");
}

// Shift + 終了時のエクスプローラー再起動確認ダイアログ
bool PromptRestartExplorerForShutdown(size_t openFolderCount, bool& outRestoreFolders) {
    return PromptRestartExplorerDialog(
        L"UClock の終了",
        L"UClockを終了してエクスプローラを再起動しますか？",
        L"モジュールを完全に解除するため、エクスプローラを再起動します。",
        L"終了して再起動",
        openFolderCount,
        outRestoreFolders);
}

// explorer.exe を安全に終了して再起動する（DLL ロック完全解除用）
void RestartExplorerProcess(DWORD explorerPid) {
    uclock::Logger::Info(L"エクスプローラーを再起動します。");

    HANDLE hExplorer = (explorerPid != 0)
        ? OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, explorerPid)
        : nullptr;

    // まず正規のシェル終了メッセージで穏便に終了を試みる
    HWND trayWnd = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (trayWnd) {
        PostMessageW(trayWnd, WM_USER + 436, 0, 0);
    }

    if (hExplorer) {
        if (WaitForSingleObject(hExplorer, 3000) != WAIT_OBJECT_0) {
            TerminateProcess(hExplorer, 0);
            WaitForSingleObject(hExplorer, 3000);
        }
        CloseHandle(hExplorer);
    } else {
        Sleep(1000);
    }

    // OS が自動再起動しなかった場合のみ explorer.exe を明示起動（フォルダ誤起動を防ぐ）
    Sleep(500);
    if (!FindWindowW(L"Shell_TrayWnd", nullptr)) {
        wchar_t winDir[MAX_PATH]{};
        const UINT len = GetWindowsDirectoryW(winDir, MAX_PATH);
        std::wstring explorerPath = (len > 0 && len < MAX_PATH)
            ? (std::wstring(winDir, len) + L"\\explorer.exe")
            : L"explorer.exe";

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(
                explorerPath.c_str(),
                nullptr,
                nullptr,
                nullptr,
                FALSE,
                0,
                nullptr,
                nullptr,
                &si,
                &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        } else {
            uclock::Logger::Warn(L"explorer.exe の起動に失敗しました。");
        }
    }
}

bool HasCommandLineFlag(const wchar_t* flag) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return false;

    bool found = false;
    for (int i = 1; i < argc; ++i) {
        if (_wcsicmp(argv[i], flag) == 0) {
            found = true;
            break;
        }
    }
    LocalFree(argv);
    return found;
}

// 実行ファイル／DLL の埋め込みバージョン情報（major.minor.patch）を読み取る
bool ReadFileVersionTriplet(const std::wstring& filePath, std::array<uint16_t, 3>& outVer) {
    DWORD dummy = 0;
    const DWORD infoSize = GetFileVersionInfoSizeW(filePath.c_str(), &dummy);
    if (infoSize == 0) {
        return false;
    }
    std::vector<BYTE> buf(infoSize);
    if (!GetFileVersionInfoW(filePath.c_str(), 0, infoSize, buf.data())) {
        return false;
    }
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT ffiLen = 0;
    if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &ffiLen) ||
        !ffi || ffiLen < sizeof(VS_FIXEDFILEINFO)) {
        return false;
    }
    outVer[0] = HIWORD(ffi->dwFileVersionMS);
    outVer[1] = LOWORD(ffi->dwFileVersionMS);
    outVer[2] = HIWORD(ffi->dwFileVersionLS);
    return true;
}

std::wstring FormatVersionTriplet(const std::array<uint16_t, 3>& v) {
    return std::to_wstring(v[0]) + L"." + std::to_wstring(v[1]) + L"." + std::to_wstring(v[2]);
}

std::wstring GetCurrentModulePath(HINSTANCE hInstance) {
    std::vector<wchar_t> buf(MAX_PATH, L'\0');
    DWORD len = GetModuleFileNameW(hInstance, buf.data(), static_cast<DWORD>(buf.size()));
    while (len == buf.size() && buf.size() < 32768) {
        buf.resize(buf.size() * 2, L'\0');
        len = GetModuleFileNameW(hInstance, buf.data(), static_cast<DWORD>(buf.size()));
    }
    return std::wstring(buf.data(), len);
}

// 本体フォルダの UClockCore.dll をロックさせないよう %TEMP%\UClock\ へシャドウコピーしてパスを返す
// 併せて、過去のロック解除済み一時 DLL を自動で掃除する
std::wstring PrepareShadowCoreDll(const std::wstring& srcDllPath) {
    WIN32_FILE_ATTRIBUTE_DATA srcAttr{};
    if (!GetFileAttributesExW(srcDllPath.c_str(), GetFileExInfoStandard, &srcAttr)) {
        return srcDllPath;
    }

    // サイズと更新日時から FNV-1a 64bit 指紋を生成（同一バイナリなら既存コピーを再利用）
    uint64_t hash = 14695981039346656037ULL;
    auto mix32 = [&hash](DWORD v) {
        for (int i = 0; i < 4; ++i) {
            hash ^= static_cast<uint64_t>((v >> (i * 8)) & 0xFFu);
            hash *= 1099511628211ULL;
        }
    };
    mix32(srcAttr.nFileSizeLow);
    mix32(srcAttr.nFileSizeHigh);
    mix32(srcAttr.ftLastWriteTime.dwLowDateTime);
    mix32(srcAttr.ftLastWriteTime.dwHighDateTime);

    wchar_t tempRoot[MAX_PATH]{};
    const DWORD tempLen = GetTempPathW(static_cast<DWORD>(std::size(tempRoot)), tempRoot);
    if (tempLen == 0 || tempLen >= std::size(tempRoot)) {
        uclock::Logger::Warn(L"一時フォルダの取得に失敗したため、元パスの UClockCore.dll を直接使用します。");
        return srcDllPath;
    }

    std::wstring shadowDir(tempRoot, tempLen);
    if (!shadowDir.empty() && shadowDir.back() != L'\\' && shadowDir.back() != L'/') {
        shadowDir.push_back(L'\\');
    }
    shadowDir += L"UClock";
    if (!CreateDirectoryW(shadowDir.c_str(), nullptr)) {
        const DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS) {
            uclock::Logger::Warn(L"シャドウコピー先フォルダの作成に失敗したため、元パスを直接使用します。");
            return srcDllPath;
        }
    }

    wchar_t fileNameBuf[64]{};
    swprintf_s(fileNameBuf, L"UClockCore_%016llX.dll", static_cast<unsigned long long>(hash));
    const std::wstring targetFileName = fileNameBuf;
    const std::wstring targetPath = shadowDir + L"\\" + targetFileName;

    // 今回使用しない古い一時 DLL（PC 再起動後など解放済みのもの）を自動掃除する
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((shadowDir + L"\\UClockCore_*.dll*").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
            if (_wcsicmp(fd.cFileName, targetFileName.c_str()) == 0) continue;
            DeleteFileW((shadowDir + L"\\" + fd.cFileName).c_str());
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    // すでに同じ指紋のシャドウ DLL が正常なサイズで存在する場合はそのまま再利用
    WIN32_FILE_ATTRIBUTE_DATA dstAttr{};
    const bool alreadyExists =
        GetFileAttributesExW(targetPath.c_str(), GetFileExInfoStandard, &dstAttr) &&
        dstAttr.nFileSizeLow == srcAttr.nFileSizeLow &&
        dstAttr.nFileSizeHigh == srcAttr.nFileSizeHigh;

    if (!alreadyExists) {
        const std::wstring tmpCopyPath = targetPath + L".tmp";
        if (!CopyFileW(srcDllPath.c_str(), tmpCopyPath.c_str(), FALSE)) {
            uclock::Logger::Warn(L"UClockCore.dll のシャドウコピー作成に失敗したため、元パスを直接使用します。");
            return srcDllPath;
        }
        if (!MoveFileExW(tmpCopyPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(tmpCopyPath.c_str());
            // 既に別プロセス等で同名ファイルが置かれていた場合はそれを検証して再利用
            if (!GetFileAttributesExW(targetPath.c_str(), GetFileExInfoStandard, &dstAttr) ||
                dstAttr.nFileSizeLow != srcAttr.nFileSizeLow ||
                dstAttr.nFileSizeHigh != srcAttr.nFileSizeHigh) {
                uclock::Logger::Warn(L"シャドウコピーの確定に失敗したため、元パスを直接使用します。");
                return srcDllPath;
            }
        }
    }

    uclock::Logger::Info(L"シャドウコピー経由でコア DLL を読み込みます: " + targetPath);
    return targetPath;
}

} // namespace

int WINAPI wWinMain(
    _In_ HINSTANCE hInstance,
    _In_opt_ HINSTANCE /*hPrevInstance*/,
    _In_ LPWSTR /*lpCmdLine*/,
    _In_ int /*nShowCmd*/) {
    // コマンドライン制御 (--unload / --unload-restart / --reload / --settings)
    if (HasCommandLineFlag(L"--unload-restart") || HasCommandLineFlag(L"/unload-restart")) {
        return SendShutdownAndRestartExplorerSignal();
    }
    if (HasCommandLineFlag(L"--unload") || HasCommandLineFlag(L"/unload")) {
        return SendShutdownSignal();
    }
    if (HasCommandLineFlag(L"--reload") || HasCommandLineFlag(L"/reload")) {
        return SendReloadSignal();
    }
    if (HasCommandLineFlag(L"--settings") || HasCommandLineFlag(L"/settings")) {
        return SendOpenSettingsSignal();
    }
    if (HasCommandLineFlag(L"--quick-action") || HasCommandLineFlag(L"/quick-action")) {
        return SendOpenQuickActionSignal();
    }
    bool pendingSearchOnLaunch =
        HasCommandLineFlag(L"--search") || HasCommandLineFlag(L"/search");

    // 多重起動防止（すでに起動中の場合は --search なら調査開始、それ以外は設定画面を開く）
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, uclock::ipc::kLoaderMutexName);
    if (!hMutex) {
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        if (pendingSearchOnLaunch) {
            SendStartElementSearchSignal();
        } else {
            SendOpenSettingsSignal();
        }
        return 0;
    }

    const std::wstring baseDir = uclock::ConfigManager::GetModuleDirectory(hInstance);
    const std::wstring iniPath = baseDir + L"\\uclock.ini";
    const std::wstring logPath = baseDir + L"\\uclock.log";
    const std::wstring coreDllPath = baseDir + L"\\UClockCore.dll";

    // 初回起動時に uclock.ini が未存在であれば埋め込み既定値から自動生成する
    uclock::ConfigManager::EnsureDefaultIniExists(iniPath, hInstance, IDR_DEFAULT_INI);

    const uclock::UClockConfig cfg = uclock::ConfigManager::Load(iniPath);
    uclock::Logger::Initialize(logPath, cfg.enableLog);
    uclock::Logger::Info(L"=== UClock ローダー起動 ===");

    // UClockCore.dll の存在およびバージョン一致チェック（更新時の入れ忘れ・IPC 不整合を防止）
    if (GetFileAttributesW(coreDllPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        uclock::Logger::Error(L"UClockCore.dll が見つかりません: " + coreDllPath);
        MessageBoxW(
            nullptr,
            L"UClockCore.dll が見つかりません。\nUClock.exe と同じフォルダに UClockCore.dll を配置してください。",
            L"UClock エラー",
            MB_OK | MB_ICONERROR);
        CloseHandle(hMutex);
        return 1;
    }
    std::array<uint16_t, 3> expectedExeVer{};
    bool hasExpectedExeVer = false;
    {
        std::array<uint16_t, 3> dllVer{};
        const std::wstring exePath = GetCurrentModulePath(hInstance);
        hasExpectedExeVer = ReadFileVersionTriplet(exePath, expectedExeVer);
        if (hasExpectedExeVer &&
            ReadFileVersionTriplet(coreDllPath, dllVer) &&
            expectedExeVer != dllVer) {
            const std::wstring msg =
                L"UClock.exe (v" + FormatVersionTriplet(expectedExeVer) + L") と UClockCore.dll (v" +
                FormatVersionTriplet(dllVer) + L") のバージョンが一致していません。\n\n"
                L"配布 ZIP 内の UClock.exe と UClockCore.dll の両方を同じフォルダへ上書きしてから再起動してください。";
            uclock::Logger::Error(msg);
            MessageBoxW(nullptr, msg.c_str(), L"UClock バージョン不一致", MB_OK | MB_ICONWARNING);
            CloseHandle(hMutex);
            return 1;
        }
    }

    // 起動時に検証済み UClockCore.dll のシャドウコピーを確定（稼働中の元 DLL 上書きによるバージョン混在を防止）
    std::wstring shadowCoreDllPath = PrepareShadowCoreDll(coreDllPath);

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    // IPC 同期イベントを作成（すべて手動リセットまたは用途に応じて初期化）
    HANDLE hShutdownEvent = CreateEventW(nullptr, TRUE, FALSE, uclock::ipc::kShutdownEventName);
    HANDLE hFullShutdownEvent = CreateEventW(nullptr, TRUE, FALSE, uclock::ipc::kFullShutdownEventName);
    HANDLE hResumeEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kResumeEventName);
    HANDLE hReadyEvent = CreateEventW(nullptr, TRUE, FALSE, uclock::ipc::kReadyEventName);
    HANDLE hCleanupDoneEvent = CreateEventW(nullptr, TRUE, FALSE, uclock::ipc::kCleanupDoneEventName);
    HANDLE hReloadEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kReloadConfigEventName);
    HANDLE hOpenSettingsEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kOpenSettingsEventName);
    HANDLE hOpenQuickActionEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kOpenQuickActionEventName);
    HANDLE hCancelTimerEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kCancelTimerEventName);
    HANDLE hUpdateHintEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kUpdateHintEventName);
    HANDLE hLoaderCommandEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kLoaderCommandEventName);
    HANDLE hEyedropperSlotChangedEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kEyedropperSlotChangedEventName);
    HANDLE hEyedropperResultEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kEyedropperResultEventName);
    HANDLE hSearchAtPointEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kSearchElementAtPointEventName);
    HANDLE hSearchResultEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kSearchElementResultEventName);
    HANDLE hTouchpadWheelEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kTouchpadWheelEventName);
    HANDLE hWindowPinResultEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kWindowPinResultEventName);
    HANDLE hShutdownRestartEvent = CreateEventW(nullptr, TRUE, FALSE, uclock::ipc::kShutdownRestartExplorerEventName);
    HANDLE hSharedStateMap = CreateFileMappingW(
        INVALID_HANDLE_VALUE,
        nullptr,
        PAGE_READWRITE,
        0,
        sizeof(uclock::ipc::SharedActionState),
        uclock::ipc::kSharedActionStateMapName);

    if (!hShutdownEvent || !hFullShutdownEvent || !hResumeEvent ||
        !hReadyEvent || !hCleanupDoneEvent || !hReloadEvent ||
        !hOpenSettingsEvent || !hOpenQuickActionEvent || !hCancelTimerEvent ||
        !hUpdateHintEvent || !hLoaderCommandEvent ||
        !hEyedropperSlotChangedEvent || !hEyedropperResultEvent ||
        !hSearchAtPointEvent || !hSearchResultEvent ||
        !hTouchpadWheelEvent || !hWindowPinResultEvent || !hShutdownRestartEvent) {
        uclock::Logger::Error(L"IPC イベントの作成に失敗しました。");
        if (hSharedStateMap) CloseHandle(hSharedStateMap);
        if (hShutdownRestartEvent) CloseHandle(hShutdownRestartEvent);
        if (hWindowPinResultEvent) CloseHandle(hWindowPinResultEvent);
        if (hTouchpadWheelEvent) CloseHandle(hTouchpadWheelEvent);
        if (hSearchResultEvent) CloseHandle(hSearchResultEvent);
        if (hSearchAtPointEvent) CloseHandle(hSearchAtPointEvent);
        if (hEyedropperResultEvent) CloseHandle(hEyedropperResultEvent);
        if (hEyedropperSlotChangedEvent) CloseHandle(hEyedropperSlotChangedEvent);
        if (hLoaderCommandEvent) CloseHandle(hLoaderCommandEvent);
        if (hUpdateHintEvent) CloseHandle(hUpdateHintEvent);
        if (hCancelTimerEvent) CloseHandle(hCancelTimerEvent);
        if (hOpenQuickActionEvent) CloseHandle(hOpenQuickActionEvent);
        if (hOpenSettingsEvent) CloseHandle(hOpenSettingsEvent);
        if (hReloadEvent) CloseHandle(hReloadEvent);
        if (hCleanupDoneEvent) CloseHandle(hCleanupDoneEvent);
        if (hReadyEvent) CloseHandle(hReadyEvent);
        if (hResumeEvent) CloseHandle(hResumeEvent);
        if (hFullShutdownEvent) CloseHandle(hFullShutdownEvent);
        if (hShutdownEvent) CloseHandle(hShutdownEvent);
        if (SUCCEEDED(coHr)) CoUninitialize();
        CloseHandle(hMutex);
        return 1;
    }

    // 共有メモリを永続マップして、高精度タッチパッド監視のホバー判定・delta加算・コマンドキューを超軽量に行う
    auto* sharedStateView = hSharedStateMap
        ? reinterpret_cast<uclock::ipc::SharedActionState*>(
            MapViewOfFile(hSharedStateMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(uclock::ipc::SharedActionState)))
        : nullptr;
    if (sharedStateView) {
        sharedStateView->clockHoverActive = 0;
        sharedStateView->touchpadWheelDelta = 0;
        sharedStateView->hoverClockLeft = 0;
        sharedStateView->hoverClockTop = 0;
        sharedStateView->hoverClockRight = 0;
        sharedStateView->hoverClockBottom = 0;
        sharedStateView->eyedropperRunning = 0;
        sharedStateView->windowPinResultMode = 0;
        sharedStateView->pinnedWindowCount = 0;
        sharedStateView->unpinTargetHwnd = 0;
        for (int i = 0; i < uclock::ipc::kMaxTrackedPinnedWindows; ++i) {
            sharedStateView->pinnedHwnds[i] = 0;
            sharedStateView->pinnedTitles[i][0] = L'\0';
        }
        wcsncpy_s(sharedStateView->appBaseDir, baseDir.c_str(), _TRUNCATE);
        sharedStateView->loaderCmdWriteSeq = 0;
        sharedStateView->loaderCmdReadSeq = 0;
        for (int i = 0; i < uclock::ipc::kLoaderCommandQueueCapacity; ++i) {
            sharedStateView->loaderCmdQueue[i] = 0;
        }
    }

    uclock::loader::TouchpadWatcher::Start(
        hInstance,
        [sharedStateView]() -> bool {
            if (!sharedStateView) {
                return false;
            }
            // スポイト稼働中も指を離さずにパレット切替できるよう監視を維持する
            if (InterlockedCompareExchange(
                    reinterpret_cast<volatile LONG*>(&sharedStateView->eyedropperRunning), 0, 0) != 0) {
                return true;
            }
            if (InterlockedCompareExchange(
                    reinterpret_cast<volatile LONG*>(&sharedStateView->clockHoverActive), 0, 0) != 0) {
                return true;
            }
            const RECT clockRc{
                sharedStateView->hoverClockLeft,
                sharedStateView->hoverClockTop,
                sharedStateView->hoverClockRight,
                sharedStateView->hoverClockBottom
            };
            if (clockRc.right > clockRc.left && clockRc.bottom > clockRc.top) {
                POINT pt{};
                if (GetCursorPos(&pt) && PtInRect(&clockRc, pt)) {
                    return true;
                }
            }
            return false;
        },
        [sharedStateView, hTouchpadWheelEvent](int delta) {
            if (sharedStateView && delta != 0) {
                if (InterlockedCompareExchange(
                        reinterpret_cast<volatile LONG*>(&sharedStateView->eyedropperRunning), 0, 0) != 0) {
                    uclock::loader::EyedropperTool::PostTouchpadWheel(delta);
                    return;
                }
                InterlockedExchangeAdd(
                    reinterpret_cast<volatile LONG*>(&sharedStateView->touchpadWheelDelta),
                    static_cast<LONG>(delta));
                if (hTouchpadWheelEvent) {
                    SetEvent(hTouchpadWheelEvent);
                }
            }
        });

    // 初回および explorer.exe 再起動時の自動再注入ループ
    bool running = true;
    bool firstAttempt = true;
    ULONGLONG lastExplorerExitTick = 0;
    while (running) {
        // 前回のコアDLLが残留している場合は先に安全終了させてからイベントを全リセットする
        if (firstAttempt && WaitForSingleObject(hReadyEvent, 0) == WAIT_OBJECT_0) {
            ResetEvent(hCleanupDoneEvent);
            SetEvent(hShutdownEvent);
            WaitForSingleObject(hCleanupDoneEvent, 1500);
        }
        ResetEvent(hShutdownEvent);
        ResetEvent(hFullShutdownEvent);
        ResetEvent(hResumeEvent);
        ResetEvent(hShutdownRestartEvent);
        ResetEvent(hReadyEvent);
        ResetEvent(hCleanupDoneEvent);

        // Windows 起動直後のサインイン時はタスクバー準備に時間がかかる場合があるため最大60秒待機
        DWORD explorerPid = 0;
        for (int waitIdx = 0; waitIdx < 120; ++waitIdx) {
            explorerPid = uclock::loader::XamlInjector::FindTaskbarExplorerPid();
            if (explorerPid != 0) break;
            if (WaitForSingleObject(hShutdownEvent, 500) == WAIT_OBJECT_0) {
                running = false;
                break;
            }
        }
        if (!running || explorerPid == 0) {
            break;
        }

        if (GetFileAttributesW(shadowCoreDllPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
            // ディスククリーンアップ等で一時ファイルが消された場合のみバージョン再確認の上で再作成
            std::array<uint16_t, 3> curDllVer{};
            if (hasExpectedExeVer &&
                ReadFileVersionTriplet(coreDllPath, curDllVer) &&
                curDllVer != expectedExeVer) {
                uclock::Logger::Warn(L"稼働中に UClockCore.dll が別バージョンへ置き換わったため自動再注入を中止します。");
                break;
            }
            shadowCoreDllPath = PrepareShadowCoreDll(coreDllPath);
        }
        // explorer.exe 内に前回の UClockCore*.dll が残っている場合:
        // - 同一バージョンで休止待機中コアが生存していれば、InitializeXamlDiagnosticsEx を呼ばず即再開する
        //   （確認ダイアログなし・エクスプローラー再起動なし・Windows.UI.Xaml.dll 再接続クラッシュ 0%）
        // - 別バージョン（アップデート）または休止コア不在時は、確認ダイアログのうえ安全に再起動して接続する
        std::vector<SavedExplorerFolder> foldersToRestore;
        bool resumedFromStandby = false;
        const auto loadedState =
            uclock::loader::XamlInjector::DetectLoadedCoreDllState(explorerPid, shadowCoreDllPath);

        if (loadedState == uclock::loader::LoadedCoreDllState::SameVersion) {
            HANDLE hStandbyMarker = OpenEventW(SYNCHRONIZE, FALSE, uclock::ipc::kCoreStandbyEventName);
            if (hStandbyMarker) {
                CloseHandle(hStandbyMarker);
                uclock::Logger::Info(L"休止待機中の UClockCore を検出しました。再注入せず即再開します。");
                ResetEvent(hReadyEvent);
                ResetEvent(hCleanupDoneEvent);
                SetEvent(hResumeEvent);
                HANDLE resumeWait[2] = { hReadyEvent, hCleanupDoneEvent };
                const DWORD resumeRes = WaitForMultipleObjects(2, resumeWait, FALSE, 5000);
                if (resumeRes == WAIT_OBJECT_0) {
                    uclock::Logger::Info(L"休止状態からの再接続が完了しました。");
                    resumedFromStandby = true;
                } else if (resumeRes == WAIT_OBJECT_0 + 1) {
                    uclock::Logger::Warn(L"休止中コアの再アタッチに失敗しました。安全のため再起動確認へ切り替えます。");
                } else {
                    uclock::Logger::Warn(L"休止中コアからの応答がタイムアウトしました。安全のため再起動確認へ切り替えます。");
                }
            }
        }

        if (!resumedFromStandby && loadedState != uclock::loader::LoadedCoreDllState::None) {
            std::vector<SavedExplorerFolder> openFolders = CaptureOpenExplorerFolders();
            bool shouldRestore = false;
            const bool confirmed = (loadedState == uclock::loader::LoadedCoreDllState::DifferentVersion)
                ? PromptRestartExplorerForUpdate(openFolders.size(), shouldRestore)
                : PromptRestartExplorerForReload(openFolders.size(), shouldRestore);
            if (!confirmed) {
                uclock::Logger::Info(L"ユーザーがエクスプローラー再起動をキャンセルしたため起動を中止します。");
                running = false;
                break;
            }
            if (shouldRestore) {
                foldersToRestore = std::move(openFolders);
            }
            SetEvent(hFullShutdownEvent);
            const DWORD oldPid = explorerPid;
            RestartExplorerProcess(oldPid);

            // 新しい explorer.exe（タスクバー）の復帰を待機
            explorerPid = 0;
            for (int waitIdx = 0; waitIdx < 30; ++waitIdx) {
                const DWORD newPid = uclock::loader::XamlInjector::FindTaskbarExplorerPid();
                if (newPid != 0 && newPid != oldPid) {
                    explorerPid = newPid;
                    break;
                }
                if (WaitForSingleObject(hShutdownEvent, 500) == WAIT_OBJECT_0) {
                    running = false;
                    break;
                }
            }
            if (!running || explorerPid == 0) {
                break;
            }
            ResetEvent(hFullShutdownEvent);
            // タスクバーの XAML 初期化が落ち着くまで少し待ってからクリーン注入する
            Sleep(800);
        }

        const HRESULT hr = resumedFromStandby
            ? S_OK
            : uclock::loader::XamlInjector::InjectTap(explorerPid, shadowCoreDllPath);
        if (FAILED(hr)) {
            if (!foldersToRestore.empty()) {
                RestoreOpenExplorerFolders(foldersToRestore);
                foldersToRestore.clear();
            }
            wchar_t hrBuf[32]{};
            swprintf_s(hrBuf, L"0x%08X", static_cast<unsigned int>(hr));
            uclock::Logger::Error(std::wstring(L"UClockCore.dll の注入に失敗しました: hr=") + hrBuf);
            if (firstAttempt) {
                MessageBoxW(
                    nullptr,
                    L"タスクバーへの UClock 接続に失敗しました。\n同フォルダの uclock.log を確認してください。",
                    L"UClock エラー",
                    MB_OK | MB_ICONERROR);
                break;
            }
            // 再起動復帰時の失敗なら少し待って再試行
            if (WaitForSingleObject(hShutdownEvent, 3000) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }
        if (!foldersToRestore.empty()) {
            uclock::Logger::Info(
                L"再起動前に開いていたフォルダウィンドウを再表示します (" +
                std::to_wstring(foldersToRestore.size()) + L" 件)。");
            RestoreOpenExplorerFolders(foldersToRestore);
            foldersToRestore.clear();
        }
        auto syncPinnedWindowsToCore = [sharedStateView, hSharedStateMap, hWindowPinResultEvent](int32_t resultMode) {
            const auto entries = uclock::loader::WindowPinTool::GetTrackedPinnedWindows();
            const int count = std::min(
                static_cast<int>(entries.size()),
                uclock::ipc::kMaxTrackedPinnedWindows);
            auto writeEntries = [&](uclock::ipc::SharedActionState* st) {
                st->windowPinResultMode = resultMode;
                for (int i = 0; i < uclock::ipc::kMaxTrackedPinnedWindows; ++i) {
                    if (i < count) {
                        st->pinnedHwnds[i] = entries[static_cast<size_t>(i)].hwndValue;
                        wcsncpy_s(st->pinnedTitles[i], entries[static_cast<size_t>(i)].title.c_str(), _TRUNCATE);
                    } else {
                        st->pinnedHwnds[i] = 0;
                        st->pinnedTitles[i][0] = L'\0';
                    }
                }
                InterlockedExchange(
                    reinterpret_cast<volatile LONG*>(&st->pinnedWindowCount),
                    static_cast<LONG>(count));
            };
            if (sharedStateView) {
                writeEntries(sharedStateView);
            } else if (hSharedStateMap) {
                void* view = MapViewOfFile(hSharedStateMap, FILE_MAP_WRITE, 0, 0, sizeof(uclock::ipc::SharedActionState));
                if (view) {
                    writeEntries(reinterpret_cast<uclock::ipc::SharedActionState*>(view));
                    UnmapViewOfFile(view);
                }
            }
            if (hWindowPinResultEvent) {
                SetEvent(hWindowPinResultEvent);
            }
        };

        firstAttempt = false;
        if (uclock::loader::WindowPinTool::PruneAndCountPinnedWindows() > 0) {
            syncPinnedWindowsToCore(-1);
        }
        if (pendingSearchOnLaunch) {
            pendingSearchOnLaunch = false;
            if (sharedStateView) {
                uclock::ipc::EnqueueCommandToView(
                    sharedStateView,
                    uclock::ipc::LoaderCommandKind::StartElementSearch);
                SetEvent(hLoaderCommandEvent);
            }
        }

        // explorer.exe プロセス終了・設定GUI・ヒント・汎用コマンド・終了イベントを低負荷待機
        HANDLE hExplorer = OpenProcess(SYNCHRONIZE, FALSE, explorerPid);
        bool needReinject = false;
        auto readSharedState = [&]() -> uclock::ipc::SharedActionState {
            return sharedStateView ? *sharedStateView : ReadSharedActionState(hSharedStateMap);
        };
        while (running && !needReinject) {
            HANDLE waitHandles[7] = {
                hShutdownEvent,
                hShutdownRestartEvent,
                hOpenSettingsEvent,
                hOpenQuickActionEvent,
                hUpdateHintEvent,
                hLoaderCommandEvent,
                hExplorer
            };
            const DWORD handleCount = hExplorer ? 7 : 6;
            const LONG curPinned = sharedStateView
                ? InterlockedCompareExchange(
                    reinterpret_cast<volatile LONG*>(&sharedStateView->pinnedWindowCount), 0, 0)
                : 0;
            const DWORD waitTimeout = (curPinned > 0) ? 1000 : INFINITE;
            const DWORD waitResult = WaitForMultipleObjects(handleCount, waitHandles, FALSE, waitTimeout);

            if (waitResult == WAIT_TIMEOUT) {
                // ピン留め中のウィンドウが閉じられたり外部解除されたら赤ドットと一覧を自動同期する
                const int latestCount = uclock::loader::WindowPinTool::PruneAndCountPinnedWindows();
                if (latestCount != static_cast<int>(curPinned)) {
                    syncPinnedWindowsToCore(-1);
                }
            } else if (waitResult == WAIT_OBJECT_0) {
                // 通常終了イベントを受信（右クリック「終了」または --unload）
                uclock::Logger::Info(L"終了シグナルを受信しました。コアDLLのクリーンアップ完了を待機します。");
                SetThreadExecutionState(ES_CONTINUOUS);
                uclock::loader::ElementSearchTool::CancelIfActive();
                uclock::loader::EyedropperTool::CancelIfActive();
                uclock::loader::WindowPinTool::CancelIfActive();
                if (uclock::loader::WindowPinTool::PruneAndCountPinnedWindows() > 0) {
                    int remaining = 0;
                    uclock::loader::WindowPinTool::UnpinWindowByHandle(0, remaining);
                    uclock::Logger::Info(L"終了に伴い、UClock でピン留めしていたウィンドウを解除しました。");
                }
                uclock::loader::HintTooltipWindow::Hide();
                uclock::loader::SettingsWindow::CloseIfOpen();
                uclock::loader::QuickActionWindow::CloseIfOpen();
                WaitForSingleObject(hCleanupDoneEvent, 5000);
                running = false;
            } else if (waitResult == WAIT_OBJECT_0 + 1) {
                // 終了＋エクスプローラー再起動イベントを受信（Shift 押下中の終了）
                ResetEvent(hShutdownRestartEvent);
                uclock::Logger::Info(L"終了＋エクスプローラー再起動シグナルを受信しました。");

                std::vector<SavedExplorerFolder> openFolders = CaptureOpenExplorerFolders();
                bool shouldRestore = false;
                if (!PromptRestartExplorerForShutdown(openFolders.size(), shouldRestore)) {
                    uclock::Logger::Info(L"ユーザーが終了＋エクスプローラー再起動をキャンセルしました。稼働を継続します。");
                    continue;
                }

                SetThreadExecutionState(ES_CONTINUOUS);
                uclock::loader::ElementSearchTool::CancelIfActive();
                uclock::loader::EyedropperTool::CancelIfActive();
                uclock::loader::WindowPinTool::CancelIfActive();
                if (uclock::loader::WindowPinTool::PruneAndCountPinnedWindows() > 0) {
                    int remaining = 0;
                    uclock::loader::WindowPinTool::UnpinWindowByHandle(0, remaining);
                    uclock::Logger::Info(L"終了に伴い、UClock でピン留めしていたウィンドウを解除しました。");
                }
                uclock::loader::HintTooltipWindow::Hide();
                uclock::loader::SettingsWindow::CloseIfOpen();
                uclock::loader::QuickActionWindow::CloseIfOpen();
                SetEvent(hFullShutdownEvent);
                SetEvent(hShutdownEvent);
                WaitForSingleObject(hCleanupDoneEvent, 5000);
                if (hExplorer) {
                    CloseHandle(hExplorer);
                    hExplorer = nullptr;
                }
                const DWORD oldPid = explorerPid;
                RestartExplorerProcess(oldPid);

                if (shouldRestore && !openFolders.empty()) {
                    // 新しい explorer.exe のタスクバー復帰を待機してからフォルダウィンドウを復元
                    for (int waitIdx = 0; waitIdx < 30; ++waitIdx) {
                        const DWORD newPid = uclock::loader::XamlInjector::FindTaskbarExplorerPid();
                        if (newPid != 0 && newPid != oldPid) {
                            break;
                        }
                        Sleep(500);
                    }
                    Sleep(800);
                    uclock::Logger::Info(
                        L"再起動前に開いていたフォルダウィンドウを再表示します (" +
                        std::to_wstring(openFolders.size()) + L" 件)。");
                    RestoreOpenExplorerFolders(openFolders);
                }
                running = false;
            } else if (waitResult == WAIT_OBJECT_0 + 2) {
                // 時計書式の設定 GUI 表示要求を受信
                uclock::loader::SettingsWindow::OpenOrActivate(
                    hInstance,
                    iniPath,
                    [hReloadEvent]() { SetEvent(hReloadEvent); });
            } else if (waitResult == WAIT_OBJECT_0 + 3) {
                // クイックアクション設定 GUI 表示要求を受信
                uclock::loader::QuickActionWindow::OpenOrActivate(
                    hInstance,
                    iniPath,
                    [hReloadEvent]() { SetEvent(hReloadEvent); });
            } else if (waitResult == WAIT_OBJECT_0 + 4) {
                // 操作ヒントツールチップ更新要求を受信
                const auto st = readSharedState();
                uclock::loader::HintTooltipWindow::Update(
                    hInstance,
                    st.hintText,
                    st.hintAnchorX,
                    st.hintAnchorY,
                    st.hintPlaceBelow != 0);
            } else if (waitResult == WAIT_OBJECT_0 + 5) {
                // コアDLL / 外部コマンドからの汎用コマンドキューを順次処理
                uclock::ipc::LoaderCommandKind cmd = uclock::ipc::LoaderCommandKind::None;
                while (uclock::ipc::PopLoaderCommand(sharedStateView, cmd)) {
                    switch (cmd) {
                    case uclock::ipc::LoaderCommandKind::TimerFinished: {
                        const auto st = readSharedState();
                        ShowTimerFinishedToastAsync(hInstance, st.finishedMinutes);
                        break;
                    }
                    case uclock::ipc::LoaderCommandKind::ConfirmCancelTimer: {
                        const auto st = readSharedState();
                        ShowCancelConfirmDialogAsync(st.remainingSeconds, hCancelTimerEvent);
                        break;
                    }
                    case uclock::ipc::LoaderCommandKind::ExecuteShortcut: {
                        const auto st = readSharedState();
                        const std::wstring keys = st.shortcutKeys;
                        if (!keys.empty()) {
                            std::thread([keys]() {
                                uclock::loader::ShortcutExecutor::Execute(keys);
                            }).detach();
                        }
                        break;
                    }
                    case uclock::ipc::LoaderCommandKind::SetCaffeineState: {
                        const auto st = readSharedState();
                        if (st.caffeineEnabled != 0) {
                            SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
                            uclock::Logger::Info(L"カフェインを有効化しました（スリープ・画面消灯を抑止）。");
                        } else {
                            SetThreadExecutionState(ES_CONTINUOUS);
                            uclock::Logger::Info(L"カフェインを解除しました。");
                        }
                        break;
                    }
                    case uclock::ipc::LoaderCommandKind::StartEyedropper: {
                        const auto reqSt = readSharedState();
                        uclock::loader::EyedropperStartParams eyeParams;
                        eyeParams.slotIndex = std::clamp(static_cast<int>(reqSt.eyedropperSlotIndex), 0, uclock::kColorPaletteSlots - 1);
                        eyeParams.autoCopyOnPick = (reqSt.eyedropperAutoCopy != 0);
                        eyeParams.loopPalette = (reqSt.eyedropperLoop != 0);
                        eyeParams.showMagnifierByDefault = (reqSt.eyedropperShowMagnifier != 0);
                        eyeParams.copyFormat = uclock::EyedropperColorFormatFromInt(reqSt.eyedropperCopyFormat);
                        eyeParams.wheelEnterDir = reqSt.eyedropperWheelEnterDir;
                        if (reqSt.clockRectRight > reqSt.clockRectLeft && reqSt.clockRectBottom > reqSt.clockRectTop) {
                            eyeParams.hasClockRect = true;
                            eyeParams.clockRect = RECT{
                                reqSt.clockRectLeft,
                                reqSt.clockRectTop,
                                reqSt.clockRectRight,
                                reqSt.clockRectBottom
                            };
                        }
                        for (int i = 0; i < uclock::kColorPaletteSlots; ++i) {
                            eyeParams.paletteHasColor[static_cast<size_t>(i)] = (reqSt.paletteHasColor[i] != 0);
                            eyeParams.paletteRgb[static_cast<size_t>(i)] = reqSt.paletteRgb[i];
                            eyeParams.paletteHex[static_cast<size_t>(i)] = reqSt.paletteHex[i];
                        }

                        const bool markedByThis = sharedStateView
                            ? (InterlockedCompareExchange(
                                   reinterpret_cast<volatile LONG*>(&sharedStateView->eyedropperRunning), 1, 0) == 0)
                            : true;
                        if (!sharedStateView || markedByThis) {
                            uclock::loader::HintTooltipWindow::Hide();
                            uclock::loader::WindowPinTool::CancelIfActive();
                            const bool started = uclock::loader::EyedropperTool::StartAsync(
                                hInstance,
                                eyeParams,
                                [sharedStateView, hSharedStateMap, hEyedropperSlotChangedEvent](int newSlotIndex) {
                                    const int clampedSlot = std::clamp(newSlotIndex, 0, uclock::kColorPaletteSlots - 1);
                                    if (sharedStateView) {
                                        sharedStateView->eyedropperActiveSlot = clampedSlot;
                                    } else if (hSharedStateMap) {
                                        void* view = MapViewOfFile(hSharedStateMap, FILE_MAP_WRITE, 0, 0, sizeof(uclock::ipc::SharedActionState));
                                        if (view) {
                                            reinterpret_cast<uclock::ipc::SharedActionState*>(view)->eyedropperActiveSlot = clampedSlot;
                                            UnmapViewOfFile(view);
                                        }
                                    }
                                    if (hEyedropperSlotChangedEvent) {
                                        SetEvent(hEyedropperSlotChangedEvent);
                                    }
                                },
                                [iniPath, sharedStateView, hSharedStateMap, hEyedropperResultEvent](
                                    uclock::loader::EyedropperOutcome outcome,
                                    int slotIndex,
                                    uint32_t rgb24,
                                    const std::wstring& hexText) {
                                    if (sharedStateView) {
                                        InterlockedExchange(reinterpret_cast<volatile LONG*>(&sharedStateView->eyedropperRunning), 0);
                                    }
                                    if (outcome == uclock::loader::EyedropperOutcome::PickedNewColor && !hexText.empty()) {
                                        // 選択中パレットへ新規色を上書き保存（uclock.ini へ永続化）
                                        uclock::UClockConfig latestCfg = uclock::ConfigManager::Load(iniPath);
                                        const int idx = std::clamp(slotIndex, 0, uclock::kColorPaletteSlots - 1);
                                        latestCfg.colorPalette[static_cast<size_t>(idx)] = hexText;
                                        uclock::ConfigManager::Save(iniPath, latestCfg);
                                        uclock::loader::QuickActionWindow::NotifyPaletteUpdated();
                                    }

                                    auto writeOutcome = [&](uclock::ipc::SharedActionState* st) {
                                        st->eyedropperResultMode = static_cast<int32_t>(outcome);
                                        st->eyedropperResultSlot = static_cast<int32_t>(slotIndex);
                                        st->pickedColorRgb = (outcome != uclock::loader::EyedropperOutcome::Cancelled) ? rgb24 : 0;
                                        wcsncpy_s(
                                            st->pickedColorHex,
                                            (outcome != uclock::loader::EyedropperOutcome::Cancelled) ? hexText.c_str() : L"",
                                            _TRUNCATE);
                                    };
                                    if (sharedStateView) {
                                        writeOutcome(sharedStateView);
                                    } else if (hSharedStateMap) {
                                        void* view = MapViewOfFile(hSharedStateMap, FILE_MAP_WRITE, 0, 0, sizeof(uclock::ipc::SharedActionState));
                                        if (view) {
                                            writeOutcome(reinterpret_cast<uclock::ipc::SharedActionState*>(view));
                                            UnmapViewOfFile(view);
                                        }
                                    }
                                    if (hEyedropperResultEvent) {
                                        SetEvent(hEyedropperResultEvent);
                                    }
                                });
                            if (!started && markedByThis && sharedStateView) {
                                InterlockedExchange(reinterpret_cast<volatile LONG*>(&sharedStateView->eyedropperRunning), 0);
                            }
                        }
                        break;
                    }
                    case uclock::ipc::LoaderCommandKind::StartElementSearch: {
                        uclock::loader::HintTooltipWindow::Hide();
                        uclock::loader::EyedropperTool::CancelIfActive();
                        uclock::loader::WindowPinTool::CancelIfActive();
                        uclock::loader::ElementSearchTool::StartAsync(
                            hInstance,
                            [iniPath, hSharedStateMap, hSearchAtPointEvent, hSearchResultEvent, hReloadEvent](bool picked, POINT pt) {
                                if (!picked) {
                                    return;
                                }

                                // ElementSearchTool スレッドを即座に開放するため、結果待機・ダイアログ表示は別スレッドで実行する
                                static std::atomic<bool> searchInFlight{ false };
                                bool expected = false;
                                if (!searchInFlight.compare_exchange_strong(expected, true)) {
                                    return;
                                }

                                HANDLE hSelfProc = GetCurrentProcess();
                                auto dupHandle = [hSelfProc](HANDLE src) -> HANDLE {
                                    if (!src) return nullptr;
                                    HANDLE dst = nullptr;
                                    if (!DuplicateHandle(hSelfProc, src, hSelfProc, &dst, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                                        return nullptr;
                                    }
                                    return dst;
                                };
                                HANDLE hMapDup = dupHandle(hSharedStateMap);
                                HANDLE hSearchAtPointDup = dupHandle(hSearchAtPointEvent);
                                HANDLE hSearchResultDup = dupHandle(hSearchResultEvent);
                                HANDLE hReloadDup = dupHandle(hReloadEvent);
                                if (!hMapDup || !hSearchAtPointDup || !hSearchResultDup) {
                                    if (hReloadDup) CloseHandle(hReloadDup);
                                    if (hSearchResultDup) CloseHandle(hSearchResultDup);
                                    if (hSearchAtPointDup) CloseHandle(hSearchAtPointDup);
                                    if (hMapDup) CloseHandle(hMapDup);
                                    searchInFlight.store(false);
                                    return;
                                }

                                std::thread([iniPath, hMapDup, hSearchAtPointDup, hSearchResultDup, hReloadDup, pt]() {
                                    struct InFlightGuard {
                                        HANDLE h1;
                                        HANDLE h2;
                                        HANDLE h3;
                                        HANDLE h4;
                                        ~InFlightGuard() {
                                            if (h4) CloseHandle(h4);
                                            if (h3) CloseHandle(h3);
                                            if (h2) CloseHandle(h2);
                                            if (h1) CloseHandle(h1);
                                            searchInFlight.store(false);
                                        }
                                    } guard{ hMapDup, hSearchAtPointDup, hSearchResultDup, hReloadDup };

                                    ResetEvent(hSearchResultDup);
                                    if (hMapDup) {
                                        void* view = MapViewOfFile(hMapDup, FILE_MAP_WRITE, 0, 0, sizeof(uclock::ipc::SharedActionState));
                                        if (view) {
                                            auto* st = reinterpret_cast<uclock::ipc::SharedActionState*>(view);
                                            st->searchClickX = pt.x;
                                            st->searchClickY = pt.y;
                                            st->searchFound = 0;
                                            st->searchTargetValue[0] = L'\0';
                                            st->searchElementName[0] = L'\0';
                                            st->searchElementType[0] = L'\0';
                                            st->searchSampleText[0] = L'\0';
                                            UnmapViewOfFile(view);
                                        }
                                    }
                                    if (hSearchAtPointDup) {
                                        SetEvent(hSearchAtPointDup);
                                    }

                                    if (WaitForSingleObject(hSearchResultDup, 4000) == WAIT_OBJECT_0) {
                                        const auto res = ReadSharedActionState(hMapDup);
                                        const std::wstring targetVal = res.searchTargetValue;
                                        const std::wstring elemName = res.searchElementName;
                                        const std::wstring elemType = res.searchElementType;
                                        const std::wstring sampleTxt = res.searchSampleText;

                                        if (res.searchFound != 0 && !targetVal.empty()) {
                                            std::wstring msg =
                                                L"クリックした箇所から以下の XAML 要素を検出しました。\n"
                                                L"時計の接続対象 (TargetElementName) として uclock.ini に保存しますか？\n\n"
                                                L"保存する識別子: " + targetVal + L"\n"
                                                L"要素名 (Name): " + (elemName.empty() ? L"(なし)" : elemName) + L"\n"
                                                L"型名: " + (elemType.empty() ? L"(不明)" : elemType);
                                            if (!sampleTxt.empty()) {
                                                msg += L"\n表示テキスト: " + sampleTxt;
                                            }
                                            const int ans = MessageBoxW(
                                                nullptr,
                                                msg.c_str(),
                                                L"UClock - 時計エリアの要素名調査",
                                                MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND);
                                            if (ans == IDYES) {
                                                uclock::UClockConfig latest = uclock::ConfigManager::Load(iniPath);
                                                latest.targetElementName = targetVal;
                                                if (uclock::ConfigManager::Save(iniPath, latest)) {
                                                    uclock::Logger::Info(L"TargetElementName を保存しました: " + targetVal);
                                                    if (hReloadDup) {
                                                        SetEvent(hReloadDup);
                                                    }
                                                }
                                            }
                                        } else {
                                            MessageBoxW(
                                                nullptr,
                                                L"クリックした位置から XAML 要素を取得できませんでした。\nタスクバーの時計の文字の上を直接クリックしてもう一度お試しください。",
                                                L"UClock - 時計エリアの要素名調査",
                                                MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
                                        }
                                    } else {
                                        MessageBoxW(
                                            nullptr,
                                            L"XAML 要素の応答がタイムアウトしました。もう一度お試しください。",
                                            L"UClock - 時計エリアの要素名調査",
                                            MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
                                    }
                                }).detach();
                            });
                        break;
                    }
                    case uclock::ipc::LoaderCommandKind::StartWindowPin: {
                        uclock::loader::HintTooltipWindow::Hide();
                        uclock::loader::EyedropperTool::CancelIfActive();
                        uclock::loader::ElementSearchTool::CancelIfActive();
                        const uclock::UClockConfig latestCfg = uclock::ConfigManager::Load(iniPath);
                        const int maxPins = latestCfg.windowPinAllowMultiple ? 3 : 1;
                        uclock::loader::WindowPinTool::StartAsync(
                            hInstance,
                            maxPins,
                            [syncPinnedWindowsToCore](
                                uclock::loader::WindowPinOutcome outcome,
                                int /*activePinnedCount*/) {
                                syncPinnedWindowsToCore(static_cast<int32_t>(outcome));
                            });
                        break;
                    }
                    case uclock::ipc::LoaderCommandKind::UnpinWindow: {
                        const auto st = readSharedState();
                        int remaining = 0;
                        const auto outcome = uclock::loader::WindowPinTool::UnpinWindowByHandle(
                            st.unpinTargetHwnd, remaining);
                        syncPinnedWindowsToCore(static_cast<int32_t>(outcome));
                        break;
                    }
                    default:
                        break;
                    }
                }
            } else if (hExplorer && waitResult == WAIT_OBJECT_0 + 6) {
                // explorer.exe が再起動された -> 30秒以内の連続異常終了時は安全のため自動再接続を停止
                const ULONGLONG nowTick = GetTickCount64();
                const bool rapidRepeatedExit =
                    (lastExplorerExitTick != 0 && (nowTick - lastExplorerExitTick) <= 30000);
                lastExplorerExitTick = nowTick;

                uclock::Logger::Warn(L"explorer.exe の終了を検知しました。");
                if (sharedStateView) {
                    InterlockedExchange(reinterpret_cast<volatile LONG*>(&sharedStateView->clockHoverActive), 0);
                    InterlockedExchange(reinterpret_cast<volatile LONG*>(&sharedStateView->touchpadWheelDelta), 0);
                    InterlockedExchange(reinterpret_cast<volatile LONG*>(&sharedStateView->eyedropperRunning), 0);
                    sharedStateView->hoverClockLeft = 0;
                    sharedStateView->hoverClockTop = 0;
                    sharedStateView->hoverClockRight = 0;
                    sharedStateView->hoverClockBottom = 0;
                }
                SetThreadExecutionState(ES_CONTINUOUS);
                uclock::loader::ElementSearchTool::CancelIfActive();
                uclock::loader::EyedropperTool::CancelIfActive();
                uclock::loader::WindowPinTool::CancelIfActive();
                uclock::loader::HintTooltipWindow::Hide();

                if (rapidRepeatedExit) {
                    uclock::Logger::Error(L"30 秒以内に explorer.exe の異常終了が連続したため、自動再接続を停止します。");
                    uclock::loader::SettingsWindow::CloseIfOpen();
                    uclock::loader::QuickActionWindow::CloseIfOpen();
                    MessageBoxW(
                        nullptr,
                        L"30 秒以内に explorer.exe の異常終了が連続して発生したため、\n"
                        L"タスクバー保護のため UClock の自動再起動を停止しました。\n\n"
                        L"Windows のアップデートや設定の影響が考えられるため、\n"
                        L"必要に応じて設定を確認のうえ手動で再起動してください。",
                        L"UClock - 安全保護機能",
                        MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
                    running = false;
                } else {
                    uclock::Logger::Warn(L"explorer.exe 再起動後に自動再接続します。");
                    needReinject = true;
                    if (WaitForSingleObject(hShutdownEvent, 2000) == WAIT_OBJECT_0) {
                        uclock::loader::SettingsWindow::CloseIfOpen();
                        uclock::loader::QuickActionWindow::CloseIfOpen();
                        running = false;
                    }
                }
            } else {
                running = false;
            }
        }
        if (hExplorer) {
            CloseHandle(hExplorer);
        }
    }

    SetThreadExecutionState(ES_CONTINUOUS);
    uclock::loader::TouchpadWatcher::Stop();
    uclock::loader::ElementSearchTool::CancelIfActive();
    uclock::loader::EyedropperTool::CancelIfActive();
    uclock::loader::WindowPinTool::CancelIfActive();
    if (uclock::loader::WindowPinTool::PruneAndCountPinnedWindows() > 0) {
        int remaining = 0;
        uclock::loader::WindowPinTool::UnpinWindowByHandle(0, remaining);
        uclock::Logger::Info(L"終了に伴い、UClock でピン留めしていたウィンドウを解除しました。");
    }
    uclock::loader::HintTooltipWindow::Shutdown();
    uclock::loader::SettingsWindow::CloseIfOpen();
    uclock::loader::QuickActionWindow::CloseIfOpen();
    uclock::Logger::Info(L"=== UClock ローダー終了 ===");

    if (sharedStateView) {
        InterlockedExchange(reinterpret_cast<volatile LONG*>(&sharedStateView->clockHoverActive), 0);
        InterlockedExchange(reinterpret_cast<volatile LONG*>(&sharedStateView->touchpadWheelDelta), 0);
        InterlockedExchange(reinterpret_cast<volatile LONG*>(&sharedStateView->eyedropperRunning), 0);
        sharedStateView->hoverClockLeft = 0;
        sharedStateView->hoverClockTop = 0;
        sharedStateView->hoverClockRight = 0;
        sharedStateView->hoverClockBottom = 0;
        UnmapViewOfFile(sharedStateView);
    }
    if (hSharedStateMap) CloseHandle(hSharedStateMap);
    CloseHandle(hShutdownRestartEvent);
    CloseHandle(hWindowPinResultEvent);
    CloseHandle(hTouchpadWheelEvent);
    CloseHandle(hSearchResultEvent);
    CloseHandle(hSearchAtPointEvent);
    CloseHandle(hEyedropperResultEvent);
    CloseHandle(hEyedropperSlotChangedEvent);
    CloseHandle(hLoaderCommandEvent);
    CloseHandle(hUpdateHintEvent);
    CloseHandle(hCancelTimerEvent);
    CloseHandle(hOpenQuickActionEvent);
    CloseHandle(hOpenSettingsEvent);
    CloseHandle(hReloadEvent);
    CloseHandle(hCleanupDoneEvent);
    CloseHandle(hReadyEvent);
    CloseHandle(hResumeEvent);
    CloseHandle(hFullShutdownEvent);
    CloseHandle(hShutdownEvent);
    if (SUCCEEDED(coHr)) {
        CoUninitialize();
    }
    CloseHandle(hMutex);
    return 0;
}
