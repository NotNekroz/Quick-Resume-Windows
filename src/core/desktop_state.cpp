// desktop_state.cpp — DWM Cloaking, Multi-Monitor Fullscreen Placement & WASAPI Audio Mute

#include "qrw/desktop_state.hpp"
#include "qrw/process_tree.hpp"

#include <dwmapi.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <algorithm>
#include <chrono>
#include <unordered_set>

#ifndef DWMWA_CLOAK
#define DWMWA_CLOAK 13
#endif

namespace qrw {

namespace {

bool IsWindowFullscreenLike(HWND hwnd, RECT& outRect) {
    if (!GetWindowRect(hwnd, &outRect)) return false;
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(hMon, &mi)) return false;
    const int winW = outRect.right - outRect.left;
    const int winH = outRect.bottom - outRect.top;
    const int monW = mi.rcMonitor.right - mi.rcMonitor.left;
    const int monH = mi.rcMonitor.bottom - mi.rcMonitor.top;
    return (winW >= monW - 4 && winH >= monH - 4);
}

void SafeRelease(IUnknown* p) {
    if (p) p->Release();
}

std::vector<HWND> EnumAllVisibleTreeWindows(const std::unordered_set<DWORD>& pidSet) {
    struct Ctx {
        const std::unordered_set<DWORD>& pidSet;
        std::vector<HWND>                hwnds;
    } ctx{ pidSet, {} };

    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (!IsWindowVisible(h)) return TRUE;
        DWORD wpid = 0;
        GetWindowThreadProcessId(h, &wpid);
        if (c->pidSet.count(wpid)) {
            c->hwnds.push_back(h);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    return ctx.hwnds;
}

} // namespace

bool DesktopState::SetTreeAudioMute(const std::vector<DWORD>& pids, bool mute) {
    if (pids.empty()) return false;
    std::unordered_set<DWORD> pidSet(pids.begin(), pids.end());

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool needUninit = SUCCEEDED(hrCo);

    bool anyChanged = false;
    IMMDeviceEnumerator* pEnum = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&pEnum))) && pEnum) {
        IMMDeviceCollection* pColl = nullptr;
        if (SUCCEEDED(pEnum->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &pColl)) && pColl) {
            UINT devCount = 0;
            pColl->GetCount(&devCount);
            for (UINT d = 0; d < devCount; ++d) {
                IMMDevice* pDev = nullptr;
                if (FAILED(pColl->Item(d, &pDev)) || !pDev) continue;
                IAudioSessionManager2* pMgr = nullptr;
                if (SUCCEEDED(pDev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                             reinterpret_cast<void**>(&pMgr))) && pMgr) {
                    IAudioSessionEnumerator* pSessEnum = nullptr;
                    if (SUCCEEDED(pMgr->GetSessionEnumerator(&pSessEnum)) && pSessEnum) {
                        int sCount = 0;
                        pSessEnum->GetCount(&sCount);
                        for (int s = 0; s < sCount; ++s) {
                            IAudioSessionControl* pCtrl = nullptr;
                            if (FAILED(pSessEnum->GetSession(s, &pCtrl)) || !pCtrl) continue;
                            IAudioSessionControl2* pCtrl2 = nullptr;
                            if (SUCCEEDED(pCtrl->QueryInterface(__uuidof(IAudioSessionControl2),
                                                                reinterpret_cast<void**>(&pCtrl2))) && pCtrl2) {
                                DWORD sPid = 0;
                                if (SUCCEEDED(pCtrl2->GetProcessId(&sPid)) && pidSet.count(sPid)) {
                                    ISimpleAudioVolume* pVol = nullptr;
                                    if (SUCCEEDED(pCtrl->QueryInterface(__uuidof(ISimpleAudioVolume),
                                                                        reinterpret_cast<void**>(&pVol))) && pVol) {
                                        if (SUCCEEDED(pVol->SetMute(mute ? TRUE : FALSE, nullptr))) {
                                            anyChanged = true;
                                        }
                                        SafeRelease(pVol);
                                    }
                                }
                                SafeRelease(pCtrl2);
                            }
                            SafeRelease(pCtrl);
                        }
                        SafeRelease(pSessEnum);
                    }
                    SafeRelease(pMgr);
                }
                SafeRelease(pDev);
            }
            SafeRelease(pColl);
        }
        SafeRelease(pEnum);
    }

    if (needUninit) CoUninitialize();
    return anyChanged;
}

void DesktopState::DetachOnSuspend(
    const ProcessTreeInfo& tree,
    bool hideWindow,
    bool muteAudio,
    SavedWindowSessionState& outState,
    uint32_t focusTrimGraceMs)
{
    outState.rootPid = tree.rootPid;
    outState.mainHwnd = tree.foregroundHwnd;
    outState.suspendedPids = tree.pids;
    outState.allWindows.clear();

    // Release cursor lock so mouse isn't trapped after hiding a fullscreen game
    ClipCursor(nullptr);

    std::unordered_set<DWORD> pidSet(tree.pids.begin(), tree.pids.end());
    std::vector<HWND> hwnds;
    auto pushUnique = [&](HWND h) {
        if (!h || !IsWindow(h)) return;
        if (std::find(hwnds.begin(), hwnds.end(), h) == hwnds.end()) {
            hwnds.push_back(h);
        }
    };

    pushUnique(tree.foregroundHwnd);
    for (HWND h : EnumAllVisibleTreeWindows(pidSet)) pushUnique(h);
    for (HWND h : ProcessTree::FindProcessWindows(tree.pids)) pushUnique(h);

    for (HWND h : hwnds) {
        SavedSingleWindowInfo info{};
        info.hwnd = h;
        info.placement.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(h, &info.placement);
        info.style = GetWindowLongPtrW(h, GWL_STYLE);
        info.exStyle = GetWindowLongPtrW(h, GWL_EXSTYLE);
        info.isFullscreen = IsWindowFullscreenLike(h, info.screenRect);
        outState.allWindows.push_back(info);
    }

    if (!outState.allWindows.empty()) {
        const auto& m = outState.allWindows.front();
        outState.mainHwnd = m.hwnd;
        outState.placement = m.placement;
        outState.mainScreenRect = m.screenRect;
        outState.style = m.style;
        outState.exStyle = m.exStyle;
        outState.mainIsFullscreen = m.isFullscreen;
    }

    auto focusYieldTime = std::chrono::steady_clock::now();
    if (hideWindow) {
        if (HWND fg = GetForegroundWindow()) {
            DWORD fgPid = 0;
            GetWindowThreadProcessId(fg, &fgPid);
            if (pidSet.count(fgPid)) {
                HWND hShell = FindWindowW(L"Shell_TrayWnd", nullptr);
                if (!hShell) hShell = GetShellWindow();
                if (hShell) SetForegroundWindow(hShell);
            }
        }
        focusYieldTime = std::chrono::steady_clock::now();

        outState.wasCloaked = true;
        BOOL cloak = TRUE;
        for (const auto& w : outState.allWindows) {
            DwmSetWindowAttribute(w.hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
            LONG_PTR newEx = (w.exStyle & ~WS_EX_APPWINDOW) | WS_EX_TOOLWINDOW;
            SetWindowLongPtrW(w.hwnd, GWL_EXSTYLE, newEx);
            ShowWindowAsync(w.hwnd, SW_HIDE);
            SetWindowPos(w.hwnd, nullptr, 0, 0, 0, 0,
                         SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_ASYNCWINDOWPOS);
        }
    }

    if (muteAudio) {
        outState.wasMuted = SetTreeAudioMute(tree.pids, true);
    }

    if (hideWindow && !outState.allWindows.empty()) {
        auto t0 = std::chrono::steady_clock::now();
        bool nudged = false;
        bool hardHidden = false;
        while (true) {
            bool allHidden = true;
            for (const auto& w : outState.allWindows) {
                if (IsWindow(w.hwnd) && IsWindowVisible(w.hwnd)) {
                    allHidden = false;
                    break;
                }
            }
            if (allHidden) break;

            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            if (elapsed >= 250) break;

            if (!nudged && elapsed >= 100) {
                nudged = true;
                for (const auto& w : outState.allWindows) {
                    if (IsWindow(w.hwnd) && IsWindowVisible(w.hwnd)) {
                        ShowWindowAsync(w.hwnd, SW_HIDE);
                        SendMessageTimeoutW(w.hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 40, nullptr);
                    }
                }
            }
            if (!hardHidden && elapsed >= 200) {
                hardHidden = true;
                for (const auto& w : outState.allWindows) {
                    if (IsWindow(w.hwnd) && IsWindowVisible(w.hwnd)) {
                        LONG_PTR st = GetWindowLongPtrW(w.hwnd, GWL_STYLE);
                        if ((st & WS_VISIBLE) != 0) {
                            SetWindowLongPtrW(w.hwnd, GWL_STYLE, st & ~WS_VISIBLE);
                        }
                        SetWindowPos(w.hwnd, nullptr, 0, 0, 0, 0,
                                     SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_ASYNCWINDOWPOS);
                    }
                }
            }
            Sleep(4);
        }
    }

    if (hideWindow && focusTrimGraceMs > 0) {
        auto sinceYield = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - focusYieldTime).count();
        if (sinceYield >= 0 && sinceYield < static_cast<long long>(focusTrimGraceMs)) {
            Sleep(static_cast<DWORD>(focusTrimGraceMs - static_cast<uint32_t>(sinceYield)));
        }
    }
}

void DesktopState::RestoreOnResume(const SavedWindowSessionState& savedState) {
    if (savedState.wasMuted) {
        SetTreeAudioMute(savedState.suspendedPids, false);
    }

    BOOL uncloak = FALSE;
    auto restoreOne = [&](HWND h, LONG_PTR origStyle, LONG_PTR origEx, const WINDOWPLACEMENT* pl, bool isFs) {
        if (!h || !IsWindow(h)) return;
        if (savedState.wasCloaked) {
            if ((origStyle & WS_VISIBLE) != 0 && (GetWindowLongPtrW(h, GWL_STYLE) & WS_VISIBLE) == 0) {
                SetWindowLongPtrW(h, GWL_STYLE, GetWindowLongPtrW(h, GWL_STYLE) | WS_VISIBLE);
            }
            SetWindowLongPtrW(h, GWL_EXSTYLE, origEx);
            DwmSetWindowAttribute(h, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
            ShowWindowAsync(h, SW_SHOWNOACTIVATE);
            SetWindowPos(h, nullptr, 0, 0, 0, 0,
                         SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_ASYNCWINDOWPOS);
        }
        if (isFs) {
            HMONITOR hMon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{ sizeof(mi) };
            if (GetMonitorInfoW(hMon, &mi)) {
                SetWindowPos(h, HWND_TOP,
                             mi.rcMonitor.left, mi.rcMonitor.top,
                             mi.rcMonitor.right - mi.rcMonitor.left,
                             mi.rcMonitor.bottom - mi.rcMonitor.top,
                             SWP_SHOWWINDOW | SWP_FRAMECHANGED);
            }
        } else if (pl && pl->length == sizeof(WINDOWPLACEMENT)) {
            WINDOWPLACEMENT copy = *pl;
            if (copy.showCmd == SW_HIDE || copy.showCmd == SW_SHOWMINIMIZED) {
                copy.showCmd = SW_SHOWNORMAL;
            }
            SetWindowPlacement(h, &copy);
        }
    };

    if (!savedState.allWindows.empty()) {
        for (size_t i = savedState.allWindows.size(); i-- > 0;) {
            const auto& w = savedState.allWindows[i];
            restoreOne(w.hwnd, w.style, w.exStyle, &w.placement, w.isFullscreen);
        }
    } else if (savedState.mainHwnd && IsWindow(savedState.mainHwnd)) {
        restoreOne(savedState.mainHwnd, savedState.style, savedState.exStyle, &savedState.placement, savedState.mainIsFullscreen);
    }

    HWND mainH = savedState.mainHwnd;
    if (mainH && IsWindow(mainH)) {
        AllowSetForegroundWindow(savedState.rootPid ? savedState.rootPid : ASFW_ANY);
        ShowWindowAsync(mainH, savedState.mainIsFullscreen ? SW_SHOW : SW_RESTORE);
        for (int i = 0; i < 20 && !IsWindowVisible(mainH); ++i) Sleep(4);
        SetForegroundWindow(mainH);
        SetWindowPos(mainH, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    }
}

} // namespace qrw
