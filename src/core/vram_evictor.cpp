// vram_evictor.cpp — Hybrid Dedicated VRAM Clearing Engine
// (WDDM D3DKMT Telemetry + In-Process DXGI Trim + Brief Foreground D3D12 ClearRTV Sweep)

#include "qrw/vram_evictor.hpp"
#include "qrw/process_tree.hpp"

#include <dxgi1_6.h>
#include <d3d12.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <winternl.h>
#include <algorithm>
#include <thread>

namespace qrw {

namespace {

using D3DKMT_HANDLE = UINT;

struct D3DKMT_OPENADAPTERFROMLUID {
    LUID          AdapterLuid;
    D3DKMT_HANDLE hAdapter;
};

struct D3DKMT_CLOSEADAPTER {
    D3DKMT_HANDLE hAdapter;
};

enum D3DKMT_MEMORY_SEGMENT_GROUP : UINT {
    D3DKMT_MEMORY_SEGMENT_GROUP_LOCAL     = 0,
    D3DKMT_MEMORY_SEGMENT_GROUP_NON_LOCAL = 1
};

struct D3DKMT_QUERYVIDEOMEMORYINFO {
    HANDLE                      hProcess;
    D3DKMT_HANDLE               hAdapter;
    D3DKMT_MEMORY_SEGMENT_GROUP MemorySegmentGroup;
    UINT64                      Budget;
    UINT64                      CurrentUsage;
    UINT64                      CurrentReservation;
    UINT64                      AvailableForReservation;
    UINT                        PhysicalAdapterIndex;
};

enum D3DKMT_SCHEDULINGPRIORITYCLASS : UINT {
    D3DKMT_SCHEDULINGPRIORITYCLASS_IDLE         = 0,
    D3DKMT_SCHEDULINGPRIORITYCLASS_BELOW_NORMAL = 1,
    D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL       = 2,
    D3DKMT_SCHEDULINGPRIORITYCLASS_ABOVE_NORMAL = 3,
    D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH         = 4,
    D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME     = 5
};

struct MemPriorityInfo { ULONG MemoryPriority; };

using PFN_OpenAdapter = NTSTATUS(APIENTRY*)(D3DKMT_OPENADAPTERFROMLUID*);
using PFN_CloseAdapter = NTSTATUS(APIENTRY*)(const D3DKMT_CLOSEADAPTER*);
using PFN_QueryVmem = NTSTATUS(APIENTRY*)(D3DKMT_QUERYVIDEOMEMORYINFO*);
using PFN_SetPrio = NTSTATUS(APIENTRY*)(HANDLE, D3DKMT_SCHEDULINGPRIORITYCLASS);

struct KmtDispatch {
    PFN_OpenAdapter  OpenAdapter  = nullptr;
    PFN_CloseAdapter CloseAdapter = nullptr;
    PFN_QueryVmem    QueryVmem    = nullptr;
    PFN_SetPrio      SetPrio      = nullptr;

    KmtDispatch() {
        HMODULE h = LoadLibraryW(L"gdi32.dll");
        if (h) {
            OpenAdapter  = reinterpret_cast<PFN_OpenAdapter>(GetProcAddress(h, "D3DKMTOpenAdapterFromLuid"));
            CloseAdapter = reinterpret_cast<PFN_CloseAdapter>(GetProcAddress(h, "D3DKMTCloseAdapter"));
            QueryVmem    = reinterpret_cast<PFN_QueryVmem>(GetProcAddress(h, "D3DKMTQueryVideoMemoryInfo"));
            SetPrio      = reinterpret_cast<PFN_SetPrio>(GetProcAddress(h, "D3DKMTSetProcessSchedulingPriorityClass"));
        }
    }
    bool Valid() const { return OpenAdapter && CloseAdapter && QueryVmem; }
};

const KmtDispatch& GetKmt() {
    static KmtDispatch s_kmt;
    return s_kmt;
}

void SetTreePriority(const std::vector<DWORD>& pids, bool idle) {
    const auto& kmt = GetKmt();
    for (DWORD pid : pids) {
        HANDLE h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_INFORMATION, FALSE, pid);
        if (!h) h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!h) continue;
        if (kmt.SetPrio) {
            kmt.SetPrio(h, idle ? D3DKMT_SCHEDULINGPRIORITYCLASS_IDLE : D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL);
        }
        SetPriorityClass(h, idle ? IDLE_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS);
        MemPriorityInfo mp{ idle ? 1UL : 5UL };
        SetProcessInformation(h, ProcessMemoryPriority, &mp, sizeof(mp));
        CloseHandle(h);
    }
}

} // namespace

VramEvictor& VramEvictor::Instance() {
    static VramEvictor s_inst;
    return s_inst;
}

std::vector<AdapterInfo> VramEvictor::EnumerateAdapters() {
    std::vector<AdapterInfo> out;
    IDXGIFactory4* fac = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) || !fac) return out;

    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* ad = nullptr;
        if (fac->EnumAdapters1(i, &ad) == DXGI_ERROR_NOT_FOUND) break;
        if (!ad) continue;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(ad->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
            AdapterInfo info{};
            info.adapterLuid = desc.AdapterLuid;
            info.vendorId = desc.VendorId;
            info.deviceId = desc.DeviceId;
            info.dedicatedVramBytes = desc.DedicatedVideoMemory;
            info.description = desc.Description;
            LARGE_INTEGER drv{};
            if (SUCCEEDED(ad->CheckInterfaceSupport(__uuidof(IDXGIDevice), &drv))) {
                info.driverVersion = static_cast<uint64_t>(drv.QuadPart);
            }
            out.push_back(std::move(info));
        }
        ad->Release();
    }
    fac->Release();
    std::sort(out.begin(), out.end(), [](const AdapterInfo& a, const AdapterInfo& b) {
        return a.dedicatedVramBytes > b.dedicatedVramBytes;
    });
    return out;
}

bool VramEvictor::QueryProcessTreeUsage(const std::vector<DWORD>& pids, ProcessGpuUsage& outUsage) {
    outUsage = {};
    const auto& kmt = GetKmt();
    if (!kmt.Valid() || pids.empty()) return false;

    auto adapters = EnumerateAdapters();
    if (adapters.empty()) return false;
    outUsage.primaryAdapterLuid = adapters.front().adapterLuid;
    uint64_t bestLocal = 0;

    for (const auto& ad : adapters) {
        D3DKMT_OPENADAPTERFROMLUID op{ ad.adapterLuid, 0 };
        if (kmt.OpenAdapter(&op) < 0 || !op.hAdapter) continue;
        uint64_t localSum = 0, nonLocalSum = 0, budget = 0;
        for (DWORD pid : pids) {
            HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pid);
            if (!h) h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!h) continue;
            D3DKMT_QUERYVIDEOMEMORYINFO ql{ h, op.hAdapter, D3DKMT_MEMORY_SEGMENT_GROUP_LOCAL };
            if (kmt.QueryVmem(&ql) >= 0) {
                localSum += ql.CurrentUsage;
                if (ql.Budget > budget) budget = ql.Budget;
            }
            D3DKMT_QUERYVIDEOMEMORYINFO qn{ h, op.hAdapter, D3DKMT_MEMORY_SEGMENT_GROUP_NON_LOCAL };
            if (kmt.QueryVmem(&qn) >= 0) nonLocalSum += qn.CurrentUsage;
            CloseHandle(h);
        }
        D3DKMT_CLOSEADAPTER cl{ op.hAdapter };
        kmt.CloseAdapter(&cl);

        outUsage.localVramBytes += localSum;
        outUsage.nonLocalVramBytes += nonLocalSum;
        if (localSum > bestLocal || outUsage.budgetBytes == 0) {
            if (localSum > bestLocal) {
                bestLocal = localSum;
                outUsage.primaryAdapterLuid = ad.adapterLuid;
            }
            if (outUsage.primaryAdapterLuid.LowPart == ad.adapterLuid.LowPart &&
                outUsage.primaryAdapterLuid.HighPart == ad.adapterLuid.HighPart) {
                outUsage.budgetBytes = budget;
            }
        }
    }
    return true;
}

bool VramEvictor::QuerySystemBudget(SystemVramBudget& outBudget) {
    outBudget = {};
    auto adapters = EnumerateAdapters();
    if (adapters.empty()) return false;

    const auto& primary = adapters.front();
    outBudget.adapterLuid = primary.adapterLuid;
    outBudget.dedicatedVramBytes = primary.dedicatedVramBytes;

    IDXGIFactory4* fac = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) && fac) {
        IDXGIAdapter1* ad1 = nullptr;
        if (SUCCEEDED(fac->EnumAdapterByLuid(primary.adapterLuid, IID_PPV_ARGS(&ad1))) && ad1) {
            IDXGIAdapter3* ad3 = nullptr;
            if (SUCCEEDED(ad1->QueryInterface(IID_PPV_ARGS(&ad3))) && ad3) {
                DXGI_QUERY_VIDEO_MEMORY_INFO info{};
                if (SUCCEEDED(ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
                    outBudget.budgetBytes = info.Budget;
                }
                ad3->Release();
            }
            ad1->Release();
        }
        fac->Release();
    }

    const auto& kmt = GetKmt();
    if (kmt.Valid()) {
        D3DKMT_OPENADAPTERFROMLUID op{ primary.adapterLuid, 0 };
        if (kmt.OpenAdapter(&op) >= 0 && op.hAdapter) {
            uint64_t totalUsed = 0;
            HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (hSnap != INVALID_HANDLE_VALUE) {
                PROCESSENTRY32W pe{ sizeof(pe) };
                if (Process32FirstW(hSnap, &pe)) {
                    do {
                        if (pe.th32ProcessID <= 4) continue;
                        HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pe.th32ProcessID);
                        if (!h) h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                        if (!h) continue;
                        D3DKMT_QUERYVIDEOMEMORYINFO q{ h, op.hAdapter, D3DKMT_MEMORY_SEGMENT_GROUP_LOCAL };
                        if (kmt.QueryVmem(&q) >= 0) totalUsed += q.CurrentUsage;
                        CloseHandle(h);
                    } while (Process32NextW(hSnap, &pe));
                }
                CloseHandle(hSnap);
            }
            D3DKMT_CLOSEADAPTER cl{ op.hAdapter };
            kmt.CloseAdapter(&cl);

            outBudget.systemUsedBytes = totalUsed;
            uint64_t cap = (outBudget.budgetBytes > 0) ? outBudget.budgetBytes : outBudget.dedicatedVramBytes;
            outBudget.freeBytes = (cap > totalUsed) ? (cap - totalUsed) : 0;
        }
    }
    return outBudget.dedicatedVramBytes > 0;
}

void VramEvictor::DemotePriorityFast(const std::vector<DWORD>& pids) {
    SetTreePriority(pids, true);
}

void VramEvictor::BoostAndRestoreOnResume(const std::vector<DWORD>& pids, LUID /*adapterLuid*/) {
    SetTreePriority(pids, false);
    const auto& kmt = GetKmt();
    if (!kmt.SetPrio) return;

    for (DWORD pid : pids) {
        HANDLE h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_INFORMATION, FALSE, pid);
        if (!h) h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (h) {
            kmt.SetPrio(h, D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH);
            CloseHandle(h);
        }
    }

    std::vector<DWORD> copy = pids;
    std::thread([copy = std::move(copy)]() {
        Sleep(6000);
        const auto& k = GetKmt();
        if (!k.SetPrio) return;
        for (DWORD pid : copy) {
            HANDLE h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_INFORMATION, FALSE, pid);
            if (!h) h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (h) {
                if (GetPriorityClass(h) != IDLE_PRIORITY_CLASS) {
                    k.SetPrio(h, D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL);
                }
                CloseHandle(h);
            }
        }
    }).detach();
}

bool VramEvictor::TryInProcessDxgiTrim(DWORD rootPid, bool hasAntiCheat, const std::wstring& trimDllPath) {
    // STRICT ANTI-CHEAT SAFETY: never inject into EAC/BattlEye/Vanguard/Enigma processes!
    if (hasAntiCheat || rootPid == 0 || trimDllPath.empty()) return false;
    if (GetFileAttributesW(trimDllPath.c_str()) == INVALID_FILE_ATTRIBUTES) return false;

    HANDLE hProc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION,
                               FALSE, rootPid);
    if (!hProc) return false;

    const size_t bytes = (trimDllPath.size() + 1) * sizeof(wchar_t);
    void* remoteBuf = VirtualAllocEx(hProc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteBuf) {
        CloseHandle(hProc);
        return false;
    }

    bool ok = false;
    if (WriteProcessMemory(hProc, remoteBuf, trimDllPath.c_str(), bytes, nullptr)) {
        auto fnLoad = reinterpret_cast<LPTHREAD_START_ROUTINE>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
        if (fnLoad) {
            HANDLE hThread = CreateRemoteThread(hProc, nullptr, 0, fnLoad, remoteBuf, 0, nullptr);
            if (hThread) {
                WaitForSingleObject(hThread, 600);
                CloseHandle(hThread);
                ok = true;
            }
        }
    }
    VirtualFreeEx(hProc, remoteBuf, 0, MEM_RELEASE);
    CloseHandle(hProc);
    return ok;
}

uint64_t VramEvictor::ForceEvictDedicatedVramSweep(
    const std::vector<DWORD>& allSuspendedPids,
    LUID adapterLuid,
    bool allowBriefForeground)
{
    ProcessGpuUsage before{};
    QueryProcessTreeUsage(allSuspendedPids, before);
    LUID targetLuid = (before.localVramBytes > 0) ? before.primaryAdapterLuid : adapterLuid;

    SetTreePriority(allSuspendedPids, true);

    IDXGIFactory4* fac = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) || !fac) return 0;

    IDXGIAdapter1* ad1 = nullptr;
    if (FAILED(fac->EnumAdapterByLuid(targetLuid, IID_PPV_ARGS(&ad1))) || !ad1) {
        fac->Release();
        return 0;
    }

    DXGI_ADAPTER_DESC1 desc{};
    ad1->GetDesc1(&desc);
    const uint64_t dedicatedVram = desc.DedicatedVideoMemory;

    ID3D12Device* dev = nullptr;
    if (SUCCEEDED(D3D12CreateDevice(ad1, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev))) && dev && dedicatedVram >= (256ULL * 1024 * 1024)) {
        const auto& kmt = GetKmt();
        HANDLE hSelf = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_INFORMATION, FALSE, GetCurrentProcessId());
        if (hSelf && kmt.SetPrio) {
            if (kmt.SetPrio(hSelf, D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME) < 0) {
                kmt.SetPrio(hSelf, D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH);
            }
        }

        ID3D12Device1* dev1 = nullptr;
        dev->QueryInterface(IID_PPV_ARGS(&dev1));

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue* cq = nullptr;
        ID3D12CommandAllocator* ca = nullptr;
        ID3D12GraphicsCommandList* cl = nullptr;
        ID3D12Fence* fence = nullptr;
        HANDLE hEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        bool ready = SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&cq))) &&
                     SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca))) &&
                     SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&cl))) &&
                     SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) &&
                     hEv != nullptr;

        HWND prevFg = GetForegroundWindow();
        DWORD exStyle = WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_TOPMOST;
        if (!allowBriefForeground) exStyle |= WS_EX_NOACTIVATE;

        HWND hWnd = CreateWindowExW(exStyle, L"STATIC", L"", WS_POPUP | WS_VISIBLE,
                                    0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (hWnd) {
            SetLayeredWindowAttributes(hWnd, 0, 1, LWA_ALPHA);
            if (allowBriefForeground) {
                AllowSetForegroundWindow(GetCurrentProcessId());
                SetForegroundWindow(hWnd);
            }
        }

        IDXGISwapChain1* sc = nullptr;
        if (ready && hWnd) {
            DXGI_SWAP_CHAIN_DESC1 scd{};
            scd.Width = 1;
            scd.Height = 1;
            scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            scd.SampleDesc.Count = 1;
            scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            scd.BufferCount = 2;
            scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            if (SUCCEEDED(fac->CreateSwapChainForHwnd(cq, hWnd, &scd, nullptr, nullptr, &sc)) && sc) {
                sc->Present(0, 0);
            }
        }

        IDXGIAdapter3* ad3 = nullptr;
        if (SUCCEEDED(ad1->QueryInterface(IID_PPV_ARGS(&ad3))) && ad3) {
            DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
            if (SUCCEEDED(ad3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi)) && mi.AvailableForReservation > 0) {
                ad3->SetVideoMemoryReservation(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL,
                                               (std::min)((dedicatedVram * 88ULL) / 100ULL, mi.AvailableForReservation));
            }
        }

        constexpr uint64_t kRtBytes = 64ULL * 1024 * 1024;
        const UINT maxRts = static_cast<UINT>((std::min)(uint64_t{160}, (((dedicatedVram * 90ULL) / 100ULL) + kRtBytes - 1) / kRtBytes));

        ID3D12DescriptorHeap* rtvHeap = nullptr;
        UINT rtvInc = 0;
        if (ready && maxRts > 0) {
            D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, maxRts, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
            if (SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)))) {
                rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            }
        }

        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = 4096;
        rd.Height = 4096;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        D3D12_CLEAR_VALUE cv{};
        cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        cv.Color[3] = 1.0f;

        std::vector<ID3D12Resource*> rts;
        std::vector<ID3D12Pageable*> wave;
        rts.reserve(maxRts);
        wave.reserve(8);
        D3D12_CPU_DESCRIPTOR_HANDLE rtvStart = rtvHeap ? rtvHeap->GetCPUDescriptorHandleForHeapStart() : D3D12_CPU_DESCRIPTOR_HANDLE{};

        UINT64 fVal = 0;
        bool clOpen = ready;
        ULONGLONG t0 = GetTickCount64();

        auto flushWave = [&]() {
            if (!wave.empty()) {
                dev->MakeResident(static_cast<UINT>(wave.size()), wave.data());
                wave.clear();
            }
            if (ready && clOpen) {
                cl->Close();
                clOpen = false;
                ID3D12CommandList* lists[] = { cl };
                cq->ExecuteCommandLists(1, lists);
                if (sc) sc->Present(0, 0);
                ++fVal;
                cq->Signal(fence, fVal);
                fence->SetEventOnCompletion(fVal, hEv);
                WaitForSingleObject(hEv, 1200);
            }
        };

        for (UINT i = 0; i < maxRts && (GetTickCount64() - t0) < 2500; ++i) {
            if (ready && !clOpen) {
                ca->Reset();
                cl->Reset(ca, nullptr);
                clOpen = true;
            }
            ID3D12Resource* res = nullptr;
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                    D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                                    IID_PPV_ARGS(&res))) || !res) {
                break;
            }
            rts.push_back(res);
            wave.push_back(res);
            if (dev1) {
                ID3D12Pageable* pg = res;
                D3D12_RESIDENCY_PRIORITY pr = D3D12_RESIDENCY_PRIORITY_MAXIMUM;
                dev1->SetResidencyPriority(1, &pg, &pr);
            }
            if (ready && rtvHeap) {
                D3D12_CPU_DESCRIPTOR_HANDLE hRtv{ rtvStart.ptr + static_cast<SIZE_T>(i) * rtvInc };
                dev->CreateRenderTargetView(res, nullptr, hRtv);
                cl->ClearRenderTargetView(hRtv, cv.Color, 0, nullptr);
            }
            if (wave.size() >= 8) flushWave();
        }
        flushWave();

        for (auto* r : rts) r->Release();
        if (rtvHeap) rtvHeap->Release();
        if (sc) sc->Release();
        if (hWnd) DestroyWindow(hWnd);
        if (allowBriefForeground && prevFg && IsWindow(prevFg) && IsWindowVisible(prevFg)) {
            SetForegroundWindow(prevFg);
        }
        if (ad3) {
            ad3->SetVideoMemoryReservation(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, 0);
            ad3->Release();
        }
        if (hEv) CloseHandle(hEv);
        if (fence) fence->Release();
        if (cl) cl->Release();
        if (ca) ca->Release();
        if (cq) cq->Release();
        if (dev1) dev1->Release();
        if (hSelf) {
            if (kmt.SetPrio) kmt.SetPrio(hSelf, D3DKMT_SCHEDULINGPRIORITYCLASS_NORMAL);
            CloseHandle(hSelf);
        }
        dev->Release();
    }

    ad1->Release();
    fac->Release();

    // Trim newly paged-out VRAM backing pages from all suspended games' System RAM!
    ProcessTree::TrimWorkingSets(allSuspendedPids);
    EmptyWorkingSet(GetCurrentProcess());

    ProcessGpuUsage after{};
    QueryProcessTreeUsage(allSuspendedPids, after);
    return (before.localVramBytes > after.localVramBytes) ? (before.localVramBytes - after.localVramBytes) : 0;
}

uint64_t VramEvictor::QueryDriverVersionForLuid(LUID adapterLuid) {
    for (const auto& ad : EnumerateAdapters()) {
        if (ad.adapterLuid.LowPart == adapterLuid.LowPart && ad.adapterLuid.HighPart == adapterLuid.HighPart) {
            return ad.driverVersion;
        }
    }
    auto all = EnumerateAdapters();
    return all.empty() ? 0 : all.front().driverVersion;
}

bool VramEvictor::ValidateDriverVersion(LUID savedLuid, uint64_t savedDriverVersion) {
    if (savedDriverVersion == 0) return true;
    uint64_t cur = QueryDriverVersionForLuid(savedLuid);
    return cur == 0 || cur == savedDriverVersion;
}

} // namespace qrw
