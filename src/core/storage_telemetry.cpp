// storage_telemetry.cpp — NVMe SMART Health (IOCTL_STORAGE_QUERY_PROPERTY), Drive Enumeration & Write Ledger

#include "qrw/storage_telemetry.hpp"
#include "qrw/config.hpp"
#include "qrw/process_tree.hpp"

#include <winioctl.h>
#include <nvme.h>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>
#include <vector>

namespace qrw {
namespace {

std::wstring TrimStr(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return L"";
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::wstring Utf8ToW(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string WToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring FormatBytesHuman(uint64_t b) {
    wchar_t buf[64]{};
    if (b >= (1ULL << 40)) std::swprintf(buf, std::size(buf), L"%.2f TB", static_cast<double>(b) / (1024.0 * 1024.0 * 1024.0 * 1024.0));
    else if (b >= (1ULL << 30)) std::swprintf(buf, std::size(buf), L"%.2f GB", static_cast<double>(b) / (1024.0 * 1024.0 * 1024.0));
    else if (b >= (1ULL << 20)) std::swprintf(buf, std::size(buf), L"%.1f MB", static_cast<double>(b) / (1024.0 * 1024.0));
    else if (b >= (1ULL << 10)) std::swprintf(buf, std::size(buf), L"%.1f KB", static_cast<double>(b) / 1024.0);
    else std::swprintf(buf, std::size(buf), L"%llu B", static_cast<unsigned long long>(b));
    return buf;
}

std::wstring ExtractVolumeRoot(const std::wstring& dirPath) {
    if (dirPath.empty()) return L"C:\\";
    wchar_t volRoot[MAX_PATH]{};
    if (GetVolumePathNameW(dirPath.c_str(), volRoot, MAX_PATH) && volRoot[0]) {
        std::wstring r(volRoot);
        if (r.back() != L'\\') r.push_back(L'\\');
        return r;
    }
    if (dirPath.size() >= 2 && dirPath[1] == L':') {
        std::wstring r;
        r.push_back(static_cast<wchar_t>(towupper(dirPath[0])));
        r += L":\\";
        return r;
    }
    return L"C:\\";
}

bool ContainsAsciiICase(const std::wstring& hay, const std::wstring& needle) {
    return ProcessTree::ToLower(hay).find(ProcessTree::ToLower(needle)) != std::wstring::npos;
}

bool TryQueryNvmeSmart(HANDLE hDev, uint8_t& outPctUsed, uint64_t& outHostWrittenBytes) {
    if (hDev == INVALID_HANDLE_VALUE) return false;
    const DWORD queryHdrSize = FIELD_OFFSET(STORAGE_PROPERTY_QUERY, AdditionalParameters);
    const DWORD protoSize = sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA);
    const DWORD dataSize = sizeof(NVME_HEALTH_INFO_LOG);
    const DWORD totalSize = queryHdrSize + protoSize + dataSize;

    std::vector<uint8_t> buf(totalSize, 0);
    const STORAGE_PROPERTY_ID props[] = {
        StorageAdapterProtocolSpecificProperty,
        StorageDeviceProtocolSpecificProperty
    };
    const DWORD subVals[] = { 0u, 0xFFFFFFFFu };

    for (auto propId : props) {
        for (DWORD subVal : subVals) {
            std::fill(buf.begin(), buf.end(), uint8_t{0});
            auto* q = reinterpret_cast<STORAGE_PROPERTY_QUERY*>(buf.data());
            q->PropertyId = propId;
            q->QueryType = PropertyStandardQuery;
            auto* proto = reinterpret_cast<STORAGE_PROTOCOL_SPECIFIC_DATA*>(q->AdditionalParameters);
            proto->ProtocolType = ProtocolTypeNvme;
            proto->DataType = NVMeDataTypeLogPage;
            proto->ProtocolDataRequestValue = NVME_LOG_PAGE_HEALTH_INFO;
            proto->ProtocolDataRequestSubValue = subVal;
            proto->ProtocolDataOffset = protoSize;
            proto->ProtocolDataLength = dataSize;

            DWORD ret = 0;
            if (DeviceIoControl(hDev, IOCTL_STORAGE_QUERY_PROPERTY, buf.data(), totalSize,
                                buf.data(), totalSize, &ret, nullptr) &&
                ret >= sizeof(STORAGE_PROTOCOL_DATA_DESCRIPTOR)) {
                auto* desc = reinterpret_cast<const STORAGE_PROTOCOL_DATA_DESCRIPTOR*>(buf.data());
                if (desc->ProtocolSpecificData.ProtocolDataLength >= sizeof(NVME_HEALTH_INFO_LOG) &&
                    desc->ProtocolSpecificData.ProtocolDataOffset >= sizeof(STORAGE_PROTOCOL_SPECIFIC_DATA)) {
                    const uint8_t* logBase = reinterpret_cast<const uint8_t*>(&desc->ProtocolSpecificData) +
                                             desc->ProtocolSpecificData.ProtocolDataOffset;
                    if (logBase + sizeof(NVME_HEALTH_INFO_LOG) <= buf.data() + ret) {
                        const auto* health = reinterpret_cast<const NVME_HEALTH_INFO_LOG*>(logBase);
                        outPctUsed = health->PercentageUsed;
                        uint64_t duLo = 0;
                        for (int i = 7; i >= 0; --i) {
                            duLo = (duLo << 8) | static_cast<uint64_t>(health->DataUnitWritten[i]);
                        }
                        // NVMe spec: DataUnitWritten is in units of 1000 * 512 bytes
                        outHostWrittenBytes = duLo * 512000ULL;
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

} // namespace

const wchar_t* DriveKindLabel(DriveKind kind) {
    switch (kind) {
    case DriveKind::NvmeSsd:   return L"NVMe SSD";
    case DriveKind::SataSsd:   return L"SATA SSD";
    case DriveKind::Hdd:       return L"HDD";
    case DriveKind::RamDisk:   return L"RAM Disk";
    case DriveKind::Removable: return L"Removable";
    default:                   return L"Storage";
    }
}

StorageDriveInfo QueryDriveHealthForPath(const std::wstring& dirPath) {
    StorageDriveInfo info{};
    info.driveRoot = ExtractVolumeRoot(dirPath);

    wchar_t sysDir[MAX_PATH]{};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    wchar_t sysDrive = sysDir[0] ? static_cast<wchar_t>(towupper(sysDir[0])) : L'C';
    wchar_t driveLetter = static_cast<wchar_t>(towupper(info.driveRoot[0]));
    if (driveLetter == sysDrive) {
        info.defaultSnapDir = ConfigManager::GetDefaultSnapshotDir();
    } else {
        info.defaultSnapDir = info.driveRoot + L"QuickResumeSnapshots";
    }

    UINT dt = GetDriveTypeW(info.driveRoot.c_str());
    ULARGE_INTEGER avail{}, total{}, freeTot{};
    if (GetDiskFreeSpaceExW(info.driveRoot.c_str(), &avail, &total, &freeTot)) {
        info.totalBytes = total.QuadPart;
        info.freeBytes = avail.QuadPart;
    }

    wchar_t volLabel[MAX_PATH]{};
    wchar_t fsName[64]{};
    GetVolumeInformationW(info.driveRoot.c_str(), volLabel, MAX_PATH, nullptr, nullptr, nullptr, fsName, 64);
    info.volumeLabel = volLabel;

    if (dt == DRIVE_RAMDISK) {
        info.kind = DriveKind::RamDisk;
        info.smartStatusNote = L"RAM Disk (zero SSD wear)";
        return info;
    }

    std::wstring volDevPath = L"\\\\.\\";
    volDevPath.push_back(driveLetter);
    volDevPath.push_back(L':');

    STORAGE_BUS_TYPE busType = BusTypeUnknown;
    DWORD physNum = DWORD(-1);
    bool hasSeekPenalty = false;
    bool gotSeekPenalty = false;

    HANDLE hVol = CreateFileW(volDevPath.c_str(), FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (hVol != INVALID_HANDLE_VALUE) {
        STORAGE_DEVICE_NUMBER sdn{};
        DWORD ret = 0;
        if (DeviceIoControl(hVol, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &sdn, sizeof(sdn), &ret, nullptr)) {
            physNum = sdn.DeviceNumber;
        }

        STORAGE_PROPERTY_QUERY spq{};
        spq.PropertyId = StorageDeviceProperty;
        spq.QueryType = PropertyStandardQuery;
        std::vector<uint8_t> devBuf(1024, 0);
        if (DeviceIoControl(hVol, IOCTL_STORAGE_QUERY_PROPERTY, &spq, sizeof(spq),
                            devBuf.data(), static_cast<DWORD>(devBuf.size()), &ret, nullptr) &&
            ret >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
            const auto* d = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(devBuf.data());
            busType = d->BusType;
            if (d->ProductIdOffset > 0 && d->ProductIdOffset < ret) {
                std::string prod(reinterpret_cast<const char*>(devBuf.data() + d->ProductIdOffset));
                info.model = TrimStr(Utf8ToW(prod));
            }
        }

        STORAGE_PROPERTY_QUERY seekQ{};
        seekQ.PropertyId = StorageDeviceSeekPenaltyProperty;
        seekQ.QueryType = PropertyStandardQuery;
        DEVICE_SEEK_PENALTY_DESCRIPTOR seekD{};
        if (DeviceIoControl(hVol, IOCTL_STORAGE_QUERY_PROPERTY, &seekQ, sizeof(seekQ),
                            &seekD, sizeof(seekD), &ret, nullptr) &&
            ret >= sizeof(seekD)) {
            gotSeekPenalty = true;
            hasSeekPenalty = (seekD.IncursSeekPenalty != FALSE);
        }
        CloseHandle(hVol);
    }

    if (ContainsAsciiICase(info.volumeLabel, L"ramdisk") ||
        ContainsAsciiICase(info.model, L"ramdisk") ||
        ContainsAsciiICase(info.model, L"imdisk") ||
        ContainsAsciiICase(info.model, L"aim")) {
        info.kind = DriveKind::RamDisk;
        info.smartStatusNote = L"RAM Disk (zero SSD wear)";
        return info;
    }

    if (dt == DRIVE_REMOVABLE) {
        info.kind = DriveKind::Removable;
    } else if (busType == BusTypeNvme) {
        info.kind = DriveKind::NvmeSsd;
    } else if (gotSeekPenalty && hasSeekPenalty) {
        info.kind = DriveKind::Hdd;
    } else if (busType == BusTypeSata || (gotSeekPenalty && !hasSeekPenalty)) {
        info.kind = DriveKind::SataSsd;
    } else {
        info.kind = DriveKind::Unknown;
    }

    if (info.kind == DriveKind::NvmeSsd || info.kind == DriveKind::SataSsd) {
        // Conservative ~300 TBW per 1 TB TLC baseline when exact vendor TBW isn't derivable from SMART
        if (info.totalBytes > 0) {
            info.ratedTbwBytes = info.totalBytes * 300ULL;
            info.tbwEstimated = true;
        }
    }

    if (info.kind == DriveKind::NvmeSsd) {
        std::wstring physPath = (physNum != DWORD(-1))
            ? (L"\\\\.\\PhysicalDrive" + std::to_wstring(physNum))
            : volDevPath;
        HANDLE hPhys = CreateFileW(physPath.c_str(), GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hPhys == INVALID_HANDLE_VALUE) {
            hPhys = CreateFileW(physPath.c_str(), 0,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        }
        if (hPhys != INVALID_HANDLE_VALUE) {
            uint8_t pctUsed = 0;
            uint64_t hostWritten = 0;
            if (TryQueryNvmeSmart(hPhys, pctUsed, hostWritten)) {
                info.smartValid = true;
                info.percentageUsed = pctUsed;
                info.driveHostBytesWritten = hostWritten;
                if (pctUsed > 0 && hostWritten > 0) {
                    info.ratedTbwBytes = (hostWritten * 100ULL) / static_cast<uint64_t>(pctUsed);
                    info.tbwEstimated = false;
                }
                wchar_t nbuf[128]{};
                std::swprintf(nbuf, std::size(nbuf), L"SMART %u%% used (%ls written)",
                              static_cast<unsigned>(pctUsed), FormatBytesHuman(hostWritten).c_str());
                info.smartStatusNote = nbuf;
            } else {
                info.smartStatusNote = L"NVMe SMART unavailable (try Admin)";
            }
            CloseHandle(hPhys);
        } else {
            info.smartStatusNote = L"Run as Admin for NVMe SMART";
        }
    } else if (info.kind == DriveKind::Hdd) {
        info.smartStatusNote = L"Mechanical HDD (no NAND wear)";
    } else if (info.kind == DriveKind::SataSsd) {
        info.smartStatusNote = L"SATA SSD (~300 TBW/TB est.)";
    } else {
        info.smartStatusNote = L"Drive telemetry unavailable";
    }

    return info;
}

std::vector<StorageDriveInfo> EnumerateSnapshotDrives() {
    std::vector<StorageDriveInfo> out;
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((mask & (1u << i)) == 0) continue;
        std::wstring root;
        root.push_back(static_cast<wchar_t>(L'A' + i));
        root += L":\\";
        UINT dt = GetDriveTypeW(root.c_str());
        if (dt != DRIVE_FIXED && dt != DRIVE_RAMDISK && dt != DRIVE_REMOVABLE) continue;
        StorageDriveInfo info = QueryDriveHealthForPath(root);
        if (info.totalBytes == 0 && info.kind != DriveKind::RamDisk) continue;
        out.push_back(std::move(info));
    }
    return out;
}

std::wstring FormatEnduranceSummary(uint64_t monthBytes, const StorageDriveInfo& drive) {
    std::wstring mStr = FormatBytesHuman(monthBytes);
    if (drive.kind == DriveKind::RamDisk) {
        return L"Quick Resume has written " + mStr + L" this month to RAM Disk (0% SSD wear).";
    }
    if (drive.kind == DriveKind::Hdd) {
        return L"Quick Resume has written " + mStr + L" this month to HDD (0% NAND wear).";
    }
    if (drive.ratedTbwBytes > 0) {
        double pct = (static_cast<double>(monthBytes) * 100.0) / static_cast<double>(drive.ratedTbwBytes);
        wchar_t buf[256]{};
        if (pct < 0.01 && monthBytes > 0) {
            std::swprintf(buf, std::size(buf),
                          L"Quick Resume has written %ls this month, <0.01%% of %ls%ls endurance.",
                          mStr.c_str(), drive.tbwEstimated ? L"~" : L"", FormatBytesHuman(drive.ratedTbwBytes).c_str());
        } else {
            std::swprintf(buf, std::size(buf),
                          L"Quick Resume has written %ls this month, about %.2f%% of %ls%ls endurance.",
                          mStr.c_str(), pct, drive.tbwEstimated ? L"~" : L"", FormatBytesHuman(drive.ratedTbwBytes).c_str());
        }
        return buf;
    }
    return L"Quick Resume has written " + mStr + L" this month.";
}

std::wstring WriteTelemetry::GetDefaultStatsPath() {
    return ConfigManager::GetDefaultAppDataDir() + L"\\write_stats.ini";
}

std::string WriteTelemetry::DateKeyFromUnix(uint64_t unixSec) {
    if (unixSec == 0) unixSec = static_cast<uint64_t>(std::time(nullptr));
    std::time_t t = static_cast<std::time_t>(unixSec);
    std::tm tmLocal{};
    localtime_s(&tmLocal, &t);
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                  tmLocal.tm_year + 1900, tmLocal.tm_mon + 1, tmLocal.tm_mday);
    return buf;
}

std::string WriteTelemetry::MonthPrefixFromUnix(uint64_t unixSec) {
    if (unixSec == 0) unixSec = static_cast<uint64_t>(std::time(nullptr));
    std::time_t t = static_cast<std::time_t>(unixSec);
    std::tm tmLocal{};
    localtime_s(&tmLocal, &t);
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-", tmLocal.tm_year + 1900, tmLocal.tm_mon + 1);
    return buf;
}

bool WriteTelemetry::Load(const std::wstring& statsPath) {
    m_lifetimeBytes = 0;
    m_lifetimeOffloads = 0;
    m_lastOffloadBytes = 0;
    m_lastOffloadUnixSec = 0;
    m_lastOffloadTitle.clear();
    m_dailyBytes.clear();
    m_gameHistory.clear();

    std::wstring path = statsPath.empty() ? GetDefaultStatsPath() : statsPath;
    std::ifstream in(WToUtf8(path));
    if (!in.is_open()) return false;

    std::string line;
    std::string section;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = line.substr(1, line.size() - 2);
            continue;
        }
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);

        try {
            if (section == "Summary") {
                if (key == "LifetimeBytes") m_lifetimeBytes = std::stoull(val);
                else if (key == "LifetimeOffloads") m_lifetimeOffloads = std::stoull(val);
                else if (key == "LastOffloadBytes") m_lastOffloadBytes = std::stoull(val);
                else if (key == "LastOffloadUnixSec") m_lastOffloadUnixSec = std::stoull(val);
                else if (key == "LastOffloadTitle") m_lastOffloadTitle = Utf8ToW(val);
            } else if (section == "Daily") {
                if (!key.empty()) m_dailyBytes[key] = std::stoull(val);
            } else if (section == "GameHistory") {
                std::stringstream ss(val);
                std::string tok;
                GameOffloadHistory h{};
                if (std::getline(ss, tok, ',')) h.lastOffloadUnixSec = std::stoull(tok);
                if (std::getline(ss, tok, ',')) h.shortResumeStreak = static_cast<uint32_t>(std::stoul(tok));
                if (std::getline(ss, tok, ',')) h.adaptiveMultiplier = (std::clamp)(static_cast<uint32_t>(std::stoul(tok)), 1u, 16u);
                m_gameHistory[ProcessTree::ToLower(Utf8ToW(key))] = h;
            }
        } catch (...) {
        }
    }
    return true;
}

bool WriteTelemetry::Save(const std::wstring& statsPath) const {
    std::wstring path = statsPath.empty() ? GetDefaultStatsPath() : statsPath;
    std::ostringstream out;
    out << "[Summary]\n";
    out << "LifetimeBytes=" << m_lifetimeBytes << "\n";
    out << "LifetimeOffloads=" << m_lifetimeOffloads << "\n";
    out << "LastOffloadBytes=" << m_lastOffloadBytes << "\n";
    out << "LastOffloadUnixSec=" << m_lastOffloadUnixSec << "\n";
    out << "LastOffloadTitle=" << WToUtf8(m_lastOffloadTitle) << "\n\n";

    out << "[Daily]\n";
    size_t skip = (m_dailyBytes.size() > 60) ? (m_dailyBytes.size() - 60) : 0;
    size_t idx = 0;
    for (const auto& [day, bytes] : m_dailyBytes) {
        if (idx++ < skip) continue;
        out << day << "=" << bytes << "\n";
    }
    out << "\n[GameHistory]\n";
    for (const auto& [exe, h] : m_gameHistory) {
        out << WToUtf8(exe) << "=" << h.lastOffloadUnixSec << "," << h.shortResumeStreak << "," << h.adaptiveMultiplier << "\n";
    }

    std::ofstream file(WToUtf8(path), std::ios::binary | std::ios::trunc);
    if (!file.is_open()) return false;
    const std::string data = out.str();
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
    return file.good();
}

void WriteTelemetry::RecordWrite(uint64_t bytes, const std::wstring& title, bool isZeroCommitOffload, uint64_t nowUnixSec) {
    if (nowUnixSec == 0) nowUnixSec = static_cast<uint64_t>(std::time(nullptr));
    m_lifetimeBytes += bytes;
    if (isZeroCommitOffload && bytes > 0) {
        ++m_lifetimeOffloads;
    }
    if (bytes > 0) {
        m_lastOffloadBytes = bytes;
        m_lastOffloadUnixSec = nowUnixSec;
        if (!title.empty()) m_lastOffloadTitle = title;
        m_dailyBytes[DateKeyFromUnix(nowUnixSec)] += bytes;
    }
}

uint64_t WriteTelemetry::GetTodayBytes(uint64_t nowUnixSec) const {
    auto it = m_dailyBytes.find(DateKeyFromUnix(nowUnixSec));
    return (it != m_dailyBytes.end()) ? it->second : 0;
}

uint64_t WriteTelemetry::GetMonthBytes(uint64_t nowUnixSec) const {
    std::string pref = MonthPrefixFromUnix(nowUnixSec);
    uint64_t sum = 0;
    for (const auto& [day, bytes] : m_dailyBytes) {
        if (day.rfind(pref, 0) == 0) sum += bytes;
    }
    return sum;
}

GameOffloadHistory WriteTelemetry::GetGameHistory(const std::wstring& exeName) const {
    auto it = m_gameHistory.find(ProcessTree::ToLower(exeName));
    return (it != m_gameHistory.end()) ? it->second : GameOffloadHistory{};
}

void WriteTelemetry::SetGameHistory(const std::wstring& exeName, const GameOffloadHistory& hist) {
    if (exeName.empty()) return;
    m_gameHistory[ProcessTree::ToLower(exeName)] = hist;
}

} // namespace qrw
