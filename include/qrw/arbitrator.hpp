#pragma once
// arbitrator.hpp — Smart Auto-Suspend, VRAM Budget Auto-Evict & Customizable Idle Timer

#include "qrw/types.hpp"
#include "qrw/storage_telemetry.hpp"
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace qrw {

enum class ArbitratorActionKind : uint8_t {
    AutoSuspendNewGame = 1,
    IdleAutoSuspend    = 2,
    EvictRamSlotToDisk = 3,
    DeferredZeroCommit = 4
};

struct ArbitratorAction {
    ArbitratorActionKind kind      = ArbitratorActionKind::AutoSuspendNewGame;
    DWORD                targetPid = 0;
    SuspendMode          mode      = SuspendMode::DiskQuickResume;
    std::wstring         exeName;
    std::wstring         reason;
};

struct RamFrozenInfo {
    DWORD        rootPid        = 0;
    uint64_t     frozenAtTickMs = 0;
    std::wstring exeName;
};

struct SuspendedSlotInfo {
    DWORD        rootPid        = 0;
    uint64_t     frozenAtTickMs = 0;
    std::wstring exeName;
    std::wstring displayTitle;
    bool         zeroCommitted  = false;
    bool         canZeroCommit  = true;
};

struct ArbitratorSnapshot {
    uint64_t                       nowTickMs         = 0;
    DWORD                          foregroundPid     = 0;
    bool                           vramInfoValid     = false;
    uint64_t                       freeVramBytes     = 0;
    std::vector<ProcessTreeInfo>   runningGames;
    std::vector<RamFrozenInfo>     ramFrozenSlots;
    std::vector<SuspendedSlotInfo> suspendedSlots;
    uint64_t                       nowUnixSec        = 0; // Wall-clock Unix seconds for persistent cooldowns
    bool                           memInfoValid      = false;
    uint64_t                       availPhysRamBytes = 0;
    uint64_t                       totalPhysRamBytes = 0;
    uint64_t                       commitChargeBytes = 0;
    uint64_t                       commitLimitBytes  = 0;
};

class Arbitrator {
public:
    std::vector<ArbitratorAction> Evaluate(const GlobalConfig& cfg, const ArbitratorSnapshot& snap);
    void LoadGameHistories(const std::unordered_map<std::wstring, GameOffloadHistory>& histories);
    GameOffloadHistory NotifyZeroCommitCompleted(const std::wstring& exeName, uint64_t nowTickMs, uint64_t nowUnixSec);
    GameOffloadHistory NotifyResumed(DWORD rootPid, uint64_t nowTickMs, const std::wstring& exeName = L"", bool wasZeroCommitted = false);
    uint64_t GetEffectiveZeroCommitDelayMs(const GlobalConfig& cfg, const std::wstring& exeName) const;
    uint64_t GetCooldownRemainingSec(const GlobalConfig& cfg, const std::wstring& exeName, uint64_t nowUnixSec) const;
    static bool IsMemoryPressureActive(const GlobalConfig& cfg, const ArbitratorSnapshot& snap);
    uint64_t GetUnfocusedDurationMs(DWORD rootPid, uint64_t nowTickMs) const;
    void Reset();

private:
    struct TrackedGame {
        DWORD        rootPid           = 0;
        std::wstring exeName;
        uint64_t     firstSeenTickMs   = 0;
        uint64_t     lastFocusedTickMs = 0;
        uint64_t     lastActionTickMs  = 0;
    };

    bool                                                 m_initialized = false;
    uint64_t                                             m_lastVramEvictTickMs = 0;
    std::unordered_map<DWORD, TrackedGame>               m_tracked;
    std::unordered_map<DWORD, uint64_t>                  m_lastZeroCommitTickMs;
    std::unordered_map<std::wstring, GameOffloadHistory> m_gameHistory;
};

} // namespace qrw
