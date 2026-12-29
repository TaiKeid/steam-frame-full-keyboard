#pragma once
#include <filesystem>
#include <string>

namespace framekeyboard::pc {
// A server restart ends the current session even if OpenVR missed Quit.
// Only a resident companion explicitly waits for the next server.
class SteamVrSession {
  public:
    enum class Phase { Waiting, Starting, Connect, Attached, Finished };
    explicit SteamVrSession(std::filesystem::path proc = "/proc");
    Phase poll(double now);
    void attached();
    void retry(double now);
    void wait_for_restart();
    bool connected() const { return phase_ == Phase::Attached; }

  private:
    std::filesystem::path proc_, server_;
    std::string started_;
    bool retiring_{};
    Phase phase_{Phase::Waiting};
    double next_{}, retry_at_{};
};
} // namespace framekeyboard::pc
