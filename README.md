# Desktop Control 0.1.4

[Русская версия](README_ru.md)

Desktop Control is a local MCP server written in C++23 for Windows 10 22H2 and Windows 11 (x64). It runs with standard user privileges and works with Win32 and packaged Windows apps, including UWP and packaged WinUI apps.

## What it can do

- Discover, launch, activate, and close application windows.
- Capture individual windows as PNG images using Windows Graphics Capture, with hardware acceleration or the WARP software backend.
- Read Windows UI Automation (UIA) controls and use supported actions such as pressing buttons, setting values, and selecting items.
- Send mouse and keyboard input, type Unicode text, and paste multiline text. When pasting supplied text, the server temporarily uses the clipboard and restores its previous contents if they can be backed up and the clipboard still belongs to the server. New clipboard contents copied during the paste take precedence.
- After input, wait for a control to appear or disappear, an owned window to open, or the target window to close.

## Connect an MCP client

1. Place `desktop-control.exe` and `desktop-control-foreground.exe` from the same build in one folder.
2. Set `command` in [mcp-config.example.json](mcp-config.example.json) to the full path to `desktop-control.exe`. Add the entry to a client that supports local MCP connections over standard input and output (`stdio`) and can receive images.
3. Start the client in your interactive Windows session with the desktop unlocked. Reconnect the client after updating the executables or changing the launch options.

The repository also includes a [Codex plugin](desktop-control-plugin/plugin.json). It starts the server from `%USERPROFILE%\Documents\Codex\desktop-control.exe`. Place both executables in that folder when using the plugin.

## Session permission and indicators

When the first task starts, Desktop Control prompts for access to screenshots, UI Automation, the mouse, and the keyboard. Click **Allow this session** to grant permission until the MCP connection closes, including for subsequent tasks in that connection. Capture and control require both permission and visible indicators. If you decline or miss the prompt, ask the client to show it again.

Blue borders mark the screens, and a yellow border marks the selected window. The panel shows the task and its current stage without taking keyboard focus. Press the physical **Esc** key or click **Stop** to pause control. Continuing requires an explicit request to resume. When a task ends, the borders disappear and the panel shows the result for about two seconds. The server excludes its overlays from screenshots and from its list of target windows and UIA elements.

The interface uses Russian when it is the first preferred Windows display language and English otherwise. To change it, add `--language ru` or `--language en` to the server's launch arguments in the MCP client configuration.

The server runs locally. The MCP client receives screenshots and UIA data and determines whether to transmit them elsewhere.

## Windows limitations

- Capture and input require an unlocked, interactive Windows desktop. Windows services, Session 0, and the secure desktop are unsupported.
- The server cannot capture or send input to minimized windows. Windows privilege isolation (UIPI) restricts control of elevated apps.
- The server captures SDR only. HDR returns an error, and Windows may withhold protected content.
- UIA coverage depends on the application. Canvas content and some custom controls may only be available in screenshots.
- When Windows denies ordinary window activation, the server can bring the window into focus with a visible mouse click. This requires an unobstructed point in the target window.

## Build and test

Install the MSVC x64 build tools, Windows SDK 10.0.22621.0 or later, and Visual Studio's CMake (3.28 or later) and Ninja tools. Full mode also requires Python for the MCP protocol test. The repository bundles [nlohmann/json 3.12.0](third_party/DEPENDENCIES.md) under the MIT license. The server downloads no dependencies at startup.

Run either command from the repository folder.

```powershell
.\build.ps1
.\build.ps1 -Mode Full
```

- **Build** is the default mode. It builds the server and its foreground helper without building or running tests. If CMake or Ninja is unavailable, use `.\build.ps1 -Direct` to build the two executables with MSVC directly.
- **Full** builds the executables and tests, runs the MCP protocol, UIA registry, and timeout tests through CTest, then runs the `fixture` and `paste_wait` integration scenarios in sequence. Run it on an unlocked desktop and leave the mouse and keyboard idle until it finishes. Logs and screenshots go into separate scenario folders under `build\integration-results` by default.

Both modes default to a Release build in `build`. Use `-BuildDir` to select another output folder. In a CMake build, use `-Configuration` to switch configurations. The script sets CMake's `BUILD_TESTING` to `OFF` for Build and `ON` for Full, including when both modes use the same build folder.

To assemble a portable package from the CMake build, run `cmake --install .\build --prefix .\build\portable` from a terminal with CMake on `PATH`. The output contains both executables, the English README, the example MCP configuration, the diagnostics script, and the dependency license.

### Interactive tests

After a Full build, you can run `build\desktop-control-integration.exe` separately on an unlocked desktop. The tests show visible indicators and use the mouse and keyboard. The test client simulates responses to its own server's consent dialog. To adjust settings for either an individual run or Full mode, copy [integration-config.example.json](integration-config.example.json) beside the test executable as `integration-config.json`. The test client writes logs and screenshots to `integration-results` beside the executable by default. Set `results_dir` to choose another folder or lower `cycles` to shorten the default scenario.

For an individual run, set `scenario` to select a test. With no setting, `fixture` runs against the bundled test application. Full mode selects its two scenarios regardless of this setting and uses a separate results subfolder for each.

| Scenario | Coverage |
| --- | --- |
| `fixture` | Screenshots, UIA, Unicode input, and input cancellation. Optional checks cover window geometry and status expiry. |
| `paste_wait` | Clipboard paste and waiting for changes in the target application. |
| `consent` | Session permission, denial, timeout, and retry. |
| `foreground` | Window activation when Windows restricts focus changes. |
| `indicator_failure` | Control pauses when an indicator fails. |
| `acceptance` | Notepad, Calculator, and Paint. `paint_only` runs only Paint. The Paint test waits for a `paint-actions.json` file in the results folder with strokes based on `paint-initial.png`. |
| `uwp_probe` | Launch, capture, and UIA in an installed copy of DevToys. Close DevToys before running this scenario. |

## Diagnostics and timeouts

Run these commands from the repository folder after building.

```powershell
.\build\desktop-control.exe --diagnostics
.\build\desktop-control.exe --timeout 300 --language ru --diagnostics
.\build\desktop-control.exe --test-worker-recovery
```

`--diagnostics` prints JSON with Windows and session information, server state, and effective `timeouts`. `--test-worker-recovery` checks recovery from hung capture, UIA, and app-launch workers and takes about 15 seconds. In the portable package, `.\diagnose.ps1` runs diagnostics and `.\diagnose.ps1 -WorkerRecovery` also runs the recovery check.

`--timeout SECONDS` accepts an integer from 1 to 86400 and sets the internal timeout for each supported stage and the lifetime of a window observation. Default timeouts include 5 s for workers and indicators, 2 s for a frame, 3 s for a UIA scan, 15 s for app launch, 45 s for session consent, 800 ms for the title-bar search, and 60 s for an observation. Set the MCP client's overall request timeout in the client. See [mcp-config.timeout.example.json](mcp-config.timeout.example.json) for server launch options.

## Source layout

- `src/main.cpp` handles command-line options, and `src/server.cpp` implements the MCP server.
- `src/desktop.cpp` manages applications, windows, and input. `src/capture.cpp` and `src/uia.cpp` handle screenshots and UI Automation.
- `src/foreground.cpp` and `src/foreground_helper.cpp` handle session permission and window focus. [foreground_permission.hpp](include/foreground_permission.hpp) exposes the native focus permission API.
- `src/indicator.cpp` implements the panel, borders, and pause controls. `resources/strings.hpp` holds the English and Russian UI strings.
- `src/common.cpp` contains shared Windows utilities and manages worker processes.
