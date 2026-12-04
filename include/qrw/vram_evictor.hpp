#pragma once
// vram_evictor.hpp — Hybrid Dedicated VRAM Clearing Engine (In-Process DXGI Trim + Foreground D3D12 RTV Sweep)

#include "qrw/types.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace qrw {

struct AdapterInfo {
    LUID         adapterLuid{};
    uint32_t     vendorId           = 0;
    uint32_t     deviceId           = 0;
    uint64_t     driverVersion      = 0;
    uint64_t     dedicatedVramBytes = 0;
    std::wstring description;
};

struct ProcessGpuUsage {
    LUID     primaryAdapterLuid{};
    uint64_t localVramBytes    = 0;
    uint64_t nonLocalVramBytes = 0;
    uint64_t budgetBytes       = 0;
};

struct SystemVramBudget {
    LUID     adapterLuid{};
    uint64_t dedicatedVramBytes = 0;
    uint64_t budgetBytes        = 0;
    uint64_t systemUsedBytes    = 0;
    uint64_t freeBytes          = 0;
};

class VramEvictor {
public:
    static VramEvictor& Instance();

    std::vector<AdapterInfo> EnumerateAdapters();
    bool QueryProcessTreeUsage(const std::vector<DWORD>& pids, ProcessGpuUsage& outUsage);
    bool QuerySystemBudget(SystemVramBudget& outBudget);

    // Fast (< 1 ms) WDDM GPU + CPU + Memory priority demotion to IDLE
    void DemotePriorityFast(const std::vector<DWORD>& pids);

    // Restores NORMAL CPU/Memory priority + 6-second HIGH WDDM GPU priority boost on resume
    void BoostAndRestoreOnResume(const std::vector<DWORD>& pids, LUID adapterLuid);

    // Optional in-process IDXGIDevice3::Trim() via qresume_trim.dll (STRICTLY skipped if hasAntiCheat == true!)
    // Must be called BEFORE NtSuspendProcess while threads can briefly execute the trim helper.
    bool TryInProcessDxgiTrim(DWORD rootPid, bool hasAntiCheat, const std::wstring& trimDllPath);

    // Brief (~250 ms) foreground D3D12 RenderTarget ClearRTV eviction sweep that physically
    // forces dxgkrnl.sys VidMm to evict IDLE suspended games out of Dedicated VRAM (no lazy cache),
    // then immediately restores previous foreground focus and trims newly paged-out RAM.
    uint64_t ForceEvictDedicatedVramSweep(
        const std::vector<DWORD>& allSuspendedPids,
        LUID adapterLuid,
        bool allowBriefForeground);

    bool ValidateDriverVersion(LUID savedLuid, uint64_t savedDriverVersion);
    uint64_t QueryDriverVersionForLuid(LUID adapterLuid);

private:
    VramEvictor() = default;
};

} // namespace qrw
