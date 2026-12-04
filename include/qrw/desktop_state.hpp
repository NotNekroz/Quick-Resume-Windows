#pragma once
#include "qrw/types.hpp"

namespace qrw {

class DesktopState {
public:
    static void DetachOnSuspend(
        const ProcessTreeInfo& tree,
        bool hideWindow,
        bool muteAudio,
        SavedWindowSessionState& outState,
        uint32_t focusTrimGraceMs = 180);

    static void RestoreOnResume(const SavedWindowSessionState& savedState);
    static bool SetTreeAudioMute(const std::vector<DWORD>& pids, bool mute);
};

} // namespace qrw
