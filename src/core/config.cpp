// config.cpp — Persistent Settings (qresume_v2.ini), Per-App Rules & Exclusion List

#include "qrw/config.hpp"
#include "qrw/process_tree.hpp"

#include <shlobj.h>
#include <algorithm>
#include <fstream>
#include <sstream>

namespace qrw {

namespace {

std::wstring Trim(const std::wstring& s) {
    const auto first = s.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return L"";
    const auto last = s.find_last_not_of(L" \t\r\n");
    return s.substr(first, last - first + 1);
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

} // namespace

std::wstring ConfigManager::GetDefaultAppDataDir() {
    wchar_t path[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, path))) {
        std::wstring dir = std::wstring(path) + L"\\QuickResumeWindows";
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir;
    }
    return L".";
}

std::wstring ConfigManager::GetDefaultConfigPath() {
    return GetDefaultAppDataDir() + L"\\qresume_v2.ini";
}

std::wstring ConfigManager::GetDefaultSnapshotDir() {
    std::wstring dir = GetDefaultAppDataDir() + L"\\Snapshots";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

GlobalConfig ConfigManager::Load(const std::wstring& configPath) {
    GlobalConfig cfg{};
    cfg.snapshotDir = GetDefaultSnapshotDir();

    std::wstring path = configPath.empty() ? GetDefaultConfigPath() : configPath;
    std::ifstream in(WideToUtf8(path));
    if (!in.is_open()) return cfg;

    std::string lineUtf8;
    std::wstring section;
    while (std::getline(in, lineUtf8)) {
        std::wstring line = Trim(Utf8ToWide(lineUtf8));
        if (line.empty() || line[0] == L'#' || line[0] == L';') continue;
        if (line.front() == L'[' && line.back() == L']') {
            section = Trim(line.substr(1, line.size() - 2));
            continue;
        }
        auto eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring key = Trim(line.substr(0, eq));
        std::wstring val = Trim(line.substr(eq + 1));

        if (section == L"Global") {
            if (key == L"DefaultMode") cfg.defaultMode = (val == L"0") ? SuspendMode::InstantRamFreeze : SuspendMode::DiskQuickResume;
            else if (key == L"AutoHideOnSuspend") cfg.autoHideOnSuspend = (val != L"0");
            else if (key == L"AutoMuteOnSuspend") cfg.autoMuteOnSuspend = (val != L"0");
            else if (key == L"ShowDesktopGpuApps") cfg.showDesktopGpuApps = (val == L"1");
            else if (key == L"DarkMode") cfg.darkMode = (val != L"0");
            else if (key == L"MaxStoreGB") cfg.maxStoreBytes = std::stoull(val) * 1024ULL * 1024ULL * 1024ULL;
            else if (key == L"FreezeHotkeyMods") cfg.freezeHotkeyMods = static_cast<UINT>(std::stoul(val));
            else if (key == L"FreezeHotkeyVk") cfg.freezeHotkeyVk = static_cast<UINT>(std::stoul(val));
            else if (key == L"QuickResumeHotkeyMods") cfg.quickResumeHotkeyMods = static_cast<UINT>(std::stoul(val));
            else if (key == L"QuickResumeHotkeyVk") cfg.quickResumeHotkeyVk = static_cast<UINT>(std::stoul(val));
            else if (key == L"OverlayHotkeyMods") cfg.overlayHotkeyMods = static_cast<UINT>(std::stoul(val));
            else if (key == L"OverlayHotkeyVk") cfg.overlayHotkeyVk = static_cast<UINT>(std::stoul(val));
            else if (key == L"AutoSuspendOnNewGame") cfg.autoSuspendOnNewGame = (val != L"0");
            else if (key == L"XInputOverlayEnabled") cfg.xinputOverlayEnabled = (val != L"0");
            else if (key == L"CloudSaveGuardEnabled") cfg.cloudSaveGuardEnabled = (val != L"0");
            else if (key == L"CloudSaveGuardTimeoutMs") cfg.cloudSaveGuardTimeoutMs = (std::min)(15000u, static_cast<uint32_t>(std::stoul(val)));
            else if (key == L"VramBudgetAutoEvict") cfg.vramBudgetAutoEvict = (val != L"0");
            else if (key == L"VramFreeThresholdMB") cfg.vramFreeThresholdMB = (std::clamp)(static_cast<uint32_t>(std::stoul(val)), 256u, 65536u);
            else if (key == L"IdleAutoSuspendEnabled") cfg.idleAutoSuspendEnabled = (val == L"1");
            else if (key == L"IdleAutoSuspendMinutes") cfg.idleAutoSuspendMinutes = (std::clamp)(static_cast<uint32_t>(std::stoul(val)), 1u, 240u);
            else if (key == L"ZeroCommitEnabled") cfg.zeroCommitEnabled = (val != L"0");
            else if (key == L"ZeroCommitDelayMinutes") {
                uint32_t v = static_cast<uint32_t>(std::stoul(val));
                if (v == 0) cfg.zeroCommitEnabled = false;
                else cfg.zeroCommitDelayMinutes = (std::clamp)(v, 1u, 240u);
            }
            else if (key == L"ZeroCommitTrigger") cfg.zeroCommitTrigger = (val == L"1") ? ZeroCommitTrigger::AggressiveTimer : ZeroCommitTrigger::PressureOnly;
            else if (key == L"CommitPressureThresholdPct") cfg.commitPressureThresholdPct = (std::clamp)(static_cast<uint32_t>(std::stoul(val)), 50u, 98u);
            else if (key == L"FreeRamThresholdMB") cfg.freeRamThresholdMB = (std::clamp)(static_cast<uint32_t>(std::stoul(val)), 512u, 65536u);
            else if (key == L"MaxSnapshotWriteMB") cfg.maxSnapshotWriteMB = (std::clamp)(static_cast<uint32_t>(std::stoul(val)), 0u, 131072u);
            else if (key == L"MinPayoffCommitMB") cfg.minPayoffCommitMB = (std::clamp)(static_cast<uint32_t>(std::stoul(val)), 0u, 32768u);
            else if (key == L"MaxWriteRatioPercent") cfg.maxWriteRatioPercent = (std::clamp)(static_cast<uint32_t>(std::stoul(val)), 0u, 100u);
            else if (key == L"ReoffloadCooldownHours") cfg.reoffloadCooldownHours = (std::clamp)(static_cast<uint32_t>(std::stoul(val)), 0u, 72u);
            else if (key == L"AdaptiveZeroCommitDelay") cfg.adaptiveZeroCommitDelay = (val != L"0");
            else if (key == L"SkipRegenerablePools") cfg.skipRegenerablePools = (val != L"0");
            else if (key == L"EnableChunkDedupe") cfg.enableChunkDedupe = (val != L"0");
            else if (key == L"EncryptSnapshots") cfg.encryptSnapshots = (val == L"1");
            else if (key == L"HybridVramEviction") cfg.hybridVramEviction = (val != L"0");
            else if (key == L"SnapshotDir" && !val.empty()) {
                cfg.snapshotDir = val;
                CreateDirectoryW(cfg.snapshotDir.c_str(), nullptr);
            }
        } else if (section == L"Exclusions") {
            if (!key.empty() && val == L"1") AddExcludedExe(cfg, key);
        } else if (section.rfind(L"App:", 0) == 0) {
            std::wstring exe = section.substr(4);
            AppRuleConfig rule = EffectiveRuleForExe(cfg, exe);
            rule.exeName = exe;
            if (key == L"Mode") rule.preferredMode = (val == L"0") ? SuspendMode::InstantRamFreeze : SuspendMode::DiskQuickResume;
            else if (key == L"AutoHide") rule.autoHideWindow = (val != L"0");
            else if (key == L"AutoMute") rule.autoMuteAudio = (val != L"0");
            else if (key == L"PinDefault") rule.pinSnapshotDefault = (val == L"1");
            UpsertAppRule(cfg, rule);
        }
    }
    return cfg;
}

bool ConfigManager::Save(const GlobalConfig& cfg, const std::wstring& configPath) {
    std::wstring path = configPath.empty() ? GetDefaultConfigPath() : configPath;
    std::ostringstream out;
    out << "[Global]\n";
    out << "DefaultMode=" << (cfg.defaultMode == SuspendMode::InstantRamFreeze ? 0 : 1) << "\n";
    out << "AutoHideOnSuspend=" << (cfg.autoHideOnSuspend ? 1 : 0) << "\n";
    out << "AutoMuteOnSuspend=" << (cfg.autoMuteOnSuspend ? 1 : 0) << "\n";
    out << "ShowDesktopGpuApps=" << (cfg.showDesktopGpuApps ? 1 : 0) << "\n";
    out << "DarkMode=" << (cfg.darkMode ? 1 : 0) << "\n";
    out << "MaxStoreGB=" << (cfg.maxStoreBytes / (1024ULL * 1024ULL * 1024ULL)) << "\n";
    out << "FreezeHotkeyMods=" << cfg.freezeHotkeyMods << "\n";
    out << "FreezeHotkeyVk=" << cfg.freezeHotkeyVk << "\n";
    out << "QuickResumeHotkeyMods=" << cfg.quickResumeHotkeyMods << "\n";
    out << "QuickResumeHotkeyVk=" << cfg.quickResumeHotkeyVk << "\n";
    out << "OverlayHotkeyMods=" << cfg.overlayHotkeyMods << "\n";
    out << "OverlayHotkeyVk=" << cfg.overlayHotkeyVk << "\n";
    out << "AutoSuspendOnNewGame=" << (cfg.autoSuspendOnNewGame ? 1 : 0) << "\n";
    out << "XInputOverlayEnabled=" << (cfg.xinputOverlayEnabled ? 1 : 0) << "\n";
    out << "CloudSaveGuardEnabled=" << (cfg.cloudSaveGuardEnabled ? 1 : 0) << "\n";
    out << "CloudSaveGuardTimeoutMs=" << cfg.cloudSaveGuardTimeoutMs << "\n";
    out << "VramBudgetAutoEvict=" << (cfg.vramBudgetAutoEvict ? 1 : 0) << "\n";
    out << "VramFreeThresholdMB=" << cfg.vramFreeThresholdMB << "\n";
    out << "IdleAutoSuspendEnabled=" << (cfg.idleAutoSuspendEnabled ? 1 : 0) << "\n";
    out << "IdleAutoSuspendMinutes=" << cfg.idleAutoSuspendMinutes << "\n";
    out << "ZeroCommitEnabled=" << (cfg.zeroCommitEnabled ? 1 : 0) << "\n";
    out << "ZeroCommitDelayMinutes=" << cfg.zeroCommitDelayMinutes << "\n";
    out << "ZeroCommitTrigger=" << (cfg.zeroCommitTrigger == ZeroCommitTrigger::AggressiveTimer ? 1 : 0) << "\n";
    out << "CommitPressureThresholdPct=" << cfg.commitPressureThresholdPct << "\n";
    out << "FreeRamThresholdMB=" << cfg.freeRamThresholdMB << "\n";
    out << "MaxSnapshotWriteMB=" << cfg.maxSnapshotWriteMB << "\n";
    out << "MinPayoffCommitMB=" << cfg.minPayoffCommitMB << "\n";
    out << "MaxWriteRatioPercent=" << cfg.maxWriteRatioPercent << "\n";
    out << "ReoffloadCooldownHours=" << cfg.reoffloadCooldownHours << "\n";
    out << "AdaptiveZeroCommitDelay=" << (cfg.adaptiveZeroCommitDelay ? 1 : 0) << "\n";
    out << "SkipRegenerablePools=" << (cfg.skipRegenerablePools ? 1 : 0) << "\n";
    out << "EnableChunkDedupe=" << (cfg.enableChunkDedupe ? 1 : 0) << "\n";
    out << "EncryptSnapshots=" << (cfg.encryptSnapshots ? 1 : 0) << "\n";
    out << "HybridVramEviction=" << (cfg.hybridVramEviction ? 1 : 0) << "\n";
    out << "SnapshotDir=" << WideToUtf8(cfg.snapshotDir) << "\n\n";

    out << "[Exclusions]\n";
    for (const auto& ex : cfg.excludedExes) out << WideToUtf8(ex) << "=1\n";
    out << "\n";

    for (const auto& r : cfg.appRules) {
        out << "[App:" << WideToUtf8(r.exeName) << "]\n";
        out << "Mode=" << (r.preferredMode == SuspendMode::InstantRamFreeze ? 0 : 1) << "\n";
        out << "AutoHide=" << (r.autoHideWindow ? 1 : 0) << "\n";
        out << "AutoMute=" << (r.autoMuteAudio ? 1 : 0) << "\n";
        out << "PinDefault=" << (r.pinSnapshotDefault ? 1 : 0) << "\n\n";
    }

    std::ofstream file(WideToUtf8(path), std::ios::binary | std::ios::trunc);
    if (!file.is_open()) return false;
    const std::string data = out.str();
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
    return file.good();
}

AppRuleConfig ConfigManager::EffectiveRuleForExe(const GlobalConfig& cfg, const std::wstring& exeName) {
    std::wstring lower = ProcessTree::ToLower(exeName);
    for (const auto& r : cfg.appRules) {
        if (ProcessTree::ToLower(r.exeName) == lower) return r;
    }
    AppRuleConfig def{};
    def.exeName = exeName;
    def.preferredMode = cfg.defaultMode;
    def.autoHideWindow = cfg.autoHideOnSuspend;
    def.autoMuteAudio = cfg.autoMuteOnSuspend;
    return def;
}

void ConfigManager::UpsertAppRule(GlobalConfig& cfg, const AppRuleConfig& rule) {
    std::wstring lower = ProcessTree::ToLower(rule.exeName);
    for (auto& existing : cfg.appRules) {
        if (ProcessTree::ToLower(existing.exeName) == lower) {
            existing = rule;
            return;
        }
    }
    cfg.appRules.push_back(rule);
}

bool ConfigManager::AddExcludedExe(GlobalConfig& cfg, const std::wstring& exeName) {
    std::wstring lower = ProcessTree::ToLower(exeName);
    if (lower.empty()) return false;
    for (const auto& ex : cfg.excludedExes) {
        if (ProcessTree::ToLower(ex) == lower) return false;
    }
    cfg.excludedExes.push_back(lower);
    return true;
}

bool ConfigManager::RemoveExcludedExe(GlobalConfig& cfg, const std::wstring& exeName) {
    std::wstring lower = ProcessTree::ToLower(exeName);
    auto before = cfg.excludedExes.size();
    cfg.excludedExes.erase(
        std::remove_if(cfg.excludedExes.begin(), cfg.excludedExes.end(),
                       [&](const std::wstring& x) { return ProcessTree::ToLower(x) == lower; }),
        cfg.excludedExes.end());
    return cfg.excludedExes.size() != before;
}

} // namespace qrw
