# Quick-Resume-Windows v2

Console-style **Quick Resume** for Windows 11 — suspend multiple running DirectX / Vulkan games in milliseconds, switch between them seamlessly from an in-game taskbar overlay or controller chord, and automatically offload suspended RAM to NVMe in the background with **Zero-Commit** (`MEM_DECOMMIT`) so paused games don't consume your Windows pagefile.

Built in native **C++23** with **Direct2D / DirectWrite**, **AVX2** zero-page scanning, **SSE4.2** hardware CRC32C, **Zstd** (level 2) & **LZ4** compression, **64 KiB SHA-256** CAS delta/dedupe packs, **NVMe SMART** telemetry, and optional **DPAPI-wrapped AES-256-GCM** encryption.

---

## Screenshots

### Main Window
![Quick-Resume-Windows v2 Main Window](docs/screenshots/main-window.png)

### In-Game Taskbar Overlay (`Ctrl+Alt+G`)
![In-Game Quick Resume Overlay over Armored Core VI](docs/screenshots/in-game-overlay.jpg)

### Options — General & Automation
![Options - General & Automation](docs/screenshots/options-modal.png)

### Options — SSD Wear & Storage
![Options - SSD Wear & Storage](docs/screenshots/options-ssd-storage.png)

---

## Key Features

* **Instant Upfront Suspend (`< 30 ms`)**:
  * Freezes process trees via `NtSuspendProcess`, yields foreground focus, and waits synchronously for all visible/owned game windows to hide (`DWMWA_CLOAK` + `SW_HIDE`) so Windows never triggers "Not Responding" ghosting prompts.
  * Includes a `180 ms` focus-loss grace period before freezing so DX12 engines can voluntarily trim staging/VRAM heaps, plus automatic **WASAPI** per-process audio muting.
* **Deferred Background Zero-Commit (`MEM_DECOMMIT`)**:
  * Upfront suspends always complete immediately using an ultra-fast `PrefetchManifest` snapshot.
  * Can be **disabled completely** (`ZeroCommitEnabled=0`), or run in **Pressure-Only** mode (default: offloads only when commit charge `>= 80%` or free RAM `< 4096 MB`), with the pure delay timer available as an opt-in **Aggressive Timer** mode.
  * Low-priority background workers scan `MEM_PRIVATE` `PAGE_READWRITE` heaps at `64 KiB` **AVX2** granularity (skipping all-zero pages), skip identifiable regenerable shader/asset pools (`DXBC`, SPIR-V, Vulkan pipeline caches, `DDS`, `KTX`, `RIFF`/`OggS`/`fLaC`/`PK`), deduplicate and delta-reuse unchanged `64 KiB` **SHA-256** chunks across slots (`packs\pack_*.qrwpk`), compress with multi-threaded **Zstd** (level 2), write unbuffered (`FILE_FLAG_NO_BUFFERING`) `.qrsnap2` containers, and call `VirtualFreeEx(..., MEM_DECOMMIT)` to drop Windows pagefile commit charges.
  * **Hard Write Budget & Minimum Payoff Gates**: Enforces a per-snapshot write cap (`4096 MB` default), skips offloads when freed commit is below `512 MB`, and aborts if the write-to-commit ratio exceeds `85%`.
  * **Anti-Thrash Protection**: Enforces a per-game re-offload cooldown (`2 hr` default) and adaptively lengthens the delay (`2x` / `4x` / `8x`) when a game is resumed shortly after offloading.
  * Automatically skips thread stacks, `PAGE_WRITECOMBINE` / `PAGE_NOCACHE` GPU staging buffers, `PAGE_READONLY`, `Locked`/`Shared` working-set pages, and special kernel memory types (`DirectMapped`, `WriteWatch`, `Placeholder`, `AWE`, `Large`/`Huge`), and cooperatively cancels in-flight offloading on early resume.
* **SSD Write Telemetry, NVMe SMART & Storage Drive Control**:
  * Tracks bytes written per offload, today, this month, and lifetime in `write_stats.ini`.
  * Queries NVMe SMART health (`IOCTL_STORAGE_QUERY_PROPERTY`) for `PercentageUsed` and host TBW to show monthly endurance impact in the UI and `qrwctl --status`.
  * 2-tab Options dialog (`General & Automation` | `SSD Wear & Storage`) lets you pick any snapshot drive (secondary SSD, HDD, or RAM disk) or browse to a custom folder.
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
| **`Home`** | Instant Quick-Resume / Disk suspend on foreground game |
| **`Alt+Home`** | Instant RAM freeze / resume on foreground game |
| **XInput `Back + Start`** (hold `180 ms`) | Toggle overlay & navigate with D-Pad / Left Stick |
| **Double-click card** | Pause running game or resume paused game |
| **Right-click card** | Context menu (Suspend RAM/Disk, Resume, Pin, Exclude, Terminate) |

---

## CLI Reference (`qrwctl.exe`)

`qrwctl.exe` communicates with the running `quick-resume-win.exe` daemon over `\\.\pipe\QRW_IPC_V2` (and supports standalone inspection/verification):

```powershell
qrwctl.exe --status             # Daemon status, VRAM, SSD writes & NVMe SMART health
qrwctl.exe --list               # List active 3D apps and saved .qrsnap2 slots
qrwctl.exe --inspect <pid>      # Inspect process tree, VRAM, access rights & PE title
qrwctl.exe --set-dir <path>     # Set snapshot storage directory (SSD, HDD, or RAM disk)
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
│   ├── arbitrator.hpp          # Auto-suspend, VRAM eviction, pressure, cooldown & adaptive Zero-Commit
│   ├── config.hpp              # Persistent INI configuration & per-app rules
│   ├── desktop_state.hpp       # Synchronous DWM cloak/hide & WASAPI audio mute
│   ├── process_tree.hpp        # 3D API detection, anti-cheat checks & NT suspend/resume
│   ├── save_guard.hpp          # Kernel file-handle write guard
│   ├── snapshot_engine.hpp     # .qrsnap2 v3 container, Zstd, CAS delta/dedupe, budget gates & AES-GCM
│   ├── storage_telemetry.hpp   # NVMe SMART health, drive classification & write ledger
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
    └── qrw_tests.cpp           # 8-suite automated verification suite (qrw_tests.exe)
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

Covers 8 suites (42 checks): AVX2 zero-page scanner & SSE4.2 CRC32C, `ConfigManager` roundtrip, `SaveGuard` kernel handle detection, `SnapshotEngine` Zstd/CAS delta & dedupe + regenerable skip + budget/payoff gates + `PAGE_WRITECOMBINE` safety + AES-256-GCM + cancellation, `Arbitrator` pressure/cooldown/adaptive Zero-Commit + live VRAM budget + XInput, game-only filter, `DesktopState` synchronous hide/restore, and `WriteTelemetry` + NVMe SMART drive health.

---

## Known Limitations

* **Same-boot resume**: Live Windows processes and WDDM GPU contexts do not survive a full OS reboot or shutdown (`ColdBootReset` slots are flagged for cleanup). Use Windows **S4 Hibernate** (`0W S4`) if you want zero-watt power-off while keeping suspended games.
* **Kernel Anti-Cheat**: Games protected by kernel drivers (e.g., active Easy Anti-Cheat, BattlEye, Vanguard) block `OpenProcess` suspend/VM access and cannot be paused.
* **Shared GPU Memory counter**: When an active game pushes evicted VRAM from suspended games out of Dedicated VRAM into system RAM/pagefile, Windows Task Manager continues to report that WDDM commit under `Shared GPU memory` as long as the suspended game's GPU device remains open.
