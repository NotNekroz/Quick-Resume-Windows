#pragma once
// storage_telemetry.hpp — NVMe SMART Health, Drive Classification & Persistent Write Ledger

#include "qrw/types.hpp"
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace qrw {

enum class DriveKind : uint8_t {
    Unknown   = 0,
    NvmeSsd   = 1,
    SataSsd   = 2,
    Hdd       = 3,
    RamDisk   = 4,
    Removable = 5
};

const wchar_t* DriveKindLabel(DriveKind kind);

struct StorageDriveInfo {
    std::wstring driveRoot;          // e.g. L"C:\\"
    std::wstring volumeLabel;
    std::wstring model;
    std::wstring defaultSnapDir;     // Default snapshot path on this drive
    DriveKind    kind                  = DriveKind::Unknown;
    uint64_t     totalBytes            = 0;
    uint64_t     freeBytes             = 0;
    bool         smartValid            = false;
    uint8_t      percentageUsed        = 0;
    uint64_t     driveHostBytesWritten = 0;
    uint64_t     ratedTbwBytes         = 0;
    bool         tbwEstimated          = true;
    std::wstring smartStatusNote;
};

struct GameOffloadHistory {
    uint64_t lastOffloadUnixSec = 0;
    uint64_t lastOffloadTickMs  = 0;
    uint32_t shortResumeStreak  = 0;
    uint32_t adaptiveMultiplier = 1;
};

StorageDriveInfo QueryDriveHealthForPath(const std::wstring& dirPath);
std::vector<StorageDriveInfo> EnumerateSnapshotDrives();
std::wstring FormatEnduranceSummary(uint64_t monthBytes, const StorageDriveInfo& drive);

class WriteTelemetry {
public:
    static std::wstring GetDefaultStatsPath();

    bool Load(const std::wstring& statsPath = L"");
    bool Save(const std::wstring& statsPath = L"") const;

    void RecordWrite(uint64_t bytes, const std::wstring& title, bool isZeroCommitOffload, uint64_t nowUnixSec = 0);

    uint64_t GetTodayBytes(uint64_t nowUnixSec = 0) const;
    uint64_t GetMonthBytes(uint64_t nowUnixSec = 0) const;
    uint64_t GetLifetimeBytes() const { return m_lifetimeBytes; }
    uint64_t GetLifetimeOffloads() const { return m_lifetimeOffloads; }
    uint64_t GetLastOffloadBytes() const { return m_lastOffloadBytes; }
    uint64_t GetLastOffloadUnixSec() const { return m_lastOffloadUnixSec; }
    const std::wstring& GetLastOffloadTitle() const { return m_lastOffloadTitle; }

    GameOffloadHistory GetGameHistory(const std::wstring& exeName) const;
    void SetGameHistory(const std::wstring& exeName, const GameOffloadHistory& hist);
    const std::unordered_map<std::wstring, GameOffloadHistory>& GetAllGameHistories() const { return m_gameHistory; }

private:
    static std::string DateKeyFromUnix(uint64_t unixSec);
    static std::string MonthPrefixFromUnix(uint64_t unixSec);

    uint64_t                                             m_lifetimeBytes      = 0;
    uint64_t                                             m_lifetimeOffloads   = 0;
    uint64_t                                             m_lastOffloadBytes   = 0;
    uint64_t                                             m_lastOffloadUnixSec = 0;
    std::wstring                                         m_lastOffloadTitle;
    std::map<std::string, uint64_t>                      m_dailyBytes;
    std::unordered_map<std::wstring, GameOffloadHistory> m_gameHistory;
};

} // namespace qrw
