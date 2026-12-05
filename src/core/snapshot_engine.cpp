// snapshot_engine.cpp — Unbuffered FILE_FLAG_NO_BUFFERING NVMe Engine + 64 KiB AVX2 Zero-Skip +
// Parallel Zstd/LZ4 + CAS Delta/Dedupe Packs + Hardware CRC32C / Optional AES-256-GCM + Zero-Commit MEM_DECOMMIT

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
#include <zstd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace qrw {

namespace {

constexpr uint32_t kFlagPinned      = 0x00000001u;
constexpr uint32_t kFlagEncrypted   = 0x00000002u;
constexpr uint32_t kFlagZeroCommit  = 0x00000004u;
constexpr uint32_t kFlagCasStoreKey = 0x00000008u;

constexpr uint16_t kChunkEncrypted  = 0x0001u;
constexpr uint16_t kChunkCasPackRef = 0x0002u;

constexpr uint32_t kCasIndexMagic   = 0x49575251u; // 'QRWI'
constexpr uint32_t kCasIndexVersion = 1u;
constexpr uint32_t kDeltaBaseMagic  = 0x42575251u; // 'QRWB'
constexpr size_t   kPackStageBytes  = 1024 * 1024; // 1 MiB aligned staging buffer

std::mutex g_casMtx;

inline size_t AlignUp4096(size_t n) {
    return (n + 4095ULL) & ~4095ULL;
}

inline uint64_t AlignDown4096U64(uint64_t n) {
    return n & ~4095ULL;
}

inline uint64_t AlignUp4096U64(uint64_t n) {
    return (n + 4095ULL) & ~4095ULL;
}

uint64_t NowUnixSec() {
    return static_cast<uint64_t>(std::time(nullptr));
}

uint64_t Fnv1a64Wide(const std::wstring& s) {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t ch : s) {
        wchar_t lc = static_cast<wchar_t>(towlower(ch));
        h ^= static_cast<uint64_t>(lc & 0xFF);
        h *= 1099511628211ULL;
        h ^= static_cast<uint64_t>((lc >> 8) & 0xFF);
        h *= 1099511628211ULL;
    }
    return h;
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

class Sha256Ctx {
public:
    bool Init() {
        static BCRYPT_ALG_HANDLE s_alg = []() {
            BCRYPT_ALG_HANDLE h = nullptr;
            if (BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_HASH_REUSABLE_FLAG) < 0) {
                h = nullptr;
            }
            return h;
        }();
        static DWORD s_objLen = []() -> DWORD {
            if (!s_alg) return 0;
            DWORD len = 0, res = 0;
            return (BCryptGetProperty(s_alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&len), sizeof(len), &res, 0) >= 0) ? len : 0;
        }();
        if (!s_alg || s_objLen == 0) return false;
        m_obj.resize(s_objLen);
        return BCryptCreateHash(s_alg, &m_hash, m_obj.data(), s_objLen, nullptr, 0, BCRYPT_HASH_REUSABLE_FLAG) >= 0;
    }

    ~Sha256Ctx() {
        if (m_hash) BCryptDestroyHash(m_hash);
    }

    bool Hash128(const uint8_t* data, uint32_t len, uint64_t& outLo, uint64_t& outHi) {
        if (!m_hash) return false;
        uint8_t digest[32]{};
        if (BCryptHashData(m_hash, const_cast<PUCHAR>(data), len, 0) < 0) return false;
        if (BCryptFinishHash(m_hash, digest, sizeof(digest), 0) < 0) return false;
        std::memcpy(&outLo, digest, 8);
        std::memcpy(&outHi, digest + 8, 8);
        return true;
    }

private:
    BCRYPT_HASH_HANDLE   m_hash = nullptr;
    std::vector<uint8_t> m_obj;
};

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

bool LoadOrCreateCasKey(const std::wstring& storeDir, uint8_t outKey32[32]) {
    std::wstring path = storeDir + L"\\cas_key.qrwkey";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        uint8_t wrapped[512]{};
        DWORD got = 0;
        bool rdOk = ReadFile(h, wrapped, sizeof(wrapped), &got, nullptr) && got > 0;
        CloseHandle(h);
        if (rdOk && UnsealKeyDpapi(wrapped, got, outKey32)) return true;
    }

    if (BCryptGenRandom(nullptr, outKey32, 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return false;
    uint8_t wrapped[512]{};
    uint32_t wLen = 0;
    if (!SealKeyDpapi(outKey32, wrapped, wLen)) return false;
    HANDLE hw = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hw == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    bool ok = WriteFile(hw, wrapped, wLen, &wr, nullptr) && wr == wLen;
    CloseHandle(hw);
    return ok;
}

bool LoadCasKey(const std::wstring& storeDir, uint8_t outKey32[32]) {
    std::wstring path = storeDir + L"\\cas_key.qrwkey";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    uint8_t wrapped[512]{};
    DWORD got = 0;
    bool rdOk = ReadFile(h, wrapped, sizeof(wrapped), &got, nullptr) && got > 0;
    CloseHandle(h);
    return rdOk && UnsealKeyDpapi(wrapped, got, outKey32);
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

bool IsRegenerableHeapRegion(HANDLE hProc, const MEMORY_BASIC_INFORMATION& mbi) {
    if (mbi.RegionSize < (256ULL * 1024ULL)) return false;
    uint8_t head[64]{};
    SIZE_T got = 0;
    if (!ReadProcessMemory(hProc, mbi.BaseAddress, head, sizeof(head), &got) || got < 16) return false;
    return SnapshotEngine::IsRegenerableRegionHeader(head, got);
}

struct CasKey {
    uint64_t hashLo = 0;
    uint64_t hashHi = 0;
    uint8_t  enc    = 0;
    bool operator==(const CasKey& o) const {
        return hashLo == o.hashLo && hashHi == o.hashHi && enc == o.enc;
    }
};

struct CasKeyHash {
    size_t operator()(const CasKey& k) const {
        return static_cast<size_t>(k.hashLo ^ (k.hashHi * 0x9e3779b97f4a7c15ULL) ^ k.enc);
    }
};

struct CasEntry {
    uint64_t   ownerExeHash     = 0;
    uint32_t   packId           = 0;
    uint32_t   uncompressedSize = 0;
    uint32_t   compressedSize   = 0;
    uint64_t   diskOffset       = 0;
    uint64_t   crc32c           = 0;
    ChunkCodec codec            = ChunkCodec::Raw;
    uint8_t    flags            = 0;
    uint8_t    aesGcmNonce[12]{};
    uint8_t    aesGcmTag[16]{};
};

#pragma pack(push, 1)
struct CasIndexHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t nextPackId;
    uint32_t entryCount;
};

struct CasIndexDiskEntry {
    uint64_t   hashLo;
    uint64_t   hashHi;
    uint64_t   ownerExeHash;
    uint32_t   packId;
    uint32_t   uncompressedSize;
    uint32_t   compressedSize;
    uint64_t   diskOffset;
    uint64_t   crc32c;
    ChunkCodec codec;
    uint8_t    flags;
    uint8_t    pad[6];
    uint8_t    aesGcmNonce[12];
    uint8_t    aesGcmTag[16];
};

struct DeltaBaseHeader {
    uint32_t magic;
    uint32_t version;
    uint64_t exeHash;
    uint32_t packIdCount;
};
#pragma pack(pop)

std::wstring PacksDir(const std::wstring& storeDir) {
    return storeDir + L"\\packs";
}

std::wstring PackPath(const std::wstring& storeDir, uint32_t packId) {
    return PacksDir(storeDir) + L"\\pack_" + std::to_wstring(packId) + L".qrwpk";
}

std::wstring CasIndexPath(const std::wstring& storeDir) {
    return storeDir + L"\\cas_index.qrwidx";
}

bool PackFileExists(const std::wstring& storeDir, uint32_t packId) {
    DWORD attr = GetFileAttributesW(PackPath(storeDir, packId).c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

void LoadCasIndexLocked(
    const std::wstring& storeDir,
    std::unordered_map<CasKey, CasEntry, CasKeyHash>& outMap,
    uint32_t& outNextPackId)
{
    outMap.clear();
    outNextPackId = 1;
    HANDLE h = CreateFileW(CasIndexPath(storeDir).c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    CasIndexHeader ih{};
    DWORD got = 0;
    if (!ReadFile(h, &ih, sizeof(ih), &got, nullptr) || got != sizeof(ih) ||
        ih.magic != kCasIndexMagic || ih.version != kCasIndexVersion) {
        CloseHandle(h);
        return;
    }
    outNextPackId = (std::max)(1u, ih.nextPackId);

    std::unordered_map<uint32_t, bool> packExistsCache;
    std::vector<CasIndexDiskEntry> recs(ih.entryCount);
    if (ih.entryCount > 0) {
        DWORD need = static_cast<DWORD>(recs.size() * sizeof(CasIndexDiskEntry));
        if (!ReadFile(h, recs.data(), need, &got, nullptr) || got != need) {
            CloseHandle(h);
            return;
        }
        for (const auto& d : recs) {
            if (d.packId == 0) continue;
            auto itEx = packExistsCache.find(d.packId);
            bool ex = false;
            if (itEx == packExistsCache.end()) {
                ex = PackFileExists(storeDir, d.packId);
                packExistsCache[d.packId] = ex;
            } else {
                ex = itEx->second;
            }
            if (!ex) continue;

            CasKey k{ d.hashLo, d.hashHi, static_cast<uint8_t>((d.flags & kChunkEncrypted) ? 1 : 0) };
            CasEntry e{};
            e.ownerExeHash = d.ownerExeHash;
            e.packId = d.packId;
            e.uncompressedSize = d.uncompressedSize;
            e.compressedSize = d.compressedSize;
            e.diskOffset = d.diskOffset;
            e.crc32c = d.crc32c;
            e.codec = d.codec;
            e.flags = d.flags;
            std::memcpy(e.aesGcmNonce, d.aesGcmNonce, 12);
            std::memcpy(e.aesGcmTag, d.aesGcmTag, 16);
            outMap.emplace(k, e);
        }
    }
    CloseHandle(h);
}

bool SaveCasIndexLocked(
    const std::wstring& storeDir,
    const std::unordered_map<CasKey, CasEntry, CasKeyHash>& map,
    uint32_t nextPackId)
{
    HANDLE h = CreateFileW(CasIndexPath(storeDir).c_str(), GENERIC_WRITE, 0,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    CasIndexHeader ih{};
    ih.magic = kCasIndexMagic;
    ih.version = kCasIndexVersion;
    ih.nextPackId = nextPackId;
    ih.entryCount = static_cast<uint32_t>(map.size());

    DWORD wr = 0;
    bool ok = WriteFile(h, &ih, sizeof(ih), &wr, nullptr) && wr == sizeof(ih);
    if (ok && !map.empty()) {
        std::vector<CasIndexDiskEntry> recs;
        recs.reserve(map.size());
        for (const auto& [k, e] : map) {
            CasIndexDiskEntry d{};
            d.hashLo = k.hashLo;
            d.hashHi = k.hashHi;
            d.ownerExeHash = e.ownerExeHash;
            d.packId = e.packId;
            d.uncompressedSize = e.uncompressedSize;
            d.compressedSize = e.compressedSize;
            d.diskOffset = e.diskOffset;
            d.crc32c = e.crc32c;
            d.codec = e.codec;
            d.flags = e.flags;
            std::memcpy(d.aesGcmNonce, e.aesGcmNonce, 12);
            std::memcpy(d.aesGcmTag, e.aesGcmTag, 16);
            recs.push_back(d);
        }
        DWORD need = static_cast<DWORD>(recs.size() * sizeof(CasIndexDiskEntry));
        ok = WriteFile(h, recs.data(), need, &wr, nullptr) && wr == need;
    }
    CloseHandle(h);
    return ok;
}

bool ReadSlotChunkTable(
    HANDLE hFile,
    const SnapHeaderV2& hdr,
    std::vector<SnapChunkEntryV3>& outChunks)
{
    outChunks.clear();
    if (hdr.chunkCount == 0) return true;
    if (hdr.version == kSnapVersionV2) {
        std::vector<SnapChunkEntryV2> v2(hdr.chunkCount);
        uint32_t tblAligned = static_cast<uint32_t>(AlignUp4096(v2.size() * sizeof(SnapChunkEntryV2)));
        uint8_t* tblBuf = static_cast<uint8_t*>(VirtualAlloc(nullptr, tblAligned, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!tblBuf) return false;
        bool ok = ReadAlignedAt(hFile, hdr.chunkTableOffset, tblBuf, tblAligned);
        if (ok) std::memcpy(v2.data(), tblBuf, v2.size() * sizeof(SnapChunkEntryV2));
        VirtualFree(tblBuf, 0, MEM_RELEASE);
        if (!ok || SnapshotEngine::ComputeCrc32c(v2.data(), v2.size() * sizeof(SnapChunkEntryV2)) != hdr.chunkTableCrc32c) {
            return false;
        }
        outChunks.reserve(v2.size());
        for (const auto& c2 : v2) {
            SnapChunkEntryV3 c3{};
            c3.kind = c2.kind;
            c3.codec = c2.codec;
            c3.flags = c2.flags;
            c3.targetPid = c2.targetPid;
            c3.targetVirtualAddress = c2.targetVirtualAddress;
            c3.uncompressedSize = c2.uncompressedSize;
            c3.compressedSize = c2.compressedSize;
            c3.alignedDiskSize = c2.alignedDiskSize;
            c3.pageProtection = c2.pageProtection;
            c3.packId = 0;
            c3.diskOffset = c2.diskOffset;
            c3.crc32c = c2.crc32c;
            std::memcpy(c3.aesGcmNonce, c2.aesGcmNonce, 12);
            std::memcpy(c3.aesGcmTag, c2.aesGcmTag, 16);
            outChunks.push_back(c3);
        }
        return true;
    }

    if (hdr.version == kSnapVersion) {
        outChunks.resize(hdr.chunkCount);
        uint32_t tblAligned = static_cast<uint32_t>(AlignUp4096(outChunks.size() * sizeof(SnapChunkEntryV3)));
        uint8_t* tblBuf = static_cast<uint8_t*>(VirtualAlloc(nullptr, tblAligned, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!tblBuf) return false;
        bool ok = ReadAlignedAt(hFile, hdr.chunkTableOffset, tblBuf, tblAligned);
        if (ok) std::memcpy(outChunks.data(), tblBuf, outChunks.size() * sizeof(SnapChunkEntryV3));
        VirtualFree(tblBuf, 0, MEM_RELEASE);
        if (!ok || SnapshotEngine::ComputeCrc32c(outChunks.data(), outChunks.size() * sizeof(SnapChunkEntryV3)) != hdr.chunkTableCrc32c) {
            outChunks.clear();
            return false;
        }
        return true;
    }

    return false;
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

bool SnapshotEngine::IsRegenerableRegionHeader(const uint8_t* data, size_t len) {
    if (!data || len < 16) return false;
    uint32_t m0 = 0, m1 = 0, m2 = 0;
    std::memcpy(&m0, data, 4);
    std::memcpy(&m1, data + 4, 4);
    std::memcpy(&m2, data + 8, 4);

    // DirectX shader bytecode ('DXBC'), DDS textures ('DDS '), RIFF audio/media, OggS, fLaC, ZIP/PAK
    if (std::memcmp(data, "DXBC", 4) == 0 ||
        std::memcmp(data, "DDS ", 4) == 0 ||
        std::memcmp(data, "RIFF", 4) == 0 ||
        std::memcmp(data, "OggS", 4) == 0 ||
        std::memcmp(data, "fLaC", 4) == 0 ||
        std::memcmp(data, "NVSC", 4) == 0 ||
        std::memcmp(data, "AMDS", 4) == 0 ||
        std::memcmp(data, "PK\x03\x04", 4) == 0) {
        return true;
    }
    // SPIR-V binary magic (little or big endian)
    if (m0 == 0x07230203u || m0 == 0x03022307u) return true;
    // Khronos KTX / KTX2 textures
    if (len >= 12 && (std::memcmp(data, "\xABKTX 11\xBB", 8) == 0 || std::memcmp(data, "\xABKTX 20\xBB", 8) == 0)) {
        return true;
    }
    // Vulkan VkPipelineCache header (headerSize == 32, headerVersion == 1, known GPU vendorID)
    if (m0 == 32u && m1 == 1u && (m2 == 0x10DEu || m2 == 0x1002u || m2 == 0x8086u)) {
        return true;
    }
    return false;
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
    const bool doZeroCommit = opts.zeroCommit && diag.canReadVm && diag.canWriteVm;
    const bool doEncrypt    = opts.encryptAesGcm;
    const bool fastManifestOnly = !doZeroCommit && (opts.fastManifestOnly || ((tree.privateRamBytes > (128ULL * 1024 * 1024)) && (opts.maxPrivateCap == 0)));
    const bool useCasDedupe = doZeroCommit && opts.enableChunkDedupe;

    // Collect thread stack AllocationBases so MEM_DECOMMIT NEVER touches any thread stack!
    std::unordered_map<DWORD, std::unordered_set<uintptr_t>> stackBasesByPid;
    struct RegionCandidate {
        DWORD    pid;
        void*    base;
        size_t   size;
        uint32_t prot;
        bool     canDecommit;
    };
    std::vector<RegionCandidate> candidates;
    uint64_t candidateDecommitBytes = 0;

    if (!fastManifestOnly) {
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

        for (DWORD pid : tree.pids) {
            if (isCancelled()) break;
            HANDLE hProc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
            if (!hProc) continue;
            const auto& protectedStacks = stackBasesByPid[pid];
            uint8_t* addr = nullptr;
            MEMORY_BASIC_INFORMATION mbi{};
            while (VirtualQueryEx(hProc, addr, &mbi, sizeof(mbi)) == sizeof(mbi)) {
                uint8_t* next = static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
                bool privCommit = (mbi.State == MEM_COMMIT) && (mbi.Type == MEM_PRIVATE);
                bool readable = (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_READONLY)) != 0;
                bool forbidden = (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS | PAGE_WRITECOMBINE | PAGE_NOCACHE)) != 0 ||
                                 (mbi.AllocationProtect & (PAGE_WRITECOMBINE | PAGE_NOCACHE)) != 0;
                bool captureRegion = doZeroCommit
                    ? IsSafeZeroCommitRegion(hProc, mbi, protectedStacks)
                    : (privCommit && readable && !forbidden);

                if (captureRegion) {
                    if (opts.skipRegenerablePools && IsRegenerableHeapRegion(hProc, mbi)) {
                        res.skippedRegenerableBytes += mbi.RegionSize;
                    } else {
                        bool canDecommit = doZeroCommit && mbi.RegionSize >= kSubBlockBytes &&
                                           (mbi.Protect == PAGE_READWRITE || mbi.Protect == PAGE_READONLY) &&
                                           !protectedStacks.count(reinterpret_cast<uintptr_t>(mbi.AllocationBase));
                        candidates.push_back({ pid, mbi.BaseAddress, mbi.RegionSize, mbi.Protect, canDecommit });
                        if (canDecommit) candidateDecommitBytes += mbi.RegionSize;
                    }
                }
                if (next <= addr) break;
                addr = next;
            }
            CloseHandle(hProc);
        }

        if (isCancelled()) {
            res.cancelled = true;
            res.errorMessage = L"Cancelled.";
            return res;
        }

        // Pre-flight minimum payoff check: 0 bytes written to SSD when commit payoff is too small!
        if (doZeroCommit && opts.minDecommitBytes > 0 && candidateDecommitBytes < opts.minDecommitBytes) {
            res.skippedForLowPayoff = true;
            res.actualDiskBytesWritten = 0;
            res.errorMessage = L"Skipped: freed commit below minimum payoff threshold.";
            res.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            return res;
        }
    }

    EnforceLruBudget((tree.privateRamBytes / 4) + (16ULL * 1024 * 1024));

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
                (doZeroCommit ? kFlagZeroCommit : 0u) |
                (useCasDedupe ? kFlagCasStoreKey : 0u);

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
        if (useCasDedupe) {
            std::lock_guard<std::mutex> lk(g_casMtx);
            if (!LoadOrCreateCasKey(m_storeDir, dek)) {
                res.errorMessage = L"Failed loading/creating CAS AES-256-GCM key.";
                return res;
            }
        } else {
            if (BCryptGenRandom(nullptr, dek, 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0 ||
                !SealKeyDpapi(dek, hdr.wrappedAesKey, hdr.wrappedKeySize)) {
                res.errorMessage = L"Failed generating/sealing AES-256-GCM key.";
                return res;
            }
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
    uint64_t actualBytesFlushed = hdrSectorSz;
    std::vector<SnapChunkEntryV3> chunks;
    uint64_t totalRawRam = 0;
    uint64_t totalZeroSkipped = 0;
    uint64_t totalDecommitted = 0;
    uint64_t totalDeltaReused = 0;
    uint64_t totalDeduped = 0;
    std::atomic<bool> writeOk{ true };
    std::atomic<bool> budgetExceeded{ false };
    std::atomic<bool> ratioExceeded{ false };

    struct DecommitTarget { DWORD pid; void* base; size_t size; };
    std::vector<DecommitTarget> decommitList;

    uint32_t newPackId = 0;
    std::wstring newPackPath;
    std::vector<std::pair<CasKey, CasEntry>> newCasEntries;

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

            SnapChunkEntryV3 e{};
            e.kind = ChunkKind::PrefetchManifest;
            e.codec = (src == comp.data()) ? ChunkCodec::Lz4 : ChunkCodec::Raw;
            e.targetPid = tree.rootPid;
            e.uncompressedSize = rawLen;
            e.compressedSize = compLen;
            e.alignedDiskSize = alignedLen;
            e.diskOffset = diskOffset;
            e.crc32c = ComputeCrc32c(buf, compLen);
            if (!WriteAlignedAt(hFile, diskOffset, buf, alignedLen)) writeOk.store(false);
            else actualBytesFlushed += alignedLen;
            VirtualFree(buf, 0, MEM_RELEASE);
            diskOffset += alignedLen;
            hdr.compressedPayloadBytes += compLen;
            chunks.push_back(e);
        }
        if (totalRawRam == 0) totalRawRam = (std::max)(tree.workingSetBytes, uint64_t{4096});
    } else {
        // HIGH-SPEED ZERO-COMMIT / FULL-RAM CAPTURE:
        // Persistent worker pool + 64 KiB AVX2 zero-skip + SHA-256 CAS dedupe/delta + Zstd level 2 + unbuffered writer!
        const uint64_t curExeHash = Fnv1a64Wide(tree.exeName);
        std::unordered_map<CasKey, CasEntry, CasKeyHash> baseCasIndex;
        if (useCasDedupe) {
            CreateDirectoryW(PacksDir(m_storeDir).c_str(), nullptr);
            std::lock_guard<std::mutex> lk(g_casMtx);
            LoadCasIndexLocked(m_storeDir, baseCasIndex, newPackId);
            if (newPackId == 0) newPackId = 1;
            newPackPath = PackPath(m_storeDir, newPackId);
        }

        if (!useCasDedupe && tree.privateRamBytes > (64ULL * 1024 * 1024)) {
            FILE_ALLOCATION_INFO fai{};
            fai.AllocationSize.QuadPart = static_cast<LONGLONG>(AlignUp4096(tree.privateRamBytes / 3));
            SetFileInformationByHandle(hFile, FileAllocationInfo, &fai, sizeof(fai));
        }

        struct RawJob {
            DWORD                pid;
            uint64_t             va;
            uint32_t             prot;
            std::vector<uint8_t> data;
        };
        struct EncResult {
            bool             ok = false;
            bool             isDeltaHit = false;
            bool             isCrossDedupeHit = false;
            SnapChunkEntryV3 entry{};
            uint8_t*         buf = nullptr;
        };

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

        auto stopRequested = [&]() -> bool {
            return isCancelled() || budgetExceeded.load(std::memory_order_relaxed) || ratioExceeded.load(std::memory_order_relaxed);
        };

        std::thread writer([&]() {
            if (opts.backgroundMode) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

            HANDLE hPack = INVALID_HANDLE_VALUE;
            uint8_t* packStage = nullptr;
            size_t packStageUsed = 0;
            uint64_t packFileOff = 0;
            uint64_t newBytesWritten = 0;
            uint64_t rawNonZeroSeen = 0;
            std::unordered_map<CasKey, CasEntry, CasKeyHash> intraSlotIndex;

            if (useCasDedupe) {
                packStage = static_cast<uint8_t*>(VirtualAlloc(nullptr, kPackStageBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            }

            auto flushPackStage = [&](bool finalFlush) -> bool {
                if (!useCasDedupe || packStageUsed == 0) return true;
                if (hPack == INVALID_HANDLE_VALUE) {
                    hPack = CreateFileW(newPackPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                    if (hPack == INVALID_HANDLE_VALUE) return false;
                }
                size_t toWrite = finalFlush ? AlignUp4096(packStageUsed) : (packStageUsed & ~4095ULL);
                if (toWrite == 0) return true;
                if (finalFlush && toWrite > packStageUsed) {
                    std::memset(packStage + packStageUsed, 0, toWrite - packStageUsed);
                }
                if (!WriteAlignedAt(hPack, packFileOff, packStage, static_cast<uint32_t>(toWrite))) {
                    return false;
                }
                packFileOff += toWrite;
                actualBytesFlushed += toWrite;
                size_t rem = (finalFlush || toWrite >= packStageUsed) ? 0 : (packStageUsed - toWrite);
                if (rem > 0) std::memmove(packStage, packStage + toWrite, rem);
                packStageUsed = rem;
                return true;
            };

            while (true) {
                EncResult r{};
                {
                    std::unique_lock<std::mutex> lk(wMtx);
                    wCv.wait(lk, [&]() { return !outQ.empty() || liveWorkers.load() == 0; });
                    if (outQ.empty()) break;
                    r = std::move(outQ.front());
                    outQ.pop_front();
                }
                if (stopRequested()) {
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

                if (useCasDedupe) {
                    if (r.buf == nullptr) {
                        // Base CAS hit from worker
                        if (r.isDeltaHit) totalDeltaReused += r.entry.uncompressedSize;
                        else if (r.isCrossDedupeHit) totalDeduped += r.entry.uncompressedSize;
                        chunks.push_back(r.entry);
                        continue;
                    }

                    // Check intra-slot dedupe in case another worker hashed the same block
                    CasKey ck{ r.entry.contentHashLo, r.entry.contentHashHi, static_cast<uint8_t>(doEncrypt ? 1 : 0) };
                    auto intraIt = intraSlotIndex.find(ck);
                    if (intraIt != intraSlotIndex.end()) {
                        VirtualFree(r.buf, 0, MEM_RELEASE);
                        r.entry.packId = intraIt->second.packId;
                        r.entry.diskOffset = intraIt->second.diskOffset;
                        r.entry.compressedSize = intraIt->second.compressedSize;
                        r.entry.alignedDiskSize = 0;
                        r.entry.codec = intraIt->second.codec;
                        r.entry.flags = intraIt->second.flags;
                        r.entry.crc32c = intraIt->second.crc32c;
                        std::memcpy(r.entry.aesGcmNonce, intraIt->second.aesGcmNonce, 12);
                        std::memcpy(r.entry.aesGcmTag, intraIt->second.aesGcmTag, 16);
                        totalDeduped += r.entry.uncompressedSize;
                        chunks.push_back(r.entry);
                        continue;
                    }

                    rawNonZeroSeen += r.entry.uncompressedSize;
                    if (opts.maxSnapshotWriteBytes > 0 &&
                        (newBytesWritten + r.entry.compressedSize + hdrSectorSz) > opts.maxSnapshotWriteBytes) {
                        budgetExceeded.store(true);
                        VirtualFree(r.buf, 0, MEM_RELEASE);
                        continue;
                    }
                    if (opts.maxWriteRatioPercent > 0 && opts.maxWriteRatioPercent < 100 &&
                        rawNonZeroSeen >= (256ULL * 1024 * 1024) &&
                        ((newBytesWritten + r.entry.compressedSize) * 100ULL) > (rawNonZeroSeen * (opts.maxWriteRatioPercent + 10ULL))) {
                        ratioExceeded.store(true);
                        VirtualFree(r.buf, 0, MEM_RELEASE);
                        continue;
                    }

                    if (packStageUsed + r.entry.compressedSize > kPackStageBytes) {
                        if (!flushPackStage(false)) {
                            writeOk.store(false);
                            VirtualFree(r.buf, 0, MEM_RELEASE);
                            continue;
                        }
                    }

                    uint64_t chunkPackOff = packFileOff + packStageUsed;
                    std::memcpy(packStage + packStageUsed, r.buf, r.entry.compressedSize);
                    packStageUsed += r.entry.compressedSize;
                    VirtualFree(r.buf, 0, MEM_RELEASE);

                    r.entry.packId = newPackId;
                    r.entry.diskOffset = chunkPackOff;
                    r.entry.alignedDiskSize = 0;
                    r.entry.flags |= kChunkCasPackRef;
                    newBytesWritten += r.entry.compressedSize;
                    hdr.compressedPayloadBytes += r.entry.compressedSize;
                    chunks.push_back(r.entry);

                    CasEntry ce{};
                    ce.ownerExeHash = curExeHash;
                    ce.packId = newPackId;
                    ce.uncompressedSize = r.entry.uncompressedSize;
                    ce.compressedSize = r.entry.compressedSize;
                    ce.diskOffset = chunkPackOff;
                    ce.crc32c = r.entry.crc32c;
                    ce.codec = r.entry.codec;
                    ce.flags = r.entry.flags;
                    std::memcpy(ce.aesGcmNonce, r.entry.aesGcmNonce, 12);
                    std::memcpy(ce.aesGcmTag, r.entry.aesGcmTag, 16);
                    intraSlotIndex.emplace(ck, ce);
                    newCasEntries.emplace_back(ck, ce);
                } else {
                    rawNonZeroSeen += r.entry.uncompressedSize;
                    if (opts.maxSnapshotWriteBytes > 0 &&
                        (newBytesWritten + r.entry.alignedDiskSize + hdrSectorSz) > opts.maxSnapshotWriteBytes) {
                        budgetExceeded.store(true);
                        if (r.buf) VirtualFree(r.buf, 0, MEM_RELEASE);
                        continue;
                    }
                    if (opts.maxWriteRatioPercent > 0 && opts.maxWriteRatioPercent < 100 &&
                        rawNonZeroSeen >= (256ULL * 1024 * 1024) &&
                        ((newBytesWritten + r.entry.alignedDiskSize) * 100ULL) > (rawNonZeroSeen * (opts.maxWriteRatioPercent + 10ULL))) {
                        ratioExceeded.store(true);
                        if (r.buf) VirtualFree(r.buf, 0, MEM_RELEASE);
                        continue;
                    }
                    if (writeOk.load() && r.buf) {
                        r.entry.diskOffset = diskOffset;
                        if (!WriteAlignedAt(hFile, diskOffset, r.buf, r.entry.alignedDiskSize)) {
                            writeOk.store(false);
                        } else {
                            diskOffset += r.entry.alignedDiskSize;
                            actualBytesFlushed += r.entry.alignedDiskSize;
                            newBytesWritten += r.entry.alignedDiskSize;
                            hdr.compressedPayloadBytes += r.entry.compressedSize;
                            chunks.push_back(r.entry);
                        }
                    }
                    if (r.buf) VirtualFree(r.buf, 0, MEM_RELEASE);
                }
            }

            if (useCasDedupe) {
                if (writeOk.load() && !stopRequested()) {
                    if (!flushPackStage(true)) writeOk.store(false);
                    if (hPack != INVALID_HANDLE_VALUE && !FlushFileBuffers(hPack)) writeOk.store(false);
                }
                if (hPack != INVALID_HANDLE_VALUE) CloseHandle(hPack);
                if (packStage) VirtualFree(packStage, 0, MEM_RELEASE);
            }
        });

        std::vector<std::thread> workers;
        workers.reserve(numWorkers);
        for (size_t w = 0; w < numWorkers; ++w) {
            workers.emplace_back([&]() {
                if (opts.backgroundMode) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                AesGcmCtx localAes;
                bool aesReady = !doEncrypt || localAes.Init(dek);
                Sha256Ctx sha;
                bool shaReady = !useCasDedupe || sha.Init();
                ZSTD_CCtx* zc = ZSTD_createCCtx();
                std::vector<uint8_t> compBuf;
                compBuf.reserve(ZSTD_compressBound(kMaxChunkRaw));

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
                    if (stopRequested()) continue;

                    const uint8_t* basePtr = job.data.data();
                    const size_t totalLen = job.data.size();
                    size_t pos = 0;
                    while (pos < totalLen) {
                        if (stopRequested()) break;
                        size_t blk = (std::min)(static_cast<size_t>(kSubBlockBytes), totalLen - pos);
                        if (IsAllZeroAvx2(basePtr + pos, blk)) {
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

                        if (useCasDedupe) {
                            // 64 KiB CAS chunking: hash -> delta/dedupe lookup -> Zstd level 2 on miss
                            const uint8_t* rawPtr = basePtr + pos;
                            const uint32_t rawLen = static_cast<uint32_t>(blk);
                            uint64_t hLo = 0, hHi = 0;
                            bool hasHash = shaReady && sha.Hash128(rawPtr, rawLen, hLo, hHi);

                            if (hasHash) {
                                CasKey ck{ hLo, hHi, static_cast<uint8_t>(doEncrypt ? 1 : 0) };
                                auto it = baseCasIndex.find(ck);
                                if (it != baseCasIndex.end() && it->second.uncompressedSize == rawLen) {
                                    EncResult hr{};
                                    hr.ok = true;
                                    hr.isDeltaHit = (it->second.ownerExeHash == curExeHash);
                                    hr.isCrossDedupeHit = !hr.isDeltaHit;
                                    hr.entry.kind = ChunkKind::PrivateRam;
                                    hr.entry.codec = it->second.codec;
                                    hr.entry.flags = it->second.flags;
                                    hr.entry.targetPid = job.pid;
                                    hr.entry.targetVirtualAddress = job.va + pos;
                                    hr.entry.uncompressedSize = rawLen;
                                    hr.entry.compressedSize = it->second.compressedSize;
                                    hr.entry.alignedDiskSize = 0;
                                    hr.entry.pageProtection = job.prot;
                                    hr.entry.packId = it->second.packId;
                                    hr.entry.diskOffset = it->second.diskOffset;
                                    hr.entry.crc32c = it->second.crc32c;
                                    hr.entry.contentHashLo = hLo;
                                    hr.entry.contentHashHi = hHi;
                                    std::memcpy(hr.entry.aesGcmNonce, it->second.aesGcmNonce, 12);
                                    std::memcpy(hr.entry.aesGcmTag, it->second.aesGcmTag, 16);
                                    hr.buf = nullptr;
                                    {
                                        std::lock_guard<std::mutex> lk(wMtx);
                                        outQ.push_back(std::move(hr));
                                    }
                                    wCv.notify_one();
                                    pos += blk;
                                    continue;
                                }
                            }

                            EncResult er{};
                            if (aesReady && zc) {
                                ChunkCodec codec = ChunkCodec::Raw;
                                uint32_t compLen = rawLen;
                                size_t bound = ZSTD_compressBound(rawLen);
                                compBuf.resize(bound);
                                size_t zres = ZSTD_compressCCtx(zc, compBuf.data(), bound, rawPtr, rawLen, 2);
                                if (!ZSTD_isError(zres) && zres < rawLen) {
                                    codec = ChunkCodec::Zstd;
                                    compLen = static_cast<uint32_t>(zres);
                                }
                                const uint8_t* src = (codec == ChunkCodec::Zstd) ? compBuf.data() : rawPtr;
                                uint8_t* buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, compLen, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
                                if (buf) {
                                    bool encOk = true;
                                    if (doEncrypt) {
                                        encOk = localAes.Encrypt(src, compLen, buf, er.entry.aesGcmNonce, er.entry.aesGcmTag);
                                        er.entry.flags = kChunkEncrypted | kChunkCasPackRef;
                                    } else {
                                        std::memcpy(buf, src, compLen);
                                        er.entry.flags = kChunkCasPackRef;
                                    }
                                    if (encOk) {
                                        er.entry.kind = ChunkKind::PrivateRam;
                                        er.entry.codec = codec;
                                        er.entry.targetPid = job.pid;
                                        er.entry.targetVirtualAddress = job.va + pos;
                                        er.entry.uncompressedSize = rawLen;
                                        er.entry.compressedSize = compLen;
                                        er.entry.pageProtection = job.prot;
                                        er.entry.crc32c = ComputeCrc32c(buf, compLen);
                                        er.entry.contentHashLo = hLo;
                                        er.entry.contentHashHi = hHi;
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
                            pos += blk;
                        } else {
                            // Non-CAS inline Zstd mode: coalesce consecutive non-zero 64 KiB sub-blocks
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
                            if (aesReady && zc) {
                                ChunkCodec codec = ChunkCodec::Raw;
                                uint32_t compLen = rawLen;
                                size_t bound = ZSTD_compressBound(rawLen);
                                compBuf.resize(bound);
                                size_t zres = ZSTD_compressCCtx(zc, compBuf.data(), bound, rawPtr, rawLen, 2);
                                if (!ZSTD_isError(zres) && zres < rawLen) {
                                    codec = ChunkCodec::Zstd;
                                    compLen = static_cast<uint32_t>(zres);
                                }
                                const uint8_t* src = (codec == ChunkCodec::Zstd) ? compBuf.data() : rawPtr;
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
                }
                if (zc) ZSTD_freeCCtx(zc);
                if (liveWorkers.fetch_sub(1) == 1) wCv.notify_one();
            });
        }

        const uint64_t estBytes = (std::max)(tree.privateRamBytes, uint64_t{1});
        DWORD openPid = 0;
        HANDLE hProc = nullptr;
        for (const auto& rc : candidates) {
            if (!writeOk.load() || stopRequested()) break;
            if (opts.maxPrivateCap > 0 && totalRawRam >= opts.maxPrivateCap) break;
            if (rc.pid != openPid) {
                if (hProc) CloseHandle(hProc);
                hProc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, rc.pid);
                openPid = rc.pid;
            }
            if (!hProc) continue;

            size_t off = 0;
            size_t regCaptured = 0;
            while (writeOk.load() && !stopRequested() && off < rc.size) {
                if (opts.maxPrivateCap > 0 && totalRawRam >= opts.maxPrivateCap) break;
                size_t toRead = (std::min)(static_cast<size_t>(kMaxChunkRaw), rc.size - off);
                if (opts.maxPrivateCap > 0) toRead = (std::min)(toRead, static_cast<size_t>(opts.maxPrivateCap - totalRawRam));

                uint8_t* va = static_cast<uint8_t*>(rc.base) + off;
                std::vector<uint8_t> buf(toRead);
                SIZE_T got = 0;
                if (ReadProcessMemory(hProc, va, buf.data(), toRead, &got) && got > 0) {
                    buf.resize(got);
                    totalRawRam += got;
                    regCaptured += got;
                    bool pushed = false;
                    {
                        std::unique_lock<std::mutex> lk(qMtx);
                        qSpaceCv.wait(lk, [&]() { return inQ.size() < numWorkers * 2 || stopRequested(); });
                        if (!stopRequested()) {
                            inQ.push_back({ rc.pid, reinterpret_cast<uint64_t>(va), rc.prot, std::move(buf) });
                            pushed = true;
                        }
                    }
                    if (pushed) qCv.notify_one();
                }
                off += toRead;
            }

            if (rc.canDecommit && !stopRequested() && regCaptured == rc.size) {
                decommitList.push_back({ rc.pid, rc.base, rc.size });
            }

            if (onProgress && !stopRequested()) {
                uint32_t pct = static_cast<uint32_t>((std::min)(uint64_t{95}, (totalRawRam * 95ULL) / estBytes));
                onProgress(pct, L"Offloading '" + tree.displayTitle + L"' (" + std::to_wstring(pct) + L"%)...");
            }
        }
        if (hProc) CloseHandle(hProc);

        {
            std::lock_guard<std::mutex> lk(qMtx);
            if (stopRequested()) inQ.clear();
            stopIn = true;
        }
        qCv.notify_all();
        for (auto& t : workers) t.join();
        writer.join();

        for (const auto& c : chunks) {
            if (c.codec == ChunkCodec::ZeroFill) totalZeroSkipped += c.uncompressedSize;
        }
    }

    auto cleanupAborted = [&]() {
        VirtualFree(hdrSector, 0, MEM_RELEASE);
        CloseHandle(hFile);
        DeleteFileW(snapPath.c_str());
        if (!newPackPath.empty()) DeleteFileW(newPackPath.c_str());
        SecureZeroMemory(dek, sizeof(dek));
        res.actualDiskBytesWritten = actualBytesFlushed;
        res.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    };

    if (isCancelled()) {
        cleanupAborted();
        res.cancelled = true;
        res.errorMessage = L"Cancelled.";
        return res;
    }

    if (budgetExceeded.load()) {
        cleanupAborted();
        res.skippedByBudget = true;
        res.errorMessage = L"Skipped: snapshot exceeded per-snapshot write budget.";
        return res;
    }

    uint64_t effectiveDecommitBytes = 0;
    for (const auto& d : decommitList) effectiveDecommitBytes += d.size;
    uint32_t tblAligned = static_cast<uint32_t>(AlignUp4096((std::max)(size_t{1}, chunks.size() * sizeof(SnapChunkEntryV3))));
    uint64_t projectedNewWriteBytes = actualBytesFlushed + tblAligned;

    if (doZeroCommit && ratioExceeded.load()) {
        cleanupAborted();
        res.skippedForLowPayoff = true;
        res.errorMessage = L"Skipped: poor compression ratio.";
        return res;
    }
    if (doZeroCommit && opts.minDecommitBytes > 0 && effectiveDecommitBytes < opts.minDecommitBytes) {
        cleanupAborted();
        res.skippedForLowPayoff = true;
        res.errorMessage = L"Skipped: freed commit below minimum payoff threshold.";
        return res;
    }
    if (doZeroCommit && opts.maxWriteRatioPercent > 0 && opts.maxWriteRatioPercent < 100 &&
        effectiveDecommitBytes > 0 &&
        (projectedNewWriteBytes * 100ULL) > (effectiveDecommitBytes * static_cast<uint64_t>(opts.maxWriteRatioPercent))) {
        cleanupAborted();
        res.skippedForLowPayoff = true;
        res.errorMessage = L"Skipped: write-to-commit ratio exceeded payoff threshold.";
        return res;
    }

    if (!writeOk.load() || totalRawRam == 0) {
        cleanupAborted();
        res.errorMessage = L"Snapshot capture failed.";
        return res;
    }

    // Write V3 chunk table & atomically commit header ('QRWT' -> 'QRW2')
    hdr.rawRamBytes = totalRawRam;
    hdr.zeroSkippedBytes = totalZeroSkipped;
    hdr.chunkCount = static_cast<uint32_t>(chunks.size());
    hdr.chunkTableOffset = diskOffset;
    hdr.chunkTableCrc32c = chunks.empty() ? 0 : ComputeCrc32c(chunks.data(), chunks.size() * sizeof(SnapChunkEntryV3));

    uint8_t* tblBuf = static_cast<uint8_t*>(VirtualAlloc(nullptr, tblAligned, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    std::memset(tblBuf, 0, tblAligned);
    if (!chunks.empty()) std::memcpy(tblBuf, chunks.data(), chunks.size() * sizeof(SnapChunkEntryV3));

    bool ok = WriteAlignedAt(hFile, hdr.chunkTableOffset, tblBuf, tblAligned);
    if (ok) actualBytesFlushed += tblAligned;
    VirtualFree(tblBuf, 0, MEM_RELEASE);

    if (ok) {
        hdr.magic = kSnapMagicCommit;
        hdr.headerCrc32c = 0;
        hdr.headerCrc32c = ComputeCrc32c(&hdr, sizeof(hdr) - sizeof(hdr.headerCrc32c));
        std::memset(hdrSector, 0, hdrSectorSz);
        std::memcpy(hdrSector, &hdr, sizeof(hdr));
        ok = WriteAlignedAt(hFile, 0, hdrSector, hdrSectorSz);
        if (ok) actualBytesFlushed += hdrSectorSz;
        if (ok && doZeroCommit) ok = (FlushFileBuffers(hFile) != FALSE);
    }

    if (ok) {
        LARGE_INTEGER eofPos{};
        eofPos.QuadPart = static_cast<LONGLONG>(hdr.chunkTableOffset + tblAligned);
        SetFilePointerEx(hFile, eofPos, nullptr, FILE_BEGIN);
        SetEndOfFile(hFile);
    }

    if (ok && isCancelled()) {
        cleanupAborted();
        res.cancelled = true;
        res.errorMessage = L"Cancelled.";
        return res;
    }

    if (ok && useCasDedupe && !newCasEntries.empty()) {
        std::lock_guard<std::mutex> lk(g_casMtx);
        std::unordered_map<CasKey, CasEntry, CasKeyHash> idxMap;
        uint32_t nextId = 1;
        LoadCasIndexLocked(m_storeDir, idxMap, nextId);
        for (const auto& kv : newCasEntries) idxMap[kv.first] = kv.second;
        nextId = (std::max)(nextId, newPackId + 1);
        SaveCasIndexLocked(m_storeDir, idxMap, nextId);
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
            if (WriteAlignedAt(hFile, 0, hdrSector, hdrSectorSz)) {
                actualBytesFlushed += hdrSectorSz;
            }
        }
    }

    LARGE_INTEGER finalSz{};
    GetFileSizeEx(hFile, &finalSz);
    CloseHandle(hFile);
    VirtualFree(hdrSector, 0, MEM_RELEASE);
    SecureZeroMemory(dek, sizeof(dek));

    if (!ok) {
        DeleteFileW(snapPath.c_str());
        if (!newPackPath.empty()) DeleteFileW(newPackPath.c_str());
        res.actualDiskBytesWritten = actualBytesFlushed;
        res.errorMessage = L"Failed committing .qrsnap2 header.";
        return res;
    }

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
    res.compressedDiskBytes = static_cast<uint64_t>(finalSz.QuadPart) + (useCasDedupe ? hdr.compressedPayloadBytes : 0ULL);
    res.actualDiskBytesWritten = actualBytesFlushed;
    res.deltaReusedBytes = totalDeltaReused;
    res.dedupedBytes = totalDeduped;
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

    std::wstring storeDirForSlot = m_storeDir;
    size_t slashPos = path.find_last_of(L"\\/");
    if (slashPos != std::wstring::npos) {
        storeDirForSlot = path.substr(0, slashPos);
    }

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

    if (hdr.magic != kSnapMagicCommit || (hdr.version != kSnapVersion && hdr.version != kSnapVersionV2)) {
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
    const bool casStoreKey = (hdr.flags & kFlagCasStoreKey) != 0;
    uint8_t dek[32]{};
    if (encrypted) {
        bool keyOk = casStoreKey
            ? LoadCasKey(storeDirForSlot, dek)
            : UnsealKeyDpapi(hdr.wrappedAesKey, hdr.wrappedKeySize, dek);
        if (!keyOk) {
            CloseHandle(hFile);
            res.errorMessage = L"Failed unsealing AES-256-GCM key via DPAPI.";
            return res;
        }
    }

    const bool sameBoot = (hdr.osBootTime100ns == QueryOsBootTime100ns());
    const bool liveAlive = sameBoot && ProcessTree::IsProcessAlive(hdr.rootPid, hdr.processCreateTime100ns);
    if (!verifyOnly && !liveAlive) {
        SecureZeroMemory(dek, sizeof(dek));
        CloseHandle(hFile);
        res.errorMessage = L"OS restarted or game exited — cannot resume live WDDM session.";
        return res;
    }

    std::vector<SnapChunkEntryV3> chunks;
    if (!ReadSlotChunkTable(hFile, hdr, chunks)) {
        SecureZeroMemory(dek, sizeof(dek));
        CloseHandle(hFile);
        res.errorMessage = L"Chunk table CRC32C mismatch.";
        return res;
    }

    std::unordered_map<uint32_t, std::vector<WIN32_MEMORY_RANGE_ENTRY>> bgPrefetch;
    std::atomic<uint64_t> restoredBytes{ 0 };

    if (!verifyOnly && !forceMemoryRollback && !zeroCommit && liveAlive) {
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
            } else if (c.compressedSize > 0) {
                diskIdx.push_back(i);
            }
        }

        // Group disk chunks by packId and sort by diskOffset for coalesced sequential unbuffered reads
        std::sort(diskIdx.begin(), diskIdx.end(), [&](size_t a, size_t b) {
            if (chunks[a].packId != chunks[b].packId) return chunks[a].packId < chunks[b].packId;
            return chunks[a].diskOffset < chunks[b].diskOffset;
        });

        struct ReadJob {
            size_t               chunkIndex;
            std::vector<uint8_t> data;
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
                ZSTD_DCtx* zd = ZSTD_createDCtx();
                std::vector<uint8_t> plainBuf;
                std::vector<uint8_t> decompBuf;

                while (true) {
                    ReadJob job{};
                    {
                        std::unique_lock<std::mutex> lk(qMtx);
                        qCv.wait(lk, [&]() { return !q.empty() || readDone; });
                        if (q.empty()) break;
                        job = std::move(q.front());
                        q.pop_front();
                    }
                    qSpaceCv.notify_one();

                    if (!failed.load(std::memory_order_relaxed)) {
                        const auto& c = chunks[job.chunkIndex];
                        if (ComputeCrc32c(job.data.data(), c.compressedSize) != c.crc32c) {
                            std::lock_guard<std::mutex> lk(errMtx);
                            if (firstErr.empty()) firstErr = L"Chunk CRC32C verification failed (tamper/corruption).";
                            failed.store(true);
                        } else {
                            const uint8_t* compSrc = job.data.data();
                            bool decOk = true;
                            if ((c.flags & kChunkEncrypted) != 0) {
                                plainBuf.resize(c.compressedSize);
                                decOk = localAes.Decrypt(job.data.data(), c.compressedSize, c.aesGcmNonce, c.aesGcmTag, plainBuf.data());
                                compSrc = plainBuf.data();
                            }
                            if (!decOk) {
                                std::lock_guard<std::mutex> lk(errMtx);
                                if (firstErr.empty()) firstErr = L"AES-256-GCM tag verification failed.";
                                failed.store(true);
                            } else {
                                const uint8_t* finalData = compSrc;
                                bool unpOk = true;
                                if (c.codec == ChunkCodec::Zstd) {
                                    decompBuf.resize(c.uncompressedSize);
                                    size_t zr = zd ? ZSTD_decompressDCtx(zd, decompBuf.data(), c.uncompressedSize, compSrc, c.compressedSize) : ZSTD_CONTENTSIZE_ERROR;
                                    unpOk = !ZSTD_isError(zr) && zr == c.uncompressedSize;
                                    finalData = decompBuf.data();
                                } else if (c.codec == ChunkCodec::Lz4) {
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
                                    if (firstErr.empty()) firstErr = L"Chunk decompression failed.";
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
                }
                if (zd) ZSTD_freeDCtx(zd);
            });
        }

        uint32_t openPackId = UINT32_MAX;
        HANDLE hPack = INVALID_HANDLE_VALUE;
        for (size_t pos = 0; pos < diskIdx.size() && !failed.load(std::memory_order_relaxed); ) {
            const uint32_t pid = chunks[diskIdx[pos]].packId;
            if (pid == 0) {
                const auto& c = chunks[diskIdx[pos]];
                uint8_t* buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, c.alignedDiskSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
                if (!buf || !ReadAlignedAt(hFile, c.diskOffset, buf, c.alignedDiskSize)) {
                    if (buf) VirtualFree(buf, 0, MEM_RELEASE);
                    std::lock_guard<std::mutex> lk(errMtx);
                    if (firstErr.empty()) firstErr = L"Unbuffered NVMe read failed.";
                    failed.store(true);
                    break;
                }
                std::vector<uint8_t> slice(buf, buf + c.compressedSize);
                VirtualFree(buf, 0, MEM_RELEASE);
                {
                    std::unique_lock<std::mutex> lk(qMtx);
                    qSpaceCv.wait(lk, [&]() { return q.size() < numWorkers * 3; });
                    q.push_back({ diskIdx[pos], std::move(slice) });
                }
                qCv.notify_one();
                ++pos;
                continue;
            }

            if (pid != openPackId) {
                if (hPack != INVALID_HANDLE_VALUE) CloseHandle(hPack);
                hPack = CreateFileW(PackPath(storeDirForSlot, pid).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                openPackId = pid;
                if (hPack == INVALID_HANDLE_VALUE) {
                    std::lock_guard<std::mutex> lk(errMtx);
                    if (firstErr.empty()) firstErr = L"Missing CAS pack file for restore.";
                    failed.store(true);
                    break;
                }
            }

            // Coalesce contiguous/nearby chunks from the same pack into <= 4 MiB aligned read
            uint64_t readStart = AlignDown4096U64(chunks[diskIdx[pos]].diskOffset);
            uint64_t readEnd = AlignUp4096U64(chunks[diskIdx[pos]].diskOffset + chunks[diskIdx[pos]].compressedSize);
            size_t endPos = pos + 1;
            while (endPos < diskIdx.size() && chunks[diskIdx[endPos]].packId == pid) {
                const auto& nc = chunks[diskIdx[endPos]];
                uint64_t candEnd = AlignUp4096U64(nc.diskOffset + nc.compressedSize);
                if (candEnd - readStart > (4ULL * 1024 * 1024)) break;
                if (nc.diskOffset > readEnd + (256ULL * 1024)) break;
                readEnd = (std::max)(readEnd, candEnd);
                ++endPos;
            }

            uint32_t spanLen = static_cast<uint32_t>(readEnd - readStart);
            uint8_t* spanBuf = static_cast<uint8_t*>(VirtualAlloc(nullptr, spanLen, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (!spanBuf || !ReadAlignedAt(hPack, readStart, spanBuf, spanLen)) {
                if (spanBuf) VirtualFree(spanBuf, 0, MEM_RELEASE);
                std::lock_guard<std::mutex> lk(errMtx);
                if (firstErr.empty()) firstErr = L"Unbuffered CAS pack read failed.";
                failed.store(true);
                break;
            }

            for (size_t k = pos; k < endPos; ++k) {
                const auto& c = chunks[diskIdx[k]];
                size_t rel = static_cast<size_t>(c.diskOffset - readStart);
                std::vector<uint8_t> slice(spanBuf + rel, spanBuf + rel + c.compressedSize);
                {
                    std::unique_lock<std::mutex> lk(qMtx);
                    qSpaceCv.wait(lk, [&]() { return q.size() < numWorkers * 3; });
                    q.push_back({ diskIdx[k], std::move(slice) });
                }
                qCv.notify_one();
            }
            VirtualFree(spanBuf, 0, MEM_RELEASE);
            pos = endPos;
        }
        if (hPack != INVALID_HANDLE_VALUE) CloseHandle(hPack);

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

RestoreResult SnapshotEngine::VerifySlot(const std::wstring& slotIdOrPath) {
    auto t0 = std::chrono::steady_clock::now();
    RestoreResult res{};

    std::wstring path = (slotIdOrPath.find(L'\\') != std::wstring::npos || slotIdOrPath.find(L'/') != std::wstring::npos)
        ? slotIdOrPath
        : (m_storeDir + L"\\" + slotIdOrPath + L".qrsnap2");

    std::wstring storeDirForSlot = m_storeDir;
    size_t slashPos = path.find_last_of(L"\\/");
    if (slashPos != std::wstring::npos) {
        storeDirForSlot = path.substr(0, slashPos);
    }

    HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        res.errorMessage = L"Snapshot file not found.";
        return res;
    }

    const uint32_t hdrSectorSz = static_cast<uint32_t>(AlignUp4096(sizeof(SnapHeaderV2)));
    uint8_t* hdrSector = static_cast<uint8_t*>(VirtualAlloc(nullptr, hdrSectorSz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!hdrSector || !ReadAlignedAt(hFile, 0, hdrSector, hdrSectorSz)) {
        if (hdrSector) VirtualFree(hdrSector, 0, MEM_RELEASE);
        CloseHandle(hFile);
        res.errorMessage = L"Failed reading snapshot header.";
        return res;
    }

    SnapHeaderV2 hdr{};
    std::memcpy(&hdr, hdrSector, sizeof(hdr));
    VirtualFree(hdrSector, 0, MEM_RELEASE);

    if (hdr.magic != kSnapMagicCommit || (hdr.version != kSnapVersion && hdr.version != kSnapVersionV2)) {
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
    const bool casStoreKey = (hdr.flags & kFlagCasStoreKey) != 0;
    uint8_t dek[32]{};
    if (encrypted) {
        bool keyOk = casStoreKey
            ? LoadCasKey(storeDirForSlot, dek)
            : UnsealKeyDpapi(hdr.wrappedAesKey, hdr.wrappedKeySize, dek);
        if (!keyOk) {
            CloseHandle(hFile);
            res.errorMessage = L"Failed unsealing AES-256-GCM key via DPAPI.";
            return res;
        }
    }

    std::vector<SnapChunkEntryV3> chunks;
    if (!ReadSlotChunkTable(hFile, hdr, chunks)) {
        SecureZeroMemory(dek, sizeof(dek));
        CloseHandle(hFile);
        res.errorMessage = L"Chunk table CRC32C mismatch.";
        return res;
    }

    uint64_t verifiedBytes = 0;
    std::vector<size_t> diskIdx;
    diskIdx.reserve(chunks.size());
    for (size_t i = 0; i < chunks.size(); ++i) {
        if (chunks[i].codec == ChunkCodec::ZeroFill) {
            verifiedBytes += chunks[i].uncompressedSize;
        } else if (chunks[i].compressedSize > 0) {
            diskIdx.push_back(i);
        }
    }

    std::sort(diskIdx.begin(), diskIdx.end(), [&](size_t a, size_t b) {
        if (chunks[a].packId != chunks[b].packId) return chunks[a].packId < chunks[b].packId;
        return chunks[a].diskOffset < chunks[b].diskOffset;
    });

    AesGcmCtx localAes;
    if (encrypted) localAes.Init(dek);
    ZSTD_DCtx* zd = ZSTD_createDCtx();
    std::vector<uint8_t> plainBuf;
    std::vector<uint8_t> decompBuf;

    bool failed = false;
    std::wstring firstErr;
    auto verifyChunk = [&](const SnapChunkEntryV3& c, const uint8_t* data) {
        if (ComputeCrc32c(data, c.compressedSize) != c.crc32c) {
            firstErr = L"Chunk CRC32C verification failed (tamper/corruption).";
            failed = true;
            return;
        }
        const uint8_t* compSrc = data;
        if ((c.flags & kChunkEncrypted) != 0) {
            plainBuf.resize(c.compressedSize);
            if (!localAes.Decrypt(data, c.compressedSize, c.aesGcmNonce, c.aesGcmTag, plainBuf.data())) {
                firstErr = L"AES-256-GCM tag verification failed.";
                failed = true;
                return;
            }
            compSrc = plainBuf.data();
        }
        if (c.codec == ChunkCodec::Zstd) {
            decompBuf.resize(c.uncompressedSize);
            size_t zr = zd ? ZSTD_decompressDCtx(zd, decompBuf.data(), c.uncompressedSize, compSrc, c.compressedSize) : ZSTD_CONTENTSIZE_ERROR;
            if (ZSTD_isError(zr) || zr != c.uncompressedSize) {
                firstErr = L"Zstd decompression failed.";
                failed = true;
                return;
            }
        } else if (c.codec == ChunkCodec::Lz4) {
            decompBuf.resize(c.uncompressedSize);
            int l = LZ4_decompress_safe(reinterpret_cast<const char*>(compSrc),
                                        reinterpret_cast<char*>(decompBuf.data()),
                                        static_cast<int>(c.compressedSize),
                                        static_cast<int>(c.uncompressedSize));
            if (l != static_cast<int>(c.uncompressedSize)) {
                firstErr = L"LZ4 decompression failed.";
                failed = true;
                return;
            }
        }
        verifiedBytes += c.uncompressedSize;
    };

    uint32_t openPackId = UINT32_MAX;
    HANDLE hPack = INVALID_HANDLE_VALUE;
    for (size_t pos = 0; pos < diskIdx.size() && !failed; ) {
        const uint32_t pid = chunks[diskIdx[pos]].packId;
        if (pid == 0) {
            const auto& c = chunks[diskIdx[pos]];
            uint8_t* buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, c.alignedDiskSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (!buf || !ReadAlignedAt(hFile, c.diskOffset, buf, c.alignedDiskSize)) {
                if (buf) VirtualFree(buf, 0, MEM_RELEASE);
                firstErr = L"Unbuffered NVMe read failed.";
                failed = true;
                break;
            }
            verifyChunk(c, buf);
            VirtualFree(buf, 0, MEM_RELEASE);
            ++pos;
            continue;
        }

        if (pid != openPackId) {
            if (hPack != INVALID_HANDLE_VALUE) CloseHandle(hPack);
            hPack = CreateFileW(PackPath(storeDirForSlot, pid).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            openPackId = pid;
            if (hPack == INVALID_HANDLE_VALUE) {
                firstErr = L"Missing CAS pack file for verify.";
                failed = true;
                break;
            }
        }

        uint64_t readStart = AlignDown4096U64(chunks[diskIdx[pos]].diskOffset);
        uint64_t readEnd = AlignUp4096U64(chunks[diskIdx[pos]].diskOffset + chunks[diskIdx[pos]].compressedSize);
        size_t endPos = pos + 1;
        while (endPos < diskIdx.size() && chunks[diskIdx[endPos]].packId == pid) {
            const auto& nc = chunks[diskIdx[endPos]];
            uint64_t candEnd = AlignUp4096U64(nc.diskOffset + nc.compressedSize);
            if (candEnd - readStart > (4ULL * 1024 * 1024)) break;
            if (nc.diskOffset > readEnd + (256ULL * 1024)) break;
            readEnd = (std::max)(readEnd, candEnd);
            ++endPos;
        }

        uint32_t spanLen = static_cast<uint32_t>(readEnd - readStart);
        uint8_t* spanBuf = static_cast<uint8_t*>(VirtualAlloc(nullptr, spanLen, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!spanBuf || !ReadAlignedAt(hPack, readStart, spanBuf, spanLen)) {
            if (spanBuf) VirtualFree(spanBuf, 0, MEM_RELEASE);
            firstErr = L"Unbuffered CAS pack read failed.";
            failed = true;
            break;
        }
        for (size_t k = pos; k < endPos && !failed; ++k) {
            const auto& c = chunks[diskIdx[k]];
            verifyChunk(c, spanBuf + static_cast<size_t>(c.diskOffset - readStart));
        }
        VirtualFree(spanBuf, 0, MEM_RELEASE);
        pos = endPos;
    }
    if (hPack != INVALID_HANDLE_VALUE) CloseHandle(hPack);
    if (zd) ZSTD_freeDCtx(zd);
    SecureZeroMemory(dek, sizeof(dek));
    CloseHandle(hFile);

    if (failed) {
        res.errorMessage = firstErr;
        return res;
    }

    res.success = true;
    res.restoredRootPid = hdr.rootPid;
    res.restoredBytes = verifiedBytes;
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
            s.compressedDiskBytes = static_cast<uint64_t>(fsz.QuadPart) + ((hdr.flags & kFlagCasStoreKey) ? hdr.compressedPayloadBytes : 0ULL);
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
    bool ok = (DeleteFileW(fp.c_str()) != FALSE);
    GarbageCollectPacks();
    return ok;
}

bool SnapshotEngine::RetireSlotAsDeltaBase(const std::wstring& slotId) {
    std::wstring fp = m_storeDir + L"\\" + slotId + L".qrsnap2";
    HANDLE h = CreateFileW(fp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return DeleteSlot(slotId);

    const uint32_t hdrSectorSz = static_cast<uint32_t>(AlignUp4096(sizeof(SnapHeaderV2)));
    uint8_t* hdrSector = static_cast<uint8_t*>(VirtualAlloc(nullptr, hdrSectorSz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    bool okHdr = hdrSector && ReadAlignedAt(h, 0, hdrSector, hdrSectorSz);
    SnapHeaderV2 hdr{};
    if (okHdr) std::memcpy(&hdr, hdrSector, sizeof(hdr));
    if (hdrSector) VirtualFree(hdrSector, 0, MEM_RELEASE);

    std::vector<SnapChunkEntryV3> chunks;
    bool okTbl = okHdr && hdr.magic == kSnapMagicCommit && ReadSlotChunkTable(h, hdr, chunks);
    CloseHandle(h);

    if (okTbl && hdr.version == kSnapVersion) {
        std::unordered_set<uint32_t> packIds;
        for (const auto& c : chunks) {
            if (c.packId > 0) packIds.insert(c.packId);
        }
        if (!packIds.empty()) {
            uint64_t exeHash = Fnv1a64Wide(hdr.exeName);
            wchar_t hexBuf[32]{};
            std::swprintf(hexBuf, std::size(hexBuf), L"%016llx", static_cast<unsigned long long>(exeHash));
            std::wstring basePath = m_storeDir + L"\\delta_" + hexBuf + L".qrwbase";
            HANDLE hb = CreateFileW(basePath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hb != INVALID_HANDLE_VALUE) {
                std::vector<uint32_t> pidList(packIds.begin(), packIds.end());
                DeltaBaseHeader dbh{ kDeltaBaseMagic, 1u, exeHash, static_cast<uint32_t>(pidList.size()) };
                DWORD wr = 0;
                WriteFile(hb, &dbh, sizeof(dbh), &wr, nullptr);
                WriteFile(hb, pidList.data(), static_cast<DWORD>(pidList.size() * sizeof(uint32_t)), &wr, nullptr);
                CloseHandle(hb);
            }
        }
    }

    bool delOk = (DeleteFileW(fp.c_str()) != FALSE);
    GarbageCollectPacks();
    return delOk;
}

uint64_t SnapshotEngine::GarbageCollectPacks() {
    std::lock_guard<std::mutex> lk(g_casMtx);
    std::unordered_set<uint32_t> livePacks;

    // 1. Mark packIds referenced by live .qrsnap2 slots
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((m_storeDir + L"\\*.qrsnap2").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        const uint32_t hdrSectorSz = static_cast<uint32_t>(AlignUp4096(sizeof(SnapHeaderV2)));
        uint8_t* hdrSector = static_cast<uint8_t*>(VirtualAlloc(nullptr, hdrSectorSz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring fp = m_storeDir + L"\\" + fd.cFileName;
            HANDLE h = CreateFileW(fp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                SnapHeaderV2 hdr{};
                if (hdrSector && ReadAlignedAt(h, 0, hdrSector, hdrSectorSz)) {
                    std::memcpy(&hdr, hdrSector, sizeof(hdr));
                    if (hdr.magic == kSnapMagicCommit && hdr.version == kSnapVersion) {
                        std::vector<SnapChunkEntryV3> chunks;
                        if (ReadSlotChunkTable(h, hdr, chunks)) {
                            for (const auto& c : chunks) {
                                if (c.packId > 0) livePacks.insert(c.packId);
                            }
                        }
                    }
                }
                CloseHandle(h);
            }
        } while (FindNextFileW(hFind, &fd));
        if (hdrSector) VirtualFree(hdrSector, 0, MEM_RELEASE);
        FindClose(hFind);
    }

    // 2. Mark packIds referenced by delta_*.qrwbase files
    hFind = FindFirstFileW((m_storeDir + L"\\delta_*.qrwbase").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring bp = m_storeDir + L"\\" + fd.cFileName;
            HANDLE h = CreateFileW(bp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                DeltaBaseHeader dbh{};
                DWORD got = 0;
                if (ReadFile(h, &dbh, sizeof(dbh), &got, nullptr) && got == sizeof(dbh) &&
                    dbh.magic == kDeltaBaseMagic && dbh.packIdCount > 0 && dbh.packIdCount <= 65536) {
                    std::vector<uint32_t> pids(dbh.packIdCount);
                    if (ReadFile(h, pids.data(), static_cast<DWORD>(pids.size() * sizeof(uint32_t)), &got, nullptr) &&
                        got == static_cast<DWORD>(pids.size() * sizeof(uint32_t))) {
                        for (uint32_t id : pids) livePacks.insert(id);
                    }
                }
                CloseHandle(h);
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    // 3. Sweep unreferenced pack_*.qrwpk files
    uint64_t freed = 0;
    hFind = FindFirstFileW((PacksDir(m_storeDir) + L"\\pack_*.qrwpk").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring name(fd.cFileName);
            uint32_t pid = 0;
            if (std::swscanf(name.c_str(), L"pack_%u.qrwpk", &pid) == 1 && !livePacks.count(pid)) {
                uint64_t sz = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                if (DeleteFileW((PacksDir(m_storeDir) + L"\\" + name).c_str())) {
                    freed += sz;
                }
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    // 4. Prune cas_index.qrwidx entries whose packId is no longer live
    std::unordered_map<CasKey, CasEntry, CasKeyHash> idxMap;
    uint32_t nextId = 1;
    LoadCasIndexLocked(m_storeDir, idxMap, nextId);
    size_t before = idxMap.size();
    for (auto it = idxMap.begin(); it != idxMap.end(); ) {
        if (!livePacks.count(it->second.packId)) it = idxMap.erase(it);
        else ++it;
    }
    if (idxMap.size() != before) {
        SaveCasIndexLocked(m_storeDir, idxMap, nextId);
    }

    return freed;
}

uint64_t SnapshotEngine::GetTotalStoreBytesUsed() {
    uint64_t sum = 0;
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((m_storeDir + L"\\*.qrsnap2").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            sum += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
    hFind = FindFirstFileW((PacksDir(m_storeDir) + L"\\pack_*.qrwpk").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            sum += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
    return sum;
}

uint64_t SnapshotEngine::EnforceLruBudget(uint64_t incomingBytesNeeded) {
    uint64_t used = GetTotalStoreBytesUsed();
    if (used + incomingBytesNeeded <= m_maxBudgetBytes) return 0;

    uint64_t freed = 0;

    // 1. Evict oldest delta_*.qrwbase files first (they are only for future delta optimization)
    struct BaseFile { std::wstring path; uint64_t mtime; };
    std::vector<BaseFile> bases;
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((m_storeDir + L"\\delta_*.qrwbase").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            uint64_t mt = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
            bases.push_back({ m_storeDir + L"\\" + fd.cFileName, mt });
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
    std::sort(bases.begin(), bases.end(), [](const BaseFile& a, const BaseFile& b) { return a.mtime < b.mtime; });
    for (const auto& b : bases) {
        if (used + incomingBytesNeeded <= m_maxBudgetBytes) break;
        if (DeleteFileW(b.path.c_str())) {
            uint64_t g = GarbageCollectPacks();
            freed += g;
            used = (used > g) ? (used - g) : 0;
        }
    }

    // 2. Evict oldest unpinned .qrsnap2 slots if still over budget
    if (used + incomingBytesNeeded > m_maxBudgetBytes) {
        auto slots = ListSlots();
        std::sort(slots.begin(), slots.end(), [](const SnapshotSlotSummary& a, const SnapshotSlotSummary& b) {
            return a.lastUsedUnixSec < b.lastUsedUnixSec;
        });
        for (const auto& s : slots) {
            if (s.pinned) continue;
            if (used + incomingBytesNeeded <= m_maxBudgetBytes) break;
            if (DeleteSlot(s.slotId)) {
                used = GetTotalStoreBytesUsed();
                freed += s.compressedDiskBytes;
            }
        }
    }
    return freed;
}

} // namespace qrw
