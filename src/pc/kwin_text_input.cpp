#include "kwin_text_input.hpp"

namespace framekeyboard::pc {
namespace {
constexpr auto service = "org.kde.KWin";
constexpr auto path = "/VirtualKeyboard";
constexpr auto keyboard = "org.kde.kwin.VirtualKeyboard";
constexpr auto properties = "org.freedesktop.DBus.Properties";

// Qt can accept direct Unicode via KWin's keymap even while its input
// method is inactive. The separate "active" flag would force hex entry.
constexpr auto support = "activeClientSupportsTextInput";

// The hidden VR panel polls at 250 ms intervals. sd-bus checks timeouts
// before draining queued replies, so the transport needs room for several
// idle frames. DesktopInput separately limits a pending keystroke to 150 ms.
constexpr std::uint64_t reply_timeout_us = 2'000'000;
} // namespace

KWinTextInput::KWinTextInput() {
    if (sd_bus_open_user(&bus_) < 0 || sd_bus_set_method_call_timeout(bus_, reply_timeout_us) < 0 ||
        sd_bus_match_signal_async(bus_, nullptr, service, path, keyboard,
                                  "activeClientSupportsTextInputChanged", changed, nullptr, this) < 0 ||
        sd_bus_match_signal_async(bus_, nullptr, service, path, properties, "PropertiesChanged", changed,
                                  nullptr, this) < 0) {
        close();
    }
}
KWinTextInput::~KWinTextInput() {
    close();
}
void KWinTextInput::close() {
    request_ = sd_bus_slot_unref(request_);
    bus_ = sd_bus_close_unref(bus_);
}

int KWinTextInput::changed(sd_bus_message*, void* data, sd_bus_error*) {
    static_cast<KWinTextInput*>(data)->dirty_ = true;
    return 0;
}

int KWinTextInput::received(sd_bus_message* message, void* data, sd_bus_error*) {
    auto& self = *static_cast<KWinTextInput*>(data);
    int value{};
    self.supported_ = !sd_bus_message_is_method_error(message, nullptr) &&
                      sd_bus_message_read(message, "v", "b", &value) > 0 && value;
    self.request_ = sd_bus_slot_unref(self.request_);
    return 1;
}

std::optional<bool> KWinTextInput::poll(std::uint64_t activation) {
    if (!bus_) {
        return false;
    }
    for (int i = 0; i < 16; ++i) {
        const auto result = sd_bus_process(bus_, nullptr);
        if (result < 0) {
            close();
            return false;
        }
        if (!result) {
            break;
        }
    }
    // Focus changes and text-input changes may arrive in the same batch.
    // Retire the old callback before reading the new client's capability.
    if (dirty_ || activation_ != activation) {
        dirty_ = false;
        activation_ = activation;
        supported_ = false;
        request_ = sd_bus_slot_unref(request_);
        if (sd_bus_call_method_async(bus_, &request_, service, path, properties, "Get", received, this,
                                     "ss", keyboard, support) < 0) {
            return false;
        }
    }
    if (request_) {
        return std::nullopt;
    }
    return supported_;
}
} // namespace framekeyboard::pc
