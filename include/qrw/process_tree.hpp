#pragma once
#include "qrw/types.hpp"

namespace qrw {

struct ProcessAccessDiagnostic {
    uint32_t     grantedAccessMask = 0;
    bool         canSuspendResume  = false;
    bool         canReadVm         = false;
    bool         canWriteVm        = false;
    bool         antiCheatDetected = false;
    std::wstring antiCheatName;
};

class ProcessTree {
public:
    static ProcessAccessDiagnostic DiagnoseAccess(DWORD pid);

    static bool ResolveFromForeground(
        const std::vector<std::wstring>& extraExclusions,
        ProcessTreeInfo& outInfo,
        std::wstring* rejectReason = nullptr);

    static bool ResolveFromPid(
        DWORD targetPid,
        const std::vector<std::wstring>& extraExclusions,
        ProcessTreeInfo& outInfo,
        std::wstring* rejectReason = nullptr);

    static std::vector<ProcessTreeInfo> EnumerateActiveApps(
        const std::vector<std::wstring>& extraExclusions,
        bool only3DGames = true);

    static HANDLE CreateAndBindJobSilo(const std::vector<DWORD>& pids);
    static bool SuspendTree(const std::vector<DWORD>& pids, bool trimWorkingSetNow, uint64_t* outReclaimedRam = nullptr);
    static bool ResumeTree(const std::vector<DWORD>& pids);
    static bool TerminateTree(const std::vector<DWORD>& pids);
    static void TrimWorkingSets(const std::vector<DWORD>& pids);

    static bool IsProcessAlive(DWORD pid, uint64_t expectedCreateTime100ns = 0);
    static bool IsProcessSuspendedInKernel(DWORD pid);
    static std::vector<HWND> FindProcessWindows(const std::vector<DWORD>& pids);
    static std::wstring QueryPeFileDescription(const std::wstring& fullExePath);
    static bool IsBuiltinExcludedExe(const std::wstring& exeLower);
    static bool IsKnownGameLibraryPath(const std::wstring& fullExePathLower);
    static bool IsNonGamePathOrExe(const std::wstring& exeLower, const std::wstring& fullExePathLower);
    static std::wstring ToLower(std::wstring s);
};

} // namespace qrw
