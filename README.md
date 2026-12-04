# Quick-Resume-Windows v2

Console-style **Quick Resume** for Windows 11 — suspend multiple running DirectX / Vulkan games in milliseconds, switch between them seamlessly from an in-game taskbar overlay or controller chord, and automatically offload suspended RAM to NVMe in the background with **Zero-Commit** (`MEM_DECOMMIT`) so paused games don't consume your Windows pagefile.

Built in native **C++23** with **Direct2D / DirectWrite**, **AVX2** zero-page scanning, **SSE4.2** hardware CRC32C, **LZ4** compression, and optional **DPAPI-wrapped AES-256-GCM** encryption.

---

## Screenshots

### Main Window
![Quick-Resume-Windows v2 Main Window](docs/screenshots/main-window.png)

### In-Game Taskbar Overlay (`Ctrl+Alt+G`)
![In-Game Quick Resume Overlay over Armored Core VI](docs/screenshots/in-game-overlay.jpg)

### Options & Automation
![Options and Automation Dialog](docs/screenshots/options-modal.png)

---

## Key Features

* **Instant Upfront Suspend (`< 30 ms`)**:
  * Freezes process trees via `NtSuspendProcess`, yields foreground focus, and waits synchronously for all visible/owned game windows to hide (`DWMWA_CLOAK` + `SW_HIDE`) so Windows never triggers "Not Responding" ghosting prompts.
  * Includes a `180 ms` focus-loss grace period before freezing so DX12 engines can voluntarily trim staging/VRAM heaps, plus automatic **WASAPI** per-process audio muting.
* **Deferred Background Zero-Commit (`MEM_DECOMMIT`)**:
  * Upfront suspends always complete immediately using an ultra-fast `PrefetchManifest` snapshot.
  * After a configurable delay (default `5 min`), a low-priority background worker scans `MEM_PRIVATE` `PAGE_READWRITE` heaps at `64 KiB` **AVX2** granularity (skipping all-zero pages), compresses non-zero chunks with multi-threaded **LZ4**, writes unbuffered (`FILE_FLAG_NO_BUFFERING`) `.qrsnap2` containers, and calls `VirtualFreeEx(..., MEM_DECOMMIT)` to drop Windows pagefile commit charges.
  * Automatically skips thread stacks, `PAGE_WRITECOMBINE` / `PAGE_NOCACHE` GPU staging buffers, `PAGE_READONLY`, `Locked`/`Shared` working-set pages, and special kernel memory types (`DirectMapped`, `WriteWatch`, `Placeholder`, `AWE`, `Large`/`Huge`).
  * Cooperatively cancels in-flight offloading if you resume the game early.
* **Smart Resource Arbitrator**:
  * **Auto-Switch**: Automatically suspends the active background game when a new 3D game launches or when resuming a paused slot.
  * **VRAM Budget Auto-Evict**: Promotes the oldest RAM-paused slot to disk when free GPU VRAM drops below your threshold.
  * **Unfocused Idle Timer**: Optional countdown to auto-suspend idle background games.
  * **Periodic Working-Set Re-Trim**: Keeps physical RAM usage of suspended games near `0 MB`.
* **Save-Guard**:
  * Inspects kernel `File` handles (`NtQuerySystemInformation`) before freezing and waits briefly if the game is actively flushing a save file.
* **Controller & Keyboard UX**:
  * `Ctrl+Alt+G` or **XInput `Back + Start`** (hold `>= 180 ms`) toggles the translucent per-pixel alpha taskbar HUD; navigate and resume/suspend directly with D-Pad / thumbstick / `A` / `B` / `X` / `Y`.
  * **`0W S4` Hibernate**: Safely trigger Windows S4 hibernation while preserving `.qrsnap2` slots (note: live WDDM/process state requires resuming within the same OS boot).

---

## Default Controls & Hotkeys

| Input | Action |
| :--- | :--- |
| **`Ctrl+Alt+G`** | Toggle Quick-Resume floating taskbar overlay |
| **`Ctrl+Alt+Q`** | Instant Quick-Resume / Disk suspend on foreground game |
| **`Ctrl+Alt+F`** | Instant RAM freeze / resume on foreground game |
| **XInput `Back + Start`** (hold `180 ms`) | Toggle overlay & navigate with D-Pad / Left Stick |
| **Double-click card** | Pause running game or resume paused game |
| **Right-click card** | Context menu (Suspend RAM/Disk, Resume, Pin, Exclude, Terminate) |

---

## CLI Reference (`qrwctl.exe`)

`qrwctl.exe` communicates with the running `quick-resume-win.exe` daemon over `\\.\pipe\QRW_IPC_V2` (and supports standalone inspection/verification):

```powershell
qrwctl.exe --status             # Daemon status, GPU VRAM headroom & NVMe store usage
qrwctl.exe --list               # List active 3D apps and saved .qrsnap2 slots
qrwctl.exe --inspect <pid>      # Inspect process tree, VRAM, access rights & PE title
qrwctl.exe --freeze [pid]       # Instant RAM pause / resume
qrwctl.exe --hibernate [pid]    # Instant Disk Quick-Resume suspend
qrwctl.exe --resume <slot|pid>  # Restore snapshot slot or RAM-paused PID
qrwctl.exe --verify <slot_id>   # Verify CRC32C / AES-256-GCM integrity
qrwctl.exe --pin <slot_id>      # Pin slot to protect from LRU eviction & auto-delete
qrwctl.exe --unpin <slot_id>    # Unpin slot
qrwctl.exe --delete <slot_id>   # Delete snapshot slot
qrwctl.exe --exit               # Shut down daemon cleanly
```

---

## Project Structure

```text
Quick-Resume-Windows/
├── CMakeLists.txt
├── include/qrw/
│   ├── arbitrator.hpp          # Auto-suspend, VRAM eviction, idle & deferred Zero-Commit rules
│   ├── config.hpp              # Persistent INI configuration & per-app rules
│   ├── desktop_state.hpp       # Synchronous DWM cloak/hide & WASAPI audio mute
│   ├── process_tree.hpp        # 3D API detection, anti-cheat checks & NT suspend/resume
│   ├── save_guard.hpp          # Kernel file-handle write guard
│   ├── snapshot_engine.hpp     # .qrsnap2 container, AVX2 zero-skip, LZ4, CRC32C & AES-GCM
│   ├── theme_tokens.hpp        # Tactile Industrial Dark Mode color tokens
│   ├── types.hpp               # Domain models & Named-Pipe IPC protocol
│   ├── vram_evictor.hpp        # DXGI / D3DKMT VRAM telemetry & priority management
│   └── xinput_pad.hpp          # Documented XInputGetState controller poller
├── src/
│   ├── core/                   # Static library (qrw_core) implementations
│   ├── ui/                     # Direct2D/DirectWrite GUI & Tray Daemon (quick-resume-win.exe)
│   ├── cli/                    # Named-Pipe CLI controller (qrwctl.exe)
│   └── trim_helper/            # Optional DXGI trim DLL for non-anti-cheat D3D11 apps
└── tests/
    └── qrw_tests.cpp           # 7-suite automated verification suite (qrw_tests.exe)
```

---

## Building & Testing

### Prerequisites
* Windows 10/11 (x64)
* **MSYS2 Clang64** (`C:\msys64\clang64\bin`) with `cmake`, `ninja`, `clang++`, `zstd`, and `lz4`

### Build
```powershell
$env:PATH = "C:\msys64\clang64\bin;$env:PATH"
cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -S . -B build
cmake --build build
```

This produces:
* `build/quick-resume-win.exe` — Main Direct2D UI & system tray daemon
* `build/qrwctl.exe` — CLI IPC controller
* `build/qresume_trim.dll` — Optional D3D11 DXGI trim helper
* `build/qrw_tests.exe` — Automated test suite

### Run Tests
```powershell
.\build\qrw_tests.exe
```

Covers 7 suites (29 checks): AVX2 zero-page scanner & SSE4.2 CRC32C, `ConfigManager` roundtrip, `SaveGuard` kernel handle detection, `SnapshotEngine` Zero-Commit + `PAGE_WRITECOMBINE` safety + AES-256-GCM + cancellation, `Arbitrator` + live VRAM budget + XInput, game-only filter, and `DesktopState` synchronous hide/restore.

---

## Known Limitations

* **Same-boot resume**: Live Windows processes and WDDM GPU contexts do not survive a full OS reboot or shutdown (`ColdBootReset` slots are flagged for cleanup). Use Windows **S4 Hibernate** (`0W S4`) if you want zero-watt power-off while keeping suspended games.
* **Kernel Anti-Cheat**: Games protected by kernel drivers (e.g., active Easy Anti-Cheat, BattlEye, Vanguard) block `OpenProcess` suspend/VM access and cannot be paused.
* **Shared GPU Memory counter**: When an active game pushes evicted VRAM from suspended games out of Dedicated VRAM into system RAM/pagefile, Windows Task Manager continues to report that WDDM commit under `Shared GPU memory` as long as the suspended game's GPU device remains open.
