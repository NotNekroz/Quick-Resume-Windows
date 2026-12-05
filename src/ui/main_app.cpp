// main_app.cpp — Quick-Resume-Windows v2: Pure Direct2D/DirectWrite Tactile Industrial Dark Mode UI
// Strictly follows DESIGN.md (Compact Single-Column Window, Custom Title Bar, Bracketed CTAs,
// Pure D2D Options Modal, and Per-Pixel Alpha Taskbar Overlay).

#include "qrw/types.hpp"
#include "qrw/config.hpp"
#include "qrw/process_tree.hpp"
#include "qrw/save_guard.hpp"
#include "qrw/desktop_state.hpp"
#include "qrw/vram_evictor.hpp"
#include "qrw/snapshot_engine.hpp"
#include "qrw/storage_telemetry.hpp"
#include "qrw/arbitrator.hpp"
#include "qrw/xinput_pad.hpp"
#include "qrw/theme_tokens.hpp"
#include "d2d_widgets.hpp"

#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <powrprof.h>
#include <psapi.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif
#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif

using namespace qrw;
using namespace ui::theme;
using namespace ui::widgets;

namespace {

constexpr UINT WM_TRAYICON           = WM_APP + 10;
constexpr UINT WM_IPC_DISPATCH       = WM_APP + 11;
constexpr UINT WM_ASYNC_PROGRESS     = WM_APP + 12;
constexpr UINT WM_ASYNC_SAVE_DONE    = WM_APP + 13;
constexpr UINT WM_ASYNC_RESTORE_DONE = WM_APP + 14;
constexpr UINT WM_TOGGLE_OVERLAY     = WM_APP + 15;
constexpr UINT WM_ASYNC_REFRESH_DONE = WM_APP + 16;
constexpr UINT WM_BG_ZEROCOMMIT_DONE = WM_APP + 17;

constexpr UINT IDT_AUTO_REFRESH   = 1001;
constexpr UINT IDT_XINPUT_POLL    = 1002;
constexpr UINT IDT_COUNTDOWN_TICK = 1003;

constexpr int HK_GLOBAL_FREEZE      = 2001;
constexpr int HK_GLOBAL_QUICKRESUME = 2002;
constexpr int HK_GLOBAL_OVERLAY     = 2003;

enum MenuIds : int {
    IDM_TRAY_OPEN     = 4001,
    IDM_TRAY_OVERLAY  = 4002,
    IDM_TRAY_QR_FG    = 4003,
    IDM_TRAY_FREEZE_FG= 4004,
    IDM_TRAY_OPTIONS  = 4005,
    IDM_TRAY_POWEROFF = 4006,
    IDM_TRAY_EXIT     = 4007,

    IDM_ROW_PRIMARY    = 4101,
    IDM_ROW_FREEZE_RAM = 4102,
    IDM_ROW_PIN_TOGGLE = 4103,
    IDM_ROW_EXCLUDE    = 4104,
    IDM_ROW_KILL       = 4105,
    IDM_ROW_DISCARD    = 4106
};

enum class RowIndicator : uint8_t {
    GreenRunning   = 0,
    YellowPaused   = 1,
    RedUnavailable = 2
};

struct UnifiedRow {
    std::wstring title;
    std::wstring subtitle;
    std::wstring apiBadge;
    std::wstring stateRight;
    std::wstring exeName;
    std::wstring fullExePath;
    std::wstring slotId;
    DWORD        rootPid      = 0;
    HICON        hIcon        = nullptr;
    RowIndicator indicator    = RowIndicator::GreenRunning;
    bool         isPausedRam  = false;
    bool         isPausedNvme = false;
    bool         isPinned     = false;
};

struct FrozenSession {
    ProcessTreeInfo         tree;
    SavedWindowSessionState winState;
    std::wstring            nvmeSlotId;
    std::wstring            nvmeSlotPath;
    uint64_t                reclaimedRamBytes  = 0;
    uint64_t                decommittedBytes   = 0;
    uint64_t                reclaimedVramBytes = 0;
    uint64_t                frozenAtTickMs     = 0;
    bool                    backedByNvme       = false;
    bool                    zeroCommitted      = false;
    bool                    canZeroCommit      = true;
    bool                    isPinned           = false;
};

void ApplyWin11WindowChrome(HWND hwnd) {
    if (!hwnd) return;
    HMODULE hUx = GetModuleHandleW(L"uxtheme.dll");
    if (!hUx) hUx = LoadLibraryW(L"uxtheme.dll");
    if (hUx) {
        using PFN_SetMode = int(WINAPI*)(int);
        using PFN_Allow   = BOOL(WINAPI*)(HWND, BOOL);
        using PFN_Flush   = void(WINAPI*)();
        if (auto fn = reinterpret_cast<PFN_SetMode>(GetProcAddress(hUx, MAKEINTRESOURCEA(135)))) fn(2);
        if (auto fn = reinterpret_cast<PFN_Allow>(GetProcAddress(hUx, MAKEINTRESOURCEA(133)))) fn(hwnd, TRUE);
        if (auto fn = reinterpret_cast<PFN_Flush>(GetProcAddress(hUx, MAKEINTRESOURCEA(136)))) fn();
    }
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    DWORD corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    COLORREF borderCol = kBorderPanel;
    DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &borderCol, sizeof(borderCol));
    COLORREF captionCol = kTitleStatusBar;
    DwmSetWindowAttribute(hwnd, DWMWA_CAPTION_COLOR, &captionCol, sizeof(captionCol));
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

std::wstring FormatHotkey(UINT mods, UINT vk) {
    if (vk == 0) return L"None";
    std::wstring s;
    if (mods & MOD_CONTROL) s += L"Ctrl+";
    if (mods & MOD_ALT)     s += L"Alt+";
    if (mods & MOD_SHIFT)   s += L"Shift+";
    if (mods & MOD_WIN)     s += L"Win+";
    wchar_t kn[64]{};
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    LONG lp = static_cast<LONG>(sc << 16);
    switch (vk) {
    case VK_LEFT: case VK_UP: case VK_RIGHT: case VK_DOWN:
    case VK_PRIOR: case VK_NEXT: case VK_END: case VK_HOME:
    case VK_INSERT: case VK_DELETE: case VK_DIVIDE: case VK_NUMLOCK:
    case VK_RCONTROL: case VK_RMENU:
        lp |= (1L << 24);
        break;
    default: break;
    }
    if (GetKeyNameTextW(lp, kn, 64) > 0) s += kn;
    else s += static_cast<wchar_t>(vk);
    return s;
}

std::wstring FormatBytes(uint64_t b) {
    wchar_t buf[64]{};
    if (b >= (1ULL << 30)) std::swprintf(buf, std::size(buf), L"%.1f GB", static_cast<double>(b) / (1024.0 * 1024.0 * 1024.0));
    else std::swprintf(buf, std::size(buf), L"%llu MB", static_cast<unsigned long long>(b / (1024ULL * 1024ULL)));
    return buf;
}

struct AsyncSavePayload { ProcessTreeInfo tree; CaptureResult res; };
struct AsyncRestorePayload { std::wstring slotId; RestoreResult res; };
struct AsyncRefreshPayload {
    std::vector<SnapshotSlotSummary> slots;
    std::vector<ProcessTreeInfo>     apps;
    bool                             vramValid = false;
    SystemVramBudget                 vram{};
    uint64_t                         storeBytes = 0;
    bool                             memValid = false;
    uint64_t                         availRam = 0;
    uint64_t                         totalRam = 0;
    uint64_t                         commitCharge = 0;
    uint64_t                         commitLimit = 0;
    bool                             driveInfoValid = false;
    StorageDriveInfo                 driveInfo{};
};
struct IpcPacket { const IpcRequest* req; IpcResponse* resp; };

class QRWApp {
public:
    HWND      m_hwnd        = nullptr;
    HWND      m_hOverlay    = nullptr;
    HINSTANCE m_hInst       = nullptr;

    ID2D1Factory*          m_d2dFactory = nullptr;
    IDWriteFactory*        m_dwFactory  = nullptr;
    IWICImagingFactory*    m_wicFactory = nullptr;
    ID2D1HwndRenderTarget* m_mainRt     = nullptr;
    ID2D1DCRenderTarget*   m_ovRt       = nullptr;
    TextFormats            m_fmts;

    GlobalConfig                    m_cfg;
    std::unique_ptr<SnapshotEngine> m_engine;
    WriteTelemetry                  m_telemetry;
    StorageDriveInfo                m_driveInfo{};
    Arbitrator                      m_arbitrator;
    XInputPad                       m_xinput;
    std::wstring                    m_trimDllPath;

    std::unordered_map<DWORD, FrozenSession>       m_frozen;
    std::unordered_map<std::wstring, HICON>        m_iconCache;
    std::unordered_map<std::wstring, ID2D1Bitmap*> m_mainBmpCache;
    std::unordered_map<std::wstring, ID2D1Bitmap*> m_ovBmpCache;
    std::vector<UnifiedRow>                        m_rows;
    std::vector<UnifiedRow>                        m_ovRows;

    // Main window hit-test rects (DIPs)
    D2D1_RECT_F m_rcCapMin{};
    D2D1_RECT_F m_rcCapMax{};
    D2D1_RECT_F m_rcCapClose{};
    D2D1_RECT_F m_rcBtnRefresh{};
    D2D1_RECT_F m_rcBtnPowerS4{};
    D2D1_RECT_F m_rcBtnOptions{};
    D2D1_RECT_F m_rcListViewport{};
    D2D1_RECT_F m_rcFooterPrimary{};
    D2D1_RECT_F m_rcFooterSecondary{};
    std::vector<D2D1_RECT_F> m_rowRects;

    int   m_hoverCap      = -1; // 0=min, 1=max, 2=close
    int   m_hoverUtilBtn  = -1; // 0=refresh, 1=s4, 2=options
    int   m_hoverFooterBtn= -1; // 0=primary, 1=secondary
    int   m_pressTarget   = -1; // 1=refresh, 2=s4, 3=options, 4=footerPrimary, 5=footerSecondary
    int   m_selectedIdx   = -1;
    int   m_hoverRowIdx   = -1;
    float m_scrollDip     = 0.0f;
    float m_maxScrollDip  = 0.0f;

    // Overlay hit-test rects (DIPs)
    std::vector<D2D1_RECT_F> m_ovTileRects;
    D2D1_RECT_F              m_ovBtnRamRect{};
    D2D1_RECT_F              m_ovBtnDiskRect{};
    DWORD                    m_ovTargetPid  = 0;
    HWND                     m_ovTargetHwnd = nullptr;
    int                      m_ovHoverTile  = -1;
    int                      m_ovHoverBtn   = -1;
    int                      m_ovScrollIdx  = 0;

    bool             m_lastVramValid = false;
    SystemVramBudget m_lastVram{};
    uint64_t         m_lastStoreBytes = 0;
    bool             m_lastMemValid = false;
    uint64_t         m_lastAvailRam = 0;
    uint64_t         m_lastTotalRam = 0;
    uint64_t         m_lastCommitCharge = 0;
    uint64_t         m_lastCommitLimit = 0;
    uint64_t         m_lastDriveQueryTickMs = 0;
    uint64_t         m_lastWsRetrimTickMs = 0;

    bool         m_statusErr  = false;
    std::wstring m_statusText = L"Ready — press Ctrl+Alt+G or double-click any game to pause/resume.";
    std::wstring m_pendingSlotId;
    DWORD        m_pendingRamPid = 0;

    std::atomic<bool> m_running{ true };
    std::atomic<bool> m_asyncBusy{ false };
    std::atomic<bool> m_refreshBusy{ false };
    std::mutex        m_progMtx;
    std::wstring      m_progText;
    std::thread       m_ipcThread;

    struct BgZeroCommitResult {
        DWORD         rootPid = 0;
        std::wstring  oldSlotId;
        std::wstring  displayTitle;
        CaptureResult res;
    };
    std::thread                         m_bgZeroCommitThread;
    std::atomic<bool>                   m_bgRunning{ false };
    std::atomic<bool>                   m_bgCancel{ false };
    DWORD                               m_bgTargetPid = 0;
    std::mutex                          m_bgResMtx;
    std::unique_ptr<BgZeroCommitResult> m_bgResult;

    float DpiScale() const {
        UINT dpi = m_hwnd ? GetDpiForWindow(m_hwnd) : 96;
        return static_cast<float>(dpi) / 96.0f;
    }

    int ToPhys(int dip) const {
        UINT dpi = m_hwnd ? GetDpiForWindow(m_hwnd) : 96;
        return MulDiv(dip, static_cast<int>(dpi), 96);
    }

    D2D1_POINT_2F ToDipPt(LPARAM lp) const {
        float sc = DpiScale();
        return D2D1::Point2F(static_cast<float>(GET_X_LPARAM(lp)) / sc,
                             static_cast<float>(GET_Y_LPARAM(lp)) / sc);
    }

    void InitGraphics() {
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &m_d2dFactory);
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&m_dwFactory));
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_wicFactory));
        m_fmts.Init(m_dwFactory);
    }

    void ClearBmpCache(std::unordered_map<std::wstring, ID2D1Bitmap*>& cache) {
        for (auto& [_, bmp] : cache) {
            if (bmp) bmp->Release();
        }
        cache.clear();
    }

    void ShutdownGraphics() {
        ClearBmpCache(m_mainBmpCache);
        ClearBmpCache(m_ovBmpCache);
        for (auto& [_, ic] : m_iconCache) {
            if (ic) DestroyIcon(ic);
        }
        m_iconCache.clear();
        if (m_mainRt) { m_mainRt->Release(); m_mainRt = nullptr; }
        if (m_ovRt)   { m_ovRt->Release(); m_ovRt = nullptr; }
        m_fmts.Release();
        if (m_wicFactory) { m_wicFactory->Release(); m_wicFactory = nullptr; }
        if (m_dwFactory)  { m_dwFactory->Release(); m_dwFactory = nullptr; }
        if (m_d2dFactory) { m_d2dFactory->Release(); m_d2dFactory = nullptr; }
    }

    HICON GetCachedIcon(const std::wstring& exePath) {
        if (exePath.empty()) return nullptr;
        auto it = m_iconCache.find(exePath);
        if (it != m_iconCache.end()) return it->second;
        SHFILEINFOW sfi{};
        HICON hIc = nullptr;
        if (SHGetFileInfoW(exePath.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON)) {
            hIc = sfi.hIcon;
        }
        m_iconCache[exePath] = hIc;
        return hIc;
    }

    ID2D1Bitmap* GetCachedBitmap(
        ID2D1RenderTarget* rt,
        std::unordered_map<std::wstring, ID2D1Bitmap*>& cache,
        const std::wstring& key,
        HICON hIcon)
    {
        if (!rt || !hIcon || !m_wicFactory) return nullptr;
        if (!key.empty()) {
            auto it = cache.find(key);
            if (it != cache.end()) return it->second;
        }
        IWICBitmap* wicBmp = nullptr;
        if (FAILED(m_wicFactory->CreateBitmapFromHICON(hIcon, &wicBmp)) || !wicBmp) return nullptr;
        IWICFormatConverter* conv = nullptr;
        ID2D1Bitmap* d2dBmp = nullptr;
        if (SUCCEEDED(m_wicFactory->CreateFormatConverter(&conv)) && conv) {
            if (SUCCEEDED(conv->Initialize(wicBmp, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                rt->CreateBitmapFromWicBitmap(conv, nullptr, &d2dBmp);
            }
            conv->Release();
        }
        wicBmp->Release();
        if (d2dBmp && !key.empty()) cache[key] = d2dBmp;
        return d2dBmp;
    }

    void InvalidateMain() {
        if (m_hwnd) InvalidateRect(m_hwnd, nullptr, FALSE);
    }

    void SetStatus(const std::wstring& txt, bool isErr = false) {
        m_statusText = txt;
        m_statusErr = isErr;
        InvalidateMain();
    }

    void ShowToast(const std::wstring& title, const std::wstring& body) {
        NOTIFYICONDATAW nid{ sizeof(nid) };
        nid.hWnd = m_hwnd;
        nid.uID = 1;
        nid.uFlags = NIF_INFO;
        nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
        wcsncpy_s(nid.szInfoTitle, title.c_str(), _TRUNCATE);
        wcsncpy_s(nid.szInfo, body.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    void RegisterHotkeys() {
        UnregisterHotKey(m_hwnd, HK_GLOBAL_FREEZE);
        UnregisterHotKey(m_hwnd, HK_GLOBAL_QUICKRESUME);
        UnregisterHotKey(m_hwnd, HK_GLOBAL_OVERLAY);
        if (m_cfg.quickResumeHotkeyVk) RegisterHotKey(m_hwnd, HK_GLOBAL_QUICKRESUME, m_cfg.quickResumeHotkeyMods | MOD_NOREPEAT, m_cfg.quickResumeHotkeyVk);
        if (m_cfg.freezeHotkeyVk)      RegisterHotKey(m_hwnd, HK_GLOBAL_FREEZE, m_cfg.freezeHotkeyMods | MOD_NOREPEAT, m_cfg.freezeHotkeyVk);
        if (m_cfg.overlayHotkeyVk)     RegisterHotKey(m_hwnd, HK_GLOBAL_OVERLAY, m_cfg.overlayHotkeyMods | MOD_NOREPEAT, m_cfg.overlayHotkeyVk);
    }

    std::vector<DWORD> CollectAllSuspendedPids(const std::vector<DWORD>& extra) const {
        std::vector<DWORD> out = extra;
        for (const auto& [_, s] : m_frozen) {
            for (DWORD p : s.tree.pids) {
                if (std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p);
            }
        }
        return out;
    }

    bool ConsumeBgZeroCommitResult(std::wstring* outUpgradedOldSlot = nullptr, std::wstring* outUpgradedNewSlot = nullptr) {
        std::unique_ptr<BgZeroCommitResult> r;
        {
            std::lock_guard<std::mutex> lk(m_bgResMtx);
            r = std::move(m_bgResult);
        }
        if (!r) return false;
        if (m_bgZeroCommitThread.joinable()) m_bgZeroCommitThread.join();
        m_bgTargetPid = 0;

        if (r->res.actualDiskBytesWritten > 0) {
            m_telemetry.RecordWrite(r->res.actualDiskBytesWritten, r->displayTitle, r->res.success);
            m_telemetry.Save();
        }

        if (r->res.success) {
            std::wstring exeName;
            auto it = m_frozen.find(r->rootPid);
            if (it != m_frozen.end()) {
                it->second.backedByNvme = true;
                it->second.zeroCommitted = true;
                it->second.nvmeSlotId = r->res.slotId;
                it->second.nvmeSlotPath = r->res.filePath;
                it->second.reclaimedRamBytes = r->res.rawRamBytes;
                it->second.decommittedBytes = r->res.decommittedBytes;
                exeName = it->second.tree.exeName;
            }
            if (!exeName.empty()) {
                auto h = m_arbitrator.NotifyZeroCommitCompleted(exeName, GetTickCount64(), static_cast<uint64_t>(std::time(nullptr)));
                m_telemetry.SetGameHistory(exeName, h);
                m_telemetry.Save();
            }
            if (!r->oldSlotId.empty() && r->oldSlotId != r->res.slotId) {
                m_engine->DeleteSlot(r->oldSlotId);
            }
            if (outUpgradedOldSlot) *outUpgradedOldSlot = r->oldSlotId;
            if (outUpgradedNewSlot) *outUpgradedNewSlot = r->res.slotId;

            wchar_t msg[360]{};
            uint64_t savedReuse = r->res.deltaReusedBytes + r->res.dedupedBytes;
            if (savedReuse > 0) {
                std::swprintf(msg, std::size(msg),
                              L"Zero-Commit complete for '%ls' (Wrote %ls, Delta/Dedupe %ls, Decommitted %ls)",
                              r->displayTitle.c_str(),
                              FormatBytes(r->res.actualDiskBytesWritten).c_str(),
                              FormatBytes(savedReuse).c_str(),
                              FormatBytes(r->res.decommittedBytes).c_str());
            } else {
                std::swprintf(msg, std::size(msg),
                              L"Background Zero-Commit complete for '%ls' (Disk %ls, Decommitted %ls, ZeroSkip %ls)",
                              r->displayTitle.c_str(),
                              FormatBytes(r->res.actualDiskBytesWritten).c_str(),
                              FormatBytes(r->res.decommittedBytes).c_str(),
                              FormatBytes(r->res.zeroSkippedBytes).c_str());
            }
            SetStatus(msg, false);
        } else if (!r->res.cancelled) {
            SetStatus(L"Background Zero-Commit skipped for '" + r->displayTitle + L"': " + r->res.errorMessage, false);
        }
        return true;
    }

    void CancelAndJoinBgZeroCommit(std::wstring* inoutSlotIdToRemap = nullptr) {
        if (m_bgZeroCommitThread.joinable()) {
            m_bgCancel.store(true, std::memory_order_release);
            m_bgZeroCommitThread.join();
        }
        std::wstring oldSlot, newSlot;
        ConsumeBgZeroCommitResult(&oldSlot, &newSlot);
        if (inoutSlotIdToRemap && !oldSlot.empty() && *inoutSlotIdToRemap == oldSlot && !newSlot.empty()) {
            *inoutSlotIdToRemap = newSlot;
        }
    }

    bool StartBgZeroCommit(DWORD rootPid) {
        if (!m_cfg.zeroCommitEnabled) return false;
        if (m_bgRunning.load() || m_asyncBusy.load() || !m_running.load()) return false;
        auto it = m_frozen.find(rootPid);
        if (it == m_frozen.end() || it->second.zeroCommitted || !it->second.canZeroCommit) return false;

        if (!ProcessTree::IsProcessAlive(rootPid, it->second.tree.createTime100ns) ||
            !ProcessTree::IsProcessSuspendedInKernel(rootPid)) {
            return false;
        }

        auto diag = ProcessTree::DiagnoseAccess(rootPid);
        if (!diag.canReadVm || !diag.canWriteVm) {
            it->second.canZeroCommit = false;
            return false;
        }

        if (m_bgZeroCommitThread.joinable()) m_bgZeroCommitThread.join();
        ConsumeBgZeroCommitResult();

        auto rule = ConfigManager::EffectiveRuleForExe(m_cfg, it->second.tree.exeName);
        CaptureOptions opts{};
        opts.pinSlot = it->second.isPinned || rule.pinSnapshotDefault;
        opts.zeroCommit = true;
        opts.fastManifestOnly = false;
        opts.backgroundMode = true;
        opts.encryptAesGcm = m_cfg.encryptSnapshots;
        opts.skipRegenerablePools = m_cfg.skipRegenerablePools;
        opts.enableChunkDedupe = m_cfg.enableChunkDedupe;
        opts.maxSnapshotWriteBytes = static_cast<uint64_t>(m_cfg.maxSnapshotWriteMB) * 1024ULL * 1024ULL;
        opts.minDecommitBytes = static_cast<uint64_t>(m_cfg.minPayoffCommitMB) * 1024ULL * 1024ULL;
        opts.maxWriteRatioPercent = m_cfg.maxWriteRatioPercent;
        opts.cancelFlag = &m_bgCancel;

        ProcessTreeInfo tree = it->second.tree;
        SavedWindowSessionState wsCopy = it->second.winState;
        std::wstring oldSlotId = it->second.nvmeSlotId;
        std::wstring title = tree.displayTitle;

        m_bgCancel.store(false, std::memory_order_release);
        m_bgRunning.store(true, std::memory_order_release);
        m_bgTargetPid = rootPid;

        SetStatus(L"Background Zero-Commit offloading '" + title + L"'...", false);

        HWND target = m_hwnd;
        m_bgZeroCommitThread = std::thread([this, target, tree = std::move(tree), opts, wsCopy = std::move(wsCopy),
                                            oldSlotId = std::move(oldSlotId), title = std::move(title)]() mutable {
            auto cb = [this, target](uint32_t, const std::wstring& st) {
                { std::lock_guard<std::mutex> lk(m_progMtx); m_progText = L"[Background] " + st; }
                PostMessageW(target, WM_ASYNC_PROGRESS, 0, 0);
            };
            CaptureResult cr = m_engine->Capture(tree, opts, &wsCopy, cb);
            {
                std::lock_guard<std::mutex> lk(m_bgResMtx);
                m_bgResult = std::make_unique<BgZeroCommitResult>(
                    BgZeroCommitResult{ tree.rootPid, std::move(oldSlotId), std::move(title), std::move(cr) });
            }
            m_bgRunning.store(false, std::memory_order_release);
            if (m_running.load()) PostMessageW(target, WM_BG_ZEROCOMMIT_DONE, 0, 0);
        });
        return true;
    }

    bool FreezeRam(DWORD optPid, IpcResponse* outResp = nullptr, bool evictAsync = true) {
        CancelAndJoinBgZeroCommit();
        auto t0 = std::chrono::steady_clock::now();
        if (optPid != 0 && m_frozen.count(optPid)) return ResumeRam(optPid, outResp);

        ProcessTreeInfo tree{};
        std::wstring reason;
        bool ok = (optPid != 0)
            ? ProcessTree::ResolveFromPid(optPid, m_cfg.excludedExes, tree, &reason)
            : ProcessTree::ResolveFromForeground(m_cfg.excludedExes, tree, &reason);
        if (!ok) {
            SetStatus(L"Skipped: " + reason, true);
            if (outResp) { outResp->success = false; wcsncpy_s(outResp->message, reason.c_str(), _TRUNCATE); }
            return false;
        }
        if (m_frozen.count(tree.rootPid)) return ResumeRam(tree.rootPid, outResp);

        if (m_cfg.cloudSaveGuardEnabled) {
            auto guard = SaveGuard::WaitForSafeSuspend(tree.pids, m_cfg.cloudSaveGuardTimeoutMs);
            if (!guard.isSafe) {
                std::wstring msg = L"Save-Guard: " + guard.summary + L" — skipped pausing '" + tree.displayTitle + L"'.";
                SetStatus(msg, true);
                ShowToast(L"Save Write Active", msg);
                if (outResp) { outResp->success = false; wcsncpy_s(outResp->message, msg.c_str(), _TRUNCATE); }
                return false;
            }
        }

        if (m_cfg.hybridVramEviction && !tree.hasAntiCheat) {
            VramEvictor::Instance().TryInProcessDxgiTrim(tree.rootPid, tree.hasAntiCheat, m_trimDllPath);
        }

        auto rule = ConfigManager::EffectiveRuleForExe(m_cfg, tree.exeName);
        FrozenSession sess{};
        sess.tree = tree;
        sess.frozenAtTickMs = GetTickCount64();
        sess.winState.hJobObject = ProcessTree::CreateAndBindJobSilo(tree.pids);
        DesktopState::DetachOnSuspend(tree, rule.autoHideWindow, rule.autoMuteAudio, sess.winState);

        if (!ProcessTree::SuspendTree(tree.pids, false, nullptr)) {
            DesktopState::RestoreOnResume(sess.winState);
            if (sess.winState.hJobObject) CloseHandle(sess.winState.hJobObject);
            std::wstring err = L"Cannot suspend '" + tree.displayTitle + L"' (protected by anti-cheat or access denied).";
            SetStatus(err, true);
            if (outResp) { outResp->success = false; wcsncpy_s(outResp->message, err.c_str(), _TRUNCATE); }
            return false;
        }

        VramEvictor::Instance().DemotePriorityFast(tree.pids);
        auto accessDiag = ProcessTree::DiagnoseAccess(tree.rootPid);
        sess.canZeroCommit = accessDiag.canReadVm && accessDiag.canWriteVm;
        sess.reclaimedRamBytes = tree.workingSetBytes;
        m_frozen[tree.rootPid] = std::move(sess);

        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (evictAsync) {
            auto allPids = CollectAllSuspendedPids(tree.pids);
            DWORD rootPid = tree.rootPid;
            LUID luid = tree.gpuAdapterLuid;
            bool hybrid = m_cfg.hybridVramEviction;
            std::thread([allPids = std::move(allPids), rootPid, luid, hybrid]() {
                if (!ProcessTree::IsProcessSuspendedInKernel(rootPid)) return;
                ProcessTree::TrimWorkingSets(allPids);
                if (hybrid && ProcessTree::IsProcessSuspendedInKernel(rootPid)) {
                    VramEvictor::Instance().ForceEvictDedicatedVramSweep(allPids, luid, true);
                }
            }).detach();

            wchar_t msg[256]{};
            std::swprintf(msg, std::size(msg), L"Paused '%ls' in %.0f ms", tree.displayTitle.c_str(), ms);
            SetStatus(msg, false);
            ShowToast(L"Game Paused", msg);
            RequestAsyncRefresh();
            if (outResp) { outResp->success = true; outResp->affectedPid = tree.rootPid; outResp->elapsedMs = ms; wcsncpy_s(outResp->message, msg, _TRUNCATE); }
        }
        return true;
    }

    bool ResumeRam(DWORD rootPid, IpcResponse* outResp = nullptr) {
        CancelAndJoinBgZeroCommit();
        auto it = m_frozen.find(rootPid);
        if (it == m_frozen.end()) return false;
        if (it->second.backedByNvme && !it->second.nvmeSlotId.empty()) {
            return RestoreNvme(it->second.nvmeSlotId, outResp);
        }

        auto t0 = std::chrono::steady_clock::now();
        FrozenSession sess = std::move(it->second);
        m_frozen.erase(it);

        VramEvictor::Instance().BoostAndRestoreOnResume(sess.tree.pids, sess.tree.gpuAdapterLuid);
        ProcessTree::ResumeTree(sess.tree.pids);
        DesktopState::RestoreOnResume(sess.winState);
        if (sess.winState.hJobObject) CloseHandle(sess.winState.hJobObject);

        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        auto hist = m_arbitrator.NotifyResumed(rootPid, GetTickCount64(), sess.tree.exeName, sess.zeroCommitted);
        if (sess.zeroCommitted && !sess.tree.exeName.empty()) {
            m_telemetry.SetGameHistory(sess.tree.exeName, hist);
            m_telemetry.Save();
        }
        wchar_t msg[256]{};
        std::swprintf(msg, std::size(msg), L"Resumed '%ls' in %.0f ms", sess.tree.displayTitle.c_str(), ms);
        SetStatus(msg, false);
        RequestAsyncRefresh();
        if (outResp) { outResp->success = true; outResp->affectedPid = rootPid; outResp->elapsedMs = ms; wcsncpy_s(outResp->message, msg, _TRUNCATE); }
        return true;
    }

    bool HibernateNvme(DWORD optPid, bool forcePin, IpcResponse* outResp = nullptr, bool promoteFrozen = false) {
        if (m_asyncBusy.load()) {
            SetStatus(L"Wait for the active NVMe operation to finish.");
            if (outResp) { outResp->success = false; wcsncpy_s(outResp->message, L"Busy with another NVMe operation.", _TRUNCATE); }
            return false;
        }
        CancelAndJoinBgZeroCommit();

        ProcessTreeInfo tree{};
        std::wstring reason;
        bool alreadyFrozen = false;
        if (optPid != 0 && m_frozen.count(optPid)) {
            if (!promoteFrozen && outResp == nullptr) return ResumeRam(optPid, nullptr);
            tree = m_frozen[optPid].tree;
            alreadyFrozen = true;
        } else {
            bool ok = (optPid != 0)
                ? ProcessTree::ResolveFromPid(optPid, m_cfg.excludedExes, tree, &reason)
                : ProcessTree::ResolveFromForeground(m_cfg.excludedExes, tree, &reason);
            if (!ok) {
                SetStatus(L"Skipped: " + reason, true);
                if (outResp) { outResp->success = false; wcsncpy_s(outResp->message, reason.c_str(), _TRUNCATE); }
                return false;
            }
        }

        if (!alreadyFrozen && !FreezeRam(tree.rootPid, nullptr, false)) return false;

        auto rule = ConfigManager::EffectiveRuleForExe(m_cfg, tree.exeName);
        CaptureOptions opts{};
        opts.pinSlot = forcePin || rule.pinSnapshotDefault;
        opts.zeroCommit = false;
        opts.fastManifestOnly = true;
        opts.backgroundMode = false;
        opts.encryptAesGcm = m_cfg.encryptSnapshots;

        SavedWindowSessionState wsCopy{};
        bool hasWs = m_frozen.count(tree.rootPid) != 0;
        if (hasWs) wsCopy = m_frozen[tree.rootPid].winState;

        auto allPids = CollectAllSuspendedPids(tree.pids);
        bool hybridVram = m_cfg.hybridVramEviction;

        if (outResp != nullptr) {
            VramEvictor::Instance().DemotePriorityFast(allPids);
            CaptureResult cr = m_engine->Capture(tree, opts, hasWs ? &wsCopy : nullptr);
            FinalizeSave(tree, cr, outResp);
            if (cr.success && hybridVram) {
                DWORD rPid = tree.rootPid;
                LUID luid = tree.gpuAdapterLuid;
                std::thread([allPids = std::move(allPids), rPid, luid]() {
                    if (ProcessTree::IsProcessSuspendedInKernel(rPid)) {
                        VramEvictor::Instance().ForceEvictDedicatedVramSweep(allPids, luid, true);
                    }
                }).detach();
            }
            return cr.success;
        }

        m_asyncBusy.store(true);
        SetStatus(L"Suspending '" + tree.displayTitle + L"' to NVMe...");
        HWND target = m_hwnd;
        std::thread([this, target, tree, opts, wsCopy, hasWs, allPids = std::move(allPids), hybridVram]() mutable {
            VramEvictor::Instance().DemotePriorityFast(allPids);
            auto cb = [this, target](uint32_t, const std::wstring& st) {
                { std::lock_guard<std::mutex> lk(m_progMtx); m_progText = st; }
                PostMessageW(target, WM_ASYNC_PROGRESS, 0, 0);
            };
            CaptureResult cr = m_engine->Capture(tree, opts, hasWs ? &wsCopy : nullptr, cb);
            DWORD rPid = tree.rootPid;
            LUID luid = tree.gpuAdapterLuid;
            auto* pl = new AsyncSavePayload{ std::move(tree), std::move(cr) };
            PostMessageW(target, WM_ASYNC_SAVE_DONE, 0, reinterpret_cast<LPARAM>(pl));

            if (hybridVram && ProcessTree::IsProcessSuspendedInKernel(rPid)) {
                VramEvictor::Instance().ForceEvictDedicatedVramSweep(allPids, luid, true);
            }
        }).detach();
        return true;
    }

    void FinalizeSave(const ProcessTreeInfo& tree, const CaptureResult& cr, IpcResponse* outResp) {
        m_asyncBusy.store(false);
        if (cr.actualDiskBytesWritten > 0) {
            m_telemetry.RecordWrite(cr.actualDiskBytesWritten, tree.displayTitle, cr.decommittedBytes > 0);
            m_telemetry.Save();
        }
        if (!cr.success) {
            SetStatus(L"NVMe save failed: " + cr.errorMessage, true);
            if (outResp) { outResp->success = false; wcsncpy_s(outResp->message, cr.errorMessage.c_str(), _TRUNCATE); }
        } else {
            if (m_frozen.count(tree.rootPid)) {
                auto& s = m_frozen[tree.rootPid];
                s.backedByNvme = true;
                s.zeroCommitted = (cr.decommittedBytes > 0);
                s.nvmeSlotId = cr.slotId;
                s.nvmeSlotPath = cr.filePath;
                s.reclaimedRamBytes = cr.rawRamBytes;
                s.decommittedBytes = cr.decommittedBytes;
                s.reclaimedVramBytes = cr.rawVramBytes;
            }
            wchar_t msg[320]{};
            if (cr.decommittedBytes > 0) {
                std::swprintf(msg, std::size(msg),
                              L"Paused '%ls' in %.2f s (Disk %ls, Decommitted %ls, ZeroSkip %ls)",
                              tree.displayTitle.c_str(), cr.elapsedMs / 1000.0,
                              FormatBytes(cr.compressedDiskBytes).c_str(),
                              FormatBytes(cr.decommittedBytes).c_str(),
                              FormatBytes(cr.zeroSkippedBytes).c_str());
            } else if (m_cfg.zeroCommitEnabled && m_cfg.zeroCommitTrigger == ZeroCommitTrigger::PressureOnly) {
                std::swprintf(msg, std::size(msg),
                              L"Paused '%ls' in %.0f ms (Zero-Commit on RAM pressure)",
                              tree.displayTitle.c_str(), cr.elapsedMs);
            } else if (m_cfg.zeroCommitEnabled && m_cfg.zeroCommitDelayMinutes > 0) {
                std::swprintf(msg, std::size(msg),
                              L"Paused '%ls' in %.0f ms (Zero-Commit in %u min)",
                              tree.displayTitle.c_str(), cr.elapsedMs, m_cfg.zeroCommitDelayMinutes);
            } else {
                std::swprintf(msg, std::size(msg),
                              L"Paused '%ls' in %.0f ms",
                              tree.displayTitle.c_str(), cr.elapsedMs);
            }
            SetStatus(msg, false);
            ShowToast(L"Quick Resume Saved", msg);
            if (outResp) {
                outResp->success = true;
                outResp->affectedPid = tree.rootPid;
                outResp->reclaimedBytes = cr.decommittedBytes + cr.rawVramBytes;
                outResp->elapsedMs = cr.elapsedMs;
                wcsncpy_s(outResp->slotId, cr.slotId.c_str(), _TRUNCATE);
                wcsncpy_s(outResp->message, msg, _TRUNCATE);
            }
        }
        RequestAsyncRefresh();

        if (!m_pendingSlotId.empty() || m_pendingRamPid != 0) {
            std::wstring nextSlot = std::move(m_pendingSlotId);
            DWORD nextPid = m_pendingRamPid;
            m_pendingSlotId.clear();
            m_pendingRamPid = 0;
            if (!nextSlot.empty()) RestoreNvme(nextSlot);
            else if (nextPid != 0) ResumeRam(nextPid);
        }
    }

    bool RestoreNvme(const std::wstring& slotId, IpcResponse* outResp = nullptr) {
        if (m_asyncBusy.load()) {
            SetStatus(L"Wait for the active NVMe operation to finish.");
            if (outResp) { outResp->success = false; wcsncpy_s(outResp->message, L"Busy.", _TRUNCATE); }
            return false;
        }
        std::wstring resolvedSlot = slotId;
        CancelAndJoinBgZeroCommit(&resolvedSlot);
        std::wstring restoreTarget = resolvedSlot;
        for (const auto& [_, fs] : m_frozen) {
            if (fs.nvmeSlotId == resolvedSlot && !fs.nvmeSlotPath.empty()) {
                restoreTarget = fs.nvmeSlotPath;
                break;
            }
        }
        if (outResp != nullptr) {
            RestoreResult r = m_engine->Restore(restoreTarget, false, false);
            FinalizeRestore(resolvedSlot, r, outResp);
            return r.success;
        }
        m_asyncBusy.store(true);
        SetStatus(L"Resuming game from NVMe...");
        HWND target = m_hwnd;
        std::thread([this, target, resolvedSlot, restoreTarget]() {
            RestoreResult r = m_engine->Restore(restoreTarget, false, false);
            auto* pl = new AsyncRestorePayload{ resolvedSlot, std::move(r) };
            PostMessageW(target, WM_ASYNC_RESTORE_DONE, 0, reinterpret_cast<LPARAM>(pl));
        }).detach();
        return true;
    }

    void FinalizeRestore(const std::wstring& slotId, const RestoreResult& r, IpcResponse* outResp) {
        m_asyncBusy.store(false);
        if (!r.success) {
            SetStatus(L"Cannot resume: " + r.errorMessage, true);
            if (outResp) { outResp->success = false; wcsncpy_s(outResp->message, r.errorMessage.c_str(), _TRUNCATE); }
            RequestAsyncRefresh();
            return;
        }
        DesktopState::RestoreOnResume(r.windowState);
        std::wstring resumedExe;
        bool wasZeroCommitted = false;
        auto it = m_frozen.find(r.restoredRootPid);
        if (it != m_frozen.end()) {
            resumedExe = it->second.tree.exeName;
            wasZeroCommitted = it->second.zeroCommitted;
            if (it->second.winState.hJobObject) CloseHandle(it->second.winState.hJobObject);
            m_frozen.erase(it);
        }
        for (const auto& sl : m_engine->ListSlots()) {
            if (sl.slotId == slotId && !sl.pinned) {
                if (resumedExe.empty()) resumedExe = sl.exeName;
                if (sl.zeroCommit) wasZeroCommitted = true;
                if (sl.zeroCommit && m_cfg.enableChunkDedupe) m_engine->RetireSlotAsDeltaBase(slotId);
                else m_engine->DeleteSlot(slotId);
                break;
            }
        }
        auto hist = m_arbitrator.NotifyResumed(r.restoredRootPid, GetTickCount64(), resumedExe, wasZeroCommitted);
        if (wasZeroCommitted && !resumedExe.empty()) {
            m_telemetry.SetGameHistory(resumedExe, hist);
            m_telemetry.Save();
        }
        wchar_t msg[256]{};
        std::swprintf(msg, std::size(msg), L"Resumed game in %.0f ms", r.elapsedMs);
        SetStatus(msg, false);
        RequestAsyncRefresh();
        if (outResp) { outResp->success = true; outResp->affectedPid = r.restoredRootPid; outResp->elapsedMs = r.elapsedMs; wcsncpy_s(outResp->message, msg, _TRUNCATE); }
    }

    bool TryAutoSwitchBeforeResume(const std::wstring& targetSlotId, DWORD targetRamPid) {
        if (!m_cfg.autoSuspendOnNewGame || m_asyncBusy.load()) return false;
        DWORD runningPid = 0;
        std::wstring runningExe;
        for (const auto& r : m_rows) {
            if (r.indicator == RowIndicator::GreenRunning && r.rootPid != 0 && r.rootPid != targetRamPid &&
                !m_frozen.count(r.rootPid) && !ProcessTree::IsProcessSuspendedInKernel(r.rootPid)) {
                runningPid = r.rootPid;
                runningExe = r.exeName;
                break;
            }
        }
        if (runningPid == 0) return false;
        auto rule = ConfigManager::EffectiveRuleForExe(m_cfg, runningExe);
        if (rule.preferredMode == SuspendMode::DiskQuickResume) {
            m_pendingSlotId = targetSlotId;
            m_pendingRamPid = targetRamPid;
            if (HibernateNvme(runningPid, false, nullptr, false)) return true;
            m_pendingSlotId.clear();
            m_pendingRamPid = 0;
            return false;
        }
        FreezeRam(runningPid, nullptr, true);
        return false;
    }

    void ActivateRow(int idx) {
        if (idx < 0 || static_cast<size_t>(idx) >= m_rows.size()) return;
        UnifiedRow row = m_rows[static_cast<size_t>(idx)];
        if (row.indicator == RowIndicator::RedUnavailable) {
            if (!row.slotId.empty()) {
                m_engine->DeleteSlot(row.slotId);
                SetStatus(L"Removed pre-restart snapshot entry.");
                RequestAsyncRefresh();
            }
            return;
        }
        if (row.isPausedNvme && !row.slotId.empty()) {
            if (!TryAutoSwitchBeforeResume(row.slotId, 0)) RestoreNvme(row.slotId);
            return;
        }
        if (row.isPausedRam && row.rootPid != 0) {
            if (!TryAutoSwitchBeforeResume(L"", row.rootPid)) ResumeRam(row.rootPid);
            return;
        }
        if (row.rootPid != 0) {
            auto rule = ConfigManager::EffectiveRuleForExe(m_cfg, row.exeName);
            if (rule.preferredMode == SuspendMode::DiskQuickResume) HibernateNvme(row.rootPid, false);
            else FreezeRam(row.rootPid);
        }
    }

    void ExecuteFooterAction(bool secondary) {
        if (m_selectedIdx < 0 || static_cast<size_t>(m_selectedIdx) >= m_rows.size()) return;
        UnifiedRow row = m_rows[static_cast<size_t>(m_selectedIdx)];
        if (row.indicator == RowIndicator::RedUnavailable) {
            if (!secondary && !row.slotId.empty()) {
                m_engine->DeleteSlot(row.slotId);
                SetStatus(L"Removed pre-restart snapshot entry.");
                RequestAsyncRefresh();
            }
            return;
        }
        if (row.isPausedNvme || row.isPausedRam) {
            if (!secondary) {
                ActivateRow(m_selectedIdx);
            } else {
                CancelAndJoinBgZeroCommit();
                if (row.rootPid != 0) {
                    auto it = m_frozen.find(row.rootPid);
                    if (it != m_frozen.end()) {
                        ProcessTree::TerminateTree(it->second.tree.pids);
                        if (it->second.winState.hJobObject) CloseHandle(it->second.winState.hJobObject);
                        m_frozen.erase(it);
                    } else {
                        ProcessTree::TerminateTree({ row.rootPid });
                    }
                }
                if (!row.slotId.empty()) m_engine->DeleteSlot(row.slotId);
                SetStatus(L"Terminated '" + row.title + L"'.");
                RequestAsyncRefresh();
            }
            return;
        }
        if (row.rootPid != 0) {
            if (!secondary) FreezeRam(row.rootPid);
            else HibernateNvme(row.rootPid, false);
        }
    }

    void ApplyRefreshData(const AsyncRefreshPayload& pl) {
        m_lastVramValid = pl.vramValid;
        m_lastVram = pl.vram;
        m_lastStoreBytes = pl.storeBytes;
        m_lastMemValid = pl.memValid;
        m_lastAvailRam = pl.availRam;
        m_lastTotalRam = pl.totalRam;
        m_lastCommitCharge = pl.commitCharge;
        m_lastCommitLimit = pl.commitLimit;
        if (pl.driveInfoValid) m_driveInfo = pl.driveInfo;
        const auto& slots = pl.slots;
        const auto& apps = pl.apps;

        std::vector<UnifiedRow> built;
        std::unordered_map<DWORD, SnapshotSlotSummary> liveSlots;
        for (const auto& s : slots) {
            if (s.state == EntryState::HibernatedLive && s.originalRootPid != 0) liveSlots[s.originalRootPid] = s;
        }

        for (const auto& a : apps) {
            if (m_frozen.count(a.rootPid) || liveSlots.count(a.rootPid)) continue;
            UnifiedRow r{};
            r.title = a.displayTitle;
            r.apiBadge = a.graphicsApi.empty() ? L"App" : a.graphicsApi;
            r.subtitle = L"PID " + std::to_wstring(a.rootPid) + L"  •  Commit " +
                         FormatBytes(a.privateRamBytes) + L"  •  VRAM " + FormatBytes(a.localVramBytes);
            r.stateRight = a.antiCheatBlocked ? L"PROTECTED" : L"RUNNING";
            r.exeName = a.exeName;
            r.fullExePath = a.fullExePath;
            r.rootPid = a.rootPid;
            r.hIcon = GetCachedIcon(a.fullExePath);
            r.indicator = a.antiCheatBlocked ? RowIndicator::RedUnavailable : RowIndicator::GreenRunning;
            built.push_back(std::move(r));
        }

        for (const auto& [pid, s] : m_frozen) {
            UnifiedRow r{};
            r.title = s.tree.displayTitle;
            r.exeName = s.tree.exeName;
            r.fullExePath = s.tree.fullExePath;
            r.rootPid = pid;
            r.slotId = s.nvmeSlotId;
            r.hIcon = GetCachedIcon(s.tree.fullExePath);
            r.indicator = RowIndicator::YellowPaused;
            r.isPausedNvme = s.backedByNvme;
            r.isPausedRam = !s.backedByNvme;
            r.isPinned = s.isPinned;
            r.apiBadge = s.backedByNvme ? L"NVMe" : L"RAM";
            if (s.zeroCommitted) {
                r.subtitle = L"Zero-Commit  •  Decommitted " + FormatBytes(s.decommittedBytes) +
                             L"  •  VRAM " + FormatBytes(s.reclaimedVramBytes);
                r.stateRight = L"NVME 0W";
            } else if (m_bgRunning.load() && m_bgTargetPid == pid) {
                r.subtitle = L"Offloading to NVMe (Zero-Commit)  •  Double-click to resume";
                r.stateRight = L"OFFLOADING";
            } else if (s.canZeroCommit && m_cfg.zeroCommitEnabled) {
                r.subtitle = L"Instant Pause  •  PID " + std::to_wstring(pid) + L"  •  VRAM " + FormatBytes(s.reclaimedVramBytes);
                r.stateRight = L"INSTANT";
            } else {
                r.subtitle = L"Paused in RAM  •  PID " + std::to_wstring(pid);
                r.stateRight = L"RAM";
            }
            built.push_back(std::move(r));
        }

        for (const auto& sl : slots) {
            if (sl.state == EntryState::HibernatedLive && m_frozen.count(sl.originalRootPid)) continue;
            UnifiedRow r{};
            r.title = sl.displayTitle;
            r.exeName = sl.exeName;
            r.fullExePath = sl.fullExePath;
            r.slotId = sl.slotId;
            r.rootPid = sl.originalRootPid;
            r.hIcon = GetCachedIcon(sl.fullExePath);
            r.isPinned = sl.pinned;
            if (sl.state == EntryState::HibernatedLive) {
                r.indicator = RowIndicator::YellowPaused;
                r.isPausedNvme = true;
                r.apiBadge = L"NVMe";
                r.subtitle = L"Paused on NVMe  •  Disk " + FormatBytes(sl.compressedDiskBytes);
                r.stateRight = sl.zeroCommit ? L"NVME 0W" : L"NVME";
            } else {
                r.indicator = RowIndicator::RedUnavailable;
                r.apiBadge = L"RESET";
                r.subtitle = L"OS restarted or exited (click Clear Entry to remove)";
                r.stateRight = L"INVALID";
            }
            built.push_back(std::move(r));
        }

        m_rows = std::move(built);
        if (m_rows.empty()) m_selectedIdx = -1;
        else if (m_selectedIdx < 0 || static_cast<size_t>(m_selectedIdx) >= m_rows.size()) m_selectedIdx = 0;

        InvalidateMain();
        if (m_hOverlay && IsWindowVisible(m_hOverlay)) RenderOverlay(false);

        if (!m_asyncBusy.load() && !m_bgRunning.load() &&
            (m_cfg.autoSuspendOnNewGame || m_cfg.vramBudgetAutoEvict || m_cfg.idleAutoSuspendEnabled ||
             (m_cfg.zeroCommitEnabled && !m_frozen.empty()))) {
            ArbitratorSnapshot snap{};
            snap.nowTickMs = GetTickCount64();
            snap.nowUnixSec = static_cast<uint64_t>(std::time(nullptr));
            snap.vramInfoValid = pl.vramValid;
            snap.freeVramBytes = pl.vram.freeBytes;
            snap.memInfoValid = m_lastMemValid;
            snap.availPhysRamBytes = m_lastAvailRam;
            snap.totalPhysRamBytes = m_lastTotalRam;
            snap.commitChargeBytes = m_lastCommitCharge;
            snap.commitLimitBytes = m_lastCommitLimit;
            if (HWND fg = GetForegroundWindow()) GetWindowThreadProcessId(fg, &snap.foregroundPid);
            for (const auto& a : apps) {
                if (!m_frozen.count(a.rootPid) && !ProcessTree::IsProcessSuspendedInKernel(a.rootPid)) snap.runningGames.push_back(a);
            }
            for (const auto& [pid, s] : m_frozen) {
                if (!s.backedByNvme) snap.ramFrozenSlots.push_back({ pid, s.frozenAtTickMs, s.tree.exeName });
                snap.suspendedSlots.push_back({
                    pid, s.frozenAtTickMs, s.tree.exeName, s.tree.displayTitle,
                    s.zeroCommitted, s.canZeroCommit
                });
            }
            for (const auto& act : m_arbitrator.Evaluate(m_cfg, snap)) {
                if (act.targetPid == 0) continue;
                SetStatus(act.reason, false);
                if (act.kind == ArbitratorActionKind::DeferredZeroCommit) {
                    StartBgZeroCommit(act.targetPid);
                } else if (act.kind == ArbitratorActionKind::EvictRamSlotToDisk) {
                    ShowToast(L"Smart Arbitrator", act.reason);
                    if (!StartBgZeroCommit(act.targetPid)) {
                        HibernateNvme(act.targetPid, false, nullptr, true);
                    }
                } else if (act.mode == SuspendMode::DiskQuickResume) {
                    ShowToast(L"Smart Arbitrator", act.reason);
                    HibernateNvme(act.targetPid, false, nullptr, false);
                } else {
                    ShowToast(L"Smart Arbitrator", act.reason);
                    FreezeRam(act.targetPid, nullptr, true);
                }
                break;
            }
        }
    }

    void RequestAsyncRefresh() {
        if (!m_running.load() || m_refreshBusy.exchange(true)) return;
        HWND target = m_hwnd;
        auto excl = m_cfg.excludedExes;
        bool only3d = !m_cfg.showDesktopGpuApps;
        std::wstring dir = m_cfg.snapshotDir;
        uint64_t budget = m_cfg.maxStoreBytes;
        uint64_t nowTick = GetTickCount64();
        bool needDriveRefresh = (m_lastDriveQueryTickMs == 0) || (nowTick - m_lastDriveQueryTickMs >= 60'000ULL);
        if (needDriveRefresh) m_lastDriveQueryTickMs = nowTick;

        struct WsTrimTarget {
            DWORD              rootPid;
            std::vector<DWORD> pids;
        };
        std::vector<WsTrimTarget> retrimTargets;
        if (!m_frozen.empty() && !m_asyncBusy.load() && !m_bgRunning.load()) {
            uint64_t now = GetTickCount64();
            if (m_lastWsRetrimTickMs == 0 || (now - m_lastWsRetrimTickMs) >= 30'000ULL) {
                m_lastWsRetrimTickMs = now;
                DWORD bgPid = m_bgTargetPid;
                for (const auto& [pid, s] : m_frozen) {
                    if (pid != 0 && pid != bgPid && !s.tree.pids.empty()) {
                        retrimTargets.push_back({ pid, s.tree.pids });
                    }
                }
            }
        }

        std::thread([this, target, excl = std::move(excl), only3d, dir, budget, needDriveRefresh, retrimTargets = std::move(retrimTargets)]() {
            for (const auto& rt : retrimTargets) {
                if (!ProcessTree::IsProcessSuspendedInKernel(rt.rootPid)) continue;
                uint64_t totalWs = 0;
                for (DWORD p : rt.pids) {
                    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p);
                    if (hp) {
                        PROCESS_MEMORY_COUNTERS pmc{ sizeof(pmc) };
                        if (GetProcessMemoryInfo(hp, &pmc, sizeof(pmc))) totalWs += pmc.WorkingSetSize;
                        CloseHandle(hp);
                    }
                }
                if (totalWs > (32ULL * 1024 * 1024)) {
                    ProcessTree::TrimWorkingSets(rt.pids);
                }
            }

            auto* pl = new AsyncRefreshPayload();
            SnapshotEngine eng(dir, budget);
            pl->slots = eng.ListSlots();
            pl->storeBytes = eng.GetTotalStoreBytesUsed();
            pl->apps = ProcessTree::EnumerateActiveApps(excl, only3d);
            pl->vramValid = VramEvictor::Instance().QuerySystemBudget(pl->vram);

            MEMORYSTATUSEX ms{ sizeof(ms) };
            PERFORMANCE_INFORMATION pi{ sizeof(pi) };
            if (GlobalMemoryStatusEx(&ms) && GetPerformanceInfo(&pi, sizeof(pi))) {
                pl->memValid = true;
                pl->availRam = ms.ullAvailPhys;
                pl->totalRam = ms.ullTotalPhys;
                pl->commitCharge = static_cast<uint64_t>(pi.CommitTotal) * pi.PageSize;
                pl->commitLimit = static_cast<uint64_t>(pi.CommitLimit) * pi.PageSize;
            }
            if (needDriveRefresh) {
                pl->driveInfoValid = true;
                pl->driveInfo = QueryDriveHealthForPath(dir);
            }
            if (!m_running.load() || !PostMessageW(target, WM_ASYNC_REFRESH_DONE, 0, reinterpret_cast<LPARAM>(pl))) {
                delete pl;
                m_refreshBusy.store(false);
            }
        }).detach();
    }

    void RehydrateSessions() {
        for (auto& rec : m_engine->RecoverLiveSessions()) {
            FrozenSession s{};
            s.tree.rootPid = rec.windowState.rootPid;
            s.tree.exeName = rec.exeName;
            s.tree.fullExePath = rec.fullExePath;
            s.tree.displayTitle = rec.displayTitle;
            s.tree.createTime100ns = rec.createTime100ns;
            s.tree.pids = rec.windowState.suspendedPids;
            s.tree.gpuAdapterLuid = rec.gpuAdapterLuid;
            s.winState = rec.windowState;
            s.nvmeSlotId = rec.slotId;
            s.reclaimedRamBytes = rec.rawRamBytes;
            s.decommittedBytes = rec.decommittedBytes;
            s.reclaimedVramBytes = rec.rawVramBytes;
            s.frozenAtTickMs = GetTickCount64();
            s.backedByNvme = true;
            s.zeroCommitted = rec.zeroCommit;
            s.isPinned = rec.pinned;
            m_frozen[s.tree.rootPid] = std::move(s);
        }
    }

    void RenderMainD2D(HWND hwnd, HDC printDc = nullptr, ID2D1RenderTarget* customRt = nullptr) {
        if (!m_d2dFactory) return;
        RECT rc{};
        UINT pxW = 1, pxH = 1;
        if (customRt) {
            D2D1_SIZE_U sz = customRt->GetPixelSize();
            pxW = (std::max)(1u, sz.width);
            pxH = (std::max)(1u, sz.height);
        } else {
            GetClientRect(hwnd, &rc);
            pxW = static_cast<UINT>((std::max)(1L, rc.right - rc.left));
            pxH = static_cast<UINT>((std::max)(1L, rc.bottom - rc.top));
        }

        ID2D1DCRenderTarget* tmpDcRt = nullptr;
        std::unordered_map<std::wstring, ID2D1Bitmap*> tmpBmpCache;
        ID2D1RenderTarget* rt = customRt;
        if (!rt && printDc) {
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
            if (SUCCEEDED(m_d2dFactory->CreateDCRenderTarget(&props, &tmpDcRt)) && tmpDcRt) {
                UINT dpi = GetDpiForWindow(hwnd);
                tmpDcRt->SetDpi(static_cast<float>(dpi), static_cast<float>(dpi));
                tmpDcRt->BindDC(printDc, &rc);
                rt = tmpDcRt;
            }
        } else if (!rt) {
            if (!m_mainRt) {
                m_d2dFactory->CreateHwndRenderTarget(
                    D2D1::RenderTargetProperties(),
                    D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(pxW, pxH)),
                    &m_mainRt);
                if (m_mainRt) {
                    UINT dpi = GetDpiForWindow(hwnd);
                    m_mainRt->SetDpi(static_cast<float>(dpi), static_cast<float>(dpi));
                }
            } else {
                D2D1_SIZE_U cur = m_mainRt->GetPixelSize();
                if (cur.width != pxW || cur.height != pxH) {
                    m_mainRt->Resize(D2D1::SizeU(pxW, pxH));
                }
            }
            rt = m_mainRt;
        }
        if (!rt) return;

        auto& bmpCache = (printDc || customRt) ? tmpBmpCache : m_mainBmpCache;
        float sc = DpiScale();
        if (customRt) {
            float dx = 96.0f, dy = 96.0f;
            customRt->GetDpi(&dx, &dy);
            sc = dx / 96.0f;
        }
        float w = static_cast<float>(pxW) / sc;
        float h = static_cast<float>(pxH) / sc;

        rt->BeginDraw();
        rt->Clear(ToD2D(kWindowBg));

        ID2D1SolidColorBrush* br = nullptr;
        rt->CreateSolidColorBrush(ToD2D(kTextPrimary), &br);
        if (!br) { rt->EndDraw(); if (tmpDcRt) tmpDcRt->Release(); return; }

        // 1. Custom 32px Win32 Title Bar
        DrawTitleBar(rt, br, m_fmts, w, L"Quick-Resume-Windows v2",
                     true, IsZoomed(hwnd) != FALSE, m_hoverCap,
                     m_rcCapMin, m_rcCapMax, m_rcCapClose);

        // 2. Header & Utility Toolbar (y = 32..76, 44px height)
        constexpr float kToolTop = 32.0f;
        constexpr float kToolH   = 44.0f;
        constexpr float kToolBot = kToolTop + kToolH;
        br->SetColor(ToD2D(kBorderChrome));
        rt->DrawLine(D2D1::Point2F(0.0f, kToolBot - 0.5f), D2D1::Point2F(w, kToolBot - 0.5f), br, 1.0f);

        float btnH = 26.0f;
        float btnY = kToolTop + (kToolH - btnH) * 0.5f;
        float rightX = w - 16.0f;
        m_rcBtnOptions = D2D1::RectF(rightX - 72.0f, btnY, rightX, btnY + btnH);
        rightX = m_rcBtnOptions.left - 6.0f;
        m_rcBtnPowerS4 = D2D1::RectF(rightX - 64.0f, btnY, rightX, btnY + btnH);
        rightX = m_rcBtnPowerS4.left - 6.0f;
        m_rcBtnRefresh = D2D1::RectF(rightX - 68.0f, btnY, rightX, btnY + btnH);

        DrawUtilityButton(rt, br, m_fmts, m_rcBtnRefresh, L"Refresh", m_hoverUtilBtn == 0, m_pressTarget == 1);
        DrawUtilityButton(rt, br, m_fmts, m_rcBtnPowerS4, L"0W S4",   m_hoverUtilBtn == 1, m_pressTarget == 2);
        DrawUtilityButton(rt, br, m_fmts, m_rcBtnOptions, L"Options", m_hoverUtilBtn == 2, m_pressTarget == 3);

        if (m_fmts.tfHeader) {
            br->SetColor(ToD2D(kTextPrimary));
            rt->DrawTextW(L"Quick-Resume", 12, m_fmts.tfHeader,
                                D2D1::RectF(16.0f, kToolTop, 132.0f, kToolBot), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        float pillX = 128.0f;
        float pillY = kToolTop + (kToolH - 20.0f) * 0.5f;
        std::wstring hkTxt = FormatHotkey(m_cfg.overlayHotkeyMods, m_cfg.overlayHotkeyVk);
        if (pillX + 90.0f < m_rcBtnRefresh.left) {
            pillX += DrawPill(rt, br, m_fmts, pillX, pillY, 20.0f, hkTxt, kTextSecondary, kSlotBg, kBorderSlot, true) + 6.0f;
        }
        if (m_lastVramValid && pillX + 120.0f < m_rcBtnRefresh.left) {
            wchar_t vbuf[48]{};
            std::swprintf(vbuf, std::size(vbuf), L"VRAM %ls free", FormatBytes(m_lastVram.freeBytes).c_str());
            DrawPill(rt, br, m_fmts, pillX, pillY, 20.0f, vbuf, kTextMuted, kSlotBg, kBorderSlot, true);
        }

        // 3. Persistent Bottom Status Bar (24px height)
        constexpr float kStatusH = 24.0f;
        float statusTop = h - kStatusH;
        br->SetColor(ToD2D(kTitleStatusBar));
        rt->FillRectangle(D2D1::RectF(0.0f, statusTop, w, h), br);
        br->SetColor(ToD2D(kBorderChrome));
        rt->DrawLine(D2D1::Point2F(0.0f, statusTop + 0.5f), D2D1::Point2F(w, statusTop + 0.5f), br, 1.0f);

        std::wstring rightStat;
        if (m_bgRunning.load()) {
            rightStat = L"Offloading Zero-Commit...";
        } else {
            wchar_t sbuf[96]{};
            std::wstring todayStr = FormatBytes(m_telemetry.GetTodayBytes());
            if (!m_cfg.zeroCommitEnabled) {
                std::swprintf(sbuf, std::size(sbuf), L"ZC Off  •  Today %ls  •  NVMe %ls",
                              todayStr.c_str(), FormatBytes(m_lastStoreBytes).c_str());
            } else if (m_cfg.zeroCommitTrigger == ZeroCommitTrigger::PressureOnly) {
                std::swprintf(sbuf, std::size(sbuf), L"ZC Pressure  •  Today %ls  •  NVMe %ls",
                              todayStr.c_str(), FormatBytes(m_lastStoreBytes).c_str());
            } else {
                std::swprintf(sbuf, std::size(sbuf), L"ZC %um  •  Today %ls  •  NVMe %ls",
                              m_cfg.zeroCommitDelayMinutes, todayStr.c_str(), FormatBytes(m_lastStoreBytes).c_str());
            }
            rightStat = sbuf;
        }
        float rightStatW = MeasureTextWidth(m_dwFactory, m_fmts.tfMono, rightStat) + 12.0f;
        if (m_fmts.tfMono) {
            br->SetColor(ToD2D(m_bgRunning.load() ? kPrimaryBlue : kTextMuted));
            rt->DrawTextW(rightStat.c_str(), static_cast<UINT32>(rightStat.size()), m_fmts.tfMono,
                                D2D1::RectF(w - 12.0f - rightStatW, statusTop, w - 12.0f, h), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        if (m_fmts.tfStatus) {
            br->SetColor(ToD2D(m_statusErr ? kSecondaryCoral : kTextStatus));
            rt->DrawTextW(m_statusText.c_str(), static_cast<UINT32>(m_statusText.size()), m_fmts.tfStatus,
                                D2D1::RectF(12.0f, statusTop, w - 20.0f - rightStatW, h), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // 4. Quick-Action Footer Card
        constexpr float kFooterH = 56.0f;
        float footerTop = statusTop - 16.0f - kFooterH;
        D2D1_RECT_F footerRc = D2D1::RectF(16.0f, footerTop, w - 16.0f, footerTop + kFooterH);
        br->SetColor(ToD2D(kPanelBg));
        rt->FillRoundedRectangle(D2D1::RoundedRect(footerRc, 5.0f, 5.0f), br);
        br->SetColor(ToD2D(kBorderPanel));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(footerRc.left + 0.5f, footerRc.top + 0.5f, footerRc.right - 0.5f, footerRc.bottom - 0.5f), 5.0f, 5.0f), br, 1.0f);

        bool hasSel = (m_selectedIdx >= 0 && static_cast<size_t>(m_selectedIdx) < m_rows.size());
        m_rcFooterPrimary = {};
        m_rcFooterSecondary = {};
        float ctaY = footerTop + (kFooterH - 28.0f) * 0.5f;

        if (hasSel) {
            const auto& sel = m_rows[static_cast<size_t>(m_selectedIdx)];
            float ctaRight = footerRc.right - 12.0f;

            if (sel.indicator == RowIndicator::RedUnavailable) {
                m_rcFooterPrimary = D2D1::RectF(ctaRight - 124.0f, ctaY, ctaRight, ctaY + 28.0f);
                DrawPrimaryCta(rt, br, m_fmts, m_rcFooterPrimary, L"[ Clear Entry ]",
                               m_hoverFooterBtn == 0, m_pressTarget == 4);
                ctaRight = m_rcFooterPrimary.left - 8.0f;
            } else if (sel.isPausedNvme || sel.isPausedRam) {
                m_rcFooterSecondary = D2D1::RectF(ctaRight - 116.0f, ctaY, ctaRight, ctaY + 28.0f);
                m_rcFooterPrimary   = D2D1::RectF(m_rcFooterSecondary.left - 8.0f - 128.0f, ctaY, m_rcFooterSecondary.left - 8.0f, ctaY + 28.0f);
                DrawPrimaryCta(rt, br, m_fmts, m_rcFooterPrimary, L"[ Resume Game ]",
                               m_hoverFooterBtn == 0, m_pressTarget == 4);
                DrawSecondaryCta(rt, br, m_fmts, m_rcFooterSecondary, L"[ Terminate ]",
                                 m_hoverFooterBtn == 1, m_pressTarget == 5);
                ctaRight = m_rcFooterPrimary.left - 12.0f;
            } else {
                m_rcFooterSecondary = D2D1::RectF(ctaRight - 148.0f, ctaY, ctaRight, ctaY + 28.0f);
                m_rcFooterPrimary   = D2D1::RectF(m_rcFooterSecondary.left - 8.0f - 142.0f, ctaY, m_rcFooterSecondary.left - 8.0f, ctaY + 28.0f);
                DrawPrimaryCta(rt, br, m_fmts, m_rcFooterPrimary, L"[ Suspend to RAM ]",
                               m_hoverFooterBtn == 0, m_pressTarget == 4, sel.indicator == RowIndicator::RedUnavailable);
                DrawSecondaryCta(rt, br, m_fmts, m_rcFooterSecondary, L"[ Suspend to Disk ]",
                                 m_hoverFooterBtn == 1, m_pressTarget == 5, sel.indicator == RowIndicator::RedUnavailable);
                ctaRight = m_rcFooterPrimary.left - 12.0f;
            }

            if (m_fmts.tfPill) {
                br->SetColor(ToD2D(kTextMuted));
                rt->DrawTextW(L"SELECTED TARGET", 15, m_fmts.tfMono,
                                    D2D1::RectF(footerRc.left + 12.0f, footerTop + 8.0f, ctaRight, footerTop + 22.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            if (m_fmts.tfSection) {
                br->SetColor(ToD2D(kTextPrimary));
                rt->DrawTextW(sel.title.c_str(), static_cast<UINT32>(sel.title.size()), m_fmts.tfSection,
                                    D2D1::RectF(footerRc.left + 12.0f, footerTop + 24.0f, ctaRight, footerTop + 46.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        } else {
            if (m_fmts.tfMono) {
                br->SetColor(ToD2D(kTextMuted));
                rt->DrawTextW(L"Select a game card above or press Ctrl+Alt+G to quick-suspend.", 61, m_fmts.tfMono,
                                    D2D1::RectF(footerRc.left + 12.0f, footerTop, footerRc.right - 12.0f, footerTop + kFooterH), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        // 5. Entity Cards Stack (y = kToolBot + 14 .. footerTop - 10)
        m_rcListViewport = D2D1::RectF(16.0f, kToolBot + 14.0f, w - 16.0f, (std::max)(kToolBot + 24.0f, footerTop - 10.0f));
        m_rowRects.clear();

        constexpr float kCardH   = 64.0f;
        constexpr float kCardGap = 10.0f;
        float viewH = m_rcListViewport.bottom - m_rcListViewport.top;
        float contentH = m_rows.empty() ? 0.0f : (static_cast<float>(m_rows.size()) * kCardH + static_cast<float>(m_rows.size() - 1) * kCardGap);
        m_maxScrollDip = (std::max)(0.0f, contentH - viewH);
        m_scrollDip = std::clamp(m_scrollDip, 0.0f, m_maxScrollDip);

        rt->PushAxisAlignedClip(m_rcListViewport, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        if (m_rows.empty()) {
            D2D1_RECT_F emptyRc = D2D1::RectF(m_rcListViewport.left, m_rcListViewport.top, m_rcListViewport.right,
                                              (std::min)(m_rcListViewport.bottom, m_rcListViewport.top + 88.0f));
            br->SetColor(ToD2D(kPanelBg));
            rt->FillRoundedRectangle(D2D1::RoundedRect(emptyRc, 5.0f, 5.0f), br);
            br->SetColor(ToD2D(kBorderPanel));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(emptyRc.left + 0.5f, emptyRc.top + 0.5f, emptyRc.right - 0.5f, emptyRc.bottom - 0.5f), 5.0f, 5.0f), br, 1.0f);
            if (m_fmts.tfMonoCenter) {
                br->SetColor(ToD2D(kTextMuted));
                const wchar_t* msg = L"No DirectX or Vulkan games detected.\nLaunch a game or press Ctrl+Alt+G to open the Quick-Resume overlay.";
                rt->DrawTextW(msg, static_cast<UINT32>(wcslen(msg)), m_fmts.tfMonoCenter, emptyRc, br);
            }
        } else {
            DWORD fgPid = 0;
            if (HWND fg = GetForegroundWindow()) GetWindowThreadProcessId(fg, &fgPid);
            uint64_t nowMs = GetTickCount64();
            float cardRight = m_maxScrollDip > 0.5f ? (m_rcListViewport.right - 8.0f) : m_rcListViewport.right;

            for (size_t i = 0; i < m_rows.size(); ++i) {
                float y = m_rcListViewport.top + static_cast<float>(i) * (kCardH + kCardGap) - m_scrollDip;
                D2D1_RECT_F cardRc = D2D1::RectF(m_rcListViewport.left, y, cardRight, y + kCardH);
                m_rowRects.push_back(cardRc);
                if (cardRc.bottom < m_rcListViewport.top || cardRc.top > m_rcListViewport.bottom) continue;

                const auto& r = m_rows[i];
                bool isSel = (static_cast<int>(i) == m_selectedIdx);
                bool isHov = (static_cast<int>(i) == m_hoverRowIdx);

                br->SetColor(ToD2D(isSel ? kCardSelectedBg : (isHov ? kCardHoverBg : kPanelBg)));
                rt->FillRoundedRectangle(D2D1::RoundedRect(cardRc, 5.0f, 5.0f), br);
                br->SetColor(ToD2D(isSel ? kPrimaryBlue : kBorderPanel));
                rt->DrawRoundedRectangle(D2D1::RoundedRect(
                    D2D1::RectF(cardRc.left + 0.5f, cardRc.top + 0.5f, cardRc.right - 0.5f, cardRc.bottom - 0.5f), 5.0f, 5.0f), br, 1.0f);

                // 36x36 rounded icon slot (#141517, 1px #34383F, 6px radius)
                float ix = cardRc.left + 12.0f;
                float iy = cardRc.top + (kCardH - 36.0f) * 0.5f;
                D2D1_RECT_F iconSlot = D2D1::RectF(ix, iy, ix + 36.0f, iy + 36.0f);
                br->SetColor(ToD2D(kTitleStatusBar));
                rt->FillRoundedRectangle(D2D1::RoundedRect(iconSlot, 6.0f, 6.0f), br);
                br->SetColor(ToD2D(kBorderSlot));
                rt->DrawRoundedRectangle(D2D1::RoundedRect(
                    D2D1::RectF(iconSlot.left + 0.5f, iconSlot.top + 0.5f, iconSlot.right - 0.5f, iconSlot.bottom - 0.5f), 6.0f, 6.0f), br, 1.0f);
                if (r.hIcon) {
                    if (ID2D1Bitmap* bmp = GetCachedBitmap(rt, bmpCache, r.fullExePath, r.hIcon)) {
                        rt->DrawBitmap(bmp, D2D1::RectF(ix + 4.0f, iy + 4.0f, ix + 32.0f, iy + 32.0f));
                    }
                }

                // Right-aligned state readout + 8px status dot
                std::wstring rightLabel = r.stateRight;
                if (r.indicator == RowIndicator::GreenRunning && m_cfg.idleAutoSuspendEnabled && m_cfg.idleAutoSuspendMinutes > 0 && r.rootPid != 0) {
                    if (fgPid == r.rootPid) rightLabel = L"ACTIVE";
                    else {
                        uint64_t totMs = static_cast<uint64_t>(m_cfg.idleAutoSuspendMinutes) * 60'000ULL;
                        uint64_t unfMs = m_arbitrator.GetUnfocusedDurationMs(r.rootPid, nowMs);
                        uint64_t remSec = ((totMs > unfMs) ? (totMs - unfMs) : 0ULL) / 1000ULL;
                        wchar_t tbuf[32]{};
                        std::swprintf(tbuf, std::size(tbuf), L"IDLE %llu:%02llu", remSec / 60ULL, remSec % 60ULL);
                        rightLabel = tbuf;
                    }
                } else if (r.indicator == RowIndicator::YellowPaused && !r.stateRight.empty() && r.stateRight == L"INSTANT" && m_cfg.zeroCommitEnabled) {
                    auto fIt = m_frozen.find(r.rootPid);
                    if (fIt != m_frozen.end() && !fIt->second.zeroCommitted && fIt->second.canZeroCommit) {
                        uint64_t cdSec = m_arbitrator.GetCooldownRemainingSec(m_cfg, fIt->second.tree.exeName, static_cast<uint64_t>(std::time(nullptr)));
                        if (cdSec > 0) {
                            wchar_t cbuf[32]{};
                            if (cdSec >= 3600ULL) std::swprintf(cbuf, std::size(cbuf), L"CD %lluh%02llum", cdSec / 3600ULL, (cdSec % 3600ULL) / 60ULL);
                            else std::swprintf(cbuf, std::size(cbuf), L"CD %llum", (cdSec + 59ULL) / 60ULL);
                            rightLabel = cbuf;
                        } else if (m_cfg.zeroCommitTrigger == ZeroCommitTrigger::PressureOnly) {
                            rightLabel = L"PRESSURE";
                        } else if (m_cfg.zeroCommitDelayMinutes > 0) {
                            uint64_t delayMs = m_arbitrator.GetEffectiveZeroCommitDelayMs(m_cfg, fIt->second.tree.exeName);
                            uint64_t elapsed = (nowMs >= fIt->second.frozenAtTickMs) ? (nowMs - fIt->second.frozenAtTickMs) : 0ULL;
                            if (elapsed < delayMs) {
                                uint64_t remSec = (delayMs - elapsed) / 1000ULL;
                                wchar_t zbuf[32]{};
                                std::swprintf(zbuf, std::size(zbuf), L"ZC %llu:%02llu", remSec / 60ULL, remSec % 60ULL);
                                rightLabel = zbuf;
                            } else {
                                rightLabel = L"ZC QUEUED";
                            }
                        }
                    }
                }

                float dotCx = cardRc.right - 16.0f;
                float dotCy = cardRc.top + kCardH * 0.5f;
                COLORREF dotCol = (r.indicator == RowIndicator::GreenRunning) ? kStatusRunning :
                                  (r.indicator == RowIndicator::YellowPaused) ? kStatusPaused : kSecondaryCoral;
                br->SetColor(ToD2D(dotCol));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotCx, dotCy), 4.0f, 4.0f), br);

                float rw = MeasureTextWidth(m_dwFactory, m_fmts.tfMono, rightLabel) + 6.0f;
                float textRight = dotCx - 10.0f - rw;
                if (m_fmts.tfMono) {
                    br->SetColor(ToD2D(kTextMuted));
                    rt->DrawTextW(rightLabel.c_str(), static_cast<UINT32>(rightLabel.size()), m_fmts.tfMono,
                                        D2D1::RectF(textRight, cardRc.top, dotCx - 10.0f, cardRc.bottom), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }

                // Title + API & PIN pills + Mono subtitle
                float tx = ix + 36.0f + 12.0f;
                float pillsW = 0.0f;
                if (!r.apiBadge.empty()) pillsW += MeasureTextWidth(m_dwFactory, m_fmts.tfPill, r.apiBadge) + 18.0f;
                if (r.isPinned)          pillsW += MeasureTextWidth(m_dwFactory, m_fmts.tfPill, L"PIN") + 18.0f;

                float titleMaxW = (std::max)(80.0f, (textRight - 8.0f) - tx - pillsW);
                float titleW = (std::min)(titleMaxW, MeasureTextWidth(m_dwFactory, m_fmts.tfCardTitle, r.title) + 2.0f);
                if (m_fmts.tfCardTitle) {
                    br->SetColor(ToD2D(kTextPrimary));
                    rt->DrawTextW(r.title.c_str(), static_cast<UINT32>(r.title.size()), m_fmts.tfCardTitle,
                                        D2D1::RectF(tx, cardRc.top + 11.0f, tx + titleW, cardRc.top + 31.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
                float px = tx + titleW + 8.0f;
                if (!r.apiBadge.empty() && px + 30.0f < textRight) {
                    px += DrawPill(rt, br, m_fmts, px, cardRc.top + 12.0f, 18.0f, r.apiBadge, kTextSecondary, kSlotBg, kBorderSlot) + 6.0f;
                }
                if (r.isPinned && px + 30.0f < textRight) {
                    DrawPill(rt, br, m_fmts, px, cardRc.top + 12.0f, 18.0f, L"PIN", kPrimaryBlue, kSlotBg, kPrimaryBlue);
                }
                if (m_fmts.tfMono) {
                    br->SetColor(ToD2D(r.indicator == RowIndicator::RedUnavailable ? kSecondaryCoral : kTextSecondary));
                    rt->DrawTextW(r.subtitle.c_str(), static_cast<UINT32>(r.subtitle.size()), m_fmts.tfMono,
                                        D2D1::RectF(tx, cardRc.top + 34.0f, textRight - 8.0f, cardRc.top + 54.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }

            // Thin 4px custom scrollbar
            if (m_maxScrollDip > 0.5f && contentH > 0.0f) {
                float thumbH = (std::max)(24.0f, viewH * (viewH / contentH));
                float thumbY = m_rcListViewport.top + (viewH - thumbH) * (m_scrollDip / m_maxScrollDip);
                br->SetColor(ToD2D(kBorderControl));
                rt->FillRoundedRectangle(D2D1::RoundedRect(
                    D2D1::RectF(m_rcListViewport.right - 4.0f, thumbY, m_rcListViewport.right, thumbY + thumbH), 2.0f, 2.0f), br);
            }
        }
        rt->PopAxisAlignedClip();

        // Outer 1px window frame border (#2E3238)
        br->SetColor(ToD2D(kBorderPanel));
        rt->DrawRectangle(D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f), br, 1.0f);

        br->Release();
        HRESULT hrEnd = rt->EndDraw();
        if (tmpDcRt) {
            ClearBmpCache(tmpBmpCache);
            tmpDcRt->Release();
        } else if (customRt) {
            ClearBmpCache(tmpBmpCache);
        } else if (hrEnd == D2DERR_RECREATE_TARGET) {
            ClearBmpCache(m_mainBmpCache);
            m_mainRt->Release();
            m_mainRt = nullptr;
        }
    }

    // Floating Layered Overlay (DESIGN.md Section 6: 255 SourceConstantAlpha, 78% Panel Fill, 100% Crisp Text/Buttons, 10px above taskbar)
    void RenderOverlay(bool showAndFocus) {
        if (!m_hOverlay || !m_d2dFactory) return;
        m_ovRows.clear();
        for (const auto& r : m_rows) {
            if (r.indicator == RowIndicator::YellowPaused) m_ovRows.push_back(r);
        }
        int total = static_cast<int>(m_ovRows.size());
        if (m_ovScrollIdx > (std::max)(0, total - 4)) m_ovScrollIdx = (std::max)(0, total - 4);
        int vis = (std::min)(4, total - m_ovScrollIdx);

        HMONITOR hm = MonitorFromWindow(m_ovTargetHwnd ? m_ovTargetHwnd : m_hwnd, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{ sizeof(mi) };
        GetMonitorInfoW(hm, &mi);

        UINT dpi = GetDpiForWindow(m_hwnd ? m_hwnd : m_hOverlay);
        float sc = static_cast<float>(dpi) / 96.0f;

        constexpr float kDipW = 640.0f;
        constexpr float kDipH = 152.0f;
        int physW = MulDiv(static_cast<int>(kDipW), static_cast<int>(dpi), 96);
        int physH = MulDiv(static_cast<int>(kDipH), static_cast<int>(dpi), 96);

        HDC screenDc = GetDC(nullptr);
        HDC memDc = CreateCompatibleDC(screenDc);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = physW;
        bmi.bmiHeader.biHeight = -physH;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP dib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(memDc, dib);

        if (!m_ovRt) {
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            m_d2dFactory->CreateDCRenderTarget(&props, &m_ovRt);
        }

        if (m_ovRt) {
            m_ovRt->SetDpi(static_cast<float>(dpi), static_cast<float>(dpi));
            RECT bindRc{ 0, 0, physW, physH };
            m_ovRt->BindDC(memDc, &bindRc);
            m_ovRt->BeginDraw();
            m_ovRt->Clear(D2D1::ColorF(0, 0, 0, 0));

            ID2D1SolidColorBrush* br = nullptr;
            m_ovRt->CreateSolidColorBrush(ToD2D(kTextPrimary), &br);
            if (br) {
                // 78% opacity panel (#1B1D20, alpha 200) + 12% white hairline (alpha 31), 6px radius
                br->SetColor(OverlayPanelBg());
                m_ovRt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, kDipW, kDipH), 6.0f, 6.0f), br);
                br->SetColor(OverlayBorder());
                m_ovRt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, kDipW - 0.5f, kDipH - 0.5f), 6.0f, 6.0f), br, 1.0f);

                // Header (100% opaque)
                if (m_fmts.tfSection) {
                    br->SetColor(ToD2D(kTextPrimary));
                    m_ovRt->DrawTextW(L"QUICK RESUME", 12, m_fmts.tfSection, D2D1::RectF(14.0f, 10.0f, 124.0f, 30.0f), br);
                }
                std::wstring cntTxt = std::to_wstring(total) + L" SUSPENDED";
                DrawPill(m_ovRt, br, m_fmts, 118.0f, 11.0f, 18.0f, cntTxt, kTextSecondary, kSlotBg, kBorderSlot);

                if (m_fmts.tfMono) {
                    br->SetColor(ToD2D(kTextMuted));
                    m_ovRt->DrawTextW(L"ACTIVE TARGET", 13, m_fmts.tfMono, D2D1::RectF(470.0f, 10.0f, kDipW - 14.0f, 30.0f), br);
                }

                // Suspended game tiles (100% opaque)
                m_ovTileRects.clear();
                if (vis == 0) {
                    D2D1_RECT_F emp = D2D1::RectF(14.0f, 38.0f, 452.0f, 138.0f);
                    br->SetColor(ToD2D(kSlotBg));
                    m_ovRt->FillRoundedRectangle(D2D1::RoundedRect(emp, 5.0f, 5.0f), br);
                    br->SetColor(ToD2D(kBorderSlot));
                    m_ovRt->DrawRoundedRectangle(D2D1::RoundedRect(
                        D2D1::RectF(emp.left + 0.5f, emp.top + 0.5f, emp.right - 0.5f, emp.bottom - 0.5f), 5.0f, 5.0f), br, 1.0f);
                    if (m_fmts.tfMonoCenter) {
                        br->SetColor(ToD2D(kTextMuted));
                        m_ovRt->DrawTextW(L"No games suspended", 18, m_fmts.tfMonoCenter, emp, br);
                    }
                } else {
                    for (int c = 0; c < vis; ++c) {
                        int di = m_ovScrollIdx + c;
                        float tx = 14.0f + static_cast<float>(c) * 111.0f;
                        float ty = 38.0f, tw = 103.0f, th = 100.0f;
                        D2D1_RECT_F tr = D2D1::RectF(tx, ty, tx + tw, ty + th);
                        bool hov = (di == m_ovHoverTile);

                        br->SetColor(ToD2D(hov ? kCardSelectedBg : kSlotBg));
                        m_ovRt->FillRoundedRectangle(D2D1::RoundedRect(tr, 5.0f, 5.0f), br);
                        br->SetColor(ToD2D(hov ? kPrimaryBlue : kBorderSlot));
                        m_ovRt->DrawRoundedRectangle(D2D1::RoundedRect(
                            D2D1::RectF(tr.left + 0.5f, tr.top + 0.5f, tr.right - 0.5f, tr.bottom - 0.5f), 5.0f, 5.0f), br, hov ? 1.5f : 1.0f);

                        if (m_ovRows[di].hIcon) {
                            if (ID2D1Bitmap* b = GetCachedBitmap(m_ovRt, m_ovBmpCache, m_ovRows[di].fullExePath, m_ovRows[di].hIcon)) {
                                m_ovRt->DrawBitmap(b, D2D1::RectF(tx + 31.5f, ty + 14.0f, tx + 71.5f, ty + 54.0f));
                            }
                        }
                        if (m_fmts.tfStatus) {
                            m_fmts.tfStatus->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                            br->SetColor(ToD2D(kTextPrimary));
                            m_ovRt->DrawTextW(m_ovRows[di].title.c_str(), static_cast<UINT32>(m_ovRows[di].title.size()), m_fmts.tfStatus,
                                              D2D1::RectF(tx + 6.0f, ty + 62.0f, tx + tw - 6.0f, ty + th - 8.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                            m_fmts.tfStatus->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                        }
                        m_ovTileRects.push_back(tr);
                    }
                }

                // Right-side 100% opaque bracketed CTAs
                m_ovBtnRamRect  = D2D1::RectF(470.0f, 44.0f, kDipW - 14.0f, 80.0f);
                m_ovBtnDiskRect = D2D1::RectF(470.0f, 92.0f, kDipW - 14.0f, 128.0f);
                DrawPrimaryCta(m_ovRt, br, m_fmts, m_ovBtnRamRect, L"[ Suspend to RAM ]", m_ovHoverBtn == 0);
                DrawSecondaryCta(m_ovRt, br, m_fmts, m_ovBtnDiskRect, L"[ Suspend to Disk ]", m_ovHoverBtn == 1);

                br->Release();
            }
            if (m_ovRt->EndDraw() == D2DERR_RECREATE_TARGET) {
                ClearBmpCache(m_ovBmpCache);
                m_ovRt->Release();
                m_ovRt = nullptr;
            }
        }

        int wx = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - physW) / 2;
        int wy = mi.rcWork.bottom - physH - static_cast<int>(std::lround(10.0f * sc));

        POINT pos{ wx, wy }, src{ 0, 0 };
        SIZE sz{ physW, physH };
        BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        UpdateLayeredWindow(m_hOverlay, screenDc, &pos, &sz, memDc, &src, 0, &bf, ULW_ALPHA);

        SelectObject(memDc, old);
        DeleteObject(dib);
        DeleteDC(memDc);
        ReleaseDC(nullptr, screenDc);

        if (showAndFocus) {
            SetWindowPos(m_hOverlay, HWND_TOPMOST, wx, wy, physW, physH, SWP_SHOWWINDOW);
            AllowSetForegroundWindow(GetCurrentProcessId());
            SetForegroundWindow(m_hOverlay);
            SetFocus(m_hOverlay);
        }
    }

    void HideOverlay(bool restoreFocus = false) {
        if (!m_hOverlay || !IsWindowVisible(m_hOverlay)) return;
        m_ovHoverTile = -1;
        m_ovHoverBtn = -1;
        ShowWindow(m_hOverlay, SW_HIDE);
        if (restoreFocus && m_ovTargetHwnd && IsWindow(m_ovTargetHwnd) && IsWindowVisible(m_ovTargetHwnd)) {
            SetForegroundWindow(m_ovTargetHwnd);
        }
    }

    void ToggleOverlay() {
        if (!m_hOverlay) return;
        if (IsWindowVisible(m_hOverlay)) { HideOverlay(true); return; }
        m_ovTargetPid = 0;
        m_ovTargetHwnd = nullptr;
        if (HWND fg = GetForegroundWindow(); fg && fg != m_hwnd && fg != m_hOverlay) {
            DWORD pid = 0;
            GetWindowThreadProcessId(fg, &pid);
            if (pid != 0 && pid != GetCurrentProcessId()) { m_ovTargetPid = pid; m_ovTargetHwnd = fg; }
        }
        m_ovHoverTile = m_ovRows.empty() ? -1 : 0;
        m_ovHoverBtn  = m_ovRows.empty() ? 1 : -1;
        RenderOverlay(true);
    }

    void ActivateOverlayTile(int idx) {
        if (idx < 0 || static_cast<size_t>(idx) >= m_ovRows.size()) return;
        UnifiedRow ch = m_ovRows[static_cast<size_t>(idx)];
        HideOverlay(false);
        if (ch.isPausedNvme && !ch.slotId.empty()) {
            if (!TryAutoSwitchBeforeResume(ch.slotId, 0)) RestoreNvme(ch.slotId);
        } else if (ch.rootPid != 0) {
            if (!TryAutoSwitchBeforeResume(L"", ch.rootPid)) ResumeRam(ch.rootPid);
        }
    }

    void ActivateOverlaySuspend(bool disk) {
        DWORD target = m_ovTargetPid;
        HideOverlay(false);
        if (target != 0) {
            if (disk) HibernateNvme(target, false);
            else FreezeRam(target);
        }
    }

    void PollXInput() {
        if (!m_cfg.xinputOverlayEnabled || !m_xinput.IsAvailable()) return;
        bool vis = (m_hOverlay && IsWindowVisible(m_hOverlay));
        for (PadAction a : m_xinput.Poll(vis, GetTickCount64())) {
            if (a == PadAction::ToggleOverlay) { ToggleOverlay(); return; }
            if (!vis) continue;
            int tot = static_cast<int>(m_ovRows.size());
            switch (a) {
            case PadAction::NavLeft:
                if (m_ovHoverBtn >= 0 && tot > 0) { m_ovHoverBtn = -1; m_ovHoverTile = (std::min)(tot - 1, m_ovScrollIdx + 3); }
                else if (m_ovHoverTile > 0) { --m_ovHoverTile; if (m_ovHoverTile < m_ovScrollIdx) m_ovScrollIdx = m_ovHoverTile; }
                RenderOverlay(false);
                break;
            case PadAction::NavRight:
                if (m_ovHoverBtn < 0 && m_ovHoverTile + 1 < tot) { ++m_ovHoverTile; if (m_ovHoverTile >= m_ovScrollIdx + 4) m_ovScrollIdx = m_ovHoverTile - 3; }
                else { m_ovHoverTile = -1; m_ovHoverBtn = 1; }
                RenderOverlay(false);
                break;
            case PadAction::NavUp:   m_ovHoverBtn = 0; m_ovHoverTile = -1; RenderOverlay(false); break;
            case PadAction::NavDown: m_ovHoverBtn = 1; m_ovHoverTile = -1; RenderOverlay(false); break;
            case PadAction::Confirm:
                if (m_ovHoverTile >= 0) ActivateOverlayTile(m_ovHoverTile);
                else if (m_ovHoverBtn == 0) ActivateOverlaySuspend(false);
                else if (m_ovHoverBtn == 1) ActivateOverlaySuspend(true);
                return;
            case PadAction::Cancel: HideOverlay(true); return;
            case PadAction::QuickDiskPause: ActivateOverlaySuspend(true); return;
            case PadAction::QuickRamFreeze: ActivateOverlaySuspend(false); return;
            default: break;
            }
        }
    }

    void HandleIpc(const IpcRequest& req, IpcResponse& resp) {
        resp = {};
        std::string cmd(req.command);
        if (cmd == "STATUS") {
            resp.success = true;
            std::swprintf(resp.message, std::size(resp.message),
                          L"Quick-Resume-Windows v2 Running | Paused: %zu | Store: %ls | Today: %ls | Month: %ls | Lifetime: %ls",
                          m_frozen.size(), FormatBytes(m_engine->GetTotalStoreBytesUsed()).c_str(),
                          FormatBytes(m_telemetry.GetTodayBytes()).c_str(),
                          FormatBytes(m_telemetry.GetMonthBytes()).c_str(),
                          FormatBytes(m_telemetry.GetLifetimeBytes()).c_str());
        } else if (cmd == "FREEZE") {
            FreezeRam(req.targetPid, &resp);
        } else if (cmd == "HIBERNATE") {
            HibernateNvme(req.targetPid, req.pinFlag, &resp);
        } else if (cmd == "RESUME") {
            if (req.targetPid != 0) ResumeRam(req.targetPid, &resp);
            else RestoreNvme(req.argument, &resp);
        } else if (cmd == "PIN") {
            std::wstring targetSlot = req.argument;
            CancelAndJoinBgZeroCommit(&targetSlot);
            resp.success = m_engine->SetSlotPinned(targetSlot, req.pinFlag);
            if (resp.success) {
                for (auto& [_, s] : m_frozen) {
                    if (s.nvmeSlotId == targetSlot) { s.isPinned = req.pinFlag; break; }
                }
            }
            wcsncpy_s(resp.message, resp.success ? L"Updated slot pin state." : L"Slot not found.", _TRUNCATE);
            RequestAsyncRefresh();
        } else if (cmd == "DELETE") {
            std::wstring targetSlot = req.argument;
            CancelAndJoinBgZeroCommit(&targetSlot);
            resp.success = m_engine->DeleteSlot(targetSlot);
            wcsncpy_s(resp.message, resp.success ? L"Deleted snapshot slot." : L"Slot not found.", _TRUNCATE);
            RequestAsyncRefresh();
        } else if (cmd == "EXIT") {
            resp.success = true;
            wcsncpy_s(resp.message, L"Shutting down Quick-Resume-Windows v2.", _TRUNCATE);
            PostMessageW(m_hwnd, WM_COMMAND, IDM_TRAY_EXIT, 0);
        }
    }

    void StartIpcServer() {
        m_ipcThread = std::thread([this]() {
            while (m_running.load()) {
                HANDLE hPipe = CreateNamedPipeW(kIpcPipeName, PIPE_ACCESS_DUPLEX,
                                                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
                                                4, sizeof(IpcResponse), sizeof(IpcRequest), 0, nullptr);
                if (hPipe == INVALID_HANDLE_VALUE) { Sleep(250); continue; }
                BOOL conn = ConnectNamedPipe(hPipe, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
                if (conn && m_running.load()) {
                    IpcRequest req{};
                    DWORD rd = 0;
                    if (ReadFile(hPipe, &req, sizeof(req), &rd, nullptr) && rd == sizeof(req)) {
                        IpcResponse resp{};
                        IpcPacket pkt{ &req, &resp };
                        SendMessageW(m_hwnd, WM_IPC_DISPATCH, 0, reinterpret_cast<LPARAM>(&pkt));
                        DWORD wr = 0;
                        WriteFile(hPipe, &resp, sizeof(resp), &wr, nullptr);
                        FlushFileBuffers(hPipe);
                    }
                }
                DisconnectNamedPipe(hPipe);
                CloseHandle(hPipe);
            }
        });
    }

    void OpenRowContextMenu(int idx, POINT screenPt) {
        if (idx < 0 || static_cast<size_t>(idx) >= m_rows.size()) return;
        m_selectedIdx = idx;
        InvalidateMain();
        const auto& r = m_rows[static_cast<size_t>(idx)];
        HMENU hm = CreatePopupMenu();
        if (r.indicator == RowIndicator::RedUnavailable) {
            AppendMenuW(hm, MF_STRING, IDM_ROW_DISCARD, L"Clear Snapshot Entry");
        } else if (r.isPausedNvme || r.isPausedRam) {
            AppendMenuW(hm, MF_STRING, IDM_ROW_PRIMARY, L"Resume Game");
            if (!r.slotId.empty()) {
                AppendMenuW(hm, MF_STRING, IDM_ROW_PIN_TOGGLE, r.isPinned ? L"Unpin Snapshot" : L"Pin Snapshot");
            }
            AppendMenuW(hm, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hm, MF_STRING, IDM_ROW_KILL, L"Terminate Process");
        } else {
            AppendMenuW(hm, MF_STRING, IDM_ROW_FREEZE_RAM, L"Suspend to RAM");
            AppendMenuW(hm, MF_STRING, IDM_ROW_PRIMARY, L"Suspend to Disk (Quick Resume)");
            AppendMenuW(hm, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hm, MF_STRING, IDM_ROW_EXCLUDE, L"Exclude Executable");
        }
        SetForegroundWindow(m_hwnd);
        int cmd = TrackPopupMenu(hm, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, m_hwnd, nullptr);
        DestroyMenu(hm);
        if (cmd == IDM_ROW_PRIMARY) {
            if (r.isPausedNvme || r.isPausedRam) ActivateRow(idx);
            else HibernateNvme(r.rootPid, false);
        } else if (cmd == IDM_ROW_FREEZE_RAM) {
            FreezeRam(r.rootPid);
        } else if (cmd == IDM_ROW_PIN_TOGGLE && !r.slotId.empty()) {
            std::wstring sid = r.slotId;
            CancelAndJoinBgZeroCommit(&sid);
            bool nextPin = !r.isPinned;
            if (m_engine->SetSlotPinned(sid, nextPin)) {
                for (auto& [_, s] : m_frozen) {
                    if (s.nvmeSlotId == sid) { s.isPinned = nextPin; break; }
                }
                RequestAsyncRefresh();
            }
        } else if (cmd == IDM_ROW_EXCLUDE && !r.exeName.empty()) {
            if (ConfigManager::AddExcludedExe(m_cfg, r.exeName)) {
                ConfigManager::Save(m_cfg);
                RequestAsyncRefresh();
            }
        } else if (cmd == IDM_ROW_KILL) {
            ExecuteFooterAction(true);
        } else if (cmd == IDM_ROW_DISCARD && !r.slotId.empty()) {
            m_engine->DeleteSlot(r.slotId);
            RequestAsyncRefresh();
        }
    }

    void OpenOptionsDialog();
};

QRWApp* g_App = nullptr;

// ============================================================================
// Pure Direct2D Options Modal Dialog (Zero Native Win32 Controls)
// ============================================================================
struct OptState {
    GlobalConfig                  draft;
    ID2D1HwndRenderTarget*        rt = nullptr;
    bool                          done = false;
    bool                          exclusionsReset = false;
    int                           activeTab = 0; // 0=General & Automation, 1=SSD Wear & Storage
    int                           hoverId = -1;
    int                           activeHotkey = -1; // 0=overlay, 1=qr, 2=freeze
    int                           activeEdit   = -1; // 0=vram, 1=idle, 2=commitPct, 3=freeRam, 4=zcDelay, 5=maxWrite, 6=minCommit, 7=maxRatio, 8=cooldown
    std::wstring                  editBuf;

    std::vector<StorageDriveInfo> drives;
    StorageDriveInfo              curDriveInfo{};
    uint64_t                      todayBytes = 0;
    uint64_t                      monthBytes = 0;
    uint64_t                      lifetimeBytes = 0;
    uint64_t                      lastBytes = 0;
    uint64_t                      lifetimeOffloads = 0;

    D2D1_RECT_F rcClose{};
    D2D1_RECT_F rcTab[2]{};
    D2D1_RECT_F rcHk[3]{};
    D2D1_RECT_F rcMode[2]{};
    D2D1_RECT_F rcChk[10]{}; // Tab 0: 0..7 automation, 8=vramEvict, 9=idleEnable
    D2D1_RECT_F rcDrivePill[6]{};
    D2D1_RECT_F rcBtnBrowse{};
    D2D1_RECT_F rcZcEnable{};
    D2D1_RECT_F rcZcTrigger[2]{};
    D2D1_RECT_F rcZcChk[3]{}; // 0=adaptive, 1=skipRegen, 2=chunkDedupe
    D2D1_RECT_F rcMinus[9]{};
    D2D1_RECT_F rcVal[9]{};
    D2D1_RECT_F rcPlus[9]{};
    D2D1_RECT_F rcBtnReset{};
    D2D1_RECT_F rcBtnCancel{};
    D2D1_RECT_F rcBtnSave{};
};

void CommitOptEdit(OptState* st) {
    if (!st || st->activeEdit < 0) return;
    int v = st->editBuf.empty() ? 0 : _wtoi(st->editBuf.c_str());
    switch (st->activeEdit) {
    case 0: st->draft.vramFreeThresholdMB        = static_cast<uint32_t>(std::clamp(v > 0 ? v : 2048, 256, 65536)); break;
    case 1: st->draft.idleAutoSuspendMinutes     = static_cast<uint32_t>(std::clamp(v > 0 ? v : 15, 1, 240)); break;
    case 2: st->draft.commitPressureThresholdPct = static_cast<uint32_t>(std::clamp(v > 0 ? v : 80, 50, 98)); break;
    case 3: st->draft.freeRamThresholdMB         = static_cast<uint32_t>(std::clamp(v > 0 ? v : 4096, 512, 65536)); break;
    case 4: st->draft.zeroCommitDelayMinutes     = static_cast<uint32_t>(std::clamp(v > 0 ? v : 5, 1, 240)); break;
    case 5: st->draft.maxSnapshotWriteMB         = static_cast<uint32_t>(std::clamp(v, 0, 131072)); break;
    case 6: st->draft.minPayoffCommitMB          = static_cast<uint32_t>(std::clamp(v, 0, 32768)); break;
    case 7: st->draft.maxWriteRatioPercent       = static_cast<uint32_t>(std::clamp(v, 0, 100)); break;
    case 8: st->draft.reoffloadCooldownHours     = static_cast<uint32_t>(std::clamp(v, 0, 72)); break;
    default: break;
    }
    st->activeEdit = -1;
    st->editBuf.clear();
}

std::wstring PickSnapshotFolderDialog(HWND owner, const std::wstring& initialDir) {
    std::wstring result;
    IFileOpenDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dlg))) && dlg) {
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM);
        dlg->SetTitle(L"Select Snapshot Storage Folder");
        if (!initialDir.empty()) {
            IShellItem* psi = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(initialDir.c_str(), nullptr, IID_PPV_ARGS(&psi))) && psi) {
                dlg->SetFolder(psi);
                psi->Release();
            }
        }
        if (SUCCEEDED(dlg->Show(owner))) {
            IShellItem* res = nullptr;
            if (SUCCEEDED(dlg->GetResult(&res)) && res) {
                PWSTR pszPath = nullptr;
                if (SUCCEEDED(res->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
                    result = pszPath;
                    CoTaskMemFree(pszPath);
                }
                res->Release();
            }
        }
        dlg->Release();
    }
    return result;
}

void RenderOptionsD2D(HWND hwnd, OptState* st, HDC printDc = nullptr, ID2D1RenderTarget* customRt = nullptr) {
    if (!st || !g_App || !g_App->m_d2dFactory) return;
    RECT rc{};
    UINT pxW = 1, pxH = 1;
    if (customRt) {
        D2D1_SIZE_U sz = customRt->GetPixelSize();
        pxW = (std::max)(1u, sz.width);
        pxH = (std::max)(1u, sz.height);
    } else {
        GetClientRect(hwnd, &rc);
        pxW = static_cast<UINT>((std::max)(1L, rc.right - rc.left));
        pxH = static_cast<UINT>((std::max)(1L, rc.bottom - rc.top));
    }

    ID2D1DCRenderTarget* tmpDcRt = nullptr;
    ID2D1RenderTarget* rt = customRt;
    if (!rt && printDc) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        if (SUCCEEDED(g_App->m_d2dFactory->CreateDCRenderTarget(&props, &tmpDcRt)) && tmpDcRt) {
            UINT dpi = GetDpiForWindow(hwnd);
            tmpDcRt->SetDpi(static_cast<float>(dpi), static_cast<float>(dpi));
            tmpDcRt->BindDC(printDc, &rc);
            rt = tmpDcRt;
        }
    } else if (!rt) {
        if (!st->rt) {
            g_App->m_d2dFactory->CreateHwndRenderTarget(
                D2D1::RenderTargetProperties(),
                D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(pxW, pxH)),
                &st->rt);
            if (st->rt) {
                UINT dpi = GetDpiForWindow(hwnd);
                st->rt->SetDpi(static_cast<float>(dpi), static_cast<float>(dpi));
            }
        } else {
            D2D1_SIZE_U cur = st->rt->GetPixelSize();
            if (cur.width != pxW || cur.height != pxH) {
                st->rt->Resize(D2D1::SizeU(pxW, pxH));
            }
        }
        rt = st->rt;
    }
    if (!rt) return;

    float sc = 1.0f;
    if (customRt) {
        float dx = 96.0f, dy = 96.0f;
        customRt->GetDpi(&dx, &dy);
        sc = dx / 96.0f;
    } else {
        UINT dpi = GetDpiForWindow(hwnd);
        sc = static_cast<float>(dpi) / 96.0f;
    }
    float w = static_cast<float>(pxW) / sc;
    float h = static_cast<float>(pxH) / sc;
    const auto& fmts = g_App->m_fmts;

    rt->BeginDraw();
    rt->Clear(ToD2D(kWindowBg));

    ID2D1SolidColorBrush* br = nullptr;
    rt->CreateSolidColorBrush(ToD2D(kTextPrimary), &br);
    if (!br) { rt->EndDraw(); if (tmpDcRt) tmpDcRt->Release(); return; }

    D2D1_RECT_F dummyMin{}, dummyMax{};
    DrawTitleBar(rt, br, fmts, w, L"Options & Automation", false, false, st->hoverId == 99 ? 2 : -1,
                 dummyMin, dummyMax, st->rcClose);

    auto drawPanel = [&](float x, float y, float pw, float ph, const wchar_t* hdr) {
        D2D1_RECT_F pr = D2D1::RectF(x, y, x + pw, y + ph);
        br->SetColor(ToD2D(kPanelBg));
        rt->FillRoundedRectangle(D2D1::RoundedRect(pr, 5.0f, 5.0f), br);
        br->SetColor(ToD2D(kBorderPanel));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(pr.left + 0.5f, pr.top + 0.5f, pr.right - 0.5f, pr.bottom - 0.5f), 5.0f, 5.0f), br, 1.0f);
        if (fmts.tfSection && hdr) {
            br->SetColor(ToD2D(kTextPrimary));
            rt->DrawTextW(hdr, static_cast<UINT32>(wcslen(hdr)), fmts.tfSection,
                              D2D1::RectF(x + 12.0f, y + 8.0f, x + pw - 12.0f, y + 26.0f), br);
        }
    };

    float cw = w - 32.0f;

    // Tab bar (y = 38..64)
    const wchar_t* tabLabels[2] = { L"General & Automation", L"SSD Wear & Storage" };
    float tabW = (cw - 8.0f) * 0.5f;
    for (int t = 0; t < 2; ++t) {
        float tx = 16.0f + static_cast<float>(t) * (tabW + 8.0f);
        st->rcTab[t] = D2D1::RectF(tx, 38.0f, tx + tabW, 64.0f);
        bool sel = (st->activeTab == t);
        bool hov = (st->hoverId == 5 + t);
        br->SetColor(ToD2D(sel ? kSelectionFill : (hov ? kControlHover : kSlotBg)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcTab[t], 4.0f, 4.0f), br);
        br->SetColor(ToD2D(sel ? kPrimaryBlue : kBorderControl));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(st->rcTab[t].left + 0.5f, st->rcTab[t].top + 0.5f, st->rcTab[t].right - 0.5f, st->rcTab[t].bottom - 0.5f), 4.0f, 4.0f), br, 1.0f);
        if (fmts.tfBtn) {
            br->SetColor(ToD2D(sel ? kTextPrimary : kTextSecondary));
            rt->DrawTextW(tabLabels[t], static_cast<UINT32>(wcslen(tabLabels[t])), fmts.tfBtn, st->rcTab[t], br);
        }
    }

    auto drawStepperAt = [&](int idx, float rx, float ry, float valW, const std::wstring& valStr, bool enabled = true) {
        st->rcPlus[idx]  = D2D1::RectF(rx - 22.0f, ry, rx, ry + 22.0f);
        st->rcVal[idx]   = D2D1::RectF(st->rcPlus[idx].left - 3.0f - valW, ry, st->rcPlus[idx].left - 3.0f, ry + 22.0f);
        st->rcMinus[idx] = D2D1::RectF(st->rcVal[idx].left - 3.0f - 22.0f, ry, st->rcVal[idx].left - 3.0f, ry + 22.0f);

        DrawUtilityButton(rt, br, fmts, st->rcMinus[idx], L"-", enabled && st->hoverId == 50 + idx * 3, false, !enabled);
        DrawUtilityButton(rt, br, fmts, st->rcPlus[idx],  L"+", enabled && st->hoverId == 52 + idx * 3, false, !enabled);

        bool ed = enabled && (st->activeEdit == idx);
        bool hv = enabled && (st->hoverId == 51 + idx * 3);
        br->SetColor(ToD2D(ed ? kCardSelectedBg : (hv ? kControlHover : kSlotBg)));
        rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcVal[idx], 4.0f, 4.0f), br);
        br->SetColor(ToD2D(ed ? kPrimaryBlue : kBorderControl));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(st->rcVal[idx].left + 0.5f, st->rcVal[idx].top + 0.5f, st->rcVal[idx].right - 0.5f, st->rcVal[idx].bottom - 0.5f), 4.0f, 4.0f), br, 1.0f);

        std::wstring disp = ed ? (st->editBuf + L"|") : valStr;
        if (fmts.tfMonoCenter) {
            br->SetColor(ToD2D(!enabled ? kTextMuted : (ed ? kPrimaryBlue : kTextPrimary)));
            rt->DrawTextW(disp.c_str(), static_cast<UINT32>(disp.size()), fmts.tfMonoCenter, st->rcVal[idx], br);
        }
    };

    if (st->activeTab == 0) {
        // Section 1: Hotkeys & Default Action (y = 74..196)
        drawPanel(16.0f, 74.0f, cw, 122.0f, L"Hotkeys & Default Click Mode");
        const wchar_t* hkLabels[3] = { L"Overlay", L"Quick Resume", L"RAM Freeze" };
        std::wstring hkVals[3] = {
            st->activeHotkey == 0 ? L"Press keys..." : FormatHotkey(st->draft.overlayHotkeyMods, st->draft.overlayHotkeyVk),
            st->activeHotkey == 1 ? L"Press keys..." : FormatHotkey(st->draft.quickResumeHotkeyMods, st->draft.quickResumeHotkeyVk),
            st->activeHotkey == 2 ? L"Press keys..." : FormatHotkey(st->draft.freezeHotkeyMods, st->draft.freezeHotkeyVk)
        };
        float colW = (cw - 24.0f - 16.0f) / 3.0f;
        for (int i = 0; i < 3; ++i) {
            float hx = 28.0f + static_cast<float>(i) * (colW + 8.0f);
            if (fmts.tfMono) {
                br->SetColor(ToD2D(kTextMuted));
                rt->DrawTextW(hkLabels[i], static_cast<UINT32>(wcslen(hkLabels[i])), fmts.tfMono,
                                  D2D1::RectF(hx, 104.0f, hx + colW, 118.0f), br);
            }
            st->rcHk[i] = D2D1::RectF(hx, 120.0f, hx + colW, 144.0f);
            bool act = (st->activeHotkey == i);
            bool hov = (st->hoverId == 10 + i);
            br->SetColor(ToD2D(act ? kCardSelectedBg : (hov ? kControlHover : kSlotBg)));
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcHk[i], 4.0f, 4.0f), br);
            br->SetColor(ToD2D(act ? kPrimaryBlue : kBorderControl));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(st->rcHk[i].left + 0.5f, st->rcHk[i].top + 0.5f, st->rcHk[i].right - 0.5f, st->rcHk[i].bottom - 0.5f), 4.0f, 4.0f), br, 1.0f);
            if (fmts.tfMonoCenter) {
                br->SetColor(ToD2D(act ? kPrimaryBlue : kTextPrimary));
                rt->DrawTextW(hkVals[i].c_str(), static_cast<UINT32>(hkVals[i].size()), fmts.tfMonoCenter, st->rcHk[i], br);
            }
        }

        float segW = (cw - 24.0f - 8.0f) * 0.5f;
        const wchar_t* segLbl[2] = { L"Disk Quick Resume (Instant)", L"Instant RAM Freeze" };
        for (int i = 0; i < 2; ++i) {
            float sx = 28.0f + static_cast<float>(i) * (segW + 8.0f);
            st->rcMode[i] = D2D1::RectF(sx, 156.0f, sx + segW, 182.0f);
            bool sel = (i == 0 && st->draft.defaultMode == SuspendMode::DiskQuickResume) ||
                       (i == 1 && st->draft.defaultMode == SuspendMode::InstantRamFreeze);
            bool hov = (st->hoverId == 20 + i);
            br->SetColor(ToD2D(sel ? kSelectionFill : (hov ? kControlHover : kSlotBg)));
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcMode[i], 4.0f, 4.0f), br);
            br->SetColor(ToD2D(sel ? kPrimaryBlue : kBorderControl));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(st->rcMode[i].left + 0.5f, st->rcMode[i].top + 0.5f, st->rcMode[i].right - 0.5f, st->rcMode[i].bottom - 0.5f), 4.0f, 4.0f), br, 1.0f);
            if (fmts.tfBtn) {
                br->SetColor(ToD2D(sel ? kTextPrimary : kTextSecondary));
                rt->DrawTextW(segLbl[i], static_cast<UINT32>(wcslen(segLbl[i])), fmts.tfBtn, st->rcMode[i], br);
            }
        }

        // Section 2: Automation & Behavior (y = 206..438)
        drawPanel(16.0f, 206.0f, cw, 232.0f, L"Automation & Behavior");
        const wchar_t* chkLabels[8] = {
            L"Hide paused game from Taskbar & Alt+Tab",
            L"Mute game audio while paused",
            L"Show desktop GPU apps too",
            L"Auto-suspend background games & Auto-Switch on resume",
            L"XInput controller overlay (hold Back+Start)",
            L"Cloud-Save / File-Lock Guard before freezing",
            L"Hybrid Dedicated VRAM clearing (DXGI Trim + sweep)",
            L"Encrypt .qrsnap2 files with AES-256-GCM"
        };
        bool chkVals[8] = {
            st->draft.autoHideOnSuspend,
            st->draft.autoMuteOnSuspend,
            st->draft.showDesktopGpuApps,
            st->draft.autoSuspendOnNewGame,
            st->draft.xinputOverlayEnabled,
            st->draft.cloudSaveGuardEnabled,
            st->draft.hybridVramEviction,
            st->draft.encryptSnapshots
        };
        for (int i = 0; i < 8; ++i) {
            float cy = 238.0f + static_cast<float>(i) * 24.0f;
            st->rcChk[i] = D2D1::RectF(28.0f, cy, cw + 4.0f, cy + 20.0f);
            DrawCheckbox(rt, br, fmts, st->rcChk[i], chkLabels[i], chkVals[i], st->hoverId == 30 + i);
        }

        // Section 3: Timers & Thresholds (y = 448..542)
        drawPanel(16.0f, 448.0f, cw, 94.0f, L"VRAM & Idle Automation");
        st->rcChk[8] = D2D1::RectF(28.0f, 480.0f, w - 180.0f, 502.0f);
        DrawCheckbox(rt, br, fmts, st->rcChk[8], L"Auto-evict RAM slot if free VRAM <", st->draft.vramBudgetAutoEvict, st->hoverId == 38);
        drawStepperAt(0, w - 28.0f, 480.0f, 76.0f, std::to_wstring(st->draft.vramFreeThresholdMB) + L" MB", st->draft.vramBudgetAutoEvict);

        st->rcChk[9] = D2D1::RectF(28.0f, 510.0f, w - 180.0f, 532.0f);
        DrawCheckbox(rt, br, fmts, st->rcChk[9], L"Idle auto-suspend unfocused games", st->draft.idleAutoSuspendEnabled, st->hoverId == 39);
        drawStepperAt(1, w - 28.0f, 510.0f, 76.0f, std::to_wstring(st->draft.idleAutoSuspendMinutes) + L" min", st->draft.idleAutoSuspendEnabled);
    } else {
        // Tab 1: SSD Wear & Storage
        // Panel 1: SSD Write Telemetry & SMART Health (y = 74..162)
        drawPanel(16.0f, 74.0f, cw, 88.0f, L"SSD Write Telemetry & SMART Health");
        std::wstring summaryLine = FormatEnduranceSummary(st->monthBytes, st->curDriveInfo);
        if (fmts.tfBody) {
            br->SetColor(ToD2D(st->curDriveInfo.kind == DriveKind::RamDisk ? kStatusRunning : kTextPrimary));
            rt->DrawTextW(summaryLine.c_str(), static_cast<UINT32>(summaryLine.size()), fmts.tfBody,
                          D2D1::RectF(28.0f, 100.0f, w - 28.0f, 118.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        wchar_t statsLine[160]{};
        std::swprintf(statsLine, std::size(statsLine), L"Last: %ls  •  Today: %ls  •  Lifetime: %ls (%llu offloads)",
                      FormatBytes(st->lastBytes).c_str(),
                      FormatBytes(st->todayBytes).c_str(),
                      FormatBytes(st->lifetimeBytes).c_str(),
                      static_cast<unsigned long long>(st->lifetimeOffloads));
        if (fmts.tfMono) {
            br->SetColor(ToD2D(kTextSecondary));
            rt->DrawTextW(statsLine, static_cast<UINT32>(wcslen(statsLine)), fmts.tfMono,
                          D2D1::RectF(28.0f, 121.0f, w - 28.0f, 137.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        wchar_t drvLine[180]{};
        std::swprintf(drvLine, std::size(drvLine), L"%ls (%ls)  •  %ls free  •  %ls",
                      st->curDriveInfo.driveRoot.c_str(),
                      DriveKindLabel(st->curDriveInfo.kind),
                      FormatBytes(st->curDriveInfo.freeBytes).c_str(),
                      st->curDriveInfo.smartStatusNote.c_str());
        if (fmts.tfMono) {
            br->SetColor(ToD2D(kTextMuted));
            rt->DrawTextW(drvLine, static_cast<UINT32>(wcslen(drvLine)), fmts.tfMono,
                          D2D1::RectF(28.0f, 140.0f, w - 28.0f, 156.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // Panel 2: Snapshot Storage Drive & Folder (y = 172..256)
        drawPanel(16.0f, 172.0f, cw, 84.0f, L"Snapshot Storage Drive & Folder");
        st->rcBtnBrowse = D2D1::RectF(w - 28.0f - 84.0f, 200.0f, w - 28.0f, 224.0f);
        DrawUtilityButton(rt, br, fmts, st->rcBtnBrowse, L"Browse...", st->hoverId == 89);

        float px = 28.0f;
        float maxPillRight = st->rcBtnBrowse.left - 8.0f;
        size_t maxDrives = (std::min)(st->drives.size(), size_t{6});
        for (size_t i = 0; i < 6; ++i) st->rcDrivePill[i] = {};
        for (size_t i = 0; i < maxDrives; ++i) {
            const auto& d = st->drives[i];
            wchar_t lbl[48]{};
            std::swprintf(lbl, std::size(lbl), L"%lc: %ls", d.driveRoot[0],
                          d.kind == DriveKind::RamDisk ? L"RAMDisk" :
                          (d.kind == DriveKind::NvmeSsd ? L"NVMe" :
                          (d.kind == DriveKind::SataSsd ? L"SSD" :
                          (d.kind == DriveKind::Hdd ? L"HDD" : L"Disk"))));
            float pw = (std::max)(66.0f, MeasureTextWidth(g_App->m_dwFactory, fmts.tfMono, lbl) + 16.0f);
            if (px + pw > maxPillRight) break;
            st->rcDrivePill[i] = D2D1::RectF(px, 200.0f, px + pw, 224.0f);
            bool sel = !st->draft.snapshotDir.empty() &&
                       towupper(st->draft.snapshotDir[0]) == towupper(d.driveRoot[0]);
            bool hov = (st->hoverId == 80 + static_cast<int>(i));
            br->SetColor(ToD2D(sel ? kSelectionFill : (hov ? kControlHover : kSlotBg)));
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcDrivePill[i], 4.0f, 4.0f), br);
            br->SetColor(ToD2D(sel ? kPrimaryBlue : kBorderControl));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(st->rcDrivePill[i].left + 0.5f, st->rcDrivePill[i].top + 0.5f, st->rcDrivePill[i].right - 0.5f, st->rcDrivePill[i].bottom - 0.5f), 4.0f, 4.0f), br, 1.0f);
            if (fmts.tfMonoCenter) {
                br->SetColor(ToD2D(sel ? kTextPrimary : kTextSecondary));
                rt->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), fmts.tfMonoCenter, st->rcDrivePill[i], br);
            }
            px += pw + 6.0f;
        }
        if (fmts.tfMono) {
            br->SetColor(ToD2D(kTextSecondary));
            rt->DrawTextW(st->draft.snapshotDir.c_str(), static_cast<UINT32>(st->draft.snapshotDir.size()), fmts.tfMono,
                          D2D1::RectF(28.0f, 232.0f, w - 28.0f, 250.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // Panel 3: Zero-Commit Policy, Write Budget & Anti-Thrash (y = 266..572)
        drawPanel(16.0f, 266.0f, cw, 306.0f, L"Zero-Commit Policy, Write Budget & Anti-Thrash");
        st->rcZcEnable = D2D1::RectF(28.0f, 296.0f, w - 28.0f, 316.0f);
        DrawCheckbox(rt, br, fmts, st->rcZcEnable, L"Enable Background Zero-Commit offload", st->draft.zeroCommitEnabled, st->hoverId == 40);

        const float zcSegW = (cw - 24.0f - 8.0f) * 0.5f;
        const wchar_t* trigLbl[2] = { L"Pressure-Only (Recommended)", L"Aggressive Timer" };
        for (int i = 0; i < 2; ++i) {
            float sx = 28.0f + static_cast<float>(i) * (zcSegW + 8.0f);
            st->rcZcTrigger[i] = D2D1::RectF(sx, 322.0f, sx + zcSegW, 346.0f);
            bool sel = (i == 0 && st->draft.zeroCommitTrigger == ZeroCommitTrigger::PressureOnly) ||
                       (i == 1 && st->draft.zeroCommitTrigger == ZeroCommitTrigger::AggressiveTimer);
            bool hov = st->draft.zeroCommitEnabled && (st->hoverId == 41 + i);
            br->SetColor(ToD2D(!st->draft.zeroCommitEnabled ? kPanelBg : (sel ? kSelectionFill : (hov ? kControlHover : kSlotBg))));
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcZcTrigger[i], 4.0f, 4.0f), br);
            br->SetColor(ToD2D((st->draft.zeroCommitEnabled && sel) ? kPrimaryBlue : kBorderControl));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(st->rcZcTrigger[i].left + 0.5f, st->rcZcTrigger[i].top + 0.5f, st->rcZcTrigger[i].right - 0.5f, st->rcZcTrigger[i].bottom - 0.5f), 4.0f, 4.0f), br, 1.0f);
            if (fmts.tfBtn) {
                br->SetColor(ToD2D(!st->draft.zeroCommitEnabled ? kTextMuted : (sel ? kTextPrimary : kTextSecondary)));
                rt->DrawTextW(trigLbl[i], static_cast<UINT32>(wcslen(trigLbl[i])), fmts.tfBtn, st->rcZcTrigger[i], br);
            }
        }

        const bool zcOn = st->draft.zeroCommitEnabled;
        const bool isPressure = (st->draft.zeroCommitTrigger == ZeroCommitTrigger::PressureOnly);
        float leftLabelX  = 28.0f;
        float leftStepRx  = 274.0f;
        float rightLabelX = 292.0f;
        float rightStepRx = w - 28.0f;

        auto drawCompactLabel = [&](float lx, float ry, float maxX, const wchar_t* text, bool en) {
            if (fmts.tfBody) {
                br->SetColor(ToD2D(en ? kTextSecondary : kTextMuted));
                rt->DrawTextW(text, static_cast<UINT32>(wcslen(text)), fmts.tfBody,
                              D2D1::RectF(lx, ry + 2.0f, maxX, ry + 22.0f), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        };

        // Row A (y=356): Commit pressure >= | Free RAM <
        drawCompactLabel(leftLabelX, 356.0f, 150.0f, L"Commit >=", zcOn && isPressure);
        drawStepperAt(2, leftStepRx, 356.0f, 64.0f, std::to_wstring(st->draft.commitPressureThresholdPct) + L" %", zcOn && isPressure);

        drawCompactLabel(rightLabelX, 356.0f, 412.0f, L"Free RAM <", zcOn && isPressure);
        drawStepperAt(3, rightStepRx, 356.0f, 68.0f, std::to_wstring(st->draft.freeRamThresholdMB) + L" MB", zcOn && isPressure);

        // Row B (y=386): Timer delay | Max write / snap
        drawCompactLabel(leftLabelX, 386.0f, 150.0f, L"Timer delay", zcOn && !isPressure);
        drawStepperAt(4, leftStepRx, 386.0f, 64.0f, std::to_wstring(st->draft.zeroCommitDelayMinutes) + L" min", zcOn && !isPressure);

        drawCompactLabel(rightLabelX, 386.0f, 412.0f, L"Max write", zcOn);
        drawStepperAt(5, rightStepRx, 386.0f, 68.0f,
                      st->draft.maxSnapshotWriteMB == 0 ? L"Off" : (std::to_wstring(st->draft.maxSnapshotWriteMB) + L" MB"), zcOn);

        // Row C (y=416): Min commit payoff | Max write ratio
        drawCompactLabel(leftLabelX, 416.0f, 150.0f, L"Min commit", zcOn);
        drawStepperAt(6, leftStepRx, 416.0f, 64.0f,
                      st->draft.minPayoffCommitMB == 0 ? L"Off" : (std::to_wstring(st->draft.minPayoffCommitMB) + L" MB"), zcOn);

        drawCompactLabel(rightLabelX, 416.0f, 412.0f, L"Max ratio", zcOn);
        drawStepperAt(7, rightStepRx, 416.0f, 68.0f,
                      (st->draft.maxWriteRatioPercent == 0 || st->draft.maxWriteRatioPercent >= 100) ? L"Off" : (std::to_wstring(st->draft.maxWriteRatioPercent) + L" %"), zcOn);

        // Row D (y=446): Re-offload cooldown
        drawCompactLabel(leftLabelX, 446.0f, 150.0f, L"Cooldown", zcOn);
        drawStepperAt(8, leftStepRx, 446.0f, 64.0f,
                      st->draft.reoffloadCooldownHours == 0 ? L"Off" : (std::to_wstring(st->draft.reoffloadCooldownHours) + L" hr"), zcOn);

        const wchar_t* zcChkLbl[3] = {
            L"Adaptive delay (lengthen after rapid resumes)",
            L"Skip regenerable shader & asset pools",
            L"Delta snapshots & cross-slot dedupe (Zstd)"
        };
        bool zcChkVal[3] = {
            st->draft.adaptiveZeroCommitDelay,
            st->draft.skipRegenerablePools,
            st->draft.enableChunkDedupe
        };
        for (int i = 0; i < 3; ++i) {
            float cy = 480.0f + static_cast<float>(i) * 24.0f;
            st->rcZcChk[i] = D2D1::RectF(28.0f, cy, w - 28.0f, cy + 20.0f);
            DrawCheckbox(rt, br, fmts, st->rcZcChk[i], zcChkLbl[i], zcChkVal[i], st->hoverId == 44 + i);
        }
    }

    // Footer buttons (y = h - 52 .. h)
    float fy = h - 42.0f;
    std::wstring resetLbl = st->exclusionsReset ? L"Exclusions Cleared" : (L"Reset Exclusions (" + std::to_wstring(st->draft.excludedExes.size()) + L")");
    st->rcBtnReset  = D2D1::RectF(16.0f, fy, 178.0f, fy + 28.0f);
    st->rcBtnSave   = D2D1::RectF(w - 16.0f - 134.0f, fy, w - 16.0f, fy + 28.0f);
    st->rcBtnCancel = D2D1::RectF(st->rcBtnSave.left - 8.0f - 78.0f, fy, st->rcBtnSave.left - 8.0f, fy + 28.0f);

    DrawUtilityButton(rt, br, fmts, st->rcBtnReset, resetLbl.c_str(), st->hoverId == 70, false, st->exclusionsReset);
    DrawUtilityButton(rt, br, fmts, st->rcBtnCancel, L"Cancel", st->hoverId == 71);
    DrawPrimaryCta(rt, br, fmts, st->rcBtnSave, L"[ Save Settings ]", st->hoverId == 72);

    br->SetColor(ToD2D(kBorderPanel));
    rt->DrawRectangle(D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f), br, 1.0f);

    br->Release();
    HRESULT hrEnd = rt->EndDraw();
    if (tmpDcRt) {
        tmpDcRt->Release();
    } else if (!customRt && hrEnd == D2DERR_RECREATE_TARGET) {
        st->rt->Release();
        st->rt = nullptr;
    }
}

LRESULT CALLBACK OptionsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<OptState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    auto toDip = [&](LPARAM lp) {
        UINT dpi = GetDpiForWindow(hwnd);
        float sc = static_cast<float>(dpi) / 96.0f;
        return D2D1::Point2F(static_cast<float>(GET_X_LPARAM(lp)) / sc,
                             static_cast<float>(GET_Y_LPARAM(lp)) / sc);
    };

    switch (msg) {
    case WM_CREATE: {
        st = static_cast<OptState*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        ApplyWin11WindowChrome(hwnd);
        return 0;
    }
    case WM_NCCALCSIZE:
        if (wParam == TRUE) return 0;
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_NCPAINT:
        return 0;
    case WM_NCACTIVATE:
        InvalidateRect(hwnd, nullptr, FALSE);
        return TRUE;
    case WM_NCHITTEST: {
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(hwnd, &pt);
        UINT dpi = GetDpiForWindow(hwnd);
        float sc = static_cast<float>(dpi) / 96.0f;
        float dx = static_cast<float>(pt.x) / sc;
        float dy = static_cast<float>(pt.y) / sc;
        if (dy < 32.0f && st && !HitTest(st->rcClose, dx, dy)) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_MOUSEMOVE: {
        if (!st) break;
        auto pt = toDip(lParam);
        int hv = -1;
        if (HitTest(st->rcClose, pt.x, pt.y)) hv = 99;
        else if (HitTest(st->rcBtnReset, pt.x, pt.y)) hv = 70;
        else if (HitTest(st->rcBtnCancel, pt.x, pt.y)) hv = 71;
        else if (HitTest(st->rcBtnSave, pt.x, pt.y)) hv = 72;
        else if (HitTest(st->rcTab[0], pt.x, pt.y)) hv = 5;
        else if (HitTest(st->rcTab[1], pt.x, pt.y)) hv = 6;
        else if (st->activeTab == 0) {
            for (int i = 0; i < 3; ++i) if (HitTest(st->rcHk[i], pt.x, pt.y)) hv = 10 + i;
            for (int i = 0; i < 2; ++i) if (HitTest(st->rcMode[i], pt.x, pt.y)) hv = 20 + i;
            for (int i = 0; i < 10; ++i) if (HitTest(st->rcChk[i], pt.x, pt.y)) hv = 30 + i;
            for (int i = 0; i < 2; ++i) {
                if (HitTest(st->rcMinus[i], pt.x, pt.y)) hv = 50 + i * 3;
                else if (HitTest(st->rcVal[i], pt.x, pt.y)) hv = 51 + i * 3;
                else if (HitTest(st->rcPlus[i], pt.x, pt.y)) hv = 52 + i * 3;
            }
        } else {
            if (HitTest(st->rcBtnBrowse, pt.x, pt.y)) hv = 89;
            else if (HitTest(st->rcZcEnable, pt.x, pt.y)) hv = 40;
            else {
                for (int i = 0; i < 2; ++i) if (HitTest(st->rcZcTrigger[i], pt.x, pt.y)) hv = 41 + i;
                for (int i = 0; i < 3; ++i) if (HitTest(st->rcZcChk[i], pt.x, pt.y)) hv = 44 + i;
                for (int i = 0; i < 6; ++i) if (HitTest(st->rcDrivePill[i], pt.x, pt.y)) hv = 80 + i;
                for (int i = 2; i < 9; ++i) {
                    if (HitTest(st->rcMinus[i], pt.x, pt.y)) hv = 50 + i * 3;
                    else if (HitTest(st->rcVal[i], pt.x, pt.y)) hv = 51 + i * 3;
                    else if (HitTest(st->rcPlus[i], pt.x, pt.y)) hv = 52 + i * 3;
                }
            }
        }
        if (hv != st->hoverId) { st->hoverId = hv; InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    }
    case WM_LBUTTONUP: {
        if (!st) break;
        auto pt = toDip(lParam);
        if (HitTest(st->rcClose, pt.x, pt.y) || HitTest(st->rcBtnCancel, pt.x, pt.y)) {
            st->done = true; DestroyWindow(hwnd); return 0;
        }
        if (HitTest(st->rcBtnSave, pt.x, pt.y)) {
            CommitOptEdit(st);
            bool dirChanged = (g_App->m_cfg.snapshotDir != st->draft.snapshotDir) ||
                              (g_App->m_cfg.maxStoreBytes != st->draft.maxStoreBytes);
            g_App->m_cfg = st->draft;
            if (!g_App->m_cfg.zeroCommitEnabled || dirChanged) g_App->CancelAndJoinBgZeroCommit();
            if (dirChanged) {
                CreateDirectoryW(g_App->m_cfg.snapshotDir.c_str(), nullptr);
                g_App->m_engine = std::make_unique<SnapshotEngine>(g_App->m_cfg.snapshotDir, g_App->m_cfg.maxStoreBytes);
                g_App->m_driveInfo = QueryDriveHealthForPath(g_App->m_cfg.snapshotDir);
            }
            ConfigManager::Save(g_App->m_cfg);
            g_App->RegisterHotkeys();
            g_App->RequestAsyncRefresh();
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (HitTest(st->rcBtnReset, pt.x, pt.y)) {
            CommitOptEdit(st);
            st->draft.excludedExes.clear();
            st->exclusionsReset = true;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        st->activeHotkey = -1;
        for (int t = 0; t < 2; ++t) {
            if (HitTest(st->rcTab[t], pt.x, pt.y)) {
                CommitOptEdit(st);
                st->activeTab = t;
                st->hoverId = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }

        if (st->activeTab == 0) {
            for (int i = 0; i < 3; ++i) {
                if (HitTest(st->rcHk[i], pt.x, pt.y)) {
                    CommitOptEdit(st);
                    st->activeHotkey = i;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            for (int i = 0; i < 2; ++i) {
                if (HitTest(st->rcMode[i], pt.x, pt.y)) {
                    CommitOptEdit(st);
                    st->draft.defaultMode = (i == 0) ? SuspendMode::DiskQuickResume : SuspendMode::InstantRamFreeze;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            for (int i = 0; i < 10; ++i) {
                if (HitTest(st->rcChk[i], pt.x, pt.y)) {
                    CommitOptEdit(st);
                    switch (i) {
                    case 0: st->draft.autoHideOnSuspend      = !st->draft.autoHideOnSuspend; break;
                    case 1: st->draft.autoMuteOnSuspend      = !st->draft.autoMuteOnSuspend; break;
                    case 2: st->draft.showDesktopGpuApps     = !st->draft.showDesktopGpuApps; break;
                    case 3: st->draft.autoSuspendOnNewGame   = !st->draft.autoSuspendOnNewGame; break;
                    case 4: st->draft.xinputOverlayEnabled   = !st->draft.xinputOverlayEnabled; break;
                    case 5: st->draft.cloudSaveGuardEnabled  = !st->draft.cloudSaveGuardEnabled; break;
                    case 6: st->draft.hybridVramEviction     = !st->draft.hybridVramEviction; break;
                    case 7: st->draft.encryptSnapshots       = !st->draft.encryptSnapshots; break;
                    case 8: st->draft.vramBudgetAutoEvict    = !st->draft.vramBudgetAutoEvict; break;
                    case 9: st->draft.idleAutoSuspendEnabled = !st->draft.idleAutoSuspendEnabled; break;
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            for (int i = 0; i < 2; ++i) {
                bool stepEnabled = (i == 0) ? st->draft.vramBudgetAutoEvict : st->draft.idleAutoSuspendEnabled;
                if (!stepEnabled) continue;
                if (HitTest(st->rcMinus[i], pt.x, pt.y) || HitTest(st->rcPlus[i], pt.x, pt.y)) {
                    CommitOptEdit(st);
                    int delta = HitTest(st->rcPlus[i], pt.x, pt.y) ? 1 : -1;
                    if (i == 0) st->draft.vramFreeThresholdMB = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(st->draft.vramFreeThresholdMB) + delta * 256, 256, 65536));
                    if (i == 1) st->draft.idleAutoSuspendMinutes = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(st->draft.idleAutoSuspendMinutes) + delta, 1, 240));
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (HitTest(st->rcVal[i], pt.x, pt.y)) {
                    CommitOptEdit(st);
                    st->activeEdit = i;
                    uint32_t cur = (i == 0) ? st->draft.vramFreeThresholdMB : st->draft.idleAutoSuspendMinutes;
                    st->editBuf = std::to_wstring(cur);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
        } else {
            if (HitTest(st->rcBtnBrowse, pt.x, pt.y)) {
                CommitOptEdit(st);
                std::wstring chosen = PickSnapshotFolderDialog(hwnd, st->draft.snapshotDir);
                if (!chosen.empty()) {
                    st->draft.snapshotDir = chosen;
                    st->curDriveInfo = QueryDriveHealthForPath(chosen);
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            for (size_t i = 0; i < (std::min)(st->drives.size(), size_t{6}); ++i) {
                if (HitTest(st->rcDrivePill[i], pt.x, pt.y)) {
                    CommitOptEdit(st);
                    st->draft.snapshotDir = st->drives[i].defaultSnapDir;
                    st->curDriveInfo = st->drives[i];
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            if (HitTest(st->rcZcEnable, pt.x, pt.y)) {
                CommitOptEdit(st);
                st->draft.zeroCommitEnabled = !st->draft.zeroCommitEnabled;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (st->draft.zeroCommitEnabled) {
                for (int i = 0; i < 2; ++i) {
                    if (HitTest(st->rcZcTrigger[i], pt.x, pt.y)) {
                        CommitOptEdit(st);
                        st->draft.zeroCommitTrigger = (i == 0) ? ZeroCommitTrigger::PressureOnly : ZeroCommitTrigger::AggressiveTimer;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                }
            }
            for (int i = 0; i < 3; ++i) {
                if (HitTest(st->rcZcChk[i], pt.x, pt.y)) {
                    CommitOptEdit(st);
                    if (i == 0) st->draft.adaptiveZeroCommitDelay = !st->draft.adaptiveZeroCommitDelay;
                    else if (i == 1) st->draft.skipRegenerablePools = !st->draft.skipRegenerablePools;
                    else st->draft.enableChunkDedupe = !st->draft.enableChunkDedupe;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            const bool isPressure = (st->draft.zeroCommitTrigger == ZeroCommitTrigger::PressureOnly);
            for (int i = 2; i < 9; ++i) {
                bool stepEnabled = st->draft.zeroCommitEnabled &&
                    ((i == 2 || i == 3) ? isPressure : ((i == 4) ? !isPressure : true));
                if (!stepEnabled) continue;
                if (HitTest(st->rcMinus[i], pt.x, pt.y) || HitTest(st->rcPlus[i], pt.x, pt.y)) {
                    CommitOptEdit(st);
                    int delta = HitTest(st->rcPlus[i], pt.x, pt.y) ? 1 : -1;
                    switch (i) {
                    case 2: st->draft.commitPressureThresholdPct = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(st->draft.commitPressureThresholdPct) + delta * 5, 50, 98)); break;
                    case 3: st->draft.freeRamThresholdMB         = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(st->draft.freeRamThresholdMB) + delta * 512, 512, 65536)); break;
                    case 4: st->draft.zeroCommitDelayMinutes     = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(st->draft.zeroCommitDelayMinutes) + delta, 1, 240)); break;
                    case 5: st->draft.maxSnapshotWriteMB         = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(st->draft.maxSnapshotWriteMB) + delta * 512, 0, 131072)); break;
                    case 6: st->draft.minPayoffCommitMB          = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(st->draft.minPayoffCommitMB) + delta * 128, 0, 32768)); break;
                    case 7: st->draft.maxWriteRatioPercent       = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(st->draft.maxWriteRatioPercent) + delta * 5, 0, 100)); break;
                    case 8: st->draft.reoffloadCooldownHours     = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(st->draft.reoffloadCooldownHours) + delta, 0, 72)); break;
                    default: break;
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (HitTest(st->rcVal[i], pt.x, pt.y)) {
                    CommitOptEdit(st);
                    st->activeEdit = i;
                    uint32_t cur = 0;
                    switch (i) {
                    case 2: cur = st->draft.commitPressureThresholdPct; break;
                    case 3: cur = st->draft.freeRamThresholdMB; break;
                    case 4: cur = st->draft.zeroCommitDelayMinutes; break;
                    case 5: cur = st->draft.maxSnapshotWriteMB; break;
                    case 6: cur = st->draft.minPayoffCommitMB; break;
                    case 7: cur = st->draft.maxWriteRatioPercent; break;
                    case 8: cur = st->draft.reoffloadCooldownHours; break;
                    default: break;
                    }
                    st->editBuf = std::to_wstring(cur);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
        }
        CommitOptEdit(st);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_SYSKEYDOWN:
        if (!st || st->activeHotkey < 0) break;
        [[fallthrough]];
    case WM_KEYDOWN: {
        if (!st) break;
        if (st->activeHotkey >= 0) {
            UINT vk = static_cast<UINT>(wParam);
            if (vk == VK_ESCAPE) { st->activeHotkey = -1; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
            if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN) return 0;
            UINT mods = 0;
            if (GetKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
            if (GetKeyState(VK_MENU) & 0x8000)    mods |= MOD_ALT;
            if (GetKeyState(VK_SHIFT) & 0x8000)   mods |= MOD_SHIFT;
            if (st->activeHotkey == 0) { st->draft.overlayHotkeyMods = mods; st->draft.overlayHotkeyVk = vk; }
            if (st->activeHotkey == 1) { st->draft.quickResumeHotkeyMods = mods; st->draft.quickResumeHotkeyVk = vk; }
            if (st->activeHotkey == 2) { st->draft.freezeHotkeyMods = mods; st->draft.freezeHotkeyVk = vk; }
            st->activeHotkey = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (st->activeEdit >= 0) {
            if (wParam == VK_RETURN) { CommitOptEdit(st); InvalidateRect(hwnd, nullptr, FALSE); return 0; }
            if (wParam == VK_ESCAPE) { st->activeEdit = -1; st->editBuf.clear(); InvalidateRect(hwnd, nullptr, FALSE); return 0; }
            if (wParam == VK_BACK && !st->editBuf.empty()) { st->editBuf.pop_back(); InvalidateRect(hwnd, nullptr, FALSE); return 0; }
            return 0;
        }
        if (wParam == VK_ESCAPE) { st->done = true; DestroyWindow(hwnd); return 0; }
        break;
    }
    case WM_CHAR:
        if (st && st->activeEdit >= 0 && wParam >= L'0' && wParam <= L'9' && st->editBuf.size() < 5) {
            st->editBuf.push_back(static_cast<wchar_t>(wParam));
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        break;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        RenderOptionsD2D(hwnd, st);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_PRINTCLIENT:
        RenderOptionsD2D(hwnd, st, reinterpret_cast<HDC>(wParam));
        return 0;
    case WM_CLOSE:
        if (st) st->done = true;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (st && st->rt) { st->rt->Release(); st->rt = nullptr; }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void QRWApp::OpenOptionsDialog() {
    OptState st{};
    st.draft = m_cfg;
    st.drives = EnumerateSnapshotDrives();
    st.curDriveInfo = QueryDriveHealthForPath(m_cfg.snapshotDir);
    st.todayBytes = m_telemetry.GetTodayBytes();
    st.monthBytes = m_telemetry.GetMonthBytes();
    st.lifetimeBytes = m_telemetry.GetLifetimeBytes();
    st.lastBytes = m_telemetry.GetLastOffloadBytes();
    st.lifetimeOffloads = m_telemetry.GetLifetimeOffloads();

    RECT pr{};
    GetWindowRect(m_hwnd, &pr);
    int w = ToPhys(560), h = ToPhys(630);
    int x = pr.left + ((pr.right - pr.left) - w) / 2;
    int y = pr.top + ((pr.bottom - pr.top) - h) / 2;
    EnableWindow(m_hwnd, FALSE);
    HWND hDlg = CreateWindowExW(0, L"QRWOptionsClass", L"Options & Automation",
                                WS_POPUP | WS_SYSMENU, x, y, w, h, m_hwnd, nullptr, m_hInst, &st);
    ShowWindow(hDlg, SW_SHOWNORMAL);
    MSG msg{};
    while (!st.done && IsWindow(hDlg) && GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    EnableWindow(m_hwnd, TRUE);
    SetForegroundWindow(m_hwnd);
    InvalidateMain();
}

// ============================================================================
// Overlay & Main Window Procedures
// ============================================================================
LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto toDip = [&](LPARAM lp) {
        UINT dpi = GetDpiForWindow(g_App->m_hwnd ? g_App->m_hwnd : hwnd);
        float sc = static_cast<float>(dpi) / 96.0f;
        return D2D1::Point2F(static_cast<float>(GET_X_LPARAM(lp)) / sc,
                             static_cast<float>(GET_Y_LPARAM(lp)) / sc);
    };
    switch (msg) {
    case WM_MOUSEMOVE: {
        auto pt = toDip(lParam);
        int ht = -1, hb = -1;
        for (size_t i = 0; i < g_App->m_ovTileRects.size(); ++i) {
            if (HitTest(g_App->m_ovTileRects[i], pt.x, pt.y)) ht = g_App->m_ovScrollIdx + static_cast<int>(i);
        }
        if (ht < 0) {
            if (HitTest(g_App->m_ovBtnRamRect, pt.x, pt.y)) hb = 0;
            else if (HitTest(g_App->m_ovBtnDiskRect, pt.x, pt.y)) hb = 1;
        }
        if (ht != g_App->m_ovHoverTile || hb != g_App->m_ovHoverBtn) {
            g_App->m_ovHoverTile = ht; g_App->m_ovHoverBtn = hb;
            g_App->RenderOverlay(false);
        }
        return 0;
    }
    case WM_LBUTTONUP:
        if (g_App->m_ovHoverTile >= 0) g_App->ActivateOverlayTile(g_App->m_ovHoverTile);
        else if (g_App->m_ovHoverBtn == 0) g_App->ActivateOverlaySuspend(false);
        else if (g_App->m_ovHoverBtn == 1) g_App->ActivateOverlaySuspend(true);
        return 0;
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) { g_App->HideOverlay(true); return 0; }
        break;
    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) g_App->HideOverlay(false);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        g_App->m_hwnd = hwnd;
        ApplyWin11WindowChrome(hwnd);

        NOTIFYICONDATAW nid{ sizeof(nid) };
        nid.hWnd = hwnd;
        nid.uID = 1;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = WM_TRAYICON;
        HICON hTrayIcon = static_cast<HICON>(LoadImageW(
            GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
            LR_DEFAULTCOLOR | LR_SHARED));
        nid.hIcon = hTrayIcon ? hTrayIcon : LoadIconW(nullptr, IDI_APPLICATION);
        wcscpy_s(nid.szTip, L"Quick-Resume-Windows v2 (Ctrl+Alt+G)");
        Shell_NotifyIconW(NIM_ADD, &nid);

        g_App->RegisterHotkeys();
        g_App->RehydrateSessions();
        g_App->RequestAsyncRefresh();
        g_App->StartIpcServer();
        SetTimer(hwnd, IDT_AUTO_REFRESH, 3000, nullptr);
        SetTimer(hwnd, IDT_XINPUT_POLL, 33, nullptr);
        SetTimer(hwnd, IDT_COUNTDOWN_TICK, 1000, nullptr);
        return 0;
    }
    case WM_NCCALCSIZE:
        if (wParam == TRUE) {
            if (IsZoomed(hwnd)) {
                auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
                int pad = GetSystemMetrics(SM_CXSIZEFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
                params->rgrc[0].left   += pad;
                params->rgrc[0].top    += pad;
                params->rgrc[0].right  -= pad;
                params->rgrc[0].bottom -= pad;
            }
            return 0;
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_NCPAINT:
        return 0;
    case WM_NCACTIVATE:
        InvalidateRect(hwnd, nullptr, FALSE);
        return TRUE;
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = g_App ? g_App->ToPhys(560) : 560;
        mmi->ptMinTrackSize.y = g_App ? g_App->ToPhys(420) : 420;
        return 0;
    }
    case WM_NCHITTEST: {
        if (!g_App) break;
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(hwnd, &pt);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        if (!IsZoomed(hwnd)) {
            int b = g_App->ToPhys(6);
            bool left   = pt.x < b;
            bool right  = pt.x >= rc.right - b;
            bool top    = pt.y < b;
            bool bottom = pt.y >= rc.bottom - b;
            if (top && left)     return HTTOPLEFT;
            if (top && right)    return HTTOPRIGHT;
            if (bottom && left)  return HTBOTTOMLEFT;
            if (bottom && right) return HTBOTTOMRIGHT;
            if (left)   return HTLEFT;
            if (right)  return HTRIGHT;
            if (top)    return HTTOP;
            if (bottom) return HTBOTTOM;
        }
        float sc = g_App->DpiScale();
        float dx = static_cast<float>(pt.x) / sc;
        float dy = static_cast<float>(pt.y) / sc;
        if (dy < 32.0f) {
            if (HitTest(g_App->m_rcCapMin, dx, dy) ||
                HitTest(g_App->m_rcCapMax, dx, dy) ||
                HitTest(g_App->m_rcCapClose, dx, dy)) {
                return HTCLIENT;
            }
            return HTCAPTION;
        }
        return HTCLIENT;
    }
    case WM_DPICHANGED: {
        auto* sug = reinterpret_cast<RECT*>(lParam);
        SetWindowPos(hwnd, nullptr, sug->left, sug->top, sug->right - sug->left, sug->bottom - sug->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        if (g_App && g_App->m_mainRt) {
            UINT dpi = HIWORD(wParam);
            g_App->m_mainRt->SetDpi(static_cast<float>(dpi), static_cast<float>(dpi));
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_SIZE:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_MOUSEMOVE: {
        if (!g_App) break;
        auto pt = g_App->ToDipPt(lParam);
        int hc = -1, hu = -1, hf = -1, hr = -1;
        if (HitTest(g_App->m_rcCapMin, pt.x, pt.y)) hc = 0;
        else if (HitTest(g_App->m_rcCapMax, pt.x, pt.y)) hc = 1;
        else if (HitTest(g_App->m_rcCapClose, pt.x, pt.y)) hc = 2;
        else if (HitTest(g_App->m_rcBtnRefresh, pt.x, pt.y)) hu = 0;
        else if (HitTest(g_App->m_rcBtnPowerS4, pt.x, pt.y)) hu = 1;
        else if (HitTest(g_App->m_rcBtnOptions, pt.x, pt.y)) hu = 2;
        else if (HitTest(g_App->m_rcFooterPrimary, pt.x, pt.y)) hf = 0;
        else if (HitTest(g_App->m_rcFooterSecondary, pt.x, pt.y)) hf = 1;
        else if (HitTest(g_App->m_rcListViewport, pt.x, pt.y)) {
            for (size_t i = 0; i < g_App->m_rowRects.size(); ++i) {
                if (HitTest(g_App->m_rowRects[i], pt.x, pt.y)) { hr = static_cast<int>(i); break; }
            }
        }
        if (hc != g_App->m_hoverCap || hu != g_App->m_hoverUtilBtn ||
            hf != g_App->m_hoverFooterBtn || hr != g_App->m_hoverRowIdx) {
            g_App->m_hoverCap = hc;
            g_App->m_hoverUtilBtn = hu;
            g_App->m_hoverFooterBtn = hf;
            g_App->m_hoverRowIdx = hr;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (!g_App) break;
        auto pt = g_App->ToDipPt(lParam);
        int press = -1;
        if (HitTest(g_App->m_rcBtnRefresh, pt.x, pt.y)) press = 1;
        else if (HitTest(g_App->m_rcBtnPowerS4, pt.x, pt.y)) press = 2;
        else if (HitTest(g_App->m_rcBtnOptions, pt.x, pt.y)) press = 3;
        else if (HitTest(g_App->m_rcFooterPrimary, pt.x, pt.y)) press = 4;
        else if (HitTest(g_App->m_rcFooterSecondary, pt.x, pt.y)) press = 5;
        if (press != g_App->m_pressTarget) {
            g_App->m_pressTarget = press;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        if (!g_App) break;
        auto pt = g_App->ToDipPt(lParam);
        g_App->m_pressTarget = -1;
        if (HitTest(g_App->m_rcCapMin, pt.x, pt.y)) { ShowWindow(hwnd, SW_MINIMIZE); return 0; }
        if (HitTest(g_App->m_rcCapMax, pt.x, pt.y)) { ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE); return 0; }
        if (HitTest(g_App->m_rcCapClose, pt.x, pt.y)) { ShowWindow(hwnd, SW_HIDE); return 0; }
        if (HitTest(g_App->m_rcBtnRefresh, pt.x, pt.y)) { g_App->RequestAsyncRefresh(); return 0; }
        if (HitTest(g_App->m_rcBtnPowerS4, pt.x, pt.y)) { SendMessageW(hwnd, WM_COMMAND, IDM_TRAY_POWEROFF, 0); return 0; }
        if (HitTest(g_App->m_rcBtnOptions, pt.x, pt.y)) { g_App->OpenOptionsDialog(); return 0; }
        if (HitTest(g_App->m_rcFooterPrimary, pt.x, pt.y)) { g_App->ExecuteFooterAction(false); return 0; }
        if (HitTest(g_App->m_rcFooterSecondary, pt.x, pt.y)) { g_App->ExecuteFooterAction(true); return 0; }
        if (HitTest(g_App->m_rcListViewport, pt.x, pt.y)) {
            for (size_t i = 0; i < g_App->m_rowRects.size(); ++i) {
                if (HitTest(g_App->m_rowRects[i], pt.x, pt.y)) {
                    g_App->m_selectedIdx = static_cast<int>(i);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    break;
                }
            }
        }
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        if (!g_App) break;
        auto pt = g_App->ToDipPt(lParam);
        if (HitTest(g_App->m_rcListViewport, pt.x, pt.y)) {
            for (size_t i = 0; i < g_App->m_rowRects.size(); ++i) {
                if (HitTest(g_App->m_rowRects[i], pt.x, pt.y)) {
                    g_App->m_selectedIdx = static_cast<int>(i);
                    g_App->ActivateRow(static_cast<int>(i));
                    break;
                }
            }
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        if (!g_App) break;
        auto pt = g_App->ToDipPt(lParam);
        if (HitTest(g_App->m_rcListViewport, pt.x, pt.y)) {
            for (size_t i = 0; i < g_App->m_rowRects.size(); ++i) {
                if (HitTest(g_App->m_rowRects[i], pt.x, pt.y)) {
                    POINT spt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                    ClientToScreen(hwnd, &spt);
                    g_App->OpenRowContextMenu(static_cast<int>(i), spt);
                    break;
                }
            }
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        if (!g_App) break;
        int d = GET_WHEEL_DELTA_WPARAM(wParam);
        g_App->m_scrollDip = std::clamp(g_App->m_scrollDip - (d > 0 ? 44.0f : -44.0f), 0.0f, g_App->m_maxScrollDip);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        if (g_App) g_App->RenderMainD2D(hwnd);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_PRINTCLIENT:
        if (g_App) g_App->RenderMainD2D(hwnd, reinterpret_cast<HDC>(wParam));
        return 0;
    case WM_TIMER:
        if (wParam == IDT_XINPUT_POLL) { g_App->PollXInput(); return 0; }
        if (wParam == IDT_COUNTDOWN_TICK &&
            (g_App->m_cfg.idleAutoSuspendEnabled || (g_App->m_cfg.zeroCommitEnabled && !g_App->m_frozen.empty())) &&
            IsWindowVisible(hwnd)) {
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == IDT_AUTO_REFRESH && !g_App->m_asyncBusy.load()) g_App->RequestAsyncRefresh();
        return 0;
    case WM_HOTKEY:
        if (wParam == HK_GLOBAL_OVERLAY) g_App->ToggleOverlay();
        else if (wParam == HK_GLOBAL_FREEZE) g_App->FreezeRam(0);
        else if (wParam == HK_GLOBAL_QUICKRESUME) g_App->HibernateNvme(0, false);
        return 0;
    case WM_IPC_DISPATCH:
        if (auto* p = reinterpret_cast<IpcPacket*>(lParam)) g_App->HandleIpc(*p->req, *p->resp);
        return 0;
    case WM_ASYNC_PROGRESS: {
        std::wstring t;
        { std::lock_guard<std::mutex> lk(g_App->m_progMtx); t = g_App->m_progText; }
        if (!t.empty()) g_App->SetStatus(t, false);
        return 0;
    }
    case WM_ASYNC_SAVE_DONE: {
        std::unique_ptr<AsyncSavePayload> p(reinterpret_cast<AsyncSavePayload*>(lParam));
        if (p) g_App->FinalizeSave(p->tree, p->res, nullptr);
        return 0;
    }
    case WM_ASYNC_RESTORE_DONE: {
        std::unique_ptr<AsyncRestorePayload> p(reinterpret_cast<AsyncRestorePayload*>(lParam));
        if (p) g_App->FinalizeRestore(p->slotId, p->res, nullptr);
        return 0;
    }
    case WM_ASYNC_REFRESH_DONE: {
        std::unique_ptr<AsyncRefreshPayload> p(reinterpret_cast<AsyncRefreshPayload*>(lParam));
        g_App->m_refreshBusy.store(false);
        if (p && g_App->m_running.load()) g_App->ApplyRefreshData(*p);
        return 0;
    }
    case WM_BG_ZEROCOMMIT_DONE:
        if (g_App->ConsumeBgZeroCommitResult()) g_App->RequestAsyncRefresh();
        return 0;
    case WM_TRAYICON:
        if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
            ShowWindow(hwnd, IsWindowVisible(hwnd) ? SW_HIDE : SW_SHOW);
            if (IsWindowVisible(hwnd)) SetForegroundWindow(hwnd);
        } else if (lParam == WM_RBUTTONUP) {
            HMENU hm = CreatePopupMenu();
            AppendMenuW(hm, MF_STRING, IDM_TRAY_OPEN, L"Open Quick-Resume-Windows v2");
            AppendMenuW(hm, MF_STRING, IDM_TRAY_OVERLAY, L"Quick Resume Overlay\tCtrl+Alt+G");
            AppendMenuW(hm, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(hm, MF_STRING, IDM_TRAY_OPTIONS, L"Options...");
            AppendMenuW(hm, MF_STRING, IDM_TRAY_EXIT, L"Exit");
            POINT pt{}; GetCursorPos(&pt); SetForegroundWindow(hwnd);
            TrackPopupMenu(hm, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
            DestroyMenu(hm);
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDM_TRAY_OPTIONS: g_App->OpenOptionsDialog(); break;
        case IDM_TRAY_POWEROFF:
            if (MessageBoxW(hwnd, L"Hibernate PC (0W S4) preserving all Quick Resume slots?", L"0W Hibernate", MB_YESNO | MB_ICONQUESTION) == IDYES) {
                g_App->CancelAndJoinBgZeroCommit();
                SetSuspendState(TRUE, FALSE, FALSE);
            }
            break;
        case IDM_TRAY_OPEN: ShowWindow(hwnd, SW_SHOW); SetForegroundWindow(hwnd); break;
        case IDM_TRAY_OVERLAY: g_App->ToggleOverlay(); break;
        case IDM_TRAY_EXIT: DestroyWindow(hwnd); break;
        }
        return 0;
    case WM_CLOSE:
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    case WM_DESTROY: {
        KillTimer(hwnd, IDT_AUTO_REFRESH);
        KillTimer(hwnd, IDT_XINPUT_POLL);
        KillTimer(hwnd, IDT_COUNTDOWN_TICK);
        UnregisterHotKey(hwnd, HK_GLOBAL_FREEZE);
        UnregisterHotKey(hwnd, HK_GLOBAL_QUICKRESUME);
        UnregisterHotKey(hwnd, HK_GLOBAL_OVERLAY);
        g_App->m_running.store(false);
        g_App->CancelAndJoinBgZeroCommit();
        HANDLE hWake = CreateFileW(kIpcPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hWake != INVALID_HANDLE_VALUE) CloseHandle(hWake);
        if (g_App->m_ipcThread.joinable()) g_App->m_ipcThread.join();
        NOTIFYICONDATAW nid{ sizeof(nid) };
        nid.hWnd = hwnd; nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        g_App->ShutdownGraphics();
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool SaveWicBitmapPng(IWICImagingFactory* wic, IWICBitmap* bmp, const std::wstring& outPath) {
    if (!wic || !bmp) return false;
    IWICStream* stream = nullptr;
    if (FAILED(wic->CreateStream(&stream)) || !stream) return false;
    bool ok = false;
    if (SUCCEEDED(stream->InitializeFromFilename(outPath.c_str(), GENERIC_WRITE))) {
        IWICBitmapEncoder* enc = nullptr;
        if (SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && enc) {
            if (SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache))) {
                IWICBitmapFrameEncode* frame = nullptr;
                if (SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) && frame) {
                    if (SUCCEEDED(frame->Initialize(nullptr))) {
                        UINT w = 0, h = 0;
                        bmp->GetSize(&w, &h);
                        frame->SetSize(w, h);
                        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
                        frame->SetPixelFormat(&fmt);
                        if (SUCCEEDED(frame->WriteSource(bmp, nullptr)) && SUCCEEDED(frame->Commit())) {
                            ok = SUCCEEDED(enc->Commit());
                        }
                    }
                    frame->Release();
                }
            }
            enc->Release();
        }
    }
    stream->Release();
    return ok;
}

int RenderOffscreenScreenshots(const std::wstring& outDir) {
    QRWApp app{};
    g_App = &app;
    app.m_cfg = ConfigManager::Load();
    app.m_telemetry.Load();
    app.m_driveInfo = QueryDriveHealthForPath(app.m_cfg.snapshotDir);
    app.InitGraphics();
    if (!app.m_d2dFactory || !app.m_wicFactory) return 1;

    CreateDirectoryW(outDir.c_str(), nullptr);
    constexpr float kDpi = 120.0f;
    auto makeRt = [&](UINT dipW, UINT dipH, IWICBitmap** outBmp, ID2D1RenderTarget** outRt) -> bool {
        UINT pxW = static_cast<UINT>(dipW * kDpi / 96.0f);
        UINT pxH = static_cast<UINT>(dipH * kDpi / 96.0f);
        if (FAILED(app.m_wicFactory->CreateBitmap(pxW, pxH, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, outBmp))) return false;
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            kDpi, kDpi);
        return SUCCEEDED(app.m_d2dFactory->CreateWicBitmapRenderTarget(*outBmp, props, outRt));
    };

    // 1. Options Tab 0 & Tab 1
    OptState st{};
    st.draft = app.m_cfg;
    st.drives = EnumerateSnapshotDrives();
    st.curDriveInfo = app.m_driveInfo;
    st.todayBytes = app.m_telemetry.GetTodayBytes();
    st.monthBytes = app.m_telemetry.GetMonthBytes();
    st.lifetimeBytes = app.m_telemetry.GetLifetimeBytes();
    st.lastBytes = app.m_telemetry.GetLastOffloadBytes();
    st.lifetimeOffloads = app.m_telemetry.GetLifetimeOffloads();

    for (int tab = 0; tab < 2; ++tab) {
        st.activeTab = tab;
        IWICBitmap* bmp = nullptr;
        ID2D1RenderTarget* rt = nullptr;
        if (makeRt(560, 630, &bmp, &rt)) {
            RenderOptionsD2D(nullptr, &st, nullptr, rt);
            SaveWicBitmapPng(app.m_wicFactory, bmp, outDir + (tab == 0 ? L"\\options-modal.png" : L"\\options-ssd-storage.png"));
        }
        if (rt) rt->Release();
        if (bmp) bmp->Release();
    }

    // 2. Main window (with sample rows if no live games detected)
    app.m_lastVramValid = VramEvictor::Instance().QuerySystemBudget(app.m_lastVram);
    app.m_rows.push_back({ L"Armored Core VI", L"Paused on NVMe  •  Disk 412.0 MB", L"NVMe", L"NVME 0W", L"armoredcore6.exe", L"", L"", 0, nullptr, RowIndicator::YellowPaused, false, true, false });
    app.m_rows.push_back({ L"Elden Ring", L"Instant Pause  •  PID 18420  •  VRAM 2.1 GB", L"RAM", L"PRESSURE", L"eldenring.exe", L"", L"", 18420, nullptr, RowIndicator::YellowPaused, true, false, false });
    app.m_selectedIdx = 0;
    {
        IWICBitmap* bmp = nullptr;
        ID2D1RenderTarget* rt = nullptr;
        if (makeRt(660, 500, &bmp, &rt)) {
            app.RenderMainD2D(nullptr, nullptr, rt);
            SaveWicBitmapPng(app.m_wicFactory, bmp, outDir + L"\\main-window.png");
        }
        if (rt) rt->Release();
        if (bmp) bmp->Release();
    }

    app.ShutdownGraphics();
    g_App = nullptr;
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, LPWSTR lpCmdLine, int nCmdShow) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    if (lpCmdLine) {
        std::wstring cmd(lpCmdLine);
        const std::wstring flag = L"--render-screenshots ";
        if (cmd.rfind(flag, 0) == 0) {
            std::wstring outDir = cmd.substr(flag.size());
            while (!outDir.empty() && (outDir.front() == L'"' || outDir.front() == L' ')) outDir.erase(outDir.begin());
            while (!outDir.empty() && (outDir.back() == L'"' || outDir.back() == L' ')) outDir.pop_back();
            int rc = outDir.empty() ? 1 : RenderOffscreenScreenshots(outDir);
            CoUninitialize();
            return rc;
        }
    }

    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\QuickResumeWindowsV2_SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND ex = FindWindowW(L"QRWMainWindowClass", nullptr)) {
            ShowWindow(ex, SW_SHOW);
            SetForegroundWindow(ex);
        }
        if (hMutex) CloseHandle(hMutex);
        return 0;
    }

    QRWApp app{};
    g_App = &app;
    app.m_hInst = hInstance;
    app.m_cfg = ConfigManager::Load();
    app.m_telemetry.Load();
    app.m_arbitrator.LoadGameHistories(app.m_telemetry.GetAllGameHistories());
    app.m_driveInfo = QueryDriveHealthForPath(app.m_cfg.snapshotDir);
    app.m_engine = std::make_unique<SnapshotEngine>(app.m_cfg.snapshotDir, app.m_cfg.maxStoreBytes);
    app.InitGraphics();

    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring dir(exePath);
    size_t sl = dir.find_last_of(L"\\/");
    app.m_trimDllPath = (sl == std::wstring::npos ? L"" : dir.substr(0, sl + 1)) + L"qresume_trim.dll";

    HBRUSH hDarkBg = CreateSolidBrush(kWindowBg);

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.hInstance = hInstance;
    HICON hAppIconBig = static_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(101), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON),
        LR_DEFAULTCOLOR | LR_SHARED));
    HICON hAppIconSm = static_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(101), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR | LR_SHARED));
    wc.hIcon = hAppIconBig ? hAppIconBig : LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = hAppIconSm ? hAppIconSm : wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = hDarkBg;
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = MainWndProc;
    wc.lpszClassName = L"QRWMainWindowClass";
    RegisterClassExW(&wc);

    wc.style = 0;
    wc.hbrBackground = nullptr;
    wc.lpfnWndProc = OverlayWndProc;
    wc.lpszClassName = L"QRWOverlayClass";
    RegisterClassExW(&wc);

    wc.hbrBackground = hDarkBg;
    wc.lpfnWndProc = OptionsWndProc;
    wc.lpszClassName = L"QRWOptionsClass";
    RegisterClassExW(&wc);

    app.m_hOverlay = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                                     L"QRWOverlayClass", L"Quick-Resume Overlay", WS_POPUP,
                                     0, 0, 10, 10, nullptr, nullptr, hInstance, nullptr);

    HMONITOR hm = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(hm, &mi);
    int initW = 660, initH = 560;
    int initX = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - initW) / 2;
    int initY = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - initH) / 2;

    HWND hwnd = CreateWindowExW(0, L"QRWMainWindowClass", L"Quick-Resume-Windows v2",
                                WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_CLIPCHILDREN,
                                initX, initY, initW, initH,
                                nullptr, nullptr, hInstance, nullptr);
    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (hDarkBg) DeleteObject(hDarkBg);
    if (hMutex) CloseHandle(hMutex);
    CoUninitialize();
    return 0;
}
