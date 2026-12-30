#pragma once

#include <cstdint>
#include <optional>
#include <systemd/sd-bus.h>

namespace framekeyboard::pc {
// Observes native text support on the focused client, independently of keyboard access.
// This lives only while the PC backend is following desktop focus.
class KWinTextInput {
  public:
    KWinTextInput();
    ~KWinTextInput();
    KWinTextInput(const KWinTextInput&) = delete;
    KWinTextInput& operator=(const KWinTextInput&) = delete;

    // Empty while a fresh reply is pending. Missing properties, errors and
    // unsupported compositors leave the user's fallback in effect.
    std::optional<bool> poll(std::uint64_t activation);

  private:
    static int changed(sd_bus_message*, void*, sd_bus_error*);
    static int received(sd_bus_message*, void*, sd_bus_error*);
    void close();
    sd_bus* bus_{};
    sd_bus_slot* request_{};
    std::uint64_t activation_{};
    bool dirty_{true}, supported_{};
};
} // namespace framekeyboard::pc
