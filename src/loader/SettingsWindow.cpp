#include "loader/SettingsWindow.h"
#include "loader/QuickActionWindow.h"

namespace uclock::loader {

void SettingsWindow::OpenOrActivate(
    HINSTANCE hInstance,
    const std::wstring& iniPath,
    std::function<void()> onConfigSaved) {
    // 統合設定ウィンドウの「時計の書式」タブ (0) を直接開く
    QuickActionWindow::OpenOrActivate(hInstance, iniPath, std::move(onConfigSaved), 0);
}

void SettingsWindow::CloseIfOpen() {
    QuickActionWindow::CloseIfOpen();
}

} // namespace uclock::loader
