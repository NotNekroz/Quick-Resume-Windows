// xinput_pad.cpp — Documented XInputGetState Poller (Zero Undocumented Bits, Deliberate Back+Start Hold)

#include "qrw/xinput_pad.hpp"

namespace qrw {

namespace {
constexpr WORD kBtnDpadUp    = 0x0001;
constexpr WORD kBtnDpadDown  = 0x0002;
constexpr WORD kBtnDpadLeft  = 0x0004;
constexpr WORD kBtnDpadRight = 0x0008;
constexpr WORD kBtnStart     = 0x0010;
constexpr WORD kBtnBack      = 0x0020;
constexpr WORD kBtnA         = 0x1000;
constexpr WORD kBtnB         = 0x2000;
constexpr WORD kBtnX         = 0x4000;
constexpr WORD kBtnY         = 0x8000;

constexpr SHORT    kStickDeadzone    = 16000;
constexpr uint64_t kProbeIntervalMs  = 1500;
constexpr uint64_t kNavRepeatMs      = 220;
constexpr uint64_t kChordHoldMs      = 180;
constexpr uint64_t kToggleDebounceMs = 600;
} // namespace

XInputPad::XInputPad() {
    static const wchar_t* kDlls[] = { L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll" };
    for (const wchar_t* dll : kDlls) {
        m_hMod = LoadLibraryW(dll);
        if (m_hMod) {
            m_fnGetState = reinterpret_cast<PFN_XInputGetState>(GetProcAddress(m_hMod, "XInputGetState"));
            if (m_fnGetState) break;
            FreeLibrary(m_hMod);
            m_hMod = nullptr;
        }
    }
}

XInputPad::~XInputPad() {
    if (m_hMod) {
        FreeLibrary(m_hMod);
        m_hMod = nullptr;
    }
}

std::vector<PadAction> XInputPad::Poll(bool overlayVisible, uint64_t nowTickMs) {
    std::vector<PadAction> actions;
    if (!m_fnGetState) return actions;

    for (DWORD port = 0; port < 4; ++port) {
        auto& st = m_slots[port];
        if (!st.connected && nowTickMs < st.nextProbeTickMs) continue;

        RawState raw{};
        if (m_fnGetState(port, &raw) != ERROR_SUCCESS) {
            st.connected = false;
            st.prevButtons = 0;
            st.chordStartTickMs = 0;
            st.chordTriggered = false;
            st.prevStickXDir = 0;
            st.prevStickYDir = 0;
            st.nextProbeTickMs = nowTickMs + kProbeIntervalMs;
            continue;
        }

        const WORD cur = raw.Gamepad.wButtons;
        if (!st.connected) {
            st.connected = true;
            st.prevButtons = cur;
            st.chordStartTickMs = 0;
            st.chordTriggered = ((cur & (kBtnBack | kBtnStart)) == (kBtnBack | kBtnStart));
            continue;
        }

        const WORD pressed = static_cast<WORD>(cur & ~st.prevButtons);
        const bool chordActive = ((cur & (kBtnBack | kBtnStart)) == (kBtnBack | kBtnStart));
        if (chordActive) {
            if (st.chordStartTickMs == 0) {
                st.chordStartTickMs = nowTickMs;
            } else if (!st.chordTriggered &&
                       (nowTickMs - st.chordStartTickMs) >= kChordHoldMs &&
                       (nowTickMs - st.lastToggleTickMs) >= kToggleDebounceMs) {
                st.chordTriggered = true;
                st.lastToggleTickMs = nowTickMs;
                actions.push_back(PadAction::ToggleOverlay);
            }
        } else {
            st.chordStartTickMs = 0;
            st.chordTriggered = false;
        }

        if (overlayVisible && !chordActive) {
            int sx = (raw.Gamepad.sThumbLX < -kStickDeadzone) ? -1 : (raw.Gamepad.sThumbLX > kStickDeadzone) ? 1 : 0;
            int sy = (raw.Gamepad.sThumbLY >  kStickDeadzone) ? -1 : (raw.Gamepad.sThumbLY < -kStickDeadzone) ? 1 : 0;
            bool rep = (nowTickMs >= st.lastNavRepeatMs + kNavRepeatMs);

            if (((pressed & kBtnDpadLeft) || (sx < 0 && st.prevStickXDir >= 0)) || (((cur & kBtnDpadLeft) || sx < 0) && rep)) {
                actions.push_back(PadAction::NavLeft);
                st.lastNavRepeatMs = nowTickMs;
            } else if (((pressed & kBtnDpadRight) || (sx > 0 && st.prevStickXDir <= 0)) || (((cur & kBtnDpadRight) || sx > 0) && rep)) {
                actions.push_back(PadAction::NavRight);
                st.lastNavRepeatMs = nowTickMs;
            } else if (((pressed & kBtnDpadUp) || (sy < 0 && st.prevStickYDir >= 0)) || (((cur & kBtnDpadUp) || sy < 0) && rep)) {
                actions.push_back(PadAction::NavUp);
                st.lastNavRepeatMs = nowTickMs;
            } else if (((pressed & kBtnDpadDown) || (sy > 0 && st.prevStickYDir <= 0)) || (((cur & kBtnDpadDown) || sy > 0) && rep)) {
                actions.push_back(PadAction::NavDown);
                st.lastNavRepeatMs = nowTickMs;
            }

            if (pressed & kBtnA) actions.push_back(PadAction::Confirm);
            if (pressed & kBtnB) actions.push_back(PadAction::Cancel);
            if (pressed & kBtnX) actions.push_back(PadAction::QuickDiskPause);
            if (pressed & kBtnY) actions.push_back(PadAction::QuickRamFreeze);

            st.prevStickXDir = sx;
            st.prevStickYDir = sy;
        } else {
            st.prevStickXDir = 0;
            st.prevStickYDir = 0;
        }
        st.prevButtons = cur;
    }
    return actions;
}

} // namespace qrw
