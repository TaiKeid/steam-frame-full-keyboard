#pragma once
namespace framekeyboard::pc {
enum class InputStatus {
    WaitingForVR,
    StartingVR,
    Permission,
    Connecting,
    Ready,
    Denied,
    Unsupported,
    NoFocus,
    Lost
};
} // namespace framekeyboard::pc
