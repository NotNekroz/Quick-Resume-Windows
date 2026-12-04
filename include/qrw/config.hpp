#pragma once
#include "qrw/types.hpp"

namespace qrw {

class ConfigManager {
public:
    static std::wstring GetDefaultAppDataDir();
    static std::wstring GetDefaultConfigPath();
    static std::wstring GetDefaultSnapshotDir();

    static GlobalConfig Load(const std::wstring& configPath = L"");
    static bool Save(const GlobalConfig& cfg, const std::wstring& configPath = L"");

    static AppRuleConfig EffectiveRuleForExe(const GlobalConfig& cfg, const std::wstring& exeName);
    static void UpsertAppRule(GlobalConfig& cfg, const AppRuleConfig& rule);
    static bool AddExcludedExe(GlobalConfig& cfg, const std::wstring& exeName);
    static bool RemoveExcludedExe(GlobalConfig& cfg, const std::wstring& exeName);
};

} // namespace qrw
