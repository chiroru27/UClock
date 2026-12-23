# UClock — Custom Taskbar Clock for Windows 11 (22H2–26H2)

[日本語](README.md) | English

![UClock Banner](docs/banner.png)

A lightweight, completely portable custom taskbar clock for the XAML-based Windows 11 taskbar, including top-positioned and slim taskbars.  
*(Tested and verified on Windows 11 26H2. Note: The application UI is currently available in Japanese only, though the clock's day and month formatting supports both English and Japanese. UI labels below are translated for reference.)*

## Key Features

![UClock Clock Format Settings](docs/settings-ui.png)

- **Completely Portable & Zero External Dependencies (`/MT` Static Linking)**: Distributed as just two files — `UClock.exe` and `UClockCore.dll`. Runs out of the box even on Windows 11 PCs without the Visual C++ Redistributable installed, and automatically generates `uclock.ini` on first launch.
- **XAML Diagnostics Attachment (`InitializeXamlDiagnosticsEx`)**: Connects directly to the XAML visual tree within `explorer.exe` without requiring PDB symbols or third-party hooking frameworks. Includes fallback connection handling when coexisting with tools such as TranslucentTB, automatic detection if internal element names change, and a built-in click-to-inspect element finder.
- **Crash-Loop Protection**: If `explorer.exe` terminates unexpectedly multiple times within 30 seconds, UClock automatically stops re-attaching and displays a notification dialog.
- **Two-Line Clock & Clipping Fixes for Slim / Top Taskbars**: Automatically relaxes `LineHeight`, `FontSize`, and `Margin` on the clock `TextBlock`, as well as `MaxHeight`, `Padding`, and `Margin` constraints on parent containers (toggleable live from the Settings GUI).
- **Unified Settings GUI (9 Tabs, Real-Time Preview & Update Check)**: Manage clock formatting (presets, custom format patterns, font picker with typeface previews, size, line height, font weight, margins), Quick Actions, and version info in a single Settings window. Supports per-tab "Reset to Default" (with confirmation), manual update checking, and direct download of the latest ZIP from GitHub Releases (no automatic background network access).
- **Windows 11–Style Context Menu & `Shift` Power-User Mode**:
  - **Normal Right-Click**: Clock Format Settings, Quick Action Settings, enabled Quick Actions (Timer only by default; Text Snippets, Shortcut, Caffeine, Eyedropper, and Window Pin can each be toggled individually), Start with Windows, and Exit UClock (Restore Default Clock).
  - **While Holding `Shift` (`Shift` + Right-Click, or pressing `Shift` while the menu is open)**: Reveals "Open Config File (`uclock.ini`)", "Reload Config", and "Inspect Clock Element Name", and switches the bottom item to **"Exit UClock + Restart Explorer"**.
- **Registry-Free Auto-Startup**: Manages startup cleanly by creating or removing a `UClock.lnk` shortcut in `shell:startup` without modifying the Windows Registry.

### Quick Actions (Scroll Wheel, Touchpad & Double-Click)

Out of the box, UClock runs as a clean, minimal two-line taskbar clock (defaults: **Scroll Up / Down = None**, **Double-Click = Open Clock Format Settings**). When desired, you can assign any of the 6 built-in utility actions below to **Scroll Up**, **Scroll Down** (supports both mouse wheels and Precision Touchpad two-finger scrolling), or **Double-Click** over the taskbar clock, and toggle each action's visibility in the right-click menu.

The **"Prioritize double-click action"** option (enabled by default) reduces accidental Notification Center popups when double-clicking the clock. A scroll overshoot prevention mechanism is also included to prevent accidental activation when returning to the default clock display.

![UClock Quick Actions Demo](docs/quick-action-demo.gif)

| Action | Description | Usage & Highlights |
|---|---|---|
| **Timer** | Quick countdown timer in minutes. Notifies you on completion via Windows Notification Center and a gentle blinking animation on the taskbar clock. | Scroll to choose minutes and click to start. Shows a small timer icon to the left of the clock while running; scroll to check remaining time, or double-click to cancel. |
| **Text Snippets** | Copy up to 5 saved text snippets with monochrome icons, line breaks (`\n`), and dynamic date/time placeholders (e.g., `{yyyy/mm/dd HH:nn}`). | Scroll through your saved snippets on the clock, preview each one in a live tooltip, and click to copy. When enabled, scrolling forward from the last slot wraps around to the first. |
| **Shortcut** | Trigger any custom keyboard shortcut (such as `Win+Tab` or `Win+Shift+S`) with a mouse gesture on the clock. | Uses a scroll-to-charge mechanism: keep scrolling until the configured threshold is reached to trigger the action. Scroll in the opposite direction or move the cursor away from the clock to cancel. Includes interactive scroll sensitivity calibration and an optional lock to prevent consecutive triggers. |
| **Caffeine** | Temporarily prevents display sleep and system standby, with an automatic timeout (default 1 hour; configurable from Unlimited to 5 hours). | Toggle via scroll-to-charge gesture or context menu. Displays a persistent orange dot to the left of the clock while active (hover to see remaining time). |
| **Eyedropper** | Sample the color of any pixel on the screen and store it in a 5-slot color palette (DPI-, multi-monitor-, and DisplayHDR-aware). Supports 6 output formats: HEX, `0x` literal, RGB, HSL, HSV, and CSS Modern RGB. | Scroll to enter pick mode; hold `Shift` (or enable always-on in Settings) to show a 15×15 pixel circular magnifier. Use the floating cursor card (with color swatch & slot badge) while scrolling through slots 1–5. Click anywhere to capture, and copy via the clock or Settings UI (supports auto-copy, wrap-around looping, and live UI sync). |
| **Window Pin** | Click any window on screen to toggle Always on Top. | Launch via scroll-to-charge gesture, double-click, or context menu. Preview the target app icon and status badge in the floating cursor card and click to toggle (single-window mode with automatic switching by default, or up to 3 simultaneous pinned windows when enabled). Displays a persistent pink dot to the left of the clock; inspect, unpin individually, or unpin all from the right-click submenu. |

![UClock General Settings](docs/quick-action-ui.png)

---

## Usage

1. Place `UClock.exe` and `UClockCore.dll` in any folder and run `UClock.exe` with **standard user privileges (no administrator rights required)**.
   - `uclock.ini` is automatically created in the same folder on first launch.
2. **Double-click** or **right-click** the taskbar clock:
   - **Clock Format Settings** (also opened by double-clicking by default, or by launching `UClock.exe` again while already running): Opens the Clock Format tab with live preview for pattern, font, size, line height, weight, and margins.
   - **Quick Action Settings**: Opens the General tab to configure input bindings, individual Quick Actions (Timer / Text Snippets / Shortcut / Caffeine / Eyedropper / Window Pin), and the About tab (manual GitHub update check, direct download of the latest ZIP, and opening `uclock.ini`).
   - **Start with Windows**: Creates or removes a shortcut in `shell:startup`.
   - **Exit UClock (Restore Default Clock)**: Reverts all taskbar changes cleanly and exits without restarting `explorer.exe`.
   - **While Holding `Shift`**: Reveals "Open Config File (`uclock.ini`)", "Reload Config", "Inspect Clock Element Name", and "Exit UClock + Restart Explorer" (releases all DLL handles immediately).
3. Command-line options:
   - `UClock.exe --settings` : Open Clock Format Settings
   - `UClock.exe --quick-action` : Open Quick Action Settings
   - `UClock.exe --search` : Click the clock area to inspect its XAML element name and save it to `uclock.ini`
   - `UClock.exe --reload` : Reload `uclock.ini`
   - `UClock.exe --unload` : Safely exit UClock and restore the default clock
   - `UClock.exe --unload-restart` : Safely exit UClock and restart `explorer.exe`

---

## Building from Source (Windows 11 / MSVC + CMake)

UClock has no third-party dependencies and can be built completely offline.

### Prerequisites
- **Visual Studio 2022** or **Build Tools for Visual Studio 2022**
  - Workload: **Desktop development with C++** (MSVC x64, Windows 11 SDK `10.0.22621.0` or later, CMake tools)

### Build Commands

```powershell
# 1. Configure CMake
cmake -S . -B build -G "Visual Studio 17 2022" -A x64

# 2. Build Release
cmake --build build --config Release
```

*Note: If your workspace is inside OneDrive or a path containing non-ASCII characters, specify an ASCII-only build directory such as `-B C:\tmp\uclock-build`.*

Once built, the two portable output files are placed in:

```text
build\bin\Release\
├── UClock.exe
└── UClockCore.dll
```

---

## Important Notes & Disclaimer

- **Windows SmartScreen Warning**: Because the prebuilt binaries are currently unsigned, Windows SmartScreen may display a "Windows protected your PC" warning when you launch the application for the first time. If you trust the source, click **"More info" → "Run anyway"**, or build directly from source.
- **Windows Update Compatibility**: Because UClock connects to the internal XAML visual tree of `explorer.exe`, future Windows Updates may alter clock element names or layout structure. If the configured element name cannot be found, UClock automatically attempts to locate the clock by matching its displayed time text. If detection still fails, hold **`Shift` + right-click → Inspect Clock Element Name** (or run `UClock.exe --search`) and click the clock to update `TargetElementName=` in `uclock.ini` automatically. Diagnostic options (`EnableLog=1` and `DumpVisualTree=1`) are also available in `uclock.ini`.
- This software is provided "as is", without warranty of any kind, under the MIT License. Use at your own risk.

---

## Troubleshooting

1. **Text is clipped vertically on a slim taskbar**
   - Open Clock Format Settings and fine-tune **Font Size** (e.g., `10.0`–`11.0`) and **Line Height** (e.g., `11.0`–`12.0`), then click Apply.
2. **Cannot overwrite `UClockCore.dll` when updating**
   - Starting with `v1.3.1`, UClock shadow-copies `UClockCore.dll` into `%TEMP%\UClock\` on startup, so the DLL in your app folder is never locked. Simply use the normal **Exit UClock (Restore Default Clock)** menu item to overwrite files or delete the folder without restarting Explorer (stale temp files are cleaned up automatically on subsequent launches).
   - When upgrading from `v1.3.0` or earlier for the first time, use **`Shift` + right-click → Exit UClock + Restart Explorer** once to release the old locked DLL before overwriting.
3. **Slight delay (~0.2 s) when single-clicking the clock to open Notification Center**
   - Uncheck **"Prioritize double-click action"** in the General tab of Settings to restore instant single-click opening.

---

## License

[MIT License](LICENSE) — Copyright (c) 2026 chiroru

Forks, modifications, redistributions, issues, and pull requests are welcome!
