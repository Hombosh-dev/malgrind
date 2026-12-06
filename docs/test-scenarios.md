# Manual Test Scenarios

Step-by-step manual verification checklists covering the 11 core end-user workflows plus real-machine Windows 10/11 and macOS packaging and hardware tests.

## Prerequisites

- A packaged build (`.deb`, `.dmg`, or `.exe`) or local dev build (`cd app && pnpm tauri dev`).
- At least one supported MCU board (e.g. ESP32 running `firmware/esp32` or `firmware/esp32_leaks`, STM32, or RP2040); for Scenario 3, a debug probe (ST-Link, J-Link, CMSIS-DAP / Raspberry Pi Debug Probe, or built-in USB-JTAG) with OpenOCD installed; for Scenario 9, two identical boards.

---

## Core User Scenarios

### 1. First Run & Setup

**Goal:** Verify clean first-launch experience, PlatformIO setup, and serial port permission handling.

1. Launch `malgrind` with a fresh data directory (no prior projects or runs).
2. Confirm the start screen opens cleanly with a prominent **+ New project** call to action and no uncaught errors.
3. On a machine without PlatformIO installed:
   - Confirm the start screen / Profile screen offers **Install PlatformIO**.
   - Click **Install PlatformIO** and verify progress logs stream live.
   - Verify PlatformIO installs into `~/.platformio/penv` (or `<SystemDrive>\.platformio\penv` on Windows) without administrator privileges and disappears from the missing-tools prompt once complete.
4. On Linux, when the current user is not in the serial port group (`dialout` / `uucp`):
   - Connect a USB serial board and open a project's **Profile** screen.
   - Confirm the board tile reports permission denied and shows **Grant access...** (or manual `sudo` instructions if `pkexec` is unavailable).
   - Click **Grant access...**, complete the `pkexec` prompt, and verify the port becomes accessible immediately without rebooting.
5. Verify that if `git` is missing, attempting a GitHub import reports a clear actionable error rather than crashing.

---

### 2. New Project from GitHub

**Goal:** Verify GitHub URL validation, shallow cloning, error visibility, and the untrusted-repository gate.

1. Click **+ New project** and select the **GitHub link** option.
2. Test invalid URLs (e.g. `not-a-url`, `https://example.com/a/b`, private/nonexistent repo):
   - Confirm invalid forms are rejected with a clear message before or during clone.
   - On a clone failure, confirm the **BuildLog** remains visible so the user can read git's error output.
3. Paste a valid public PlatformIO repository URL (test `owner/repo`, `https://github.com/owner/repo`, `.git` suffix, and trailing slash).
4. Start the clone and verify:
   - The **Cancel** button is disabled while cloning is in progress.
   - Clone progress streams in the log and completes into malgrind's managed projects directory.
5. Open the cloned project and navigate to **Profile** -> **Build & flash**:
   - Confirm malgrind requires explicit **trust** confirmation before running PlatformIO build scripts from a cloned repository.
   - Confirm trusting persists for subsequent builds of that project.

---

### 3. No-Code Debug-Probe Flow

**Goal:** Verify profiling an existing firmware over OpenOCD without source code or flashing.

1. Connect a supported debug probe wired to a target board (SWD/JTAG) and confirm `openocd` is installed.
2. Click **+ New project** and choose **No code, just a board** (confirm the description mentions **Debug Probe**).
3. Optionally attach the target's `.elf` file for symbol names (also verify it works without an ELF, showing raw addresses).
4. On the **Profile** screen:
   - Confirm the debug probe appears as a selectable device tile.
   - Confirm **Build & flash** is disabled with `"this project has no source code"`.
   - Select the debug probe and choose **Debug probe**.
5. In the **Run settings** panel:
   - Pick or enter the OpenOCD target config (e.g. `target/stm32f4x.cfg`, `target/rp2040.cfg`, or `target/esp32.cfg`).
   - Start the run.
6. Confirm live flat PC samples arrive in the **Flamegraph** and **Functions** views without modifying flash.
7. Stop the run and verify it is saved in run history and replays cleanly.

---

### 4. Flash & Profile (End-to-End Local Project)

**Goal:** Verify local project import, safe backup, Build & flash, all live views, notes, and exports.

1. Click **+ New project**, drag-and-drop `firmware/esp32` (or use *Choose folder...*), and confirm the source folder is never modified (`git status` stays clean).
2. Select the connected board and click **Build & flash**.
3. In **Run settings**, verify detected environment, sampling rate (`997 Hz`), and Advanced commands; click start.
4. Confirm malgrind backs up the board's flash to `<data_dir>/backups/<board-key>/<time>.bin` before flashing (first time on that board).
5. Once live:
   - **Flamegraph:** stacks animate smoothly; test **Core** and **Window** (`5 s`, `10 s`, `30 s`, `60 s`, `whole run`) filters.
   - **Functions:** click a function to inspect **Called by** / **Calls** and its **Samples/s** time-series strip.
   - **Memory:** verify heap charts (Free, Min free, Largest block, Total).
   - **Tasks:** verify FreeRTOS task table (CPU %, Priority, Core, State, Min stack free).
   - **Scrubber:** scrub backwards during a live run and click **Back to live**.
6. Click **Notes**, enter a note, blur the field, and verify the saved-note indicator dot appears and persists on the start screen.
7. Open **Export** and save:
   - Folded stacks (`.folded`)
   - Speedscope (`.speedscope.json`)
   - Flamegraph SVG (`.svg`)
   - Flamegraph PNG (`.png`)
   Verify each exported file is non-empty and valid.
8. Stop the run, verify its on-disk size appears in the run list, and reopen it for replay.

---

### 5. Board Reset During Run

**Goal:** Verify graceful behavior when the target MCU resets mid-profile.

1. Start a live **Attach** or **Build & flash** run on a board.
2. Wait until samples are flowing steadily for at least 5 seconds.
3. Press the physical **RESET** button on the board (or trigger a software watchdog/panic reboot).
4. Observe the live UI:
   - Confirm boot ROM / non-UTF-8 console bytes do not crash the sidecar or corrupt JSON framing.
   - Confirm the agent resumes streaming frames after reboot (or, if the USB bridge disconnects on native USB, the run ends cleanly without hanging).
5. Stop the run and confirm the recorded run opens and scrubs cleanly in replay.

---

### 6. Leak Scan & Memcheck

**Goal:** Verify opt-in memory-error detection and leak classification on `firmware/esp32_leaks`.

1. Add `firmware/esp32_leaks` as a project.
2. Select the ESP32 board -> **Build & flash**.
3. Enable **Check memory errors (slower, more RAM)** in **Run settings** and start the run.
4. Switch to the **Memcheck** view in the sidebar:
   - Wait for two consecutive 5 s scans (or click **Scan now** twice).
   - Confirm intentional leaks from `firmware/esp32_leaks` appear grouped by symbolized allocation stack (with allocator frames stripped) and classified as **Definitely lost**, **Indirectly lost**, or **Possibly lost**.
   - Confirm reachable allocations are counted in the scan summary line and NOT reported as leaks.
5. Trigger or observe error events (`alloc_failed`, `heap_corrupt`, or ring-buffer overflow `Events dropped` banner) and verify they render clearly in the Errors / banner area.
6. Stop the run, reopen it from history, and verify Memcheck results replay identically.

---

### 7. Diff Two Runs

**Goal:** Verify differential flamegraph, normalized function diff table, and live-run coexistence.

1. Record two runs (`A` baseline and `B` target) with a measurable workload difference (e.g. different delay/work ratios or compiler flags).
2. From the **Projects** or **Runs** list, select both runs (`A` and `B`) and click **Compare**.
3. Verify the **Compare runs** screen displays:
   - Run names and durations (`A` and `B` duration labels).
   - **Differential flamegraph** with widths from `B`, Red for growth, Blue for shrinkage, neutral within +/-0.05%.
   - **Functions** table (`A self %`, `B self %`, `Diff self`, `A incl %`, `B incl %`, `Diff incl`) sorted by `|Diff self|`.
4. Click **Swap A <-> B** and verify colors, signs, and labels invert accurately.
5. Toggle the **Core** filter and verify both flamegraph and table update.
6. Start a live run in the background, navigate to **Compare**, and verify comparing two stored runs works without interrupting the live session.

---

### 8. Restore Flash

**Goal:** Verify byte-for-byte flash restoration and clean rebuild without the agent.

1. Flash a known non-malgrind firmware onto the board (e.g. a blink or serial-banner sketch).
2. Profile the board with malgrind (**Build & flash**) so malgrind takes a backup first.
3. From the live run screen, click **Remove agent...** (bottom left):
   - Test **Restore original flash backup**: confirm the backup writes back byte-for-byte, the board boots the original firmware, and no malgrind agent frames are emitted.
   - Repeat with **Rebuild without agent** (when source is present) and confirm plain firmware runs cleanly.
4. Also verify terminal mode: run `malgrind-cli restore` and confirm it locates the matching board backup and restores it.

---

### 9. Multiple Identical Boards

**Goal:** Verify deterministic disambiguation of two identical boards (with or without USB serial numbers).

1. Plug in two identical boards (same VID/PID; test both serialized adapters and serial-less CH340/CP210x bridges on different physical USB ports).
2. Open the **Profile** screen (and run `malgrind-cli devices`):
   - Confirm both boards appear as separate tiles with distinct `device_id`s (`usb-<vid>-<pid>-sn-<serial>` or `usb-<vid>-<pid>-at-<location>`).
   - Confirm each tile displays adapter title, short port name, physical USB location, and serial number (if present).
3. Select Board 1 and confirm the **Run settings** panel explicitly names `Build & flash on <adapter> | <port/location>`.
4. Flash/profile Board 1 and verify Board 2 is untouched.
5. Unplug and replug both boards into the same USB sockets (even if OS port numbers swap) and verify selection tracks the physical board by `device_id`.

---

### 10. Unplug During Run

**Goal:** Verify clean recovery when a board is physically disconnected mid-run.

1. Start a live **Attach** or **Build & flash** run and collect samples for at least 5 seconds.
2. Physically unplug the USB cable from the host machine while the run is active.
3. Verify:
   - The UI shows the run ended / disconnected cleanly (no freeze, no blank screen, no unhandled sidecar crash).
   - If the sidecar ever exits unexpectedly, the error banner displays the stderr tail and a **Restart** button that respawns the sidecar cleanly.
   - The partial run is saved in history with all samples collected prior to unplugging and replays normally.
4. Replug the board and confirm it reappears in the device list and can start a new run without restarting the app.

---

### 11. Unicode & Space Paths

**Goal:** Verify non-ASCII and space-containing paths across CLI, app, projects, and exports.

1. Create a directory with spaces and non-ASCII characters (e.g. `~/Tests/Профіль malgrind — тест`).
2. Test `malgrind-cli` with Unicode/space arguments:
   - `malgrind-cli serve --data-dir "<unicode-space-dir>/data"`
   - Send `{"id":1,"cmd":"hello"}` and confirm `"ok":true` with the exact UTF-8 `data_dir` echoed back.
3. Export a `.folded`, `.speedscope.json`, `.svg`, and `.png` into the Unicode/space directory from the app and confirm every file is written with the exact filename.
4. Add a project located under a path containing spaces:
   - Confirm ESP-IDF projects report a clear, actionable warning about PlatformIO's no-spaces path limit before attempting a doomed build.
   - On Windows with a space/non-ASCII username (`%LOCALAPPDATA%` contains spaces or non-ASCII), confirm managed GitHub clones and projects default to `<SystemDrive>\.malgrind\projects`.

---

## Real-Machine Platform Packaging & Hardware Checklists

### Windows 10 (1809+) & Windows 11 (x86_64)

**Packaging & Clean-Machine Checks**
- [ ] Run `malgrind_<version>_x64-setup.exe` interactively on a clean Windows 10/11 VM (no Visual Studio, no VC++ Redistributable preinstalled).
- [ ] On Windows 10 without WebView2, confirm the installer's `downloadBootstrapper` downloads and installs WebView2 Runtime cleanly.
- [ ] Test silent install from Command Prompt / PowerShell: `malgrind_<version>_x64-setup.exe /S /D=C:\malgrind-test` (unquoted `/D=`, space-free path) and verify both `malgrind.exe` and `malgrind-cli.exe` exist in `C:\malgrind-test`.
- [ ] Verify `malgrind-cli.exe` has **no** dependency on `VCRUNTIME140.dll` or `MSVCP140.dll` (`dumpbin /dependents` or `objdump -p`).
- [ ] Launch `malgrind.exe` and confirm **no console window** flashes or remains open alongside the GUI window.
- [ ] Close the app window and confirm in Task Manager that `malgrind-cli.exe` exits promptly (no orphaned background sidecar process).
- [ ] Verify `SHA256SUMS` matches the downloaded `.exe` (`certutil -hashfile <file> SHA256`).
- [ ] Run the uninstaller and confirm installed files and shortcuts are removed cleanly.

**Windows Runtime & Hardware Checks**
- [ ] Connect a serial board mapped to **`COM10` or higher** (e.g. `COM12`) and verify device enumeration, open, 921600 baud streaming, and flashing work (`\\.\COM10` path handling).
- [ ] Verify PlatformIO setup ignores the Microsoft Store `WindowsApps\python.exe` stub and locates a real Python installation (or reports a clear error if none is installed).
- [ ] Run **Build & flash** and confirm subprocess handle isolation (`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`) does not leak the serial port handle or lock `frames.mlg` / `meta.json`.
- [ ] Test a Windows user account with spaces or non-ASCII characters in `%USERPROFILE%` / `%LOCALAPPDATA%`: verify managed clones land in `C:\.malgrind\projects` and CLI Unicode args (`utf8_argv`) work end-to-end.
- [ ] Complete Scenarios 4 (Flash & Profile), 6 (Leak Scan), 8 (Restore Flash), and 10 (Unplug During Run) on physical hardware.

---

### macOS 13.3+ (Apple Silicon `aarch64`)

**Packaging & Clean-Machine Checks**
- [ ] Download `malgrind_<version>_aarch64.dmg` and verify its checksum against `SHA256SUMS` (`shasum -a 256 -c SHA256SUMS`).
- [ ] Mount the `.dmg`, drag `malgrind.app` to `/Applications`, and eject cleanly.
- [ ] Verify ad-hoc signature and minimum OS target:
  - `codesign --verify /Applications/malgrind.app`
  - `codesign --verify /Applications/malgrind.app/Contents/MacOS/malgrind-cli`
  - `otool -l /Applications/malgrind.app/Contents/MacOS/malgrind-cli | grep "minos 13.3"`
- [ ] Launch on first run and verify the documented Gatekeeper workaround works (System Settings -> Privacy & Security -> "Open Anyway", or `xattr -dr com.apple.quarantine /Applications/malgrind.app`).
- [ ] Verify `malgrind.app/Contents/Resources/agent-src/{core,platforms,agent}` is complete and `malgrind-cli serve` responds `"ok":true` to `hello`, `setup`, and `devices`.
- [ ] Quit `malgrind` (Cmd+Q and window close) and verify via `pgrep -fl malgrind-cli` that no orphaned sidecar process remains.

**macOS Runtime & Hardware Checks**
- [ ] Connect a USB-UART board (CP210x / CH340 / FTDI) and a native-USB board (ESP32-S3/C3 or Pico): confirm IOKit enumeration (`ports_macos.cpp`, `usb_macos.cpp`) reports `/dev/cu.usb*` ports with stable `device_id`s, adapter names, and physical USB locations.
- [ ] Run a live profile at **921600 baud** and confirm `IOSSIOSPEED` configures the custom baud rate with 0 framing errors and expected ~2000 samples/s on dual-core ESP32.
- [ ] Complete Scenarios 4 (Flash & Profile), 6 (Leak Scan), 8 (Restore Flash), 9 (Multiple Identical Boards), and 10 (Unplug During Run) on physical hardware.
- [ ] If testing on a Debug Probe (ST-Link / CMSIS-DAP / J-Link) with Homebrew `openocd`, complete Scenario 3 (No-Code Debug-Probe Flow).
