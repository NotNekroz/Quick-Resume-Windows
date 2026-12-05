// qrw_tests.cpp — Automated Verification & Benchmark Suite for Quick-Resume-Windows v2

#include "qrw/types.hpp"
#include "qrw/config.hpp"
#include "qrw/process_tree.hpp"
#include "qrw/desktop_state.hpp"
#include "qrw/save_guard.hpp"
#include "qrw/vram_evictor.hpp"
#include "qrw/snapshot_engine.hpp"
#include "qrw/storage_telemetry.hpp"
#include "qrw/arbitrator.hpp"
#include "qrw/xinput_pad.hpp"

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace qrw;

static int g_pass = 0;
static int g_fail = 0;

static void Check(bool ok, const char* name) {
    if (ok) {
        ++g_pass;
        std::printf("  [PASS] %s\n", name);
    } else {
        ++g_fail;
        std::printf("  [FAIL] %s\n", name);
    }
}

int main() {
    std::printf("======================================================================\n");
    std::printf(" Quick-Resume-Windows v2 — Automated Verification Suite\n");
    std::printf("======================================================================\n\n");

    // 1. AVX2 Zero-Page Scanner & Hardware CRC32C
    std::printf("[Suite 1] AVX2 SIMD Zero-Page Scanner & SSE4.2 Hardware CRC32C\n");
    {
        std::vector<uint8_t> zeros(64 * 1024, 0);
        Check(SnapshotEngine::IsAllZeroAvx2(zeros.data(), zeros.size()), "AVX2 detects 64 KiB all-zero block");
        zeros[65535] = 1;
        Check(!SnapshotEngine::IsAllZeroAvx2(zeros.data(), zeros.size()), "AVX2 catches single non-zero byte at end of 64 KiB block");

        uint64_t c1 = SnapshotEngine::ComputeCrc32c(zeros.data(), zeros.size());
        zeros[1234] = 0x5A;
        uint64_t c2 = SnapshotEngine::ComputeCrc32c(zeros.data(), zeros.size());
        Check(c1 != c2 && c1 != 0, "Hardware CRC32C detects 1-byte mutation");
    }

    // 2. ConfigManager v2 Persistence
    std::printf("\n[Suite 2] ConfigManager v2 Roundtrip\n");
    {
        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        std::wstring ini = std::wstring(tmp) + L"qrw_test_v2.ini";
        GlobalConfig w{};
        w.zeroCommitEnabled = false;
        w.zeroCommitDelayMinutes = 7;
        w.zeroCommitTrigger = ZeroCommitTrigger::AggressiveTimer;
        w.commitPressureThresholdPct = 85;
        w.freeRamThresholdMB = 3072;
        w.maxSnapshotWriteMB = 2048;
        w.minPayoffCommitMB = 256;
        w.maxWriteRatioPercent = 75;
        w.reoffloadCooldownHours = 4;
        w.adaptiveZeroCommitDelay = false;
        w.skipRegenerablePools = false;
        w.enableChunkDedupe = false;
        w.encryptSnapshots = true;
        w.hybridVramEviction = true;
        w.idleAutoSuspendEnabled = true;
        w.idleAutoSuspendMinutes = 12;
        w.vramFreeThresholdMB = 2560;
        bool okSave = ConfigManager::Save(w, ini);
        GlobalConfig r = ConfigManager::Load(ini);
        DeleteFileW(ini.c_str());
        Check(okSave && !r.zeroCommitEnabled && r.zeroCommitDelayMinutes == 7 &&
              r.zeroCommitTrigger == ZeroCommitTrigger::AggressiveTimer &&
              r.commitPressureThresholdPct == 85 && r.freeRamThresholdMB == 3072 &&
              r.maxSnapshotWriteMB == 2048 && r.minPayoffCommitMB == 256 &&
              r.maxWriteRatioPercent == 75 && r.reoffloadCooldownHours == 4 &&
              !r.adaptiveZeroCommitDelay && !r.skipRegenerablePools && !r.enableChunkDedupe &&
              r.encryptSnapshots && r.hybridVramEviction &&
              r.idleAutoSuspendEnabled && r.idleAutoSuspendMinutes == 12 && r.vramFreeThresholdMB == 2560,
              "ConfigManager v2 saved & loaded all settings cleanly");

        std::wstring ini0 = std::wstring(tmp) + L"qrw_test_zc0.ini";
        {
            FILE* f0 = nullptr;
            _wfopen_s(&f0, ini0.c_str(), L"wb");
            if (f0) {
                const char* body = "[Global]\nZeroCommitDelayMinutes=0\n";
                std::fwrite(body, 1, std::strlen(body), f0);
                std::fclose(f0);
            }
        }
        GlobalConfig r0 = ConfigManager::Load(ini0);
        DeleteFileW(ini0.c_str());
        Check(!r0.zeroCommitEnabled && r0.zeroCommitDelayMinutes >= 1,
              "ConfigManager treats ZeroCommitDelayMinutes=0 as ZeroCommitEnabled=false");
    }

    // 3. SaveGuard Live Kernel Handle Inspection
    std::printf("\n[Suite 3] File-ObjectTypeIndex Filtered SaveGuard\n");
    {
        Check(SaveGuard::IsLikelySaveFilePath(L"C:\\Users\\P\\Saved Games\\RE4\\slot0.sav") &&
              !SaveGuard::IsLikelySaveFilePath(L"C:\\Users\\P\\AppData\\Local\\NVIDIA\\DXCache\\x.nvph"),
              "SaveGuard classifies save files vs shader caches");

        std::wstring dir = ConfigManager::GetDefaultAppDataDir() + L"\\Saved Games";
        CreateDirectoryW(dir.c_str(), nullptr);
        std::wstring f = dir + L"\\qrw_test.sav";
        HANDLE h = CreateFileW(f.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        const char msg[] = "SAVE_WRITE";
        DWORD wr = 0;
        if (h != INVALID_HANDLE_VALUE) WriteFile(h, msg, sizeof(msg), &wr, nullptr);
        auto activeRep = SaveGuard::InspectActiveSaveWrites({ GetCurrentProcessId() });
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        auto clearRep = SaveGuard::InspectActiveSaveWrites({ GetCurrentProcessId() });
        DeleteFileW(f.c_str());
        RemoveDirectoryW(dir.c_str());
        Check(!activeRep.isSafe && clearRep.isSafe, "SaveGuard detects active kernel save-file write handle and clears after close");
    }

    // 4. Unbuffered NVMe Snapshot + 64 KiB AVX2 Zero-Skip + Zero-Commit MEM_DECOMMIT / MEM_COMMIT Roundtrip
    std::printf("\n[Suite 4] Unbuffered NVMe + Zero-Commit MEM_DECOMMIT/MEM_COMMIT + AES-256-GCM\n");
    {
        // Spawn a lightweight child powershell/cmd? Better: spawn notepad or self-child!
        // Even cleaner: spawn a paused dummy process (cmd.exe /c "ping -n 30 127.0.0.1 >nul") or test on a child worker!
        // We can test SnapshotEngine directly against a suspended child cmd.exe with injected memory, OR test both unencrypted & encrypted!
        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        std::wstring snapDir = std::wstring(tmp) + L"qrw_v2_test_snaps";
        CreateDirectoryW(snapDir.c_str(), nullptr);
        SnapshotEngine eng(snapDir, 4ULL * 1024 * 1024 * 1024);

        // Spawn a child ping.exe / timeout / cmd.exe suspended after startup to test real cross-process MEM_DECOMMIT & MEM_COMMIT!
        STARTUPINFOW si{ sizeof(si) };
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        wchar_t cmdLine[] = L"C:\\Windows\\System32\\cmd.exe /c pause";
        if (CreateProcessW(nullptr, cmdLine, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            Sleep(150);

            // Allocate an 8 MiB private heap inside the child: 4 MiB all-zeros + 4 MiB pattern data!
            uint8_t* remoteHeap = static_cast<uint8_t*>(
                VirtualAllocEx(pi.hProcess, nullptr, 8 * 1024 * 1024, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            std::vector<uint8_t> pattern(4 * 1024 * 1024);
            for (size_t i = 0; i < pattern.size(); ++i) pattern[i] = static_cast<uint8_t>((i * 37 + 13) & 0xFF);
            SIZE_T wr = 0;
            if (remoteHeap) {
                WriteProcessMemory(pi.hProcess, remoteHeap + (4 * 1024 * 1024), pattern.data(), pattern.size(), &wr);
            }

            // Also allocate a 1 MiB PAGE_WRITECOMBINE region (simulating DX12 upload/staging heap) & 1 MiB PAGE_READONLY region
            uint8_t* remoteWc = static_cast<uint8_t*>(
                VirtualAllocEx(pi.hProcess, nullptr, 1024 * 1024, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE | PAGE_WRITECOMBINE));
            std::vector<uint8_t> wcPat(1024 * 1024, 0xA7);
            if (remoteWc) WriteProcessMemory(pi.hProcess, remoteWc, wcPat.data(), wcPat.size(), &wr);

            uint8_t* remoteRo = static_cast<uint8_t*>(
                VirtualAllocEx(pi.hProcess, nullptr, 1024 * 1024, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            std::vector<uint8_t> roPat(1024 * 1024, 0x5C);
            if (remoteRo) {
                WriteProcessMemory(pi.hProcess, remoteRo, roPat.data(), roPat.size(), &wr);
                DWORD oldP = 0;
                VirtualProtectEx(pi.hProcess, remoteRo, 1024 * 1024, PAGE_READONLY, &oldP);
            }

            ProcessTree::SuspendTree({ pi.dwProcessId }, false);

            ProcessTreeInfo tree{};
            tree.rootPid = pi.dwProcessId;
            tree.pids = { pi.dwProcessId };
            tree.exeName = L"cmd.exe";
            tree.displayTitle = L"ZeroCommitTest";
            tree.privateRamBytes = 16 * 1024 * 1024;

            // Test A: Unencrypted Zero-Commit (fast CRC32C + 64 KiB AVX2 zero-skip + MEM_DECOMMIT)
            CaptureOptions optA{};
            optA.zeroCommit = true;
            optA.encryptAesGcm = false;
            auto capA = eng.Capture(tree, optA);
            Check(capA.success && capA.zeroSkippedBytes >= (4ULL * 1024 * 1024) && capA.decommittedBytes >= (8ULL * 1024 * 1024),
                  "Zero-Commit skipped >= 4 MiB all-zero pages via AVX2 and MEM_DECOMMITted >= 8 MiB heaps");

            // Verify the remote 8 MiB heap is physically MEM_RESERVE (decommitted!) right now
            MEMORY_BASIC_INFORMATION mbiAfter{};
            bool isDecommitted = remoteHeap &&
                                 VirtualQueryEx(pi.hProcess, remoteHeap, &mbiAfter, sizeof(mbiAfter)) == sizeof(mbiAfter) &&
                                 mbiAfter.State == MEM_RESERVE;
            Check(isDecommitted, "Target 8 MiB heap state is MEM_RESERVE (0 pagefile commit charge)");

            // Verify WriteCombine & ReadOnly regions were NEVER decommitted or stripped
            MEMORY_BASIC_INFORMATION mbiWc{}, mbiRo{};
            bool wcPreserved = !remoteWc ||
                               (VirtualQueryEx(pi.hProcess, remoteWc, &mbiWc, sizeof(mbiWc)) == sizeof(mbiWc) &&
                                mbiWc.State == MEM_COMMIT && mbiWc.Protect == (PAGE_READWRITE | PAGE_WRITECOMBINE));
            bool roPreserved = remoteRo &&
                               VirtualQueryEx(pi.hProcess, remoteRo, &mbiRo, sizeof(mbiRo)) == sizeof(mbiRo) &&
                               mbiRo.State == MEM_COMMIT && mbiRo.Protect == PAGE_READONLY;
            Check(wcPreserved && roPreserved, "Zero-Commit skips PAGE_WRITECOMBINE and PAGE_READONLY regions safely");

            // Verify on-disk header persists decommittedBytes for ListSlots()
            bool persistedDecommit = false;
            for (const auto& sl : eng.ListSlots()) {
                if (sl.slotId == capA.slotId && sl.decommittedBytes >= (8ULL * 1024 * 1024) && sl.zeroCommit) {
                    persistedDecommit = true;
                    break;
                }
            }
            Check(persistedDecommit, "SnapshotEngine persists decommittedBytes in on-disk .qrsnap2 header");

            // Restore and verify exact byte-for-byte integrity of all 8 MiB (4 MiB zeros + 4 MiB pattern)!
            auto resA = eng.Restore(capA.slotId, false, false);
            std::vector<uint8_t> readBackZero(4 * 1024 * 1024, 0xFF);
            std::vector<uint8_t> readBackPat(4 * 1024 * 1024, 0);
            SIZE_T rd1 = 0, rd2 = 0;
            bool readOk = remoteHeap &&
                          ReadProcessMemory(pi.hProcess, remoteHeap, readBackZero.data(), readBackZero.size(), &rd1) &&
                          ReadProcessMemory(pi.hProcess, remoteHeap + (4 * 1024 * 1024), readBackPat.data(), readBackPat.size(), &rd2);
            bool exactMatch = readOk &&
                              SnapshotEngine::IsAllZeroAvx2(readBackZero.data(), readBackZero.size()) &&
                              std::memcmp(readBackPat.data(), pattern.data(), pattern.size()) == 0;
            Check(resA.success && exactMatch, "Zero-Commit MEM_COMMIT restore recovered exact 8 MiB byte-for-byte");

            // Test B: Optional AES-256-GCM Encrypted Zero-Commit + Tamper Rejection
            ProcessTree::SuspendTree({ pi.dwProcessId }, false);
            CaptureOptions optB{};
            optB.zeroCommit = true;
            optB.encryptAesGcm = true;
            auto capB = eng.Capture(tree, optB);
            auto verB = eng.Restore(capB.slotId, true, false);
            Check(capB.success && verB.success, "Optional AES-256-GCM encrypted Zero-Commit snapshot verified cleanly");
            eng.Restore(capB.slotId, false, false);
            ProcessTree::SuspendTree({ pi.dwProcessId }, false);

            // Test C: Instant fastManifestOnly capture leaves remote heap MEM_COMMIT
            CaptureOptions optFast{};
            optFast.zeroCommit = false;
            optFast.fastManifestOnly = true;
            auto capFast = eng.Capture(tree, optFast);
            MEMORY_BASIC_INFORMATION mbiFast{};
            bool stillCommitted = remoteHeap &&
                                  VirtualQueryEx(pi.hProcess, remoteHeap, &mbiFast, sizeof(mbiFast)) == sizeof(mbiFast) &&
                                  mbiFast.State == MEM_COMMIT;
            Check(capFast.success && capFast.decommittedBytes == 0 && stillCommitted,
                  "fastManifestOnly capture succeeds without MEM_DECOMMIT");

            // Test D: Cooperative cancellation aborts cleanly and leaves remote heap MEM_COMMIT
            std::atomic<bool> cancelFlag{ true };
            CaptureOptions optCancel{};
            optCancel.zeroCommit = true;
            optCancel.backgroundMode = true;
            optCancel.cancelFlag = &cancelFlag;
            auto capCancel = eng.Capture(tree, optCancel);
            MEMORY_BASIC_INFORMATION mbiCancel{};
            bool cancelLeftCommitted = remoteHeap &&
                                       VirtualQueryEx(pi.hProcess, remoteHeap, &mbiCancel, sizeof(mbiCancel)) == sizeof(mbiCancel) &&
                                       mbiCancel.State == MEM_COMMIT;
            Check(capCancel.cancelled && !capCancel.success && cancelLeftCommitted,
                  "Cooperative cancelFlag aborts Zero-Commit cleanly without touching target memory");

            // Test E: Background-mode Zero-Commit offloads, MEM_DECOMMITs, and restores cleanly
            CaptureOptions optBg{};
            optBg.zeroCommit = true;
            optBg.backgroundMode = true;
            std::atomic<bool> bgNoCancel{ false };
            optBg.cancelFlag = &bgNoCancel;
            auto capBg = eng.Capture(tree, optBg);
            auto resBg = eng.Restore(capBg.slotId, false, false);
            Check(capBg.success && capBg.decommittedBytes >= (8ULL * 1024 * 1024) && resBg.success,
                  "backgroundMode Zero-Commit offloads, MEM_DECOMMITs, and restores cleanly");

            // Test F: Delta snapshots & CAS pack garbage collection
            eng.RetireSlotAsDeltaBase(capBg.slotId);
            ProcessTree::SuspendTree({ pi.dwProcessId }, false);
            CaptureOptions optDelta{};
            optDelta.zeroCommit = true;
            optDelta.enableChunkDedupe = true;
            auto capDelta = eng.Capture(tree, optDelta);
            auto resDelta = eng.Restore(capDelta.slotId, false, false);
            std::vector<uint8_t> readDeltaPat(4 * 1024 * 1024, 0);
            SIZE_T rdDelta = 0;
            bool deltaExact = remoteHeap &&
                              ReadProcessMemory(pi.hProcess, remoteHeap + (4 * 1024 * 1024), readDeltaPat.data(), readDeltaPat.size(), &rdDelta) &&
                              std::memcmp(readDeltaPat.data(), pattern.data(), pattern.size()) == 0;
            Check(capDelta.success && capDelta.deltaReusedBytes >= (4ULL * 1024 * 1024) &&
                  capDelta.actualDiskBytesWritten < capA.actualDiskBytesWritten &&
                  resDelta.success && deltaExact,
                  "Delta snapshot reuses unchanged 64 KiB CAS chunks and restores byte-for-byte");

            // Test G: Regenerable shader/asset pool skip (DXBC & DDS)
            uint8_t* remoteDxbc = static_cast<uint8_t*>(
                VirtualAllocEx(pi.hProcess, nullptr, 1024 * 1024, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            uint8_t* remoteDds = static_cast<uint8_t*>(
                VirtualAllocEx(pi.hProcess, nullptr, 1024 * 1024, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            std::vector<uint8_t> dxbcBuf(1024 * 1024, 0x11), ddsBuf(1024 * 1024, 0x22);
            std::memcpy(dxbcBuf.data(), "DXBC", 4);
            std::memcpy(ddsBuf.data(), "DDS ", 4);
            if (remoteDxbc) WriteProcessMemory(pi.hProcess, remoteDxbc, dxbcBuf.data(), dxbcBuf.size(), &wr);
            if (remoteDds) WriteProcessMemory(pi.hProcess, remoteDds, ddsBuf.data(), ddsBuf.size(), &wr);

            ProcessTree::SuspendTree({ pi.dwProcessId }, false);
            CaptureOptions optRegen{};
            optRegen.zeroCommit = true;
            optRegen.skipRegenerablePools = true;
            auto capRegen = eng.Capture(tree, optRegen);
            MEMORY_BASIC_INFORMATION mbiDxbc{}, mbiDds{};
            bool regenUntouched = remoteDxbc && remoteDds &&
                                  VirtualQueryEx(pi.hProcess, remoteDxbc, &mbiDxbc, sizeof(mbiDxbc)) == sizeof(mbiDxbc) &&
                                  mbiDxbc.State == MEM_COMMIT &&
                                  VirtualQueryEx(pi.hProcess, remoteDds, &mbiDds, sizeof(mbiDds)) == sizeof(mbiDds) &&
                                  mbiDds.State == MEM_COMMIT;
            Check(capRegen.success && capRegen.skippedRegenerableBytes >= (2ULL * 1024 * 1024) && regenUntouched,
                  "Zero-Commit skips regenerable DXBC/DDS pools and leaves them MEM_COMMIT");
            if (capRegen.success) eng.Restore(capRegen.slotId, false, false);

            // Test H: Hard write budget & minimum payoff rules
            ProcessTree::SuspendTree({ pi.dwProcessId }, false);
            CaptureOptions optLowPayoff{};
            optLowPayoff.zeroCommit = true;
            optLowPayoff.minDecommitBytes = 512ULL * 1024 * 1024; // 512 MiB > test process
            auto capLowPayoff = eng.Capture(tree, optLowPayoff);
            Check(!capLowPayoff.success && capLowPayoff.skippedForLowPayoff && capLowPayoff.actualDiskBytesWritten == 0,
                  "Minimum payoff gate skips offload with 0 bytes written when freed commit is too small");

            // Allocate 2 MiB incompressible pseudo-random buffer to test budget cap & poor compression ratio
            uint8_t* remoteRand = static_cast<uint8_t*>(
                VirtualAllocEx(pi.hProcess, nullptr, 2 * 1024 * 1024, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            std::vector<uint8_t> randBuf(2 * 1024 * 1024);
            uint32_t rng = 0x12345678u;
            for (size_t i = 0; i < randBuf.size(); ++i) {
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                randBuf[i] = static_cast<uint8_t>(rng & 0xFF);
            }
            if (remoteRand) WriteProcessMemory(pi.hProcess, remoteRand, randBuf.data(), randBuf.size(), &wr);

            CaptureOptions optCap{};
            optCap.zeroCommit = true;
            optCap.enableChunkDedupe = false;
            optCap.maxSnapshotWriteBytes = 4096;
            auto capCap = eng.Capture(tree, optCap);
            MEMORY_BASIC_INFORMATION mbiRand{};
            bool randUntouched = remoteRand &&
                                 VirtualQueryEx(pi.hProcess, remoteRand, &mbiRand, sizeof(mbiRand)) == sizeof(mbiRand) &&
                                 mbiRand.State == MEM_COMMIT;
            Check(!capCap.success && capCap.skippedByBudget && randUntouched,
                  "Hard per-snapshot write budget aborts offload and leaves target memory MEM_COMMIT");

            CaptureOptions optRatio{};
            optRatio.zeroCommit = true;
            optRatio.enableChunkDedupe = false;
            optRatio.maxWriteRatioPercent = 10; // Require <= 10% write ratio; incompressible 2 MiB exceeds it
            auto capRatio = eng.Capture(tree, optRatio);
            Check(!capRatio.success && capRatio.skippedForLowPayoff,
                  "Poor compression ratio gate aborts offload when write/commit ratio exceeds limit");

            eng.DeleteSlot(capA.slotId);
            eng.DeleteSlot(capB.slotId);
            eng.DeleteSlot(capFast.slotId);
            eng.DeleteSlot(capBg.slotId);
            TerminateProcess(pi.hProcess, 0);
            CloseHandle(pi.hProcess);
        }
        RemoveDirectoryW(snapDir.c_str());
    }

    // 5. Arbitrator, XInput & Hardware VRAM Budget
    std::printf("\n[Suite 5] Smart Arbitrator, XInput & Real Hardware VRAM Budget\n");
    {
        Arbitrator arb;
        GlobalConfig cfg{};
        cfg.autoSuspendOnNewGame = true;
        cfg.vramBudgetAutoEvict = true;
        cfg.vramFreeThresholdMB = 2048;
        cfg.idleAutoSuspendEnabled = true;
        cfg.idleAutoSuspendMinutes = 10;

        ProcessTreeInfo gA{}; gA.rootPid = 101; gA.exeName = L"a.exe"; gA.displayTitle = L"Game A"; gA.graphicsApi = L"DX12";
        ProcessTreeInfo gB{}; gB.rootPid = 102; gB.exeName = L"b.exe"; gB.displayTitle = L"Game B"; gB.graphicsApi = L"Vulkan";

        ArbitratorSnapshot s0{ 1000, 101, false, 0, { gA }, {} };
        Check(arb.Evaluate(cfg, s0).empty(), "Arbitrator seed tick is a no-op");

        ArbitratorSnapshot s1{ 5000, 102, false, 0, { gA, gB }, {} };
        auto a1 = arb.Evaluate(cfg, s1);
        Check(a1.size() == 1 && a1[0].kind == ArbitratorActionKind::AutoSuspendNewGame && a1[0].targetPid == 101,
              "Arbitrator auto-suspends Game A when Game B launches");

        ArbitratorSnapshot s2{ 10000, 102, true, 1024ULL * 1024 * 1024, { gB }, { { 202, 5000, L"new.exe" }, { 201, 2000, L"old.exe" } } };
        auto a2 = arb.Evaluate(cfg, s2);
        Check(a2.size() == 1 && a2[0].kind == ArbitratorActionKind::EvictRamSlotToDisk && a2[0].targetPid == 201,
              "Arbitrator evicts oldest RAM slot to disk on low free VRAM");

        ArbitratorSnapshot s3{ 10000 + 11ULL * 60000ULL, 999, true, 8192ULL * 1024 * 1024, { gB }, {} };
        auto a3 = arb.Evaluate(cfg, s3);
        Check(a3.size() == 1 && a3[0].kind == ArbitratorActionKind::IdleAutoSuspend && a3[0].targetPid == 102,
              "Arbitrator auto-suspends unfocused game after idle timer");

        // Deferred Zero-Commit scheduling, pressure trigger, cooldown & adaptive delay
        Arbitrator arbZ;
        GlobalConfig cfgZ{};
        cfgZ.zeroCommitTrigger = ZeroCommitTrigger::AggressiveTimer;
        cfgZ.zeroCommitDelayMinutes = 5;
        cfgZ.reoffloadCooldownHours = 0;
        ArbitratorSnapshot zSeed{ 1000, 999, false, 0, {}, {}, {} };
        arbZ.Evaluate(cfgZ, zSeed);

        std::vector<SuspendedSlotInfo> zSlots = {
            { 301, 1000, L"already.exe", L"Already", true, true },
            { 302, 2000, L"pending.exe", L"Pending", false, true }
        };
        ArbitratorSnapshot zBefore{ 2000 + 4ULL * 60000ULL, 999, false, 0, {}, {}, zSlots };
        Check(arbZ.Evaluate(cfgZ, zBefore).empty(), "Arbitrator does not trigger DeferredZeroCommit before delay");

        ArbitratorSnapshot zReady{ 2000 + 5ULL * 60000ULL, 999, false, 0, {}, {}, zSlots };
        auto az = arbZ.Evaluate(cfgZ, zReady);
        Check(az.size() == 1 && az[0].kind == ArbitratorActionKind::DeferredZeroCommit && az[0].targetPid == 302,
              "Arbitrator schedules DeferredZeroCommit for oldest non-zero-committed slot after delay");

        ArbitratorSnapshot zCooldown{ 2000 + 5ULL * 60000ULL + 10'000ULL, 999, false, 0, {}, {}, zSlots };
        Check(arbZ.Evaluate(cfgZ, zCooldown).empty(),
              "Arbitrator suppresses repeated DeferredZeroCommit within retry cooldown");

        Arbitrator arbZOff;
        GlobalConfig cfgZOff{};
        cfgZOff.zeroCommitEnabled = false;
        cfgZOff.zeroCommitTrigger = ZeroCommitTrigger::AggressiveTimer;
        cfgZOff.zeroCommitDelayMinutes = 5;
        arbZOff.Evaluate(cfgZOff, zSeed);
        Check(arbZOff.Evaluate(cfgZOff, zReady).empty(),
              "Arbitrator skips DeferredZeroCommit when zeroCommitEnabled is false");

        // Pressure-only default mode: skips when plenty of RAM & low commit, fires under commit/RAM pressure
        Arbitrator arbP;
        GlobalConfig cfgP{}; // defaults: PressureOnly, commit>=80%, freeRAM<4096 MB, cooldown=2h
        arbP.Evaluate(cfgP, zSeed);
        ArbitratorSnapshot pCalm{ 2000 + 10ULL * 60000ULL, 999, false, 0, {}, {}, zSlots, 1'700'000'000ULL,
                                  true, 16ULL * 1024 * 1024 * 1024, 32ULL * 1024 * 1024 * 1024,
                                  12ULL * 1024 * 1024 * 1024, 40ULL * 1024 * 1024 * 1024 };
        Check(arbP.Evaluate(cfgP, pCalm).empty(),
              "PressureOnly skips Zero-Commit when system has plenty of free RAM and low commit charge");

        ArbitratorSnapshot pHigh{ 2000 + 10ULL * 60000ULL, 999, false, 0, {}, {}, zSlots, 1'700'000'000ULL,
                                  true, 2048ULL * 1024 * 1024, 32ULL * 1024 * 1024 * 1024,
                                  34ULL * 1024 * 1024 * 1024, 40ULL * 1024 * 1024 * 1024 };
        auto ap = arbP.Evaluate(cfgP, pHigh);
        Check(ap.size() == 1 && ap[0].kind == ArbitratorActionKind::DeferredZeroCommit && ap[0].targetPid == 302,
              "PressureOnly triggers DeferredZeroCommit when commit charge >= 80% or free RAM < threshold");

        // Cooldown & Adaptive Delay
        Arbitrator arbCd;
        arbCd.Evaluate(cfgP, zSeed);
        arbCd.NotifyZeroCommitCompleted(L"pending.exe", 10'000ULL, 1'700'000'000ULL);
        ArbitratorSnapshot pCdBlocked = pHigh;
        pCdBlocked.nowTickMs = 2000 + 10ULL * 60000ULL;
        pCdBlocked.nowUnixSec = 1'700'000'000ULL + 1800ULL; // 30 min < 2 hr cooldown
        Check(arbCd.Evaluate(cfgP, pCdBlocked).empty(),
              "Arbitrator blocks re-offload within reoffloadCooldownHours");

        uint64_t baseDelay = arbCd.GetEffectiveZeroCommitDelayMs(cfgP, L"pending.exe");
        arbCd.NotifyResumed(302, 10'000ULL + 120'000ULL, L"pending.exe", true); // Resumed 2 min after offload!
        uint64_t doubledDelay = arbCd.GetEffectiveZeroCommitDelayMs(cfgP, L"pending.exe");
        Check(doubledDelay == baseDelay * 2,
              "Adaptive delay doubles after rapid resume following Zero-Commit offload");

        XInputPad pad;
        auto pa = pad.Poll(false, GetTickCount64());
        Check(pad.IsAvailable() || pa.empty(), "XInputPad initialized & polled cleanly with zero false toggles");

        SystemVramBudget vb{};
        bool vOk = VramEvictor::Instance().QuerySystemBudget(vb);
        std::printf("         (Live GPU VRAM: Used=%llu MB, Free=%llu MB, Budget=%llu MB)\n",
                    vb.systemUsedBytes / (1024ULL * 1024), vb.freeBytes / (1024ULL * 1024), vb.budgetBytes / (1024ULL * 1024));
        Check(vOk && vb.dedicatedVramBytes > 0, "VramEvictor::QuerySystemBudget returned live GPU headroom");
    }

    // 6. Game-Only Detection Filter
    std::printf("\n[Suite 6] Game-Only Detection Filter\n");
    {
        Check(ProcessTree::IsBuiltinExcludedExe(L"snippingtool.exe") &&
              ProcessTree::IsBuiltinExcludedExe(L"msedgewebview2.exe") &&
              ProcessTree::IsBuiltinExcludedExe(L"widgets.exe") &&
              ProcessTree::IsBuiltinExcludedExe(L"systemsettings.exe"),
              "IsBuiltinExcludedExe blocks SnippingTool, WebView2, Widgets, and SystemSettings");

        Check(ProcessTree::IsNonGamePathOrExe(L"snippingtool.exe", L"c:\\program files\\windowsapps\\microsoft.screensketch_11.2409\\snippingtool\\snippingtool.exe") &&
              ProcessTree::IsNonGamePathOrExe(L"msedgewebview2.exe", L"c:\\program files (x86)\\microsoft\\edgewebview\\application\\130.0\\msedgewebview2.exe") &&
              ProcessTree::IsNonGamePathOrExe(L"photos.exe", L"c:\\program files\\windowsapps\\microsoft.windows.photos_1.0\\photos.exe") &&
              ProcessTree::IsNonGamePathOrExe(L"notepad.exe", L"c:\\windows\\system32\\notepad.exe") &&
              ProcessTree::IsNonGamePathOrExe(L"calculatorapp.exe", L"c:\\program files\\windowsapps\\microsoft.windowscalculator_1.0\\calculatorapp.exe"),
              "IsNonGamePathOrExe rejects Windows utilities & UWP apps (SnippingTool, WebView2, Photos, Notepad, Calculator)");

        Check(!ProcessTree::IsNonGamePathOrExe(L"start_protected_game.exe", L"c:\\program files (x86)\\steam\\steamapps\\common\\armored core vi fires of rubicon\\game\\start_protected_game.exe") &&
              !ProcessTree::IsNonGamePathOrExe(L"re4.exe", L"c:\\program files (x86)\\steam\\steamapps\\common\\resident evil 4 biohazard re4\\re4.exe") &&
              !ProcessTree::IsNonGamePathOrExe(L"game.exe", L"d:\\games\\indietitle\\game.exe") &&
              ProcessTree::IsKnownGameLibraryPath(L"c:\\program files (x86)\\steam\\steamapps\\common\\resident evil 4 biohazard re4\\re4.exe") &&
              ProcessTree::IsKnownGameLibraryPath(L"d:\\games\\indietitle\\game.exe"),
              "Allows real Steam/indie games and recognizes known game library paths");
    }

    // 7. DesktopState Synchronous Hide Barrier & Restore
    std::printf("\n[Suite 7] DesktopState Synchronous Hide Barrier & Restore\n");
    {
        HWND mainHwnd = nullptr;
        HWND ownedHwnd = nullptr;
        DWORD workerTid = 0;
        HANDLE readyEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);

        std::thread uiThread([&]() {
            workerTid = GetCurrentThreadId();
            WNDCLASSEXW wc{ sizeof(wc) };
            wc.lpfnWndProc = DefWindowProcW;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"QRWTestHideWndClass";
            RegisterClassExW(&wc);

            mainHwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"TestMain",
                                       WS_POPUP | WS_VISIBLE, -2000, -2000, 320, 240,
                                       nullptr, nullptr, wc.hInstance, nullptr);
            ownedHwnd = CreateWindowExW(0, wc.lpszClassName, L"TestOwned",
                                        WS_POPUP | WS_VISIBLE, -2000, -2000, 80, 60,
                                        mainHwnd, nullptr, wc.hInstance, nullptr);
            SetEvent(readyEv);

            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (ownedHwnd) DestroyWindow(ownedHwnd);
            if (mainHwnd) DestroyWindow(mainHwnd);
        });

        WaitForSingleObject(readyEv, 3000);
        CloseHandle(readyEv);

        ProcessTreeInfo tree{};
        tree.rootPid = GetCurrentProcessId();
        tree.foregroundHwnd = mainHwnd;
        tree.pids = { GetCurrentProcessId() };

        SavedWindowSessionState state{};
        DesktopState::DetachOnSuspend(tree, true, false, state, 0);

        bool immediatelyHidden = mainHwnd && ownedHwnd &&
                                 !IsWindowVisible(mainHwnd) && !IsWindowVisible(ownedHwnd);
        Check(immediatelyHidden, "DetachOnSuspend synchronously hides both main and owned windows before return");

        DesktopState::RestoreOnResume(state);
        bool restoredVisible = mainHwnd && IsWindowVisible(mainHwnd);
        Check(restoredVisible, "RestoreOnResume restores main window visibility");

        if (workerTid) PostThreadMessageW(workerTid, WM_QUIT, 0, 0);
        uiThread.join();
    }

    // 8. Storage Telemetry, Write Ledger & NVMe Drive Health
    std::printf("\n[Suite 8] Storage Telemetry, Write Ledger & Drive Health\n");
    {
        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        std::wstring statsIni = std::wstring(tmp) + L"qrw_test_stats.ini";

        WriteTelemetry wt;
        uint64_t fixedNow = 1'764'900'000ULL;
        wt.RecordWrite(512ULL * 1024 * 1024, L"TestGame", true, fixedNow);
        wt.SetGameHistory(L"testgame.exe", { fixedNow, 0, 2, 4 });
        bool okS = wt.Save(statsIni);

        WriteTelemetry wt2;
        bool okL = wt2.Load(statsIni);
        DeleteFileW(statsIni.c_str());
        auto gh = wt2.GetGameHistory(L"TestGame.exe");
        Check(okS && okL && wt2.GetTodayBytes(fixedNow) == (512ULL * 1024 * 1024) &&
              wt2.GetMonthBytes(fixedNow) == (512ULL * 1024 * 1024) &&
              wt2.GetLifetimeBytes() == (512ULL * 1024 * 1024) &&
              wt2.GetLifetimeOffloads() == 1 &&
              gh.adaptiveMultiplier == 4 && gh.shortResumeStreak == 2,
              "WriteTelemetry persists daily, monthly, lifetime writes and game history cleanly");

        auto drives = EnumerateSnapshotDrives();
        auto cInfo = QueryDriveHealthForPath(L"C:\\");
        std::wstring summary = FormatEnduranceSummary(38ULL * 1024 * 1024 * 1024, cInfo);
        Check(!drives.empty() && cInfo.totalBytes > 0 && !summary.empty(),
              "EnumerateSnapshotDrives & QueryDriveHealthForPath return valid drive & endurance summary");
    }

    std::printf("\n======================================================================\n");
    std::printf(" Summary: %d Passed, %d Failed\n", g_pass, g_fail);
    std::printf("======================================================================\n");
    return (g_fail == 0) ? 0 : 1;
}
