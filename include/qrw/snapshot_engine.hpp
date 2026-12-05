#pragma once
// snapshot_engine.hpp — Unbuffered IoRing + 64 KiB AVX2 Zero-Skip + Parallel LZ4 + Optional AES-256-GCM + Zero-Commit MEM_DECOMMIT

#include "qrw/types.hpp"
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace qrw {

inline constexpr uint32_t kSnapMagicTemp   = 0x54575251; // 'QRWT' during two-phase write
inline constexpr uint32_t kSnapMagicCommit = 0x32575251; // 'QRW2' committed v2/v3 container
inline constexpr uint32_t kSnapVersionV2   = 0x00020000;
inline constexpr uint32_t kSnapVersion     = 0x00020001; // V3 chunk table + CAS pack + Zstd support
inline constexpr uint32_t kSectorAlign     = 4096;
inline constexpr uint32_t kSubBlockBytes   = 64 * 1024;  // 64 KiB AVX2 zero-skip granularity!
inline constexpr uint32_t kMaxChunkRaw     = 4 * 1024 * 1024; // 4 MiB streaming chunk

enum class ChunkKind : uint8_t {
    PrivateRam       = 1,
    PrefetchManifest = 2
};

enum class ChunkCodec : uint8_t {
    Raw      = 0,
    Lz4      = 1,
    Zstd     = 2,
    ZeroFill = 3 // 0 bytes on NVMe; VirtualAllocEx(MEM_COMMIT) zero-fills for free!
};

#pragma pack(push, 1)
struct SnapHeaderV2 {
    uint32_t        magic;
    uint32_t        version;
    wchar_t         slotId[40];
    wchar_t         exeName[128];
    wchar_t         fullExePath[260];
    wchar_t         displayTitle[160];
    uint32_t        rootPid;
    uint32_t        processCount;
    uint32_t        treePids[64];
    uint64_t        processCreateTime100ns;
    uint64_t        osBootTime100ns;
    uint64_t        mainHwndValue;
    int64_t         mainOrigExStyle;
    uint32_t        extraHwndCount;
    uint64_t        extraHwnds[8];
    int64_t         extraOrigExStyles[8];
    WINDOWPLACEMENT savedPlacement;
    uint8_t         wasCloaked;
    uint8_t         wasMuted;
    uint8_t         mainIsFullscreen;
    uint8_t         pad0;
    uint64_t        createdUnixSec;
    uint64_t        lastUsedUnixSec;
    LUID            gpuAdapterLuid;
    uint64_t        gpuDriverVersion;
    uint8_t         exeFileId128[16];
    uint64_t        exeFileSize;
    uint64_t        exeLastWriteTime100ns;
    uint64_t        rawRamBytes;
    uint64_t        zeroSkippedBytes;
    uint64_t        decommittedBytes;
    uint64_t        rawVramBytes;
    uint64_t        compressedPayloadBytes;
    uint64_t        chunkTableOffset;
    uint32_t        chunkCount;
    uint32_t        flags; // Bit 0: Pinned, Bit 1: Encrypted (AES-256-GCM), Bit 2: ZeroCommit (MEM_DECOMMIT), Bit 3: CasStoreKey
    uint32_t        wrappedKeySize;
    uint8_t         wrappedAesKey[512];
    uint64_t        chunkTableCrc32c;
    uint64_t        headerCrc32c;
};

struct SnapChunkEntryV2 {
    ChunkKind kind;
    ChunkCodec codec;
    uint16_t  flags; // Bit 0: Encrypted
    uint32_t  targetPid;
    uint64_t  targetVirtualAddress;
    uint32_t  uncompressedSize;
    uint32_t  compressedSize;
    uint32_t  alignedDiskSize;
    uint32_t  pageProtection;
    uint64_t  diskOffset;
    uint64_t  crc32c;        // Hardware CRC32C of on-disk payload
    uint8_t   aesGcmNonce[12];
    uint8_t   aesGcmTag[16];
};

struct SnapChunkEntryV3 {
    ChunkKind  kind;
    ChunkCodec codec;
    uint16_t   flags; // Bit 0: Encrypted, Bit 1: CasPackRef
    uint32_t   targetPid;
    uint64_t   targetVirtualAddress;
    uint32_t   uncompressedSize;
    uint32_t   compressedSize;
    uint32_t   alignedDiskSize;
    uint32_t   pageProtection;
    uint32_t   packId;
    uint32_t   reserved0;
    uint64_t   diskOffset;
    uint64_t   crc32c;
    uint64_t   contentHashLo;
    uint64_t   contentHashHi;
    uint8_t    aesGcmNonce[12];
    uint8_t    aesGcmTag[16];
};

struct PrefetchRangeV2 {
    uint32_t pid;
    uint32_t byteSize;
    uint64_t virtualAddress;
};
#pragma pack(pop)

struct CaptureOptions {
    bool                     pinSlot               = false;
    bool                     zeroCommit            = true;  // Offload + MEM_DECOMMIT non-stack private heaps
    bool                     fastManifestOnly      = false; // Force ultra-fast <25ms PrefetchManifest capture
    bool                     backgroundMode        = false; // Gentle worker count & BELOW_NORMAL thread priority
    bool                     encryptAesGcm         = false; // Optional AES-256-GCM (off = raw speed + hardware CRC32C)
    bool                     skipRegenerablePools  = true;  // Skip identifiable shader/asset heaps
    bool                     enableChunkDedupe     = true;  // 64 KiB SHA-256 delta & cross-slot dedupe + Zstd
    uint64_t                 maxSnapshotWriteBytes = 0;     // Hard per-snapshot write cap (0 = unlimited)
    uint64_t                 minDecommitBytes      = 0;     // Min decommittable commit payoff (0 = off)
    uint32_t                 maxWriteRatioPercent  = 0;     // Skip if newDiskBytes/decommitBytes > N% (0 or >=100 = off)
    size_t                   maxPrivateCap         = 0;
    const std::atomic<bool>* cancelFlag            = nullptr; // Optional cooperative cancel before MEM_DECOMMIT
};

struct CaptureResult {
    bool         success                 = false;
    bool         cancelled               = false;
    bool         skippedByBudget         = false;
    bool         skippedForLowPayoff     = false;
    std::wstring slotId;
    std::wstring filePath;
    uint64_t     rawRamBytes             = 0;
    uint64_t     zeroSkippedBytes        = 0;
    uint64_t     decommittedBytes        = 0;
    uint64_t     rawVramBytes            = 0;
    uint64_t     compressedDiskBytes     = 0;
    uint64_t     actualDiskBytesWritten  = 0;
    uint64_t     deltaReusedBytes        = 0;
    uint64_t     dedupedBytes            = 0;
    uint64_t     skippedRegenerableBytes = 0;
    double       elapsedMs               = 0.0;
    std::wstring errorMessage;
};

struct RestoreResult {
    bool                    success         = false;
    DWORD                   restoredRootPid = 0;
    uint64_t                restoredBytes   = 0;
    double                  elapsedMs       = 0.0;
    std::wstring            errorMessage;
    SavedWindowSessionState windowState;
};

struct RecoveredSlot {
    std::wstring            slotId;
    std::wstring            exeName;
    std::wstring            fullExePath;
    std::wstring            displayTitle;
    uint64_t                createTime100ns = 0;
    uint64_t                rawRamBytes     = 0;
    uint64_t                decommittedBytes = 0;
    uint64_t                rawVramBytes    = 0;
    bool                    zeroCommit      = false;
    bool                    pinned          = false;
    LUID                    gpuAdapterLuid{};
    SavedWindowSessionState windowState;
};

class SnapshotEngine {
public:
    explicit SnapshotEngine(std::wstring storeDirectory, uint64_t maxBudgetBytes);

    using ProgressCb = std::function<void(uint32_t percent, const std::wstring& stage)>;

    CaptureResult Capture(
        const ProcessTreeInfo& tree,
        const CaptureOptions& opts,
        const SavedWindowSessionState* windowState = nullptr,
        ProgressCb onProgress = nullptr);

    RestoreResult Restore(
        const std::wstring& slotIdOrPath,
        bool verifyOnly = false,
        bool forceMemoryRollback = false);

    RestoreResult VerifySlot(const std::wstring& slotIdOrPath);

    std::vector<RecoveredSlot> RecoverLiveSessions();
    std::vector<SnapshotSlotSummary> ListSlots();
    bool SetSlotPinned(const std::wstring& slotId, bool pinned);
    bool DeleteSlot(const std::wstring& slotId);
    bool RetireSlotAsDeltaBase(const std::wstring& slotId);
    uint64_t GarbageCollectPacks();
    uint64_t EnforceLruBudget(uint64_t incomingBytesNeeded = 0);
    uint64_t GetTotalStoreBytesUsed();
    const std::wstring& GetStoreDir() const { return m_storeDir; }

    static uint64_t QueryOsBootTime100ns();
    static bool IsAllZeroAvx2(const uint8_t* data, size_t len);
    static bool IsRegenerableRegionHeader(const uint8_t* data, size_t len);
    static uint64_t ComputeCrc32c(const void* data, size_t len, uint64_t seed = 0);

private:
    std::wstring m_storeDir;
    uint64_t     m_maxBudgetBytes;
};

} // namespace qrw
