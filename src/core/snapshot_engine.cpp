// snapshot_engine.cpp — Unbuffered FILE_FLAG_NO_BUFFERING NVMe Engine + 64 KiB AVX2 Zero-Skip +
// Persistent LZ4 Worker Pool + Hardware CRC32C / Optional AES-256-GCM + Zero-Commit MEM_DECOMMIT

#include "qrw/snapshot_engine.hpp"
#include "qrw/process_tree.hpp"
#include "qrw/vram_evictor.hpp"

#include <immintrin.h>
#include <nmmintrin.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <objbase.h>
#include <winternl.h>
#include <lz4.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace qrw {

namespace {

constexpr uint32_t kFlagPinned     = 0x00000001u;
constexpr uint32_t kFlagEncrypted  = 0x00000002u;
constexpr uint32_t kFlagZeroCommit = 0x00000004u;
constexpr uint16_t kChunkEncrypted = 0x0001u;

inline size_t AlignUp4096(size_t n) {
    return (n + 4095ULL) & ~4095ULL;
}

uint64_t NowUnixSec() {
    return static_cast<uint64_t>(std::time(nullptr));
}

std::wstring GenerateSlotGuid() {
    GUID g{};
    CoCreateGuid(&g);
    wchar_t buf[64]{};
    std::swprintf(buf, std::size(buf),
                  L"%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                  g.Data1, g.Data2, g.Data3,
                  g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
                  g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return buf;
}

void QueryExeFingerprint(const std::wstring& path, uint8_t outId[16], uint64_t& outSize, uint64_t& outWriteTime) {
    std::memset(outId, 0, 16);
    outSize = 0;
    outWriteTime = 0;
    if (path.empty()) return;
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    FILE_ID_INFO fid{};
    if (GetFileInformationByHandleEx(h, FileIdInfo, &fid, sizeof(fid))) {
        std::memcpy(outId, fid.FileId.Identifier, 16);
    }
    BY_HANDLE_FILE_INFORMATION bi{};
    if (GetFileInformationByHandle(h, &bi)) {
        outSize = (static_cast<uint64_t>(bi.nFileSizeHigh) << 32) | bi.nFileSizeLow;
        outWriteTime = (static_cast<uint64_t>(bi.ftLastWriteTime.dwHighDateTime) << 32) | bi.ftLastWriteTime.dwLowDateTime;
    }
    CloseHandle(h);
}

class AesGcmCtx {
public:
    bool Init(const uint8_t key32[32]) {
        static BCRYPT_ALG_HANDLE s_alg = []() {
            BCRYPT_ALG_HANDLE h = nullptr;
            if (BCryptOpenAlgorithmProvider(&h, BCRYPT_AES_ALGORITHM, nullptr, 0) >= 0) {
                if (BCryptSetProperty(h, BCRYPT_CHAINING_MODE,
                                      reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                                      sizeof(BCRYPT_CHAIN_MODE_GCM), 0) < 0) {
                    BCryptCloseAlgorithmProvider(h, 0);
                    h = nullptr;
                }
            }
            return h;
        }();
        static DWORD s_objLen = []() -> DWORD {
            if (!s_alg) return 0;
            DWORD len = 0, res = 0;
            return (BCryptGetProperty(s_alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&len), sizeof(len), &res, 0) >= 0) ? len : 0;
        }();
        if (!s_alg || s_objLen == 0) return false;
        m_keyObj.resize(s_objLen);
        return BCryptGenerateSymmetricKey(s_alg, &m_key, m_keyObj.data(), s_objLen,
                                          const_cast<PUCHAR>(key32), 32, 0) >= 0;
    }

    ~AesGcmCtx() {
        if (m_key) BCryptDestroyKey(m_key);
        if (!m_keyObj.empty()) SecureZeroMemory(m_keyObj.data(), m_keyObj.size());
    }

    bool Encrypt(const uint8_t* plain, uint32_t len, uint8_t* out, uint8_t nonce[12], uint8_t tag[16]) {
        if (BCryptGenRandom(nullptr, nonce, 12, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return false;
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai;
        BCRYPT_INIT_AUTH_MODE_INFO(ai);
        ai.pbNonce = nonce; ai.cbNonce = 12;
        ai.pbTag = tag; ai.cbTag = 16;
        ULONG done = 0;
        return BCryptEncrypt(m_key, const_cast<PUCHAR>(plain), len, &ai, nullptr, 0, out, len, &done, 0) >= 0 && done == len;
    }

    bool Decrypt(const uint8_t* cipher, uint32_t len, const uint8_t nonce[12], const uint8_t tag[16], uint8_t* out) {
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai;
        BCRYPT_INIT_AUTH_MODE_INFO(ai);
        ai.pbNonce = const_cast<PUCHAR>(nonce); ai.cbNonce = 12;
        ai.pbTag = const_cast<PUCHAR>(tag); ai.cbTag = 16;
        ULONG done = 0;
        return BCryptDecrypt(m_key, const_cast<PUCHAR>(cipher), len, &ai, nullptr, 0, out, len, &done, 0) >= 0 && done == len;
    }

private:
    BCRYPT_KEY_HANDLE    m_key = nullptr;
    std::vector<uint8_t> m_keyObj;
};

bool SealKeyDpapi(const uint8_t key32[32], uint8_t outWrapped[512], uint32_t& outLen) {
    DATA_BLOB in{ 32, const_cast<BYTE*>(key32) };
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"QRW2", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false;
    bool ok = (out.cbData <= 512);
    if (ok) {
        std::memcpy(outWrapped, out.pbData, out.cbData);
        outLen = out.cbData;
    }
    LocalFree(out.pbData);
    return ok;
}

bool UnsealKeyDpapi(const uint8_t wrapped[512], uint32_t wrappedLen, uint8_t outKey32[32]) {
    DATA_BLOB in{ wrappedLen, const_cast<BYTE*>(wrapped) };
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false;
    bool ok = (out.cbData == 32);
    if (ok) std::memcpy(outKey32, out.pbData, 32);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return ok;
}

bool WriteAlignedAt(HANDLE hFile, uint64_t offset, const void* alignedBuf, uint32_t alignedLen) {
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    DWORD written = 0;
    return SetFilePointerEx(hFile, pos, nullptr, FILE_BEGIN) &&
           WriteFile(hFile, alignedBuf, alignedLen, &written, nullptr) &&
           written == alignedLen;
}

bool ReadAlignedAt(HANDLE hFile, uint64_t offset, void* alignedBuf, uint32_t alignedLen) {
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    DWORD got = 0;
    return SetFilePointerEx(hFile, pos, nullptr, FILE_BEGIN) &&
           ReadFile(hFile, alignedBuf, alignedLen, &got, nullptr) &&
           got == alignedLen;
}

SavedWindowSessionState BuildWindowState(const SnapHeaderV2& hdr) {
    SavedWindowSessionState ws{};
    ws.rootPid = hdr.rootPid;
    ws.mainHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(hdr.mainHwndValue));
    ws.exStyle = static_cast<LONG_PTR>(hdr.mainOrigExStyle);
    ws.mainIsFullscreen = (hdr.mainIsFullscreen != 0);
    ws.placement = hdr.savedPlacement;
    ws.wasCloaked = (hdr.wasCloaked != 0);
    ws.wasMuted = (hdr.wasMuted != 0);

    uint32_t cnt = (std::min)(hdr.processCount, 64u);
    for (uint32_t i = 0; i < cnt; ++i) {
        if (hdr.treePids[i] != 0) ws.suspendedPids.push_back(hdr.treePids[i]);
    }
    if (ws.suspendedPids.empty() && hdr.rootPid != 0) ws.suspendedPids.push_back(hdr.rootPid);

    if (ws.mainHwnd && IsWindow(ws.mainHwnd)) {
        SavedSingleWindowInfo m{};
        m.hwnd = ws.mainHwnd;
        m.exStyle = ws.exStyle;
        m.placement = ws.placement;
        m.isFullscreen = ws.mainIsFullscreen;
        ws.allWindows.push_back(m);
    }
    uint32_t exCnt = (std::min)(hdr.extraHwndCount, 8u);
    for (uint32_t i = 0; i < exCnt; ++i) {
        HWND h = reinterpret_cast<HWND>(static_cast<uintptr_t>(hdr.extraHwnds[i]));
        if (h && IsWindow(h)) {
            SavedSingleWindowInfo e{};
            e.hwnd = h;
            e.exStyle = static_cast<LONG_PTR>(hdr.extraOrigExStyles[i]);
            ws.allWindows.push_back(e);
        }
    }
    return ws;
}

struct MemoryRegionInfo {
    PVOID  AllocationBase;
    ULONG  AllocationProtect;
    ULONG  RegionType; // Bit 0: Private, Bit 4: MappedPhysical, Bit 5: DirectMapped, Bit 8: Placeholder, Bit 9: Awe, Bit 10: WriteWatch, Bit 11: Large, Bit 12: Huge
    SIZE_T RegionSize;
    SIZE_T CommitSize;
};

using PFN_NtQueryVirtualMemory = NTSTATUS(NTAPI*)(HANDLE, PVOID, ULONG, PVOID, SIZE_T, PSIZE_T);

PFN_NtQueryVirtualMemory GetNtQvm() {
    static PFN_NtQueryVirtualMemory fn = []() -> PFN_NtQueryVirtualMemory {
        HMODULE h = GetModuleHandleW(L"ntdll.dll");
        return h ? reinterpret_cast<PFN_NtQueryVirtualMemory>(GetProcAddress(h, "NtQueryVirtualMemory")) : nullptr;
    }();
    return fn;
}

bool IsSafeZeroCommitRegion(
    HANDLE hProc,
    const MEMORY_BASIC_INFORMATION& mbi,
    const std::unordered_set<uintptr_t>& protectedStacks)
{
    if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE) return false;
    if (mbi.Protect != PAGE_READWRITE || mbi.AllocationProtect != PAGE_READWRITE) return false;
    if (mbi.RegionSize < kSubBlockBytes) return false;
    if (protectedStacks.count(reinterpret_cast<uintptr_t>(mbi.AllocationBase))) return false;

    if (auto fnQvm = GetNtQvm()) {
        MemoryRegionInfo mri{};
        SIZE_T retLen = 0;
        if (fnQvm(hProc, mbi.BaseAddress, 2 /*MemoryRegionInformation*/, &mri, sizeof(mri), &retLen) >= 0) {
            constexpr ULONG kUnsafeRegionMask = (1u << 4) | (1u << 5) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12);
            if ((mri.RegionType & 1u) == 0 || (mri.RegionType & kUnsafeRegionMask) != 0) {
                return false;
            }
        }
    }

    PSAPI_WORKING_SET_EX_INFORMATION ws[2]{};
    ws[0].VirtualAddress = mbi.BaseAddress;
    DWORD wsCount = 1;
    if (mbi.RegionSize >= (1024ULL * 1024ULL)) {
        ws[1].VirtualAddress = static_cast<uint8_t*>(mbi.BaseAddress) + (mbi.RegionSize / 2);
        wsCount = 2;
    }
    if (QueryWorkingSetEx(hProc, ws, wsCount * static_cast<DWORD>(sizeof(PSAPI_WORKING_SET_EX_INFORMATION)))) {
        for (DWORD i = 0; i < wsCount; ++i) {
            if (ws[i].VirtualAttributes.Valid && (ws[i].VirtualAttributes.Locked || ws[i].VirtualAttributes.Shared)) {
                return false;
            }
        }
    }
    return true;
}

} // namespace

// AVX2 256-bit SIMD zero-page detector (~40 GB/s on modern x64 CPUs)
bool SnapshotEngine::IsAllZeroAvx2(const uint8_t* data, size_t len) {
    size_t i = 0;
    for (; i + 128 <= len; i += 128) {
        __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 32));
        __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 64));
        __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 96));
        __m256i acc = _mm256_or_si256(_mm256_or_si256(v0, v1), _mm256_or_si256(v2, v3));
        if (!_mm256_testz_si256(acc, acc)) return false;
    }
    for (; i + 32 <= len; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        if (!_mm256_testz_si256(v, v)) return false;
    }
    for (; i < len; ++i) {
        if (data[i] != 0) return false;
    }
    return true;
}

// SSE4.2 hardware CRC32C (~20 GB/s)
uint64_t SnapshotEngine::ComputeCrc32c(const void* data, size_t len, uint64_t seed) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t crc = ~seed;
    size_t i = 0;
    for (; i + 8 <= len; i += 8) {
        uint64_t v = 0;
        std::memcpy(&v, p + i, 8);
        crc = _mm_crc32_u64(crc, v);
    }
    for (; i < len; ++i) {
        crc = static_cast<uint64_t>(_mm_crc32_u8(static_cast<unsigned int>(crc), p[i]));
    }
    return ~crc;
}

uint64_t SnapshotEngine::QueryOsBootTime100ns() {
    using PFN_NtQsi = NTSTATUS(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
    static PFN_NtQsi fn = []() -> PFN_NtQsi {
        HMODULE h = GetModuleHandleW(L"ntdll.dll");
        return h ? reinterpret_cast<PFN_NtQsi>(GetProcAddress(h, "NtQuerySystemInformation")) : nullptr;
    }();
    struct SysTimeInfo { LARGE_INTEGER BootTime; LARGE_INTEGER CurrentTime; LARGE_INTEGER TimeZoneBias; ULONG TimeZoneId; ULONG Reserved; ULONGLONG BootTimeBias; ULONGLONG SleepTimeBias; };
    SysTimeInfo sti{};
    if (fn && fn(3 /*SystemTimeOfDayInformation*/, &sti, sizeof(sti), nullptr) >= 0) {
        return static_cast<uint64_t>(sti.BootTime.QuadPart);
    }
    return 0;
}

SnapshotEngine::SnapshotEngine(std::wstring storeDirectory, uint64_t maxBudgetBytes)
    : m_storeDir(std::move(storeDirectory)), m_maxBudgetBytes(maxBudgetBytes)
{
    CreateDirectoryW(m_storeDir.c_str(), nullptr);
}

CaptureResult SnapshotEngine::Capture(
    const ProcessTreeInfo& tree,
    const CaptureOptions& opts,
    const SavedWindowSessionState* windowState,
    ProgressCb onProgress)
{
    auto t0 = std::chrono::steady_clock::now();
    CaptureResult res{};
    if (tree.pids.empty()) {
        res.errorMessage = L"Empty process tree.";
        return res;
    }

    auto diag = ProcessTree::DiagnoseAccess(tree.rootPid);
    if (!diag.canSuspendResume && !diag.canReadVm) {
        res.errorMessage = L"Access denied (Anti-Cheat / Protected Process).";
        return res;
    }

    auto isCancelled = [&]() -> bool {
        return opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire);
    };
    if (isCancelled()) {
        res.cancelled = true;
        res.errorMessage = L"Cancelled.";
        return res;
    }

    CreateDirectoryW(m_storeDir.c_str(), nullptr);
    EnforceLruBudget((tree.privateRamBytes / 4) + (16ULL * 1024 * 1024));

    const bool doZeroCommit = opts.zeroCommit && diag.canReadVm && diag.canWriteVm;
    const bool doEncrypt    = opts.encryptAesGcm;
    const bool fastManifestOnly = !doZeroCommit && (opts.fastManifestOnly || ((tree.privateRamBytes > (128ULL * 1024 * 1024)) && (opts.maxPrivateCap == 0)));

    SnapHeaderV2 hdr{};
    hdr.magic = kSnapMagicTemp;
    hdr.version = kSnapVersion;
    std::wstring slotId = GenerateSlotGuid();
    wcsncpy_s(hdr.slotId, slotId.c_str(), _TRUNCATE);
    wcsncpy_s(hdr.exeName, tree.exeName.c_str(), _TRUNCATE);
    wcsncpy_s(hdr.fullExePath, tree.fullExePath.c_str(), _TRUNCATE);
    wcsncpy_s(hdr.displayTitle, tree.displayTitle.c_str(), _TRUNCATE);

    hdr.rootPid = tree.rootPid;
    hdr.processCount = static_cast<uint32_t>((std::min)(tree.pids.size(), size_t{64}));
    for (uint32_t i = 0; i < hdr.processCount; ++i) hdr.treePids[i] = tree.pids[i];
    hdr.processCreateTime100ns = tree.createTime100ns;
    hdr.osBootTime100ns = QueryOsBootTime100ns();
    hdr.createdUnixSec = NowUnixSec();
    hdr.lastUsedUnixSec = hdr.createdUnixSec;
    hdr.gpuAdapterLuid = tree.gpuAdapterLuid;
    hdr.gpuDriverVersion = VramEvictor::Instance().QueryDriverVersionForLuid(tree.gpuAdapterLuid);
    hdr.rawVramBytes = tree.localVramBytes;
    hdr.flags = (opts.pinSlot ? kFlagPinned : 0u) |
                (doEncrypt ? kFlagEncrypted : 0u) |
                (doZeroCommit ? kFlagZeroCommit : 0u);

    if (windowState) {
        hdr.mainHwndValue = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(windowState->mainHwnd));
        hdr.mainOrigExStyle = static_cast<int64_t>(windowState->exStyle);
        hdr.mainIsFullscreen = windowState->mainIsFullscreen ? 1 : 0;
        hdr.savedPlacement = windowState->placement;
        hdr.wasCloaked = windowState->wasCloaked ? 1 : 0;
        hdr.wasMuted = windowState->wasMuted ? 1 : 0;
        uint32_t exIdx = 0;
        for (size_t w = 1; w < windowState->allWindows.size() && exIdx < 8; ++w) {
            hdr.extraHwnds[exIdx] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(windowState->allWindows[w].hwnd));
            hdr.extraOrigExStyles[exIdx] = static_cast<int64_t>(windowState->allWindows[w].exStyle);
            ++exIdx;
        }
        hdr.extraHwndCount = exIdx;
    }

    QueryExeFingerprint(tree.fullExePath, hdr.exeFileId128, hdr.exeFileSize, hdr.exeLastWriteTime100ns);

    uint8_t dek[32]{};
    if (doEncrypt) {
        if (BCryptGenRandom(nullptr, dek, 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0 ||
            !SealKeyDpapi(dek, hdr.wrappedAesKey, hdr.wrappedKeySize)) {
            res.errorMessage = L"Failed generating/sealing AES-256-GCM key.";
            return res;
        }
    }

    // Open with FILE_FLAG_NO_BUFFERING for direct unbuffered NVMe throughput (zero OS file-cache pollution!)
    std::wstring snapPath = m_storeDir + L"\\" + slotId + L".qrsnap2";
    HANDLE hFile = CreateFileW(
        snapPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        SecureZeroMemory(dek, sizeof(dek));
        res.errorMessage = L"Failed creating .qrsnap2 file.";
        return res;
    }

    const uint32_t hdrSectorSz = static_cast<uint32_t>(AlignUp4096(sizeof(SnapHeaderV2)));
    uint8_t* hdrSector = static_cast<uint8_t*>(VirtualAlloc(nullptr, hdrSectorSz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    std::memset(hdrSector, 0, hdrSectorSz);
    std::memcpy(hdrSector, &hdr, sizeof(hdr));
    WriteAlignedAt(hFile, 0, hdrSector, hdrSectorSz);

    uint64_t diskOffset = hdrSectorSz;
    std::vector<SnapChunkEntryV2> chunks;
    uint64_t totalRawRam = 0;
    uint64_t totalZeroSkipped = 0;
    uint64_t totalDecommitted = 0;
    std::atomic<bool> writeOk{ true };

    struct DecommitTarget { DWORD pid; void* base; size_t size; };
    std::vector<DecommitTarget> decommitList;

    if (fastManifestOnly) {
        // Ultra-fast manifest-only mode (< 25 ms): single batched QueryWorkingSetEx per PID
        std::vector<PrefetchRangeV2> hot, warm;
        hot.reserve(2048);
        warm.reserve(512);

        for (DWORD pid : tree.pids) {
            HANDLE hProc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
            if (!hProc) continue;
            std::vector<PrefetchRangeV2> cands;
            std::vector<PSAPI_WORKING_SET_EX_INFORMATION> wsBatch;
            cands.reserve(2048);
            wsBatch.reserve(2048);

            uint8_t* addr = nullptr;
            MEMORY_BASIC_INFORMATION mbi{};
            while (VirtualQueryEx(hProc, addr, &mbi, sizeof(mbi)) == sizeof(mbi)) {
                uint8_t* next = static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
                if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                    (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)) != 0 &&
                    (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0) {
                    size_t off = 0;
                    while (off < mbi.RegionSize && cands.size() < 2048) {
                        uint32_t sl = static_cast<uint32_t>((std::min)(static_cast<size_t>(kMaxChunkRaw), mbi.RegionSize - off));
                        uint8_t* va = static_cast<uint8_t*>(mbi.BaseAddress) + off;
                        cands.push_back({ pid, sl, reinterpret_cast<uint64_t>(va) });
                        PSAPI_WORKING_SET_EX_INFORMATION wi{};
                        wi.VirtualAddress = va;
                        wsBatch.push_back(wi);
                        off += sl;
                    }
                }
                if (next <= addr || cands.size() >= 2048) break;
                addr = next;
            }

            bool wsOk = !wsBatch.empty() &&
                        QueryWorkingSetEx(hProc, wsBatch.data(),
                                          static_cast<DWORD>(wsBatch.size() * sizeof(PSAPI_WORKING_SET_EX_INFORMATION))) != FALSE;
            for (size_t i = 0; i < cands.size(); ++i) {
                if (wsOk && wsBatch[i].VirtualAttributes.Valid != 0) {
                    hot.push_back(cands[i]);
                    totalRawRam += cands[i].byteSize;
                } else if (warm.size() < 512) {
                    warm.push_back(cands[i]);
                }
            }
            CloseHandle(hProc);
        }

        for (const auto& w : warm) hot.push_back(w);
        if (!hot.empty()) {
            const uint32_t rawLen = static_cast<uint32_t>(hot.size() * sizeof(PrefetchRangeV2));
            const int bound = LZ4_compressBound(static_cast<int>(rawLen));
            std::vector<uint8_t> comp(static_cast<size_t>(bound));
            int lres = LZ4_compress_fast(reinterpret_cast<const char*>(hot.data()),
                                         reinterpret_cast<char*>(comp.data()),
                                         static_cast<int>(rawLen), bound, 4);
            const uint8_t* src = (lres > 0 && static_cast<uint32_t>(lres) < rawLen) ? comp.data() : reinterpret_cast<const uint8_t*>(hot.data());
            const uint32_t compLen = (lres > 0 && static_cast<uint32_t>(lres) < rawLen) ? static_cast<uint32_t>(lres) : rawLen;
            const uint32_t alignedLen = static_cast<uint32_t>(AlignUp4096(compLen));
            uint8_t* buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, alignedLen, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            std::memset(buf, 0, alignedLen);
            std::memcpy(buf, src, compLen);

            SnapChunkEntryV2 e{};
            e.kind = ChunkKind::PrefetchManifest;
            e.codec = (src == comp.data()) ? ChunkCodec::Lz4 : ChunkCodec::Raw;
            e.targetPid = tree.rootPid;
            e.uncompressedSize = rawLen;
            e.compressedSize = compLen;
            e.alignedDiskSize = alignedLen;
            e.diskOffset = diskOffset;
            e.crc32c = ComputeCrc32c(buf, compLen);
            if (!WriteAlignedAt(hFile, diskOffset, buf, alignedLen)) writeOk.store(false);
            VirtualFree(buf, 0, MEM_RELEASE);
            diskOffset += alignedLen;
            hdr.compressedPayloadBytes += compLen;
            chunks.push_back(e);
        }
        if (totalRawRam == 0) totalRawRam = (std::max)(tree.workingSetBytes, uint64_t{4096});
    } else {
        // HIGH-SPEED ZERO-COMMIT / FULL-RAM CAPTURE:
        // Persistent worker pool + 64 KiB AVX2 zero-skip + unbuffered sequential NVMe writer!
        struct RawJob {
            DWORD                pid;
            uint64_t             va;
            uint32_t             prot;
            std::vector<uint8_t> data;
        };
        struct EncResult {
            bool             ok = false;
            SnapChunkEntryV2 entry{};
            uint8_t*         buf = nullptr;
        };

        // Pre-allocate approximate NTFS space to prevent metadata fragmentation stalls
        if (tree.privateRamBytes > (64ULL * 1024 * 1024)) {
            FILE_ALLOCATION_INFO fai{};
            fai.AllocationSize.QuadPart = static_cast<LONGLONG>(AlignUp4096(tree.privateRamBytes / 3));
            SetFileInformationByHandle(hFile, FileAllocationInfo, &fai, sizeof(fai));
        }

        const size_t hw = static_cast<size_t>(std::thread::hardware_concurrency());
        const size_t numWorkers = opts.backgroundMode
            ? (std::clamp)(hw / 3, size_t{2}, size_t{4})
            : (std::clamp)(hw, size_t{4}, size_t{12});
        std::mutex qMtx, wMtx;
        std::condition_variable qCv, qSpaceCv, wCv;
        std::deque<RawJob> inQ;
        std::deque<EncResult> outQ;
        bool stopIn = false;
        std::atomic<size_t> liveWorkers{ numWorkers };

        std::thread writer([&]() {
            if (opts.backgroundMode) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            while (true) {
                EncResult r{};
                {
                    std::unique_lock<std::mutex> lk(wMtx);
                    wCv.wait(lk, [&]() { return !outQ.empty() || liveWorkers.load() == 0; });
                    if (outQ.empty()) break;
                    r = std::move(outQ.front());
                    outQ.pop_front();
                }
                if (isCancelled()) {
                    if (r.buf) VirtualFree(r.buf, 0, MEM_RELEASE);
                    continue;
                }
                if (!r.ok) {
                    writeOk.store(false);
                    if (r.buf) VirtualFree(r.buf, 0, MEM_RELEASE);
                    continue;
                }
                if (r.entry.codec == ChunkCodec::ZeroFill) {
                    r.entry.diskOffset = 0;
                    chunks.push_back(r.entry);
                    continue;
                }
                if (writeOk.load() && r.buf) {
                    r.entry.diskOffset = diskOffset;
                    if (!WriteAlignedAt(hFile, diskOffset, r.buf, r.entry.alignedDiskSize)) {
                        writeOk.store(false);
                    } else {
                        diskOffset += r.entry.alignedDiskSize;
                        hdr.compressedPayloadBytes += r.entry.compressedSize;
                        chunks.push_back(r.entry);
                    }
                }
                if (r.buf) VirtualFree(r.buf, 0, MEM_RELEASE);
            }
        });

        std::vector<std::thread> workers;
        workers.reserve(numWorkers);
        for (size_t w = 0; w < numWorkers; ++w) {
            workers.emplace_back([&]() {
                if (opts.backgroundMode) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                AesGcmCtx localAes;
                bool aesReady = !doEncrypt || localAes.Init(dek);
                std::vector<uint8_t> compBuf;
                compBuf.reserve(LZ4_compressBound(kMaxChunkRaw));

                while (true) {
                    RawJob job{};
                    {
                        std::unique_lock<std::mutex> lk(qMtx);
                        qCv.wait(lk, [&]() { return !inQ.empty() || stopIn; });
                        if (inQ.empty()) break;
                        job = std::move(inQ.front());
                        inQ.pop_front();
                    }
                    qSpaceCv.notify_one();
                    if (isCancelled()) continue;

                    // Scan at 64 KiB AVX2 granularity to skip zero sub-blocks and coalesce non-zero runs!
                    const uint8_t* basePtr = job.data.data();
                    const size_t totalLen = job.data.size();
                    size_t pos = 0;
                    while (pos < totalLen) {
                        if (isCancelled()) break;
                        size_t blk = (std::min)(static_cast<size_t>(kSubBlockBytes), totalLen - pos);
                        if (IsAllZeroAvx2(basePtr + pos, blk)) {
                            // Coalesce consecutive zero 64 KiB sub-blocks into 1 ZeroFill entry
                            size_t zStart = pos;
                            pos += blk;
                            while (pos < totalLen) {
                                size_t nb = (std::min)(static_cast<size_t>(kSubBlockBytes), totalLen - pos);
                                if (!IsAllZeroAvx2(basePtr + pos, nb)) break;
                                pos += nb;
                            }
                            EncResult zr{};
                            zr.ok = true;
                            zr.entry.kind = ChunkKind::PrivateRam;
                            zr.entry.codec = ChunkCodec::ZeroFill;
                            zr.entry.targetPid = job.pid;
                            zr.entry.targetVirtualAddress = job.va + zStart;
                            zr.entry.uncompressedSize = static_cast<uint32_t>(pos - zStart);
                            zr.entry.pageProtection = job.prot;
                            {
                                std::lock_guard<std::mutex> lk(wMtx);
                                outQ.push_back(std::move(zr));
                            }
                            wCv.notify_one();
                            continue;
                        }

                        // Coalesce consecutive non-zero 64 KiB sub-blocks into 1 LZ4 chunk
                        size_t nzStart = pos;
                        pos += blk;
                        while (pos < totalLen) {
                            size_t nb = (std::min)(static_cast<size_t>(kSubBlockBytes), totalLen - pos);
                            if (IsAllZeroAvx2(basePtr + pos, nb)) break;
                            pos += nb;
                        }
                        const uint8_t* rawPtr = basePtr + nzStart;
                        const uint32_t rawLen = static_cast<uint32_t>(pos - nzStart);

                        EncResult er{};
                        if (aesReady) {
                            ChunkCodec codec = ChunkCodec::Raw;
                            uint32_t compLen = rawLen;
                            int bound = LZ4_compressBound(static_cast<int>(rawLen));
                            if (bound > 0) {
                                compBuf.resize(static_cast<size_t>(bound));
                                int lres = LZ4_compress_fast(reinterpret_cast<const char*>(rawPtr),
                                                             reinterpret_cast<char*>(compBuf.data()),
                                                             static_cast<int>(rawLen), bound, 8);
                                if (lres > 0 && static_cast<uint32_t>(lres) < rawLen) {
                                    codec = ChunkCodec::Lz4;
                                    compLen = static_cast<uint32_t>(lres);
                                }
                            }
                            const uint8_t* src = (codec == ChunkCodec::Lz4) ? compBuf.data() : rawPtr;
                            uint32_t alignedLen = static_cast<uint32_t>(AlignUp4096(compLen));
                            uint8_t* buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, alignedLen, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
                            if (buf) {
                                if (alignedLen > compLen) std::memset(buf + compLen, 0, alignedLen - compLen);
                                bool encOk = true;
                                if (doEncrypt) {
                                    encOk = localAes.Encrypt(src, compLen, buf, er.entry.aesGcmNonce, er.entry.aesGcmTag);
                                    er.entry.flags = kChunkEncrypted;
                                } else {
                                    std::memcpy(buf, src, compLen);
                                }
                                if (encOk) {
                                    er.entry.kind = ChunkKind::PrivateRam;
                                    er.entry.codec = codec;
                                    er.entry.targetPid = job.pid;
                                    er.entry.targetVirtualAddress = job.va + nzStart;
                                    er.entry.uncompressedSize = rawLen;
                                    er.entry.compressedSize = compLen;
                                    er.entry.alignedDiskSize = alignedLen;
                                    er.entry.pageProtection = job.prot;
                                    er.entry.crc32c = ComputeCrc32c(buf, compLen);
                                    er.buf = buf;
                                    er.ok = true;
                                } else {
                                    VirtualFree(buf, 0, MEM_RELEASE);
                                }
                            }
                        }
                        {
                            std::lock_guard<std::mutex> lk(wMtx);
                            outQ.push_back(std::move(er));
                        }
                        wCv.notify_one();
                    }
                }
                if (liveWorkers.fetch_sub(1) == 1) wCv.notify_one();
            });
        }

        // Collect thread stack AllocationBases so MEM_DECOMMIT NEVER touches any thread stack!
        std::unordered_map<DWORD, std::unordered_set<uintptr_t>> stackBasesByPid;
        if (doZeroCommit) {
            HANDLE hTs = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (hTs != INVALID_HANDLE_VALUE) {
                std::unordered_set<DWORD> pidSet(tree.pids.begin(), tree.pids.end());
                std::unordered_map<DWORD, HANDLE> qProcs;
                for (DWORD p : tree.pids) qProcs[p] = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, p);
                THREADENTRY32 te{ sizeof(te) };
                if (Thread32First(hTs, &te)) {
                    do {
                        if (!pidSet.count(te.th32OwnerProcessID)) continue;
                        HANDLE hT = OpenThread(THREAD_GET_CONTEXT, FALSE, te.th32ThreadID);
                        if (hT) {
                            CONTEXT ctx{};
                            ctx.ContextFlags = CONTEXT_CONTROL;
                            if (GetThreadContext(hT, &ctx) && qProcs[te.th32OwnerProcessID]) {
                                MEMORY_BASIC_INFORMATION smbi{};
                                if (VirtualQueryEx(qProcs[te.th32OwnerProcessID], reinterpret_cast<LPCVOID>(ctx.Rsp), &smbi, sizeof(smbi)) == sizeof(smbi)) {
                                    stackBasesByPid[te.th32OwnerProcessID].insert(reinterpret_cast<uintptr_t>(smbi.AllocationBase));
                                }
                            }
                            CloseHandle(hT);
                        }
                    } while (Thread32Next(hTs, &te));
                }
                for (auto& [_, hp] : qProcs) if (hp) CloseHandle(hp);
                CloseHandle(hTs);
            }
        }

        const uint64_t estBytes = (std::max)(tree.privateRamBytes, uint64_t{1});
        for (DWORD pid : tree.pids) {
            if (!writeOk.load() || isCancelled()) break;
            HANDLE hProc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
            if (!hProc) continue;
            const auto& protectedStacks = stackBasesByPid[pid];

            uint8_t* addr = nullptr;
            MEMORY_BASIC_INFORMATION mbi{};
            while (writeOk.load() && !isCancelled() && VirtualQueryEx(hProc, addr, &mbi, sizeof(mbi)) == sizeof(mbi)) {
                uint8_t* next = static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
                bool privCommit = (mbi.State == MEM_COMMIT) && (mbi.Type == MEM_PRIVATE);
                bool readable = (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_READONLY)) != 0;
                bool forbidden = (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS | PAGE_WRITECOMBINE | PAGE_NOCACHE)) != 0 ||
                                 (mbi.AllocationProtect & (PAGE_WRITECOMBINE | PAGE_NOCACHE)) != 0;
                bool captureRegion = doZeroCommit
                    ? IsSafeZeroCommitRegion(hProc, mbi, protectedStacks)
                    : (privCommit && readable && !forbidden);

                if (captureRegion) {
                    size_t off = 0;
                    size_t regCaptured = 0;
                    while (writeOk.load() && !isCancelled() && off < mbi.RegionSize) {
                        if (opts.maxPrivateCap > 0 && totalRawRam >= opts.maxPrivateCap) break;
                        size_t toRead = (std::min)(static_cast<size_t>(kMaxChunkRaw), mbi.RegionSize - off);
                        if (opts.maxPrivateCap > 0) toRead = (std::min)(toRead, static_cast<size_t>(opts.maxPrivateCap - totalRawRam));

                        uint8_t* va = static_cast<uint8_t*>(mbi.BaseAddress) + off;
                        std::vector<uint8_t> buf(toRead);
                        SIZE_T got = 0;
                        if (ReadProcessMemory(hProc, va, buf.data(), toRead, &got) && got > 0) {
                            buf.resize(got);
                            totalRawRam += got;
                            regCaptured += got;
                            bool pushed = false;
                            {
                                std::unique_lock<std::mutex> lk(qMtx);
                                qSpaceCv.wait(lk, [&]() { return inQ.size() < numWorkers * 2 || isCancelled(); });
                                if (!isCancelled()) {
                                    inQ.push_back({ pid, reinterpret_cast<uint64_t>(va), mbi.Protect, std::move(buf) });
                                    pushed = true;
                                }
                            }
                            if (pushed) qCv.notify_one();
                        }
                        off += toRead;
                    }

                    if (doZeroCommit && !isCancelled() && regCaptured == mbi.RegionSize && mbi.RegionSize >= kSubBlockBytes &&
                        (mbi.Protect == PAGE_READWRITE || mbi.Protect == PAGE_READONLY) &&
                        !protectedStacks.count(reinterpret_cast<uintptr_t>(mbi.AllocationBase))) {
                        decommitList.push_back({ pid, mbi.BaseAddress, mbi.RegionSize });
                    }

                    if (onProgress && !isCancelled()) {
                        uint32_t pct = static_cast<uint32_t>((std::min)(uint64_t{95}, (totalRawRam * 95ULL) / estBytes));
                        onProgress(pct, L"Offloading '" + tree.displayTitle + L"' (" + std::to_wstring(pct) + L"%)...");
                    }
                }
                if (next <= addr || (opts.maxPrivateCap > 0 && totalRawRam >= opts.maxPrivateCap)) break;
                addr = next;
            }
            CloseHandle(hProc);
        }

        {
            std::lock_guard<std::mutex> lk(qMtx);
            if (isCancelled()) inQ.clear();
            stopIn = true;
        }
        qCv.notify_all();
        for (auto& t : workers) t.join();
        writer.join();

        for (const auto& c : chunks) {
            if (c.codec == ChunkCodec::ZeroFill) totalZeroSkipped += c.uncompressedSize;
        }
    }

    if (isCancelled()) {
        VirtualFree(hdrSector, 0, MEM_RELEASE);
        CloseHandle(hFile);
        DeleteFileW(snapPath.c_str());
        SecureZeroMemory(dek, sizeof(dek));
        res.cancelled = true;
        res.errorMessage = L"Cancelled.";
        return res;
    }

    if (!writeOk.load() || totalRawRam == 0) {
        VirtualFree(hdrSector, 0, MEM_RELEASE);
        CloseHandle(hFile);
        DeleteFileW(snapPath.c_str());
        SecureZeroMemory(dek, sizeof(dek));
        res.errorMessage = L"Snapshot capture failed.";
        return res;
    }

    // Write chunk table & atomically commit header ('QRWT' -> 'QRW2')
    hdr.rawRamBytes = totalRawRam;
    hdr.zeroSkippedBytes = totalZeroSkipped;
    hdr.chunkCount = static_cast<uint32_t>(chunks.size());
    hdr.chunkTableOffset = diskOffset;
    hdr.chunkTableCrc32c = chunks.empty() ? 0 : ComputeCrc32c(chunks.data(), chunks.size() * sizeof(SnapChunkEntryV2));

    uint32_t tblAligned = static_cast<uint32_t>(AlignUp4096((std::max)(size_t{1}, chunks.size() * sizeof(SnapChunkEntryV2))));
    uint8_t* tblBuf = static_cast<uint8_t*>(VirtualAlloc(nullptr, tblAligned, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    std::memset(tblBuf, 0, tblAligned);
    if (!chunks.empty()) std::memcpy(tblBuf, chunks.data(), chunks.size() * sizeof(SnapChunkEntryV2));

    bool ok = WriteAlignedAt(hFile, hdr.chunkTableOffset, tblBuf, tblAligned);
    VirtualFree(tblBuf, 0, MEM_RELEASE);

    if (ok) {
        hdr.magic = kSnapMagicCommit;
        hdr.headerCrc32c = 0;
        hdr.headerCrc32c = ComputeCrc32c(&hdr, sizeof(hdr) - sizeof(hdr.headerCrc32c));
        std::memset(hdrSector, 0, hdrSectorSz);
        std::memcpy(hdrSector, &hdr, sizeof(hdr));
        ok = WriteAlignedAt(hFile, 0, hdrSector, hdrSectorSz);
        if (ok && doZeroCommit) ok = (FlushFileBuffers(hFile) != FALSE);
    }

    // Truncate pre-allocated tail to exact aligned end
    if (ok) {
        LARGE_INTEGER eofPos{};
        eofPos.QuadPart = static_cast<LONGLONG>(hdr.chunkTableOffset + tblAligned);
        SetFilePointerEx(hFile, eofPos, nullptr, FILE_BEGIN);
        SetEndOfFile(hFile);
    }

    // Check cooperative cancellation one last time BEFORE touching target memory via MEM_DECOMMIT!
    if (ok && isCancelled()) {
        CloseHandle(hFile);
        VirtualFree(hdrSector, 0, MEM_RELEASE);
        SecureZeroMemory(dek, sizeof(dek));
        DeleteFileW(snapPath.c_str());
        res.cancelled = true;
        res.errorMessage = L"Cancelled.";
        return res;
    }

    // Safely MEM_DECOMMIT non-stack private heaps AFTER durable NVMe commit, then persist decommittedBytes!
    if (ok && doZeroCommit && !decommitList.empty()) {
        std::unordered_map<DWORD, HANDLE> vmProcs;
        for (const auto& d : decommitList) {
            HANDLE& hp = vmProcs[d.pid];
            if (!hp) hp = OpenProcess(PROCESS_VM_OPERATION, FALSE, d.pid);
            if (hp && VirtualFreeEx(hp, d.base, d.size, MEM_DECOMMIT)) {
                totalDecommitted += d.size;
            }
        }
        for (auto& [_, hp] : vmProcs) if (hp) CloseHandle(hp);
        if (totalDecommitted > 0) {
            hdr.decommittedBytes = totalDecommitted;
            hdr.headerCrc32c = 0;
            hdr.headerCrc32c = ComputeCrc32c(&hdr, sizeof(hdr) - sizeof(hdr.headerCrc32c));
            std::memset(hdrSector, 0, hdrSectorSz);
            std::memcpy(hdrSector, &hdr, sizeof(hdr));
            WriteAlignedAt(hFile, 0, hdrSector, hdrSectorSz);
        }
    }

    LARGE_INTEGER finalSz{};
    GetFileSizeEx(hFile, &finalSz);
    CloseHandle(hFile);
    VirtualFree(hdrSector, 0, MEM_RELEASE);
    SecureZeroMemory(dek, sizeof(dek));

    if (!ok) {
        DeleteFileW(snapPath.c_str());
        res.errorMessage = L"Failed committing .qrsnap2 header.";
        return res;
    }

    // Trim working sets asynchronously in fast manifest mode, synchronously in Zero-Commit
    if (fastManifestOnly) {
        std::vector<DWORD> pidsCopy = tree.pids;
        DWORD rootCopy = tree.rootPid;
        std::thread([pidsCopy = std::move(pidsCopy), rootCopy]() {
            if (ProcessTree::IsProcessSuspendedInKernel(rootCopy)) {
                ProcessTree::TrimWorkingSets(pidsCopy);
            }
        }).detach();
    } else {
        ProcessTree::TrimWorkingSets(tree.pids);
    }

    res.success = true;
    res.slotId = slotId;
    res.filePath = snapPath;
    res.rawRamBytes = totalRawRam;
    res.zeroSkippedBytes = totalZeroSkipped;
    res.decommittedBytes = totalDecommitted;
    res.rawVramBytes = tree.localVramBytes;
    res.compressedDiskBytes = static_cast<uint64_t>(finalSz.QuadPart);
    res.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return res;
}

RestoreResult SnapshotEngine::Restore(
    const std::wstring& slotIdOrPath,
    bool verifyOnly,
    bool forceMemoryRollback)
{
    auto t0 = std::chrono::steady_clock::now();
    RestoreResult res{};

    std::wstring path = (slotIdOrPath.find(L'\\') != std::wstring::npos || slotIdOrPath.find(L'/') != std::wstring::npos)
        ? slotIdOrPath
        : (m_storeDir + L"\\" + slotIdOrPath + L".qrsnap2");

    HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ | (verifyOnly ? 0 : GENERIC_WRITE),
                               FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        res.errorMessage = L"Snapshot file not found.";
        return res;
    }

    const uint32_t hdrSectorSz = static_cast<uint32_t>(AlignUp4096(sizeof(SnapHeaderV2)));
    uint8_t* hdrSector = static_cast<uint8_t*>(VirtualAlloc(nullptr, hdrSectorSz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!ReadAlignedAt(hFile, 0, hdrSector, hdrSectorSz)) {
        VirtualFree(hdrSector, 0, MEM_RELEASE);
        CloseHandle(hFile);
        res.errorMessage = L"Failed reading snapshot header.";
        return res;
    }

    SnapHeaderV2 hdr{};
    std::memcpy(&hdr, hdrSector, sizeof(hdr));
    VirtualFree(hdrSector, 0, MEM_RELEASE);

    if (hdr.magic != kSnapMagicCommit || hdr.version != kSnapVersion) {
        CloseHandle(hFile);
        res.errorMessage = L"Invalid or incomplete .qrsnap2 container.";
        return res;
    }
    uint64_t expectedHdrCrc = hdr.headerCrc32c;
    hdr.headerCrc32c = 0;
    if (ComputeCrc32c(&hdr, sizeof(hdr) - sizeof(hdr.headerCrc32c)) != expectedHdrCrc) {
        CloseHandle(hFile);
        res.errorMessage = L"Header CRC32C mismatch (corrupted snapshot).";
        return res;
    }
    hdr.headerCrc32c = expectedHdrCrc;

    const bool encrypted = (hdr.flags & kFlagEncrypted) != 0;
    const bool zeroCommit = (hdr.flags & kFlagZeroCommit) != 0;
    uint8_t dek[32]{};
    if (encrypted && !UnsealKeyDpapi(hdr.wrappedAesKey, hdr.wrappedKeySize, dek)) {
        CloseHandle(hFile);
        res.errorMessage = L"Failed unsealing AES-256-GCM key via DPAPI.";
        return res;
    }

    const bool sameBoot = (hdr.osBootTime100ns == QueryOsBootTime100ns());
    const bool liveAlive = sameBoot && ProcessTree::IsProcessAlive(hdr.rootPid, hdr.processCreateTime100ns);
    if (!verifyOnly && !liveAlive) {
        SecureZeroMemory(dek, sizeof(dek));
        CloseHandle(hFile);
        res.errorMessage = L"OS restarted or game exited — cannot resume live WDDM session.";
        return res;
    }

    std::vector<SnapChunkEntryV2> chunks(hdr.chunkCount);
    if (hdr.chunkCount > 0) {
        uint32_t tblAligned = static_cast<uint32_t>(AlignUp4096(chunks.size() * sizeof(SnapChunkEntryV2)));
        uint8_t* tblBuf = static_cast<uint8_t*>(VirtualAlloc(nullptr, tblAligned, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        bool okTbl = ReadAlignedAt(hFile, hdr.chunkTableOffset, tblBuf, tblAligned);
        if (okTbl) std::memcpy(chunks.data(), tblBuf, chunks.size() * sizeof(SnapChunkEntryV2));
        VirtualFree(tblBuf, 0, MEM_RELEASE);
        if (!okTbl || ComputeCrc32c(chunks.data(), chunks.size() * sizeof(SnapChunkEntryV2)) != hdr.chunkTableCrc32c) {
            SecureZeroMemory(dek, sizeof(dek));
            CloseHandle(hFile);
            res.errorMessage = L"Chunk table CRC32C mismatch.";
            return res;
        }
    }

    std::unordered_map<uint32_t, std::vector<WIN32_MEMORY_RANGE_ENTRY>> bgPrefetch;
    std::atomic<uint64_t> restoredBytes{ 0 };

    if (!verifyOnly && !forceMemoryRollback && !zeroCommit && liveAlive) {
        // Ultra-fast manifest path (< 15 ms): unpack PrefetchManifest for background prefetch
        for (const auto& c : chunks) {
            if (c.kind == ChunkKind::PrefetchManifest && c.alignedDiskSize > 0) {
                uint8_t* buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, c.alignedDiskSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
                if (ReadAlignedAt(hFile, c.diskOffset, buf, c.alignedDiskSize) && ComputeCrc32c(buf, c.compressedSize) == c.crc32c) {
                    std::vector<uint8_t> raw(c.uncompressedSize);
                    const uint8_t* src = buf;
                    bool ok = true;
                    if (c.codec == ChunkCodec::Lz4) {
                        ok = (LZ4_decompress_safe(reinterpret_cast<const char*>(buf), reinterpret_cast<char*>(raw.data()),
                                                  static_cast<int>(c.compressedSize), static_cast<int>(c.uncompressedSize)) == static_cast<int>(c.uncompressedSize));
                        src = raw.data();
                    }
                    if (ok) {
                        size_t cnt = c.uncompressedSize / sizeof(PrefetchRangeV2);
                        const auto* recs = reinterpret_cast<const PrefetchRangeV2*>(src);
                        for (size_t i = 0; i < cnt; ++i) {
                            bgPrefetch[recs[i].pid].push_back({ reinterpret_cast<PVOID>(static_cast<uintptr_t>(recs[i].virtualAddress)), recs[i].byteSize });
                        }
                    }
                }
                VirtualFree(buf, 0, MEM_RELEASE);
            }
        }
        restoredBytes.store(hdr.rawRamBytes);
    } else {
        // Multi-threaded Zero-Commit / Rollback / Verify path:
        // Re-commit ZeroFill chunks in O(1), then stream + parallel-decompress disk chunks!
        std::unordered_map<uint32_t, HANDLE> procMap;
        std::mutex procMtx;
        auto getProc = [&](uint32_t pid) -> HANDLE {
            std::lock_guard<std::mutex> lk(procMtx);
            HANDLE& h = procMap[pid];
            if (!h) h = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION, FALSE, pid);
            return h;
        };

        std::vector<size_t> diskIdx;
        diskIdx.reserve(chunks.size());
        std::atomic<bool> failed{ false };
        std::wstring firstErr;
        for (size_t i = 0; i < chunks.size(); ++i) {
            const auto& c = chunks[i];
            if (c.codec == ChunkCodec::ZeroFill) {
                restoredBytes.fetch_add(c.uncompressedSize, std::memory_order_relaxed);
                if (!verifyOnly && (zeroCommit || forceMemoryRollback) && liveAlive) {
                    if (HANDLE h = getProc(c.targetPid)) {
                        void* dst = reinterpret_cast<void*>(c.targetVirtualAddress);
                        bool doAlloc = true;
                        if (zeroCommit && !forceMemoryRollback) {
                            MEMORY_BASIC_INFORMATION mbi{};
                            if (VirtualQueryEx(h, dst, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_COMMIT) {
                                doAlloc = false;
                            }
                        }
                        if (doAlloc) {
                            if (!VirtualAllocEx(h, dst, c.uncompressedSize, MEM_COMMIT, c.pageProtection)) {
                                firstErr = L"VirtualAllocEx(MEM_COMMIT) failed on ZeroFill chunk.";
                                failed.store(true);
                                break;
                            }
                        }
                    }
                }
            } else if (c.alignedDiskSize > 0) {
                diskIdx.push_back(i);
            }
        }

        // Producer reads aligned disk chunks sequentially; N worker threads verify/decrypt/decompress/WriteProcessMemory in parallel
        struct ReadJob {
            size_t   chunkIndex;
            uint8_t* buf;
        };
        const size_t numWorkers = (std::clamp)(static_cast<size_t>(std::thread::hardware_concurrency()), size_t{2}, size_t{12});
        std::mutex qMtx, errMtx;
        std::condition_variable qCv, qSpaceCv;
        std::deque<ReadJob> q;
        bool readDone = false;

        std::vector<std::thread> workers;
        workers.reserve(numWorkers);
        for (size_t w = 0; w < numWorkers; ++w) {
            workers.emplace_back([&]() {
                AesGcmCtx localAes;
                if (encrypted) localAes.Init(dek);
                std::vector<uint8_t> plainBuf;
                std::vector<uint8_t> decompBuf;

                while (true) {
                    ReadJob job{};
                    {
                        std::unique_lock<std::mutex> lk(qMtx);
                        qCv.wait(lk, [&]() { return !q.empty() || readDone; });
                        if (q.empty()) break;
                        job = q.front();
                        q.pop_front();
                    }
                    qSpaceCv.notify_one();

                    if (!failed.load(std::memory_order_relaxed)) {
                        const auto& c = chunks[job.chunkIndex];
                        if (ComputeCrc32c(job.buf, c.compressedSize) != c.crc32c) {
                            std::lock_guard<std::mutex> lk(errMtx);
                            if (firstErr.empty()) firstErr = L"Chunk CRC32C verification failed (tamper/corruption).";
                            failed.store(true);
                        } else {
                            const uint8_t* compSrc = job.buf;
                            bool decOk = true;
                            if ((c.flags & kChunkEncrypted) != 0) {
                                plainBuf.resize(c.compressedSize);
                                decOk = localAes.Decrypt(job.buf, c.compressedSize, c.aesGcmNonce, c.aesGcmTag, plainBuf.data());
                                compSrc = plainBuf.data();
                            }
                            if (!decOk) {
                                std::lock_guard<std::mutex> lk(errMtx);
                                if (firstErr.empty()) firstErr = L"AES-256-GCM tag verification failed.";
                                failed.store(true);
                            } else {
                                const uint8_t* finalData = compSrc;
                                bool unpOk = true;
                                if (c.codec == ChunkCodec::Lz4) {
                                    decompBuf.resize(c.uncompressedSize);
                                    int l = LZ4_decompress_safe(reinterpret_cast<const char*>(compSrc),
                                                                reinterpret_cast<char*>(decompBuf.data()),
                                                                static_cast<int>(c.compressedSize),
                                                                static_cast<int>(c.uncompressedSize));
                                    unpOk = (l == static_cast<int>(c.uncompressedSize));
                                    finalData = decompBuf.data();
                                }
                                if (!unpOk) {
                                    std::lock_guard<std::mutex> lk(errMtx);
                                    if (firstErr.empty()) firstErr = L"LZ4 decompression failed.";
                                    failed.store(true);
                                } else {
                                    restoredBytes.fetch_add(c.uncompressedSize, std::memory_order_relaxed);
                                    if (!verifyOnly && (zeroCommit || forceMemoryRollback) &&
                                        c.kind == ChunkKind::PrivateRam && liveAlive) {
                                        if (HANDLE h = getProc(c.targetPid)) {
                                            void* dst = reinterpret_cast<void*>(c.targetVirtualAddress);
                                            bool skipLive = false;
                                            if (zeroCommit && !forceMemoryRollback) {
                                                MEMORY_BASIC_INFORMATION mbi{};
                                                if (VirtualQueryEx(h, dst, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_COMMIT) {
                                                    skipLive = true;
                                                } else if (!VirtualAllocEx(h, dst, c.uncompressedSize, MEM_COMMIT, PAGE_READWRITE)) {
                                                    std::lock_guard<std::mutex> lk(errMtx);
                                                    if (firstErr.empty()) firstErr = L"VirtualAllocEx(MEM_COMMIT) failed during restore.";
                                                    failed.store(true);
                                                    skipLive = true;
                                                }
                                            }
                                            if (!skipLive) {
                                                DWORD oldProt = 0;
                                                bool chg = (!zeroCommit) &&
                                                           ((c.pageProtection & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)) == 0) &&
                                                           VirtualProtectEx(h, dst, c.uncompressedSize, PAGE_READWRITE, &oldProt);
                                                SIZE_T wr = 0;
                                                if (!WriteProcessMemory(h, dst, finalData, c.uncompressedSize, &wr) || wr != c.uncompressedSize) {
                                                    std::lock_guard<std::mutex> lk(errMtx);
                                                    if (firstErr.empty()) firstErr = L"WriteProcessMemory failed during restore.";
                                                    failed.store(true);
                                                } else if (zeroCommit && c.pageProtection != PAGE_READWRITE) {
                                                    DWORD d = 0;
                                                    VirtualProtectEx(h, dst, c.uncompressedSize, c.pageProtection, &d);
                                                } else if (chg) {
                                                    DWORD d = 0;
                                                    VirtualProtectEx(h, dst, c.uncompressedSize, oldProt, &d);
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    VirtualFree(job.buf, 0, MEM_RELEASE);
                }
            });
        }

        for (size_t idx : diskIdx) {
            if (failed.load(std::memory_order_relaxed)) break;
            const auto& c = chunks[idx];
            uint8_t* buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, c.alignedDiskSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (!buf || !ReadAlignedAt(hFile, c.diskOffset, buf, c.alignedDiskSize)) {
                if (buf) VirtualFree(buf, 0, MEM_RELEASE);
                std::lock_guard<std::mutex> lk(errMtx);
                if (firstErr.empty()) firstErr = L"Unbuffered NVMe read failed.";
                failed.store(true);
                break;
            }
            {
                std::unique_lock<std::mutex> lk(qMtx);
                qSpaceCv.wait(lk, [&]() { return q.size() < numWorkers * 2; });
                q.push_back({ idx, buf });
            }
            qCv.notify_one();
        }
        {
            std::lock_guard<std::mutex> lk(qMtx);
            readDone = true;
        }
        qCv.notify_all();
        for (auto& t : workers) t.join();
        for (auto& [_, hp] : procMap) if (hp) CloseHandle(hp);

        if (failed.load()) {
            SecureZeroMemory(dek, sizeof(dek));
            CloseHandle(hFile);
            res.errorMessage = firstErr;
            return res;
        }
    }

    SecureZeroMemory(dek, sizeof(dek));
    CloseHandle(hFile);

    if (!verifyOnly && liveAlive) {
        SavedWindowSessionState ws = BuildWindowState(hdr);
        VramEvictor::Instance().BoostAndRestoreOnResume(ws.suspendedPids, hdr.gpuAdapterLuid);
        ProcessTree::ResumeTree(ws.suspendedPids);
        res.windowState = std::move(ws);

        if (!bgPrefetch.empty()) {
            std::thread([ranges = std::move(bgPrefetch)]() mutable {
                for (auto& [pid, list] : ranges) {
                    HANDLE h = OpenProcess(PROCESS_VM_OPERATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                    if (h) {
                        for (size_t off = 0; off < list.size(); off += 32) {
                            PrefetchVirtualMemory(h, (std::min)(size_t{32}, list.size() - off), list.data() + off, 0);
                        }
                        CloseHandle(h);
                    }
                }
            }).detach();
        }
    }

    res.success = true;
    res.restoredRootPid = hdr.rootPid;
    res.restoredBytes = restoredBytes.load();
    res.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return res;
}

std::vector<SnapshotSlotSummary> SnapshotEngine::ListSlots() {
    std::vector<SnapshotSlotSummary> out;
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((m_storeDir + L"\\*.qrsnap2").c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return out;

    const uint64_t curBoot = QueryOsBootTime100ns();
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring fp = m_storeDir + L"\\" + fd.cFileName;
        HANDLE h = CreateFileW(fp.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        SnapHeaderV2 hdr{};
        DWORD got = 0;
        if (ReadFile(h, &hdr, sizeof(hdr), &got, nullptr) && got == sizeof(hdr) && hdr.magic == kSnapMagicCommit) {
            SnapshotSlotSummary s{};
            s.slotId = hdr.slotId;
            s.exeName = hdr.exeName;
            s.fullExePath = hdr.fullExePath;
            s.displayTitle = hdr.displayTitle[0] ? hdr.displayTitle : hdr.exeName;
            s.snapshotFilePath = fp;
            s.originalRootPid = hdr.rootPid;
            s.processCount = hdr.processCount;
            s.createdUnixSec = hdr.createdUnixSec;
            s.lastUsedUnixSec = hdr.lastUsedUnixSec;
            s.rawRamBytes = hdr.rawRamBytes;
            s.zeroSkippedBytes = hdr.zeroSkippedBytes;
            s.decommittedBytes = hdr.decommittedBytes;
            s.rawVramBytes = hdr.rawVramBytes;
            LARGE_INTEGER fsz{};
            GetFileSizeEx(h, &fsz);
            s.compressedDiskBytes = static_cast<uint64_t>(fsz.QuadPart);
            s.pinned = (hdr.flags & kFlagPinned) != 0;
            s.encrypted = (hdr.flags & kFlagEncrypted) != 0;
            s.zeroCommit = (hdr.flags & kFlagZeroCommit) != 0;
            bool sameBoot = (hdr.osBootTime100ns == curBoot);
            s.liveProcessPresent = sameBoot && ProcessTree::IsProcessAlive(hdr.rootPid, hdr.processCreateTime100ns);
            if (!sameBoot || !s.liveProcessPresent) s.state = EntryState::ColdBootReset;
            else if (!VramEvictor::Instance().ValidateDriverVersion(hdr.gpuAdapterLuid, hdr.gpuDriverVersion)) s.state = EntryState::InvalidatedDriver;
            else s.state = EntryState::HibernatedLive;
            out.push_back(std::move(s));
        }
        CloseHandle(h);
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);

    std::sort(out.begin(), out.end(), [](const SnapshotSlotSummary& a, const SnapshotSlotSummary& b) {
        return a.lastUsedUnixSec > b.lastUsedUnixSec;
    });
    return out;
}

std::vector<RecoveredSlot> SnapshotEngine::RecoverLiveSessions() {
    std::vector<RecoveredSlot> out;
    const uint64_t curBoot = QueryOsBootTime100ns();
    for (const auto& s : ListSlots()) {
        if (s.state != EntryState::HibernatedLive) continue;
        HANDLE h = CreateFileW(s.snapshotFilePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        SnapHeaderV2 hdr{};
        DWORD got = 0;
        if (ReadFile(h, &hdr, sizeof(hdr), &got, nullptr) && got == sizeof(hdr) && hdr.osBootTime100ns == curBoot) {
            RecoveredSlot rec{};
            rec.slotId = hdr.slotId;
            rec.exeName = hdr.exeName;
            rec.fullExePath = hdr.fullExePath;
            rec.displayTitle = hdr.displayTitle[0] ? hdr.displayTitle : hdr.exeName;
            rec.createTime100ns = hdr.processCreateTime100ns;
            rec.rawRamBytes = hdr.rawRamBytes;
            rec.decommittedBytes = hdr.decommittedBytes;
            rec.rawVramBytes = hdr.rawVramBytes;
            rec.zeroCommit = (hdr.flags & kFlagZeroCommit) != 0;
            rec.pinned = (hdr.flags & kFlagPinned) != 0;
            rec.gpuAdapterLuid = hdr.gpuAdapterLuid;
            rec.windowState = BuildWindowState(hdr);
            out.push_back(std::move(rec));
        }
        CloseHandle(h);
    }
    return out;
}

bool SnapshotEngine::SetSlotPinned(const std::wstring& slotId, bool pinned) {
    std::wstring fp = m_storeDir + L"\\" + slotId + L".qrsnap2";
    HANDLE h = CreateFileW(fp.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    SnapHeaderV2 hdr{};
    DWORD got = 0;
    bool ok = ReadFile(h, &hdr, sizeof(hdr), &got, nullptr) && got == sizeof(hdr) && hdr.magic == kSnapMagicCommit;
    if (ok) {
        if (pinned) hdr.flags |= kFlagPinned;
        else hdr.flags &= ~kFlagPinned;
        hdr.headerCrc32c = 0;
        hdr.headerCrc32c = ComputeCrc32c(&hdr, sizeof(hdr) - sizeof(hdr.headerCrc32c));
        LARGE_INTEGER z{};
        SetFilePointerEx(h, z, nullptr, FILE_BEGIN);
        DWORD wr = 0;
        ok = WriteFile(h, &hdr, sizeof(hdr), &wr, nullptr) && wr == sizeof(hdr);
    }
    CloseHandle(h);
    return ok;
}

bool SnapshotEngine::DeleteSlot(const std::wstring& slotId) {
    std::wstring fp = m_storeDir + L"\\" + slotId + L".qrsnap2";
    return DeleteFileW(fp.c_str()) != FALSE;
}

uint64_t SnapshotEngine::GetTotalStoreBytesUsed() {
    uint64_t sum = 0;
    for (const auto& s : ListSlots()) sum += s.compressedDiskBytes;
    return sum;
}

uint64_t SnapshotEngine::EnforceLruBudget(uint64_t incomingBytesNeeded) {
    auto slots = ListSlots();
    uint64_t used = 0;
    for (const auto& s : slots) used += s.compressedDiskBytes;
    if (used + incomingBytesNeeded <= m_maxBudgetBytes) return 0;

    std::sort(slots.begin(), slots.end(), [](const SnapshotSlotSummary& a, const SnapshotSlotSummary& b) {
        return a.lastUsedUnixSec < b.lastUsedUnixSec;
    });
    uint64_t freed = 0;
    for (const auto& s : slots) {
        if (s.pinned) continue;
        if (used + incomingBytesNeeded <= m_maxBudgetBytes) break;
        if (DeleteSlot(s.slotId)) {
            used -= s.compressedDiskBytes;
            freed += s.compressedDiskBytes;
        }
    }
    return freed;
}

} // namespace qrw
