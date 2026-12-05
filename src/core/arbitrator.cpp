// arbitrator.cpp — Smart Auto-Suspend, VRAM Budget Auto-Evict & Customizable Idle Timer

#include "qrw/arbitrator.hpp"
#include "qrw/config.hpp"
#include "qrw/process_tree.hpp"

#include <algorithm>
#include <ctime>
#include <unordered_set>

namespace qrw {

namespace {
constexpr uint64_t kPerGameCooldownMs         = 30'000ULL;
constexpr uint64_t kVramCooldownMs            = 20'000ULL;
constexpr uint64_t kZeroCommitRetryCooldownMs = 60'000ULL;

bool IsEligible(const GlobalConfig& cfg, const ProcessTreeInfo& g) {
    if (g.rootPid == 0 || g.isDesktopNonGame || g.antiCheatBlocked || g.graphicsApi.empty()) return false;
    std::wstring lower = ProcessTree::ToLower(g.exeName);
    if (ProcessTree::IsBuiltinExcludedExe(lower)) return false;
    for (const auto& ex : cfg.excludedExes) {
        if (ProcessTree::ToLower(ex) == lower) return false;
    }
    return true;
}
} // namespace

void Arbitrator::Reset() {
    m_initialized = false;
    m_lastVramEvictTickMs = 0;
    m_tracked.clear();
    m_lastZeroCommitTickMs.clear();
    m_gameHistory.clear();
}

void Arbitrator::LoadGameHistories(const std::unordered_map<std::wstring, GameOffloadHistory>& histories) {
    m_gameHistory.clear();
    for (const auto& [exe, h] : histories) {
        m_gameHistory[ProcessTree::ToLower(exe)] = h;
    }
}

GameOffloadHistory Arbitrator::NotifyZeroCommitCompleted(const std::wstring& exeName, uint64_t nowTickMs, uint64_t nowUnixSec) {
    if (exeName.empty()) return {};
    if (nowUnixSec == 0) nowUnixSec = static_cast<uint64_t>(std::time(nullptr));
    std::wstring key = ProcessTree::ToLower(exeName);
    auto& h = m_gameHistory[key];
    h.lastOffloadTickMs = nowTickMs;
    h.lastOffloadUnixSec = nowUnixSec;
    if (h.adaptiveMultiplier == 0) h.adaptiveMultiplier = 1;
    return h;
}

GameOffloadHistory Arbitrator::NotifyResumed(DWORD rootPid, uint64_t nowTickMs, const std::wstring& exeName, bool wasZeroCommitted) {
    m_lastZeroCommitTickMs.erase(rootPid);
    auto it = m_tracked.find(rootPid);
    std::wstring resolvedExe = exeName;
    if (it != m_tracked.end()) {
        it->second.lastFocusedTickMs = nowTickMs;
        it->second.lastActionTickMs = nowTickMs;
        if (resolvedExe.empty()) resolvedExe = it->second.exeName;
    }

    GameOffloadHistory out{};
    if (wasZeroCommitted && !resolvedExe.empty()) {
        std::wstring key = ProcessTree::ToLower(resolvedExe);
        auto hIt = m_gameHistory.find(key);
        if (hIt != m_gameHistory.end()) {
            auto& h = hIt->second;
            if (h.lastOffloadTickMs > 0 && nowTickMs >= h.lastOffloadTickMs) {
                uint64_t elapsedMs = nowTickMs - h.lastOffloadTickMs;
                if (elapsedMs < (10ULL * 60'000ULL)) {
                    h.shortResumeStreak = (std::min)(h.shortResumeStreak + 1u, 3u);
                    h.adaptiveMultiplier = 1u << h.shortResumeStreak;
                } else if (elapsedMs >= (30ULL * 60'000ULL) && h.shortResumeStreak > 0) {
                    --h.shortResumeStreak;
                    h.adaptiveMultiplier = 1u << h.shortResumeStreak;
                }
            }
            out = h;
        }
    }
    return out;
}

bool Arbitrator::IsMemoryPressureActive(const GlobalConfig& cfg, const ArbitratorSnapshot& snap) {
    if (!snap.memInfoValid) return false;
    bool commitHigh = (snap.commitLimitBytes > 0) &&
                      ((snap.commitChargeBytes * 100ULL) >= (snap.commitLimitBytes * static_cast<uint64_t>(cfg.commitPressureThresholdPct)));
    bool ramLow = (cfg.freeRamThresholdMB > 0) &&
                  (snap.availPhysRamBytes < static_cast<uint64_t>(cfg.freeRamThresholdMB) * 1024ULL * 1024ULL);
    return commitHigh || ramLow;
}

uint64_t Arbitrator::GetEffectiveZeroCommitDelayMs(const GlobalConfig& cfg, const std::wstring& exeName) const {
    uint32_t mult = 1;
    if (cfg.adaptiveZeroCommitDelay && !exeName.empty()) {
        auto it = m_gameHistory.find(ProcessTree::ToLower(exeName));
        if (it != m_gameHistory.end() && it->second.adaptiveMultiplier > 1) {
            mult = it->second.adaptiveMultiplier;
        }
    }
    if (cfg.zeroCommitTrigger == ZeroCommitTrigger::PressureOnly) {
        return (std::min)(60'000ULL * static_cast<uint64_t>(mult), 60ULL * 60'000ULL);
    }
    return (std::min)(static_cast<uint64_t>(cfg.zeroCommitDelayMinutes) * 60'000ULL * static_cast<uint64_t>(mult), 120ULL * 60'000ULL);
}

uint64_t Arbitrator::GetCooldownRemainingSec(const GlobalConfig& cfg, const std::wstring& exeName, uint64_t nowUnixSec) const {
    if (cfg.reoffloadCooldownHours == 0 || exeName.empty()) return 0;
    if (nowUnixSec == 0) nowUnixSec = static_cast<uint64_t>(std::time(nullptr));
    auto it = m_gameHistory.find(ProcessTree::ToLower(exeName));
    if (it == m_gameHistory.end() || it->second.lastOffloadUnixSec == 0) return 0;
    if (nowUnixSec <= it->second.lastOffloadUnixSec) return 0;
    uint64_t cooldownSec = static_cast<uint64_t>(cfg.reoffloadCooldownHours) * 3600ULL;
    uint64_t elapsedSec = nowUnixSec - it->second.lastOffloadUnixSec;
    return (elapsedSec < cooldownSec) ? (cooldownSec - elapsedSec) : 0;
}

uint64_t Arbitrator::GetUnfocusedDurationMs(DWORD rootPid, uint64_t nowTickMs) const {
    auto it = m_tracked.find(rootPid);
    if (it == m_tracked.end() || nowTickMs <= it->second.lastFocusedTickMs) return 0;
    return nowTickMs - it->second.lastFocusedTickMs;
}

std::vector<ArbitratorAction> Arbitrator::Evaluate(const GlobalConfig& cfg, const ArbitratorSnapshot& snap) {
    std::vector<ArbitratorAction> actions;
    const uint64_t now = snap.nowTickMs;

    std::unordered_set<DWORD> alive;
    std::vector<const ProcessTreeInfo*> newGames;
    std::vector<const ProcessTreeInfo*> existingGames;

    for (const auto& g : snap.runningGames) {
        if (!IsEligible(cfg, g)) continue;
        alive.insert(g.rootPid);
        auto it = m_tracked.find(g.rootPid);
        if (it == m_tracked.end()) {
            m_tracked[g.rootPid] = { g.rootPid, g.exeName, now, now, 0 };
            newGames.push_back(&g);
        } else {
            if (g.rootPid == snap.foregroundPid) it->second.lastFocusedTickMs = now;
            existingGames.push_back(&g);
        }
    }

    for (auto it = m_tracked.begin(); it != m_tracked.end();) {
        if (!alive.count(it->first)) it = m_tracked.erase(it);
        else ++it;
    }

    if (!m_initialized) {
        m_initialized = true;
        return actions;
    }

    // 1. Auto-Suspend background games on new 3D game launch
    if (cfg.autoSuspendOnNewGame && !newGames.empty() && !existingGames.empty()) {
        const ProcessTreeInfo* cand = nullptr;
        uint64_t oldestFocus = UINT64_MAX;
        for (const auto* g : existingGames) {
            if (g->rootPid == snap.foregroundPid) continue;
            auto& tg = m_tracked[g->rootPid];
            if (tg.lastActionTickMs != 0 && now > tg.lastActionTickMs && (now - tg.lastActionTickMs) < kPerGameCooldownMs) continue;
            if (tg.lastFocusedTickMs < oldestFocus) {
                oldestFocus = tg.lastFocusedTickMs;
                cand = g;
            }
        }
        if (cand) {
            m_tracked[cand->rootPid].lastActionTickMs = now;
            actions.push_back({
                ArbitratorActionKind::AutoSuspendNewGame,
                cand->rootPid,
                SuspendMode::DiskQuickResume,
                cand->exeName,
                L"Auto-suspending '" + cand->displayTitle + L"' because '" + newGames.front()->displayTitle + L"' launched"
            });
            return actions;
        }
    }

    // 2. VRAM Budget Auto-Evict Trigger
    if (cfg.vramBudgetAutoEvict && cfg.vramFreeThresholdMB > 0 && snap.vramInfoValid && !snap.ramFrozenSlots.empty()) {
        const uint64_t threshold = static_cast<uint64_t>(cfg.vramFreeThresholdMB) * 1024ULL * 1024ULL;
        const bool cdOk = (m_lastVramEvictTickMs == 0) || (now >= m_lastVramEvictTickMs && (now - m_lastVramEvictTickMs) >= kVramCooldownMs);
        if (snap.freeVramBytes < threshold && cdOk) {
            const RamFrozenInfo* oldest = nullptr;
            for (const auto& sl : snap.ramFrozenSlots) {
                if (!oldest || sl.frozenAtTickMs < oldest->frozenAtTickMs) oldest = &sl;
            }
            if (oldest && oldest->rootPid != 0) {
                m_lastVramEvictTickMs = now;
                actions.push_back({
                    ArbitratorActionKind::EvictRamSlotToDisk,
                    oldest->rootPid,
                    SuspendMode::DiskQuickResume,
                    oldest->exeName,
                    L"Free VRAM (" + std::to_wstring(snap.freeVramBytes / (1024ULL * 1024ULL)) +
                    L" MB) < " + std::to_wstring(cfg.vramFreeThresholdMB) + L" MB — evicting '" + oldest->exeName + L"' to NVMe"
                });
                return actions;
            }
        }
    }

    // 3. Customizable unfocused idle timer
    if (cfg.idleAutoSuspendEnabled && cfg.idleAutoSuspendMinutes > 0) {
        const uint64_t idleMs = static_cast<uint64_t>(cfg.idleAutoSuspendMinutes) * 60'000ULL;
        for (const auto* g : existingGames) {
            if (g->rootPid == snap.foregroundPid) continue;
            auto& tg = m_tracked[g->rootPid];
            if (tg.lastActionTickMs != 0 && now > tg.lastActionTickMs && (now - tg.lastActionTickMs) < kPerGameCooldownMs) continue;
            if (now >= tg.lastFocusedTickMs && (now - tg.lastFocusedTickMs) >= idleMs) {
                tg.lastActionTickMs = now;
                auto rule = ConfigManager::EffectiveRuleForExe(cfg, g->exeName);
                actions.push_back({
                    ArbitratorActionKind::IdleAutoSuspend,
                    g->rootPid,
                    rule.preferredMode,
                    g->exeName,
                    L"Auto-suspending '" + g->displayTitle + L"' after " + std::to_wstring(cfg.idleAutoSuspendMinutes) + L" min unfocused"
                });
                return actions;
            }
        }
    }
    // 4. Deferred Background Zero-Commit Offload
    std::unordered_set<DWORD> activeSuspPids;
    for (const auto& sl : snap.suspendedSlots) {
        if (sl.rootPid != 0) activeSuspPids.insert(sl.rootPid);
    }
    for (auto it = m_lastZeroCommitTickMs.begin(); it != m_lastZeroCommitTickMs.end();) {
        if (!activeSuspPids.count(it->first)) it = m_lastZeroCommitTickMs.erase(it);
        else ++it;
    }

    const bool triggerAllows = (cfg.zeroCommitTrigger == ZeroCommitTrigger::PressureOnly)
        ? IsMemoryPressureActive(cfg, snap)
        : (cfg.zeroCommitDelayMinutes > 0);
    const uint64_t nowUnix = (snap.nowUnixSec != 0) ? snap.nowUnixSec : static_cast<uint64_t>(std::time(nullptr));

    if (cfg.zeroCommitEnabled && triggerAllows && !snap.suspendedSlots.empty()) {
        const SuspendedSlotInfo* oldest = nullptr;
        for (const auto& sl : snap.suspendedSlots) {
            if (sl.rootPid == 0 || sl.zeroCommitted || !sl.canZeroCommit) continue;
            if (GetCooldownRemainingSec(cfg, sl.exeName, nowUnix) > 0) continue;
            const uint64_t delayMs = GetEffectiveZeroCommitDelayMs(cfg, sl.exeName);
            if (now < sl.frozenAtTickMs || (now - sl.frozenAtTickMs) < delayMs) continue;
            auto zIt = m_lastZeroCommitTickMs.find(sl.rootPid);
            if (zIt != m_lastZeroCommitTickMs.end() && now >= zIt->second && (now - zIt->second) < kZeroCommitRetryCooldownMs) continue;
            if (!oldest || sl.frozenAtTickMs < oldest->frozenAtTickMs) oldest = &sl;
        }
        if (oldest) {
            m_lastZeroCommitTickMs[oldest->rootPid] = now;
            std::wstring label = !oldest->displayTitle.empty() ? oldest->displayTitle : oldest->exeName;
            actions.push_back({
                ArbitratorActionKind::DeferredZeroCommit,
                oldest->rootPid,
                SuspendMode::DiskQuickResume,
                oldest->exeName,
                L"Starting background Zero-Commit offload for '" + label + L"'..."
            });
            return actions;
        }
    }
    return actions;
}

} // namespace qrw
