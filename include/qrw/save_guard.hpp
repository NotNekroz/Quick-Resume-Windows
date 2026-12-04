#pragma once
#include "qrw/types.hpp"

namespace qrw {

struct SaveGuardReport {
    bool                      isSafe         = true;
    bool                      waitedForFlush = false;
    uint32_t                  waitedMs       = 0;
    std::vector<std::wstring> activeSaveFiles;
    std::wstring              summary;
};

class SaveGuard {
public:
    static SaveGuardReport InspectActiveSaveWrites(const std::vector<DWORD>& pids);
    static SaveGuardReport WaitForSafeSuspend(const std::vector<DWORD>& pids, uint32_t timeoutMs = 3000);
    static bool IsLikelySaveFilePath(const std::wstring& fullPath);
};

} // namespace qrw
