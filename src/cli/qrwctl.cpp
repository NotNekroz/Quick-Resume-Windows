// qrwctl.cpp — Named-Pipe IPC CLI Controller for Quick-Resume-Windows v2

#include "qrw/types.hpp"
#include "qrw/config.hpp"
#include "qrw/process_tree.hpp"
#include "qrw/vram_evictor.hpp"
#include "qrw/snapshot_engine.hpp"

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

using namespace qrw;

namespace {

std::wstring FmtBytes(uint64_t b) {
    wchar_t buf[64]{};
    if (b >= (1ULL << 30)) std::swprintf(buf, std::size(buf), L"%.2f GB", static_cast<double>(b) / (1024.0 * 1024.0 * 1024.0));
    else std::swprintf(buf, std::size(buf), L"%.1f MB", static_cast<double>(b) / (1024.0 * 1024.0));
    return buf;
}

bool SendIpc(const IpcRequest& req, IpcResponse& resp) {
    resp = {};
    DWORD bytes = 0;
    return CallNamedPipeW(kIpcPipeName, const_cast<IpcRequest*>(&req), sizeof(req),
                          &resp, sizeof(resp), &bytes, 15000) && bytes == sizeof(resp);
}

void PrintUsage() {
    std::wprintf(L"Quick-Resume-Windows v2 CLI (qrwctl.exe)\n"
                 L"  --status               Show daemon, GPU VRAM headroom & NVMe store status\n"
                 L"  --list                 List active 3D games & saved .qrsnap2 slots\n"
                 L"  --inspect <pid>        Inspect process tree, VRAM, access & PE title\n"
                 L"  --freeze [pid]         Instant RAM pause + background VRAM eviction\n"
                 L"  --hibernate [pid]      Full Unbuffered NVMe + Zero-Commit suspend\n"
                 L"  --resume <slot|pid>    Restore snapshot slot or RAM-paused PID\n"
                 L"  --verify <slot_id>     Verify CRC32C / AES-256-GCM integrity\n"
                 L"  --pin / --unpin <slot> Pin or unpin snapshot slot\n"
                 L"  --delete <slot_id>     Delete snapshot slot\n"
                 L"  --exit                 Shut down quick-resume-win.exe cleanly\n");
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        PrintUsage();
        return 1;
    }

    std::wstring cmd = argv[1];
    GlobalConfig cfg = ConfigManager::Load();
    SnapshotEngine engine(cfg.snapshotDir, cfg.maxStoreBytes);

    if (cmd == L"--status") {
        IpcRequest req{};
        strcpy_s(req.command, "STATUS");
        IpcResponse resp{};
        if (SendIpc(req, resp) && resp.success) {
            std::wprintf(L"[Daemon Connected] %ls\n", resp.message);
        } else {
            std::wprintf(L"[Standalone Mode] quick-resume-win.exe is not currently running.\n");
        }
        for (const auto& ad : VramEvictor::Instance().EnumerateAdapters()) {
            std::wprintf(L"GPU Adapter: %ls (Dedicated VRAM: %ls)\n",
                         ad.description.c_str(), FmtBytes(ad.dedicatedVramBytes).c_str());
        }
        SystemVramBudget vb{};
        if (VramEvictor::Instance().QuerySystemBudget(vb)) {
            std::wprintf(L"System VRAM: Used %ls | Free Headroom %ls (Budget %ls)\n",
                         FmtBytes(vb.systemUsedBytes).c_str(),
                         FmtBytes(vb.freeBytes).c_str(),
                         FmtBytes(vb.budgetBytes).c_str());
        }
        auto slots = engine.ListSlots();
        std::wprintf(L"NVMe Store : %ls (%ls / %ls used, %zu slots)\n",
                     cfg.snapshotDir.c_str(), FmtBytes(engine.GetTotalStoreBytesUsed()).c_str(),
                     FmtBytes(cfg.maxStoreBytes).c_str(), slots.size());
        return 0;
    }

    if (cmd == L"--list") {
        auto apps = ProcessTree::EnumerateActiveApps(cfg.excludedExes, false);
        std::wprintf(L"=== Active Programs (%zu) ===\n", apps.size());
        for (const auto& a : apps) {
            std::wprintf(L"  PID %-7lu | %-26ls | %-6ls | Commit %-9ls | VRAM %-9ls | %ls\n",
                         a.rootPid, a.exeName.c_str(),
                         a.graphicsApi.empty() ? L"UI" : a.graphicsApi.c_str(),
                         FmtBytes(a.privateRamBytes).c_str(),
                         FmtBytes(a.localVramBytes).c_str(),
                         a.displayTitle.c_str());
        }
        auto slots = engine.ListSlots();
        std::wprintf(L"\n=== Saved .qrsnap2 Slots (%zu) ===\n", slots.size());
        for (const auto& s : slots) {
            const wchar_t* st = (s.state == EntryState::HibernatedLive) ? L"READY" : L"RESET";
            std::wprintf(L"  [%ls] %ls | %-22ls | Disk %-8ls | Decommit %-8ls | ZeroSkip %-8ls%ls\n",
                         st, s.slotId.c_str(), s.displayTitle.c_str(),
                         FmtBytes(s.compressedDiskBytes).c_str(),
                         FmtBytes(s.decommittedBytes).c_str(),
                         FmtBytes(s.zeroSkippedBytes).c_str(),
                         s.pinned ? L" [PIN]" : L"");
        }
        return 0;
    }

    if (cmd == L"--inspect" && argc >= 3) {
        DWORD pid = static_cast<DWORD>(_wtoi(argv[2]));
        ProcessTreeInfo info{};
        std::wstring err;
        if (!ProcessTree::ResolveFromPid(pid, cfg.excludedExes, info, &err)) {
            std::wprintf(L"[ERR] %ls\n", err.c_str());
            return 1;
        }
        auto diag = ProcessTree::DiagnoseAccess(pid);
        std::wprintf(L"=== Inspect PID %lu ===\n", pid);
        std::wprintf(L"  Display Title : %ls\n", info.displayTitle.c_str());
        std::wprintf(L"  Executable    : %ls (%ls)\n", info.exeName.c_str(), info.graphicsApi.c_str());
        std::wprintf(L"  Tree PIDs (%zu): ", info.pids.size());
        for (DWORD p : info.pids) std::wprintf(L"%lu ", p);
        std::wprintf(L"\n  Private Commit: %ls | Working Set: %ls | Local VRAM: %ls\n",
                     FmtBytes(info.privateRamBytes).c_str(), FmtBytes(info.workingSetBytes).c_str(),
                     FmtBytes(info.localVramBytes).c_str());
        std::wprintf(L"  Anti-Cheat    : %ls (Suspend=%ls, ReadVM=%ls, WriteVM=%ls)\n",
                     info.hasAntiCheat ? info.antiCheatName.c_str() : L"None",
                     diag.canSuspendResume ? L"YES" : L"NO",
                     diag.canReadVm ? L"YES" : L"NO",
                     diag.canWriteVm ? L"YES" : L"NO");
        return 0;
    }

    if (cmd == L"--verify" && argc >= 3) {
        auto r = engine.Restore(argv[2], true, false);
        if (r.success) {
            std::wprintf(L"[OK] Verified %ls (%ls in %.1f ms)\n", argv[2], FmtBytes(r.restoredBytes).c_str(), r.elapsedMs);
            return 0;
        }
        std::wprintf(L"[FAIL] %ls\n", r.errorMessage.c_str());
        return 1;
    }

    IpcRequest req{};
    if (cmd == L"--freeze") {
        strcpy_s(req.command, "FREEZE");
        if (argc >= 3) req.targetPid = static_cast<uint32_t>(_wtoi(argv[2]));
    } else if (cmd == L"--hibernate") {
        strcpy_s(req.command, "HIBERNATE");
        if (argc >= 3) req.targetPid = static_cast<uint32_t>(_wtoi(argv[2]));
    } else if (cmd == L"--resume" && argc >= 3) {
        strcpy_s(req.command, "RESUME");
        DWORD maybePid = static_cast<DWORD>(_wtoi(argv[2]));
        if (maybePid != 0 && std::wstring(argv[2]).find(L'-') == std::wstring::npos) req.targetPid = maybePid;
        else wcsncpy_s(req.argument, argv[2], _TRUNCATE);
    } else if ((cmd == L"--pin" || cmd == L"--unpin") && argc >= 3) {
        strcpy_s(req.command, "PIN");
        req.pinFlag = (cmd == L"--pin");
        wcsncpy_s(req.argument, argv[2], _TRUNCATE);
    } else if (cmd == L"--delete" && argc >= 3) {
        strcpy_s(req.command, "DELETE");
        wcsncpy_s(req.argument, argv[2], _TRUNCATE);
    } else if (cmd == L"--exit") {
        strcpy_s(req.command, "EXIT");
    } else {
        PrintUsage();
        return 1;
    }

    IpcResponse resp{};
    if (!SendIpc(req, resp)) {
        std::wprintf(L"[ERR] Could not connect to quick-resume-win.exe daemon.\n");
        return 1;
    }
    std::wprintf(L"%ls %ls\n", resp.success ? L"[OK]" : L"[ERR]", resp.message);
    return resp.success ? 0 : 1;
}
