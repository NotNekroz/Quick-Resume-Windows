#pragma once
// types.hpp — Core Domain Models, Settings & Named-Pipe IPC Protocol for Quick-Resume-Windows v2

#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace qrw {

enum class SuspendMode : uint8_t {
    InstantRamFreeze = 0, // Sub-30ms thread freeze + async working-set trim & VRAM eviction
    DiskQuickResume  = 1  // Unbuffered IoRing NVMe snapshot + Zero-Commit MEM_DECOMMIT + Hybrid VRAM eviction
};

enum class ZeroCommitTrigger : uint8_t {
    PressureOnly    = 0, // Default: offload only under commit-charge / RAM pressure
    AggressiveTimer = 1  // Opt-in: offload after delay timer regardless of free RAM
};

enum class EntryState : uint8_t {
    Running           = 0,
    FrozenInRam       = 1,
    SavedOnNvme       = 2,
    HibernatedLive    = 3,
    ColdBootReset     = 4,
    InvalidatedUpdate = 5,
    InvalidatedDriver = 6
};

struct ProcessTreeInfo {
    HWND               foregroundHwnd   = nullptr;
    DWORD              rootPid          = 0;
    std::wstring       windowTitle;
    std::wstring       exeName;
    std::wstring       fullExePath;
    std::wstring       displayTitle;      // Cleaned window title or PE FileDescription fallback (e.g. EAC wrappers)
    std::wstring       graphicsApi;       // "DX12", "Vulkan", "DX11", "OpenGL", "DX9"
    bool               isDesktopNonGame = false;
    bool               antiCheatBlocked = false;
    bool               hasAntiCheat     = false; // True for EAC/BattlEye/Vanguard/Enigma (skips in-proc trim DLL)
    std::wstring       antiCheatName;
    uint64_t           createTime100ns  = 0;
    std::vector<DWORD> pids;
    uint64_t           privateRamBytes  = 0;
    uint64_t           workingSetBytes  = 0;
    uint64_t           localVramBytes   = 0;
    LUID               gpuAdapterLuid{};
};

struct AppRuleConfig {
    std::wstring exeName;
    SuspendMode  preferredMode      = SuspendMode::DiskQuickResume;
    bool         autoHideWindow     = true;
    bool         autoMuteAudio      = true;
    bool         pinSnapshotDefault = false;
};

struct GlobalConfig {
    SuspendMode  defaultMode             = SuspendMode::DiskQuickResume;
    bool         autoHideOnSuspend       = true;
    bool         autoMuteOnSuspend       = true;
    bool         showDesktopGpuApps      = false;
    bool         darkMode                = true;
    uint64_t     maxStoreBytes           = 64ULL * 1024 * 1024 * 1024;
    UINT         freezeHotkeyMods        = MOD_ALT;
    UINT         freezeHotkeyVk          = VK_HOME;
    UINT         quickResumeHotkeyMods   = 0;
    UINT         quickResumeHotkeyVk     = VK_HOME;
    UINT         overlayHotkeyMods       = MOD_CONTROL | MOD_ALT;
    UINT         overlayHotkeyVk         = 'G';
    // Smart Automation & Performance Options
    bool         autoSuspendOnNewGame    = true;  // Auto-suspend background games on launch & instant Auto-Switch on resume
    bool         xinputOverlayEnabled    = true;  // Documented XInputGetState (Back+Start hold >= 180ms)
    bool         cloudSaveGuardEnabled   = true;  // File-ObjectTypeIndex kernel write guard
    uint32_t     cloudSaveGuardTimeoutMs = 3000;
    bool         vramBudgetAutoEvict     = true;  // Evict oldest RAM-paused slot to disk when free VRAM < threshold
    uint32_t     vramFreeThresholdMB     = 2048;
    bool         idleAutoSuspendEnabled  = false; // Customizable unfocused idle countdown timer
    uint32_t     idleAutoSuspendMinutes  = 15;
    bool              zeroCommitEnabled          = true;  // Enable deferred background Zero-Commit (off = no large SSD dumps)
    uint32_t          zeroCommitDelayMinutes     = 5;     // Deferred background Zero-Commit (64 KiB AVX2 zero-skip + MEM_DECOMMIT) delay
    ZeroCommitTrigger zeroCommitTrigger          = ZeroCommitTrigger::PressureOnly;
    uint32_t          commitPressureThresholdPct = 80;    // 50..98%
    uint32_t          freeRamThresholdMB         = 4096;  // 512..65536 MB
    uint32_t          maxSnapshotWriteMB         = 4096;  // Per-snapshot disk write cap (0 = unlimited)
    uint32_t          minPayoffCommitMB          = 512;   // Min decommittable commit to justify offload (0 = off)
    uint32_t          maxWriteRatioPercent       = 85;    // Skip if newDiskBytes/decommitBytes > N% (0 or 100 = off)
    uint32_t          reoffloadCooldownHours     = 2;     // Min hours before re-offloading same game (0 = off)
    bool              adaptiveZeroCommitDelay    = true;  // Lengthen per-game delay after rapid resumes
    bool              skipRegenerablePools       = true;  // Skip identifiable shader/asset private heaps
    bool              enableChunkDedupe          = true;  // 64 KiB SHA-256 delta & cross-slot dedupe + Zstd
    bool         encryptSnapshots        = false; // Optional AES-256-GCM (off = raw speed + hardware CRC32C integrity)
    bool         hybridVramEviction      = true;  // In-proc DXGI Trim (non-AC) + brief ~250ms foreground D3D12 RTV sweep
    std::wstring snapshotDir;
    std::vector<std::wstring>  excludedExes;
    std::vector<AppRuleConfig> appRules;
};

struct SnapshotSlotSummary {
    std::wstring slotId;
    std::wstring exeName;
    std::wstring fullExePath;
    std::wstring displayTitle;
    std::wstring snapshotFilePath;
    DWORD        originalRootPid     = 0;
    uint32_t     processCount        = 1;
    uint64_t     createdUnixSec      = 0;
    uint64_t     lastUsedUnixSec     = 0;
    uint64_t     rawRamBytes         = 0;
    uint64_t     zeroSkippedBytes    = 0;
    uint64_t     decommittedBytes    = 0;
    uint64_t     rawVramBytes        = 0;
    uint64_t     compressedDiskBytes = 0;
    bool         pinned              = false;
    bool         encrypted           = false;
    bool         zeroCommit          = false;
    bool         liveProcessPresent  = false;
    EntryState   state               = EntryState::SavedOnNvme;
};

struct SavedSingleWindowInfo {
    HWND            hwnd         = nullptr;
    WINDOWPLACEMENT placement{ sizeof(WINDOWPLACEMENT) };
    RECT            screenRect{};
    LONG_PTR        style        = 0;
    LONG_PTR        exStyle      = 0;
    bool            isFullscreen = false;
};

struct SavedWindowSessionState {
    DWORD           rootPid               = 0;
    HWND            mainHwnd              = nullptr;
    WINDOWPLACEMENT placement{ sizeof(WINDOWPLACEMENT) };
    RECT            mainScreenRect{};
    LONG_PTR        style                 = 0;
    LONG_PTR        exStyle               = 0;
    bool            mainIsFullscreen      = false;
    bool            wasCloaked            = false;
    bool            wasMuted              = false;
    HANDLE          hJobObject            = nullptr;
    std::vector<DWORD>                 suspendedPids;
    std::vector<SavedSingleWindowInfo> allWindows;
};

inline constexpr const wchar_t* kIpcPipeName = L"\\\\.\\pipe\\QRW_IPC_V2";

struct IpcRequest {
    char     command[32];   // "STATUS", "FREEZE", "HIBERNATE", "RESUME", "PIN", "UNPIN", "DELETE", "EXIT"
    uint32_t targetPid;
    bool     pinFlag;
    wchar_t  argument[260];
};

struct IpcResponse {
    bool     success;
    uint32_t affectedPid;
    uint64_t reclaimedBytes;
    double   elapsedMs;
    wchar_t  slotId[64];
    wchar_t  message[512];
};

} // namespace qrw
