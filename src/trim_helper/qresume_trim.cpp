// qresume_trim.cpp — Lightweight In-Process DXGI Trim Helper (Non-Anti-Cheat Games Only)
//
// Loaded briefly into non-anti-cheat games right before suspending threads.
// Calls IDXGIDevice3::Trim() to cleanly ask the graphics driver to release
// scratch/cached VRAM allocations, then immediately unloads itself.

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>

namespace {

DWORD WINAPI TrimWorkerThread(LPVOID param) {
    HMODULE hSelf = static_cast<HMODULE>(param);

    // If the host process has D3D11/DXGI loaded, create a lightweight reference to the
    // adapter's DXGI device and issue IDXGIDevice3::Trim() to trigger driver-side residency trim.
    HMODULE hD3d11 = GetModuleHandleW(L"d3d11.dll");
    if (hD3d11) {
        using PFN_D3D11CreateDevice = HRESULT(WINAPI*)(
            IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
            const D3D_FEATURE_LEVEL*, UINT, UINT,
            ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
        auto fnCreate = reinterpret_cast<PFN_D3D11CreateDevice>(GetProcAddress(hD3d11, "D3D11CreateDevice"));
        if (fnCreate) {
            ID3D11Device* dev = nullptr;
            ID3D11DeviceContext* ctx = nullptr;
            if (SUCCEEDED(fnCreate(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                   D3D11_SDK_VERSION, &dev, nullptr, &ctx)) && dev) {
                IDXGIDevice3* dxgiDev3 = nullptr;
                if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice3), reinterpret_cast<void**>(&dxgiDev3))) && dxgiDev3) {
                    dxgiDev3->Trim();
                    dxgiDev3->Release();
                }
                if (ctx) ctx->Release();
                dev->Release();
            }
        }
    }

    FreeLibraryAndExitThread(hSelf, 0);
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID /*reserved*/) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        HANDLE hThread = CreateThread(nullptr, 0, TrimWorkerThread, hModule, 0, nullptr);
        if (hThread) CloseHandle(hThread);
    }
    return TRUE;
}
