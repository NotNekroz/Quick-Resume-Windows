#pragma once
// xinput_pad.hpp — Documented XInputGetState Poller (Deliberate Back+Start Hold >= 180ms, Zero Virtual-Pad Glitches)

#include <windows.h>
#include <cstdint>
#include <vector>

namespace qrw {

enum class PadAction : uint8_t {
    None = 0,
    ToggleOverlay,
    NavLeft,
    NavRight,
    NavUp,
    NavDown,
    Confirm,
    Cancel,
    QuickDiskPause,
    QuickRamFreeze
};

class XInputPad {
public:
    XInputPad();
    ~XInputPad();

    bool IsAvailable() const { return m_fnGetState != nullptr; }
    std::vector<PadAction> Poll(bool overlayVisible, uint64_t nowTickMs);

private:
    struct RawGamepad {
        WORD  wButtons;
        BYTE  bLeftTrigger;
        BYTE  bRightTrigger;
        SHORT sThumbLX;
        SHORT sThumbLY;
        SHORT sThumbRX;
        SHORT sThumbRY;
    };
    struct RawState {
        DWORD      dwPacketNumber;
        RawGamepad Gamepad;
    };
    using PFN_XInputGetState = DWORD(WINAPI*)(DWORD dwUserIndex, RawState* pState);

    struct SlotState {
        bool     connected        = false;
        uint64_t nextProbeTickMs  = 0;
        WORD     prevButtons      = 0;
        uint64_t chordStartTickMs = 0;
        bool     chordTriggered   = false;
        uint64_t lastToggleTickMs = 0;
        int      prevStickXDir    = 0;
        int      prevStickYDir    = 0;
        uint64_t lastNavRepeatMs  = 0;
    };

    HMODULE            m_hMod       = nullptr;
    PFN_XInputGetState m_fnGetState = nullptr;
    SlotState          m_slots[4]{};
};

} // namespace qrw
