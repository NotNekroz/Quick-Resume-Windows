// save_guard.cpp — File-ObjectTypeIndex Filtered Kernel Save-File Write-Lock Guard

#include "qrw/save_guard.hpp"
#include "qrw/process_tree.hpp"

#include <winternl.h>
#include <algorithm>
#include <chrono>
#include <unordered_map>
#include <unordered_set>

namespace qrw {

namespace {

constexpr ULONG kSystemExtendedHandleInformation = 64;
constexpr NTSTATUS kStatusInfoLengthMismatch = static_cast<NTSTATUS>(0xC0000004L);

struct SystemHandleTableEntryEx {
    PVOID     Object;
    ULONG_PTR UniqueProcessId;
    ULONG_PTR HandleValue;
    ULONG     GrantedAccess;
    USHORT    CreatorBackTraceIndex;
    USHORT    ObjectTypeIndex;
    ULONG     HandleAttributes;
    ULONG     Reserved;
};

struct SystemHandleInformationEx {
    ULONG_PTR                NumberOfHandles;
    ULONG_PTR                Reserved;
    SystemHandleTableEntryEx Handles[1];
};

using PFN_NtQuerySystemInformation = NTSTATUS(NTAPI*)(ULONG, PVOID, ULONG, PULONG);

PFN_NtQuerySystemInformation GetNtQsi() {
    static PFN_NtQuerySystemInformation fn = []() -> PFN_NtQuerySystemInformation {
        HMODULE h = GetModuleHandleW(L"ntdll.dll");
        return h ? reinterpret_cast<PFN_NtQuerySystemInformation>(GetProcAddress(h, "NtQuerySystemInformation")) : nullptr;
    }();
    return fn;
}

bool EndsWith(const std::wstring& s, const std::wstring& suf) {
    return suf.size() <= s.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

bool ContainsAny(const std::wstring& hay, const std::vector<const wchar_t*>& needles) {
    for (const wchar_t* n : needles) {
        if (hay.find(n) != std::wstring::npos) return true;
    }
    return false;
}

} // namespace

bool SaveGuard::IsLikelySaveFilePath(const std::wstring& fullPath) {
    if (fullPath.empty()) return false;
    std::wstring lower = ProcessTree::ToLower(fullPath);

    static const std::vector<const wchar_t*> kIgnoredExts = {
        L".log", L".txt", L".tmp", L".temp", L".cache", L".dxvk-cache",
        L".nvph", L".toc", L".pak", L".dll", L".exe", L".dmp", L".etl",
        L".lock", L".lck", L".pid", L".shader", L".pso", L".bin.bak"
    };
    for (const wchar_t* ext : kIgnoredExts) {
        if (EndsWith(lower, ext)) return false;
    }

    static const std::vector<const wchar_t*> kIgnoredDirs = {
        L"\\nvidia\\", L"\\amd\\", L"\\dxcache\\", L"\\glcache\\",
        L"\\shadercache\\", L"\\crashdumps\\", L"\\temp\\", L"\\webcache\\",
        L"\\gpuccache\\", L"\\code cache\\"
    };
    if (ContainsAny(lower, kIgnoredDirs)) return false;

    static const std::vector<const wchar_t*> kExplicitSaveDirs = {
        L"\\saved games\\", L"\\savegames\\", L"\\saved\\savegames\\",
        L"\\saves\\", L"\\save\\", L"\\steam\\userdata\\",
        L"\\ubisoft game launcher\\savegames\\"
    };
    if (ContainsAny(lower, kExplicitSaveDirs)) return true;

    static const std::vector<const wchar_t*> kBroadDirs = {
        L"\\my games\\", L"\\remote\\", L"\\epicgameslauncher\\saved\\",
        L"\\appdata\\local\\", L"\\appdata\\locallow\\", L"\\appdata\\roaming\\"
    };
    if (!ContainsAny(lower, kBroadDirs)) return false;

    static const std::vector<const wchar_t*> kSaveExts = {
        L".sav", L".save", L".sl2", L".ess", L".fos", L".skse",
        L".dat", L".slot", L".profile", L".cfg", L".json",
        L".xml", L".db", L".sqlite", L".vdf", L".bin", L".srm", L".mcr"
    };
    for (const wchar_t* ext : kSaveExts) {
        if (EndsWith(lower, ext)) return true;
    }
    return false;
}

SaveGuardReport SaveGuard::InspectActiveSaveWrites(const std::vector<DWORD>& pids) {
    SaveGuardReport report{};
    if (pids.empty()) return report;
    auto fnQuery = GetNtQsi();
    if (!fnQuery) return report;

    std::unordered_set<DWORD> pidSet(pids.begin(), pids.end());
    ULONG bufSize = 4 * 1024 * 1024;
    std::vector<uint8_t> buffer;
    NTSTATUS st = kStatusInfoLengthMismatch;
    for (int attempt = 0; attempt < 5; ++attempt) {
        buffer.resize(bufSize);
        ULONG retLen = 0;
        st = fnQuery(kSystemExtendedHandleInformation, buffer.data(), bufSize, &retLen);
        if (st >= 0) break;
        if (st == kStatusInfoLengthMismatch) {
            bufSize = (std::max)(bufSize * 2, retLen + 256 * 1024);
            if (bufSize > 64 * 1024 * 1024) return report;
        } else return report;
    }
    if (st < 0) return report;

    const auto* table = reinterpret_cast<const SystemHandleInformationEx*>(buffer.data());
    const ULONG_PTR count = table->NumberOfHandles;

    static USHORT s_fileTypeIdx = 0;
    if (s_fileTypeIdx == 0) {
        HANDLE hProbe = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hProbe != INVALID_HANDLE_VALUE) {
            const ULONG_PTR selfPid = static_cast<ULONG_PTR>(GetCurrentProcessId());
            const ULONG_PTR val = reinterpret_cast<ULONG_PTR>(hProbe);
            for (ULONG_PTR i = 0; i < count; ++i) {
                if (table->Handles[i].UniqueProcessId == selfPid && table->Handles[i].HandleValue == val) {
                    s_fileTypeIdx = table->Handles[i].ObjectTypeIndex;
                    break;
                }
            }
            CloseHandle(hProbe);
        }
    }

    std::unordered_map<DWORD, HANDLE> procHandles;
    for (DWORD pid : pidSet) {
        HANDLE h = OpenProcess(PROCESS_DUP_HANDLE, FALSE, pid);
        if (h) procHandles[pid] = h;
    }

    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    ULARGE_INTEGER nowUli{ { nowFt.dwLowDateTime, nowFt.dwHighDateTime } };
    constexpr uint64_t kRecentWrite100ns = 1500ULL * 10000ULL;
    constexpr ULONG kWriteMask = FILE_WRITE_DATA | FILE_APPEND_DATA | GENERIC_WRITE;

    std::unordered_set<std::wstring> seen;
    for (ULONG_PTR i = 0; i < count; ++i) {
        const auto& e = table->Handles[i];
        if (s_fileTypeIdx != 0 && e.ObjectTypeIndex != s_fileTypeIdx) continue;
        if ((e.GrantedAccess & kWriteMask) == 0) continue;
        auto it = procHandles.find(static_cast<DWORD>(e.UniqueProcessId));
        if (it == procHandles.end()) continue;

        HANDLE hDup = nullptr;
        if (!DuplicateHandle(it->second, reinterpret_cast<HANDLE>(e.HandleValue),
                             GetCurrentProcess(), &hDup, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            continue;
        }
        if (GetFileType(hDup) == FILE_TYPE_DISK) {
            wchar_t pathBuf[MAX_PATH * 2]{};
            DWORD len = GetFinalPathNameByHandleW(hDup, pathBuf, static_cast<DWORD>(std::size(pathBuf)), FILE_NAME_NORMALIZED);
            if (len > 0 && len < std::size(pathBuf)) {
                std::wstring path(pathBuf, len);
                if (path.rfind(L"\\\\?\\", 0) == 0) path = path.substr(4);
                if (IsLikelySaveFilePath(path)) {
                    BY_HANDLE_FILE_INFORMATION fi{};
                    bool active = true;
                    if (GetFileInformationByHandle(hDup, &fi)) {
                        ULARGE_INTEGER wUli{ { fi.ftLastWriteTime.dwLowDateTime, fi.ftLastWriteTime.dwHighDateTime } };
                        if (nowUli.QuadPart > wUli.QuadPart && (nowUli.QuadPart - wUli.QuadPart) > kRecentWrite100ns) {
                            active = false;
                        }
                    }
                    if (active && seen.insert(ProcessTree::ToLower(path)).second) {
                        report.activeSaveFiles.push_back(std::move(path));
                    }
                }
            }
        }
        CloseHandle(hDup);
    }

    for (auto& [_, h] : procHandles) CloseHandle(h);

    if (!report.activeSaveFiles.empty()) {
        report.isSafe = false;
        report.summary = L"Active save-file write detected (" + std::to_wstring(report.activeSaveFiles.size()) + L" file(s))";
    } else {
        report.isSafe = true;
        report.summary = L"No active save-file writes detected";
    }
    return report;
}

SaveGuardReport SaveGuard::WaitForSafeSuspend(const std::vector<DWORD>& pids, uint32_t timeoutMs) {
    auto t0 = std::chrono::steady_clock::now();
    SaveGuardReport report = InspectActiveSaveWrites(pids);
    if (report.isSafe || timeoutMs == 0) return report;

    report.waitedForFlush = true;
    while (true) {
        auto elapsed = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        if (elapsed >= timeoutMs) {
            report.waitedMs = elapsed;
            report.summary = L"Save-file write still active after " + std::to_wstring(elapsed) + L" ms";
            return report;
        }
        Sleep(150);
        report = InspectActiveSaveWrites(pids);
        report.waitedForFlush = true;
        report.waitedMs = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        if (report.isSafe) {
            report.summary = L"Save-file write flushed cleanly after " + std::to_wstring(report.waitedMs) + L" ms";
            return report;
        }
    }
}

} // namespace qrw
