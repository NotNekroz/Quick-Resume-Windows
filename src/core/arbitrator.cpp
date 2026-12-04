// arbitrator.cpp — Smart Auto-Suspend, VRAM Budget Auto-Evict & Customizable Idle Timer

#include "qrw/arbitrator.hpp"
#include "qrw/config.hpp"
#include "qrw/process_tree.hpp"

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
}

void Arbitrator::NotifyResumed(DWORD rootPid, uint64_t nowTickMs) {
    m_lastZeroCommitTickMs.erase(rootPid);
    auto it = m_tracked.find(rootPid);
    if (it != m_tracked.end()) {
        it->second.lastFocusedTickMs = nowTickMs;
        it->second.lastActionTickMs = nowTickMs;
    }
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

    if (cfg.zeroCommitDelayMinutes > 0 && !snap.suspendedSlots.empty()) {
        const uint64_t delayMs = static_cast<uint64_t>(cfg.zeroCommitDelayMinutes) * 60'000ULL;
        const SuspendedSlotInfo* oldest = nullptr;
        for (const auto& sl : snap.suspendedSlots) {
            if (sl.rootPid == 0 || sl.zeroCommitted || !sl.canZeroCommit) continue;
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
