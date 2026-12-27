cmake_minimum_required(VERSION 3.20)

project(UClock VERSION 1.4.1 LANGUAGES C CXX)

# Windows / MSVC 環境向け設定
if(NOT WIN32)
    message(WARNING "UClock は Windows 11 (MSVC) 向けプロジェクトです。")
endif()

# どの Windows 11 PC でも追加ランタイム不要で動作するよう MSVC ランタイムを静的リンク (/MT)
if(MSVC)
    cmake_policy(SET CMP0091 NEW)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ポータブル構成のため、exe / dll を同一ディレクトリへ出力
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

# 共通コンパイル定義・オプション
add_library(uclock_common STATIC
    src/common/ColorFormat.h
    src/common/ColorFormat.cpp
    src/common/Config.h
    src/common/Config.cpp
    src/common/ClockFormatter.h
    src/common/ClockFormatter.cpp
    src/common/IpcProtocol.h
    src/common/Logger.h
    src/common/Logger.cpp
    src/common/StartupManager.h
    src/common/StartupManager.cpp
)

target_link_libraries(uclock_common PUBLIC
    ole32
    shell32
    uuid
)

target_include_directories(uclock_common PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_compile_definitions(uclock_common PUBLIC
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    WINVER=0x0A00
    _WIN32_WINNT=0x0A00
)

if(MSVC)
    target_compile_options(uclock_common PUBLIC
        /utf-8
        /W4
        /EHsc
        /permissive-
    )
endif()

# ------------------------------------------------------------------------------
# UClockCore.dll (explorer.exe 内に注入される XAML TAP コア)
# ------------------------------------------------------------------------------
add_library(UClockCore SHARED
    src/core/DllMain.cpp
    src/core/UClockTapSite.h
    src/core/UClockTapSite.cpp
    src/core/ClockVisualController.h
    src/core/ClockVisualControllerHelpers.h
    src/core/ClockVisualController.cpp
    src/core/ClockElementDiscovery.cpp
    src/core/ClockQuickActions.cpp
    src/core/ClockContextMenu.cpp
    src/core/ContextMenuHandler.h
    src/core/ContextMenuHandler.cpp
    src/core/UClockCore.def
    src/core/UClockCore.rc
)

target_link_libraries(UClockCore PRIVATE
    uclock_common
    windowsapp
    ole32
    oleaut32
    user32
    shell32
    advapi32
)

if(MSVC)
    # C++/WinRT ヘッダが大きいため /bigobj を付与
    target_compile_options(UClockCore PRIVATE /bigobj)
endif()

# ------------------------------------------------------------------------------
# UClock.exe (常駐ローダー / 設定GUI / 注入・終了コントローラ)
# ------------------------------------------------------------------------------
add_executable(UClock WIN32
    src/loader/main.cpp
    src/loader/XamlInjector.h
    src/loader/XamlInjector.cpp
    src/loader/SettingsWindow.h
    src/loader/SettingsWindow.cpp
    src/loader/QuickActionWindow.h
    src/loader/QuickActionWindow.cpp
    src/loader/ChargeCalibratorDialog.h
    src/loader/ChargeCalibratorDialog.cpp
    src/loader/ShortcutCaptureDialog.h
    src/loader/ShortcutCaptureDialog.cpp
    src/loader/HintTooltipWindow.h
    src/loader/HintTooltipWindow.cpp
    src/loader/ShortcutExecutor.h
    src/loader/ShortcutExecutor.cpp
    src/loader/EyedropperTool.h
    src/loader/EyedropperTool.cpp
    src/loader/ElementSearchTool.h
    src/loader/ElementSearchTool.cpp
    src/loader/ScreenPickHelper.h
    src/loader/ScreenPickHelper.cpp
    src/loader/UpdateChecker.h
    src/loader/UpdateChecker.cpp
    src/loader/WindowPinTool.h
    src/loader/WindowPinTool.cpp
    src/loader/TouchpadWatcher.h
    src/loader/TouchpadWatcher.cpp
    src/loader/ResourceIds.h
    src/loader/UClock.rc
    src/loader/UClock.manifest
)

target_link_libraries(UClock PRIVATE
    uclock_common
    windowsapp
    ole32
    oleaut32
    user32
    gdi32
    gdiplus
    d3d11
    dxgi
    comctl32
    comdlg32
    uxtheme
    dwmapi
    shell32
    advapi32
    psapi
    hid
    msimg32
    winhttp
    version
)

# ------------------------------------------------------------------------------
# 自動動作チェック（外部依存ゼロ・UClock.exe / UClockCore.dll 本体には影響なし）
# ------------------------------------------------------------------------------
enable_testing()
add_executable(UClockTests
    tests/unit_tests.cpp
    src/loader/ShortcutExecutor.cpp
    src/loader/UpdateChecker.cpp
)

target_link_libraries(UClockTests PRIVATE
    uclock_common
    user32
    comdlg32
    shell32
    ole32
    uuid
    winhttp
)

add_test(NAME UClockUnitTests COMMAND UClockTests)
