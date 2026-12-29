#pragma once
#include "openvr.h"
#include <cstdint>

namespace framekeyboard::pc {
inline constexpr char desktop_key[] = "valve.steam.desktop";

struct DesktopView {
    vr::VROverlayHandle_t handle{};
    bool selected{};
};

// Steam Frame can show the PC Desktop as a window with a keyboard button
// while SteamVR reports no active dashboard tab. Only accept that form
// outside the dashboard. Inside it, inactive tabs may still be visible.
template <class Overlay> DesktopView desktop_view(Overlay&& overlay, bool dashboard) {
    vr::VROverlayHandle_t handle{};
    if (overlay->FindOverlay(desktop_key, &handle) != vr::VROverlayError_None || !handle) {
        return {};
    }
    if (!overlay->IsOverlayVisible(handle)) {
        return {handle, false};
    }
    if (dashboard) {
        return {handle, overlay->IsActiveDashboardOverlay(handle)};
    }
    vr::VROverlayTransformType type{};
    std::uint32_t flags{};
    const bool window = overlay->GetOverlayTransformType(handle, &type) == vr::VROverlayError_None &&
                        type == vr::VROverlayTransform_DashboardTab &&
                        overlay->GetOverlayFlags(handle, &flags) == vr::VROverlayError_None &&
                        (flags & vr::VROverlayFlags_EnableControlBarKeyboard);
    return {handle, window};
}
} // namespace framekeyboard::pc
