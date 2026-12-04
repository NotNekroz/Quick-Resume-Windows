// process_tree.cpp — 3D Graphics API Detection, PE FileDescription Resolver, Launcher Filtering & NT Suspend/Resume

#include "qrw/process_tree.hpp"
#include "qrw/vram_evictor.hpp"

#include <tlhelp32.h>
#include <psapi.h>
#include <dwmapi.h>
#include <winternl.h>
#include <algorithm>
#include <cwctype>
#include <unordered_map>
#include <unordered_set>

#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif

namespace qrw {

namespace {

using PFN_NtSuspendProcess = NTSTATUS(NTAPI*)(HANDLE);
using PFN_NtResumeProcess  = NTSTATUS(NTAPI*)(HANDLE);
using PFN_NtQuerySystemInfo = NTSTATUS(NTAPI*)(ULONG, PVOID, ULONG, PULONG);

struct NtApi {
    PFN_NtSuspendProcess  SuspendProcess  = nullptr;
    PFN_NtResumeProcess   ResumeProcess   = nullptr;
    PFN_NtQuerySystemInfo QuerySystemInfo = nullptr;
    NtApi() {
        HMODULE h = GetModuleHandleW(L"ntdll.dll");
        if (h) {
            SuspendProcess  = reinterpret_cast<PFN_NtSuspendProcess>(GetProcAddress(h, "NtSuspendProcess"));
            ResumeProcess   = reinterpret_cast<PFN_NtResumeProcess>(GetProcAddress(h, "NtResumeProcess"));
            QuerySystemInfo = reinterpret_cast<PFN_NtQuerySystemInfo>(GetProcAddress(h, "NtQuerySystemInformation"));
        }
    }
};

const NtApi& GetNt() {
    static NtApi s_nt;
    return s_nt;
}

std::wstring BaseFileName(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? path : path.substr(pos + 1);
}

std::wstring StripExe(const std::wstring& exe) {
    std::wstring low = ProcessTree::ToLower(exe);
    if (low.size() > 4 && low.compare(low.size() - 4, 4, L".exe") == 0) {
        return exe.substr(0, exe.size() - 4);
    }
    return exe;
}

bool IsLauncherExe(const std::wstring& lower) {
    static const std::unordered_set<std::wstring> kLaunchers = {
        L"explorer.exe", L"steam.exe", L"steamwebhelper.exe", L"epicgameslauncher.exe",
        L"epicwebhelper.exe", L"eadesktop.exe", L"eabackgroundservice.exe", L"upc.exe",
        L"ubisoftconnect.exe", L"battle.net.exe", L"galaxyclient.exe", L"playnite.desktopapp.exe",
        L"playnite.fullscreenapp.exe", L"xboxpcapp.exe", L"gamingservices.exe",
        L"cmd.exe", L"powershell.exe", L"pwsh.exe", L"windowsterminal.exe", L"conhost.exe",
        L"svchost.exe", L"services.exe", L"runtimebroker.exe", L"applicationframehost.exe"
    };
    return kLaunchers.count(lower) != 0;
}

bool IsAntiCheatWrapperExe(const std::wstring& lower, std::wstring& acName) {
    if (lower == L"start_protected_game.exe" || lower.find(L"easyanticheat") != std::wstring::npos) {
        acName = L"Easy Anti-Cheat";
        return true;
    }
    if (lower.find(L"beservice") != std::wstring::npos || lower.find(L"battleye") != std::wstring::npos) {
        acName = L"BattlEye";
        return true;
    }
    if (lower.find(L"vgc") != std::wstring::npos || lower.find(L"vgtray") != std::wstring::npos) {
        acName = L"Riot Vanguard";
        return true;
    }
    return false;
}

struct ModuleSignals {
    bool hasUiFramework = false;
    bool hasGameSignal  = false;
};

void InspectProcessModules(DWORD pid, ProcessTreeInfo& info, ModuleSignals& signals) {
    HANDLE hProc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!hProc) return;

    HMODULE mods[1024]{};
    DWORD needed = 0;
    bool hasDx12 = false, hasVulkan = false, hasDx11 = false, hasOpenGl = false, hasDx9 = false;

    static const std::unordered_set<std::wstring> kUiFrameworkDlls = {
        L"microsoft.ui.xaml.dll", L"windows.ui.xaml.dll", L"webview2loader.dll",
        L"embeddedbrowserwebview.dll", L"msedge.dll", L"edgehtml.dll",
        L"libcef.dll", L"chrome_elf.dll", L"libegl.dll", L"libglesv2.dll",
        L"wpfgfx_v0400.dll", L"wpfgfx_cor3.dll", L"presentationnative_cor3.dll",
        L"qt5widgets.dll", L"qt6widgets.dll"
    };

    static const std::unordered_set<std::wstring> kGameSignalDlls = {
        L"vulkan-1.dll", L"d3d9.dll", L"opengl32.dll",
        L"xinput1_3.dll", L"xinput1_4.dll", L"xinput9_1_0.dll", L"dinput8.dll",
        L"steam_api64.dll", L"steam_api.dll", L"eossdk-win64-shipping.dll",
        L"unityplayer.dll", L"fmod.dll", L"fmodstudio.dll",
        L"xaudio2_9.dll", L"xaudio2_7.dll", L"nvngx_dlss.dll",
        L"amd_fidelityfx_dx12.dll", L"sdl2.dll", L"sdl3.dll", L"glfw3.dll",
        L"openal32.dll", L"bink2w64.dll", L"physx3_x64.dll", L"physx_64.dll",
        L"d3dx9_43.dll", L"d3dx11_43.dll", L"d3dcompiler_47.dll", L"dxcompiler.dll"
    };

    if (EnumProcessModulesEx(hProc, mods, sizeof(mods), &needed, LIST_MODULES_ALL)) {
        DWORD count = (std::min)(static_cast<DWORD>(std::size(mods)), needed / static_cast<DWORD>(sizeof(HMODULE)));
        for (DWORD i = 0; i < count; ++i) {
            wchar_t name[MAX_PATH]{};
            if (!GetModuleBaseNameW(hProc, mods[i], name, MAX_PATH)) continue;
            std::wstring lower = ProcessTree::ToLower(name);
            if (lower == L"d3d12.dll" || lower == L"d3d12core.dll") hasDx12 = true;
            else if (lower == L"vulkan-1.dll") hasVulkan = true;
            else if (lower == L"d3d11.dll") hasDx11 = true;
            else if (lower == L"opengl32.dll") hasOpenGl = true;
            else if (lower == L"d3d9.dll" || lower == L"d3d10.dll" || lower == L"d3d10_1.dll") hasDx9 = true;

            if (kUiFrameworkDlls.count(lower)) signals.hasUiFramework = true;
            if (kGameSignalDlls.count(lower)) signals.hasGameSignal = true;

            if (lower.find(L"easyanticheat") != std::wstring::npos) {
                info.hasAntiCheat = true;
                signals.hasGameSignal = true;
                if (info.antiCheatName.empty()) info.antiCheatName = L"Easy Anti-Cheat";
            } else if (lower.find(L"battleye") != std::wstring::npos || lower == L"beclient_x64.dll") {
                info.hasAntiCheat = true;
                signals.hasGameSignal = true;
                if (info.antiCheatName.empty()) info.antiCheatName = L"BattlEye";
            } else if (lower == L"enigma64.dll" || lower.find(L"denuvo") != std::wstring::npos) {
                info.hasAntiCheat = true;
                signals.hasGameSignal = true;
                if (info.antiCheatName.empty()) info.antiCheatName = L"DRM/Anti-Tamper";
            }
        }
    }

    if (hasDx12) info.graphicsApi = L"DX12";
    else if (hasVulkan) info.graphicsApi = L"Vulkan";
    else if (hasDx11) info.graphicsApi = L"DX11";
    else if (hasOpenGl) info.graphicsApi = L"OpenGL";
    else if (hasDx9) info.graphicsApi = L"DX9";

    CloseHandle(hProc);
}

std::unordered_set<DWORD> SnapshotSuspendedPids() {
    std::unordered_set<DWORD> result;
    const auto& nt = GetNt();
    if (!nt.QuerySystemInfo) return result;

    ULONG bufSz = 2 * 1024 * 1024;
    std::vector<uint8_t> buf;
    for (int a = 0; a < 4; ++a) {
        buf.resize(bufSz);
        ULONG retLen = 0;
        NTSTATUS st = nt.QuerySystemInfo(5 /*SystemProcessInformation*/, buf.data(), bufSz, &retLen);
        if (st >= 0) {
            size_t off = 0;
            while (off < buf.size()) {
                const auto* spi = reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(buf.data() + off);
                if (spi->NumberOfThreads > 0) {
                    const auto* threads = reinterpret_cast<const SYSTEM_THREAD_INFORMATION*>(
                        reinterpret_cast<const uint8_t*>(spi) + sizeof(SYSTEM_PROCESS_INFORMATION));
                    bool allSuspended = true;
                    for (ULONG t = 0; t < spi->NumberOfThreads; ++t) {
                        // ThreadState == 5 (Waiting) && WaitReason == 5 (Suspended)
                        if (!(threads[t].ThreadState == 5 && threads[t].WaitReason == 5)) {
                            allSuspended = false;
                            break;
                        }
                    }
                    if (allSuspended) {
                        result.insert(static_cast<DWORD>(reinterpret_cast<uintptr_t>(spi->UniqueProcessId)));
                    }
                }
                if (spi->NextEntryOffset == 0) break;
                off += spi->NextEntryOffset;
            }
            break;
        }
        bufSz = (std::max)(bufSz * 2, retLen + 256 * 1024);
    }
    return result;
}

} // namespace

std::wstring ProcessTree::ToLower(std::wstring s) {
    for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
    return s;
}

bool ProcessTree::IsBuiltinExcludedExe(const std::wstring& exeLower) {
    static const std::unordered_set<std::wstring> kExcluded = {
        L"explorer.exe", L"dwm.exe", L"csrss.exe", L"winlogon.exe", L"lsass.exe",
        L"services.exe", L"svchost.exe", L"smss.exe", L"system", L"taskmgr.exe",
        L"quick-resume.exe", L"quick-resume-win.exe", L"quick-resumectl.exe", L"qrwctl.exe",
        L"searchhost.exe", L"shellexperiencehost.exe", L"startmenuexperiencehost.exe",
        L"textinputhost.exe", L"lockapp.exe", L"sihost.exe", L"ctfmon.exe",
        L"chrome.exe", L"msedge.exe", L"msedgewebview2.exe", L"firefox.exe", L"zen.exe", L"brave.exe", L"opera.exe",
        L"discord.exe", L"spotify.exe", L"code.exe", L"antigravity ide.exe", L"obs64.exe",
        L"steam.exe", L"steamwebhelper.exe", L"epicgameslauncher.exe", L"nvidia overlay.exe",
        L"snippingtool.exe", L"screenclippinghost.exe", L"screensketch.exe",
        L"widgets.exe", L"widgetservice.exe", L"gamebar.exe", L"gamebarftserver.exe",
        L"phoneexperiencehost.exe", L"systemsettings.exe", L"winstore.app.exe",
        L"windowsterminal.exe", L"wt.exe", L"xboxapp.exe", L"xboxpcapp.exe"
    };
    return kExcluded.count(exeLower) != 0;
}

bool ProcessTree::IsKnownGameLibraryPath(const std::wstring& fullExePathLower) {
    if (fullExePathLower.empty()) return false;
    static const wchar_t* kLibraryMarkers[] = {
        L"\\steamapps\\common\\", L"\\epic games\\", L"\\gog games\\",
        L"\\xboxgames\\", L"\\ea games\\", L"\\origin games\\",
        L"\\ubisoft game launcher\\games\\", L"\\riot games\\",
        L"\\battle.net\\", L"\\games\\"
    };
    for (const wchar_t* m : kLibraryMarkers) {
        if (fullExePathLower.find(m) != std::wstring::npos) return true;
    }
    return false;
}

bool ProcessTree::IsNonGamePathOrExe(const std::wstring& exeLower, const std::wstring& fullExePathLower) {
    if (exeLower.rfind(L"powertoys.", 0) == 0) return true;

    static const std::unordered_set<std::wstring> kNonGameExes = {
        L"msedgewebview2.exe", L"snippingtool.exe", L"screenclippinghost.exe", L"screensketch.exe",
        L"mspaint.exe", L"notepad.exe", L"calc.exe", L"calculatorapp.exe",
        L"photos.exe", L"photosapp.exe", L"microsoft.photos.exe", L"systemsettings.exe",
        L"widgets.exe", L"widgetservice.exe", L"phoneexperiencehost.exe",
        L"gamebar.exe", L"gamebarftserver.exe", L"xboxapp.exe", L"xboxpcapp.exe",
        L"winstore.app.exe", L"windowsterminal.exe", L"wt.exe",
        L"sharex.exe", L"greenshot.exe", L"flameshot.exe",
        L"dsx.exe", L"msiafterburner.exe", L"rtss.exe",
        L"nvcontainer.exe", L"nvidia share.exe", L"radeonsoftware.exe", L"amdrsserv.exe",
        L"wallpaper32.exe", L"wallpaper64.exe", L"lively.exe",
        L"vlc.exe", L"mpv.exe", L"slack.exe", L"teams.exe", L"ms-teams.exe",
        L"telegram.exe", L"whatsapp.exe", L"notion.exe", L"obsidian.exe",
        L"figma.exe", L"blender.exe", L"devenv.exe", L"rider64.exe",
        L"clion64.exe", L"idea64.exe", L"cursor.exe", L"windsurf.exe",
        L"wootility.exe", L"wootility-lekker.exe", L"stremio.exe", L"stremio-shell-ng.exe",
        L"luatools.exe", L"powertoys.exe"
    };
    if (kNonGameExes.count(exeLower) != 0) return true;

    if (!fullExePathLower.empty()) {
        if (fullExePathLower.find(L"\\windows\\") != std::wstring::npos) return true;

        static const wchar_t* kNonGameDirs[] = {
            L"\\microsoft\\edgewebview\\", L"\\microsoft\\edge\\",
            L"\\google\\chrome\\", L"\\mozilla firefox\\", L"\\powertoys\\",
            L"\\nvidia corporation\\", L"\\amd\\cnext\\", L"\\obs-studio\\",
            L"\\appdata\\local\\dsx\\", L"\\appdata\\local\\discord\\",
            L"\\appdata\\roaming\\spotify\\"
        };
        for (const wchar_t* d : kNonGameDirs) {
            if (fullExePathLower.find(d) != std::wstring::npos) return true;
        }

        if (fullExePathLower.find(L"\\windowsapps\\") != std::wstring::npos) {
            static const wchar_t* kUwpUtilities[] = {
                L"microsoft.screensketch_", L"microsoft.windows", L"microsoft.paint_",
                L"microsoft.photos_", L"microsoft.bing", L"microsoft.store",
                L"microsoft.gamingapp_", L"microsoft.xboxgamingoverlay_",
                L"microsoft.yourphone_", L"microsoft.zune", L"microsoft.clipchamp",
                L"microsoft.copilot", L"microsoft.outlook", L"microsoft.teams",
                L"microsoft.todos", L"microsoft.whiteboard", L"microsoft.stickynotes",
                L"microsoft.sechealthui", L"microsoft.desktopappinstaller",
                L"microsoft.powerautomate", L"microsoftwindows.client."
            };
            for (const wchar_t* u : kUwpUtilities) {
                if (fullExePathLower.find(u) != std::wstring::npos) return true;
            }
        }

        // Electron / CEF wrapper marker check
        auto slash = fullExePathLower.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            std::wstring dir = fullExePathLower.substr(0, slash);
            if (GetFileAttributesW((dir + L"\\resources\\app.asar").c_str()) != INVALID_FILE_ATTRIBUTES ||
                GetFileAttributesW((dir + L"\\resources\\electron.asar").c_str()) != INVALID_FILE_ATTRIBUTES ||
                GetFileAttributesW((dir + L"\\chrome_elf.dll").c_str()) != INVALID_FILE_ATTRIBUTES) {
                return true;
            }
        }
    }
    return false;
}

std::wstring ProcessTree::QueryPeFileDescription(const std::wstring& fullExePath) {
    if (fullExePath.empty()) return L"";
    DWORD dummy = 0;
    DWORD sz = GetFileVersionInfoSizeW(fullExePath.c_str(), &dummy);
    if (sz == 0) return L"";

    std::vector<uint8_t> data(sz);
    if (!GetFileVersionInfoW(fullExePath.c_str(), 0, sz, data.data())) return L"";

    struct LangCp { WORD lang; WORD cp; };
    LangCp* trans = nullptr;
    UINT transLen = 0;
    wchar_t subBlock[128]{};
    if (VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&trans), &transLen) &&
        trans && transLen >= sizeof(LangCp)) {
        std::swprintf(subBlock, std::size(subBlock), L"\\StringFileInfo\\%04x%04x\\FileDescription", trans[0].lang, trans[0].cp);
    } else {
        wcscpy_s(subBlock, L"\\StringFileInfo\\040904b0\\FileDescription");
    }

    wchar_t* desc = nullptr;
    UINT descLen = 0;
    if (VerQueryValueW(data.data(), subBlock, reinterpret_cast<void**>(&desc), &descLen) && desc && descLen > 1) {
        std::wstring out(desc);
        while (!out.empty() && std::iswspace(out.back())) out.pop_back();
        return out;
    }
    return L"";
}

ProcessAccessDiagnostic ProcessTree::DiagnoseAccess(DWORD pid) {
    ProcessAccessDiagnostic d{};
    HANDLE hFull = OpenProcess(PROCESS_SUSPEND_RESUME | PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_VM_OPERATION | PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (hFull) {
        d.canSuspendResume = true;
        d.canReadVm = true;
        d.canWriteVm = true;
        d.grantedAccessMask = PROCESS_SUSPEND_RESUME | PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_VM_OPERATION | PROCESS_QUERY_INFORMATION;
        CloseHandle(hFull);
        return d;
    }
    HANDLE hSusp = OpenProcess(PROCESS_SUSPEND_RESUME | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hSusp) {
        d.canSuspendResume = true;
        d.grantedAccessMask |= PROCESS_SUSPEND_RESUME;
        CloseHandle(hSusp);
    }
    HANDLE hRead = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (hRead) {
        d.canReadVm = true;
        d.grantedAccessMask |= PROCESS_VM_READ;
        CloseHandle(hRead);
    }
    if (!d.canSuspendResume) {
        d.antiCheatDetected = true;
        d.antiCheatName = L"Kernel Anti-Cheat / Protected Process";
    }
    return d;
}

bool ProcessTree::IsProcessAlive(DWORD pid, uint64_t expectedCreateTime100ns) {
    if (pid == 0) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    DWORD code = 0;
    bool alive = GetExitCodeProcess(h, &code) && (code == STILL_ACTIVE);
    if (alive && expectedCreateTime100ns != 0) {
        FILETIME ct{}, et{}, kt{}, ut{};
        if (GetProcessTimes(h, &ct, &et, &kt, &ut)) {
            ULARGE_INTEGER u{ { ct.dwLowDateTime, ct.dwHighDateTime } };
            if (u.QuadPart != expectedCreateTime100ns) alive = false;
        }
    }
    CloseHandle(h);
    return alive;
}

bool ProcessTree::IsProcessSuspendedInKernel(DWORD pid) {
    if (pid == 0) return false;
    auto suspended = SnapshotSuspendedPids();
    return suspended.count(pid) != 0;
}

std::vector<HWND> ProcessTree::FindProcessWindows(const std::vector<DWORD>& pids) {
    struct Ctx {
        std::unordered_set<DWORD> pidSet;
        std::vector<HWND>         hwnds;
    } ctx;
    for (DWORD p : pids) ctx.pidSet.insert(p);

    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        DWORD wpid = 0;
        GetWindowThreadProcessId(h, &wpid);
        if (c->pidSet.count(wpid)) {
            if (GetWindow(h, GW_OWNER) == nullptr) {
                RECT rc{};
                if (GetWindowRect(h, &rc) && (rc.right - rc.left) >= 160 && (rc.bottom - rc.top) >= 100) {
                    c->hwnds.push_back(h);
                }
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.hwnds;
}

bool ProcessTree::ResolveFromPid(
    DWORD targetPid,
    const std::vector<std::wstring>& extraExclusions,
    ProcessTreeInfo& outInfo,
    std::wstring* rejectReason)
{
    outInfo = {};
    if (targetPid == 0 || targetPid == GetCurrentProcessId()) {
        if (rejectReason) *rejectReason = L"Invalid target PID.";
        return false;
    }

    HANDLE hRoot = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, targetPid);
    if (!hRoot) {
        if (rejectReason) *rejectReason = L"Cannot open target process.";
        return false;
    }

    wchar_t pathBuf[MAX_PATH * 2]{};
    DWORD pathLen = static_cast<DWORD>(std::size(pathBuf));
    if (QueryFullProcessImageNameW(hRoot, 0, pathBuf, &pathLen)) {
        outInfo.fullExePath.assign(pathBuf, pathLen);
        outInfo.exeName = BaseFileName(outInfo.fullExePath);
    }

    FILETIME ct{}, et{}, kt{}, ut{};
    if (GetProcessTimes(hRoot, &ct, &et, &kt, &ut)) {
        ULARGE_INTEGER u{ { ct.dwLowDateTime, ct.dwHighDateTime } };
        outInfo.createTime100ns = u.QuadPart;
    }
    CloseHandle(hRoot);

    std::wstring lower = ToLower(outInfo.exeName);
    if (lower.empty() || IsBuiltinExcludedExe(lower) || IsLauncherExe(lower)) {
        if (rejectReason) *rejectReason = L"Excluded system/launcher process (" + outInfo.exeName + L").";
        return false;
    }
    for (const auto& ex : extraExclusions) {
        if (ToLower(ex) == lower) {
            if (rejectReason) *rejectReason = L"User-excluded process (" + outInfo.exeName + L").";
            return false;
        }
    }

    // Collect full process tree (root + descendants) via Toolhelp snapshot
    std::unordered_map<DWORD, std::vector<DWORD>> children;
    HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (hSnap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{ sizeof(pe) };
        if (Process32FirstW(hSnap, &pe)) {
            do {
                children[pe.th32ParentProcessID].push_back(pe.th32ProcessID);
            } while (Process32NextW(hSnap, &pe));
        }
        CloseHandle(hSnap);
    }

    std::vector<DWORD> queue{ targetPid };
    std::unordered_set<DWORD> visited{ targetPid };
    for (size_t i = 0; i < queue.size(); ++i) {
        DWORD cur = queue[i];
        auto it = children.find(cur);
        if (it == children.end()) continue;
        for (DWORD ch : it->second) {
            if (visited.insert(ch).second) queue.push_back(ch);
        }
    }

    outInfo.rootPid = targetPid;
    outInfo.pids = std::move(queue);

    // Inspect graphics APIs & anti-cheat across tree PIDs
    std::wstring acWrapper;
    ModuleSignals modSignals{};
    if (IsAntiCheatWrapperExe(lower, acWrapper)) {
        outInfo.hasAntiCheat = true;
        modSignals.hasGameSignal = true;
        outInfo.antiCheatName = acWrapper;
    }
    for (DWORD p : outInfo.pids) {
        InspectProcessModules(p, outInfo, modSignals);
        HANDLE hMem = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p);
        if (hMem) {
            PROCESS_MEMORY_COUNTERS_EX pmc{};
            pmc.cb = sizeof(pmc);
            if (GetProcessMemoryInfo(hMem, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
                outInfo.privateRamBytes += pmc.PrivateUsage;
                outInfo.workingSetBytes += pmc.WorkingSetSize;
            }
            CloseHandle(hMem);
        }
    }

    auto diag = DiagnoseAccess(targetPid);
    outInfo.antiCheatBlocked = !diag.canSuspendResume;
    if (diag.antiCheatDetected && outInfo.antiCheatName.empty()) {
        outInfo.antiCheatName = diag.antiCheatName;
    }

    // Find main window & clean display title (with PE FileDescription fallback for EAC wrappers like start_protected_game.exe!)
    auto hwnds = FindProcessWindows(outInfo.pids);
    if (!hwnds.empty()) {
        outInfo.foregroundHwnd = hwnds.front();
        wchar_t titleBuf[256]{};
        if (GetWindowTextW(outInfo.foregroundHwnd, titleBuf, 256) > 0) {
            outInfo.windowTitle = titleBuf;
        }
    }

    if (!outInfo.windowTitle.empty() && ToLower(outInfo.windowTitle) != L"start_protected_game") {
        outInfo.displayTitle = outInfo.windowTitle;
    } else {
        std::wstring peDesc = QueryPeFileDescription(outInfo.fullExePath);
        outInfo.displayTitle = !peDesc.empty() ? peDesc : StripExe(outInfo.exeName);
    }

    ProcessGpuUsage gpu{};
    if (VramEvictor::Instance().QueryProcessTreeUsage(outInfo.pids, gpu)) {
        outInfo.localVramBytes = gpu.localVramBytes;
        outInfo.gpuAdapterLuid = gpu.primaryAdapterLuid;
    }

    // Strict game-only classification: reject Windows utilities, UI frameworks, and tiny DX apps
    std::wstring fullLower = ToLower(outInfo.fullExePath);
    bool inGameLibrary = IsKnownGameLibraryPath(fullLower);
    if (IsNonGamePathOrExe(lower, fullLower)) {
        outInfo.isDesktopNonGame = true;
    } else if (modSignals.hasUiFramework && !inGameLibrary) {
        outInfo.isDesktopNonGame = true;
    } else if (!inGameLibrary && !modSignals.hasGameSignal &&
               (outInfo.localVramBytes < (96ULL * 1024 * 1024) || outInfo.privateRamBytes < (128ULL * 1024 * 1024))) {
        outInfo.isDesktopNonGame = true;
    }
    return true;
}

bool ProcessTree::ResolveFromForeground(
    const std::vector<std::wstring>& extraExclusions,
    ProcessTreeInfo& outInfo,
    std::wstring* rejectReason)
{
    HWND fg = GetForegroundWindow();
    if (!fg) {
        if (rejectReason) *rejectReason = L"No active foreground window.";
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (!ResolveFromPid(pid, extraExclusions, outInfo, rejectReason)) return false;
    outInfo.foregroundHwnd = fg;
    return true;
}

std::vector<ProcessTreeInfo> ProcessTree::EnumerateActiveApps(
    const std::vector<std::wstring>& extraExclusions,
    bool only3DGames)
{
    struct EnumCtx {
        std::unordered_set<DWORD> seenPids;
        std::vector<std::pair<DWORD, HWND>> candidates;
    } ctx;

    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<EnumCtx*>(lp);
        if (!IsWindowVisible(h)) return TRUE;
        if (GetWindow(h, GW_OWNER) != nullptr) return TRUE;
        if ((GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) return TRUE;
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) return TRUE;
        RECT rc{};
        if (!GetWindowRect(h, &rc) || (rc.right - rc.left) < 200 || (rc.bottom - rc.top) < 120) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid != 0 && pid != GetCurrentProcessId() && c->seenPids.insert(pid).second) {
            c->candidates.push_back({ pid, h });
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    std::vector<ProcessTreeInfo> result;
    for (const auto& [pid, hwnd] : ctx.candidates) {
        ProcessTreeInfo info{};
        if (!ResolveFromPid(pid, extraExclusions, info, nullptr)) continue;
        if (!info.foregroundHwnd) info.foregroundHwnd = hwnd;
        if (only3DGames) {
            if (info.isDesktopNonGame || info.graphicsApi.empty()) continue;
        }
        result.push_back(std::move(info));
    }
    return result;
}

HANDLE ProcessTree::CreateAndBindJobSilo(const std::vector<DWORD>& pids) {
    HANDLE hJob = CreateJobObjectW(nullptr, nullptr);
    if (!hJob) return nullptr;
    for (DWORD p : pids) {
        HANDLE h = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, p);
        if (h) {
            AssignProcessToJobObject(hJob, h);
            CloseHandle(h);
        }
    }
    return hJob;
}

void ProcessTree::TrimWorkingSets(const std::vector<DWORD>& pids) {
    for (DWORD p : pids) {
        HANDLE h = OpenProcess(PROCESS_SET_QUOTA | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p);
        if (h) {
            EmptyWorkingSet(h);
            SetProcessWorkingSetSizeEx(h, static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1), 0);
            CloseHandle(h);
        }
    }
}

bool ProcessTree::SuspendTree(const std::vector<DWORD>& pids, bool trimWorkingSetNow, uint64_t* outReclaimedRam) {
    const auto& nt = GetNt();
    if (!nt.SuspendProcess || pids.empty()) return false;

    uint64_t beforeWs = 0;
    bool anyOk = false;
    for (DWORD p : pids) {
        HANDLE h = OpenProcess(PROCESS_SUSPEND_RESUME | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p);
        if (!h) continue;
        if (trimWorkingSetNow && outReclaimedRam) {
            PROCESS_MEMORY_COUNTERS pmc{ sizeof(pmc) };
            if (GetProcessMemoryInfo(h, &pmc, sizeof(pmc))) beforeWs += pmc.WorkingSetSize;
        }
        if (nt.SuspendProcess(h) >= 0) anyOk = true;
        CloseHandle(h);
    }

    if (anyOk && trimWorkingSetNow) {
        TrimWorkingSets(pids);
        if (outReclaimedRam) {
            uint64_t afterWs = 0;
            for (DWORD p : pids) {
                HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p);
                if (h) {
                    PROCESS_MEMORY_COUNTERS pmc{ sizeof(pmc) };
                    if (GetProcessMemoryInfo(h, &pmc, sizeof(pmc))) afterWs += pmc.WorkingSetSize;
                    CloseHandle(h);
                }
            }
            *outReclaimedRam = (beforeWs > afterWs) ? (beforeWs - afterWs) : 0;
        }
    }
    return anyOk;
}

bool ProcessTree::ResumeTree(const std::vector<DWORD>& pids) {
    const auto& nt = GetNt();
    if (!nt.ResumeProcess || pids.empty()) return false;
    bool anyOk = false;
    for (DWORD p : pids) {
        HANDLE h = OpenProcess(PROCESS_SUSPEND_RESUME, FALSE, p);
        if (!h) continue;
        // Drain stacked suspend counts cleanly
        for (int i = 0; i < 4; ++i) {
            if (nt.ResumeProcess(h) >= 0) anyOk = true;
        }
        CloseHandle(h);
    }
    return anyOk;
}

bool ProcessTree::TerminateTree(const std::vector<DWORD>& pids) {
    bool anyOk = false;
    for (DWORD p : pids) {
        HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, p);
        if (h) {
            if (TerminateProcess(h, 1)) anyOk = true;
            CloseHandle(h);
        }
    }
    return anyOk;
}

} // namespace qrw
