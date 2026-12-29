#pragma once
#include <filesystem>
#include <string>

namespace framekeyboard::pc {
// One PC launch waits for at most one SteamVR session. A restart of the
// server belongs to a new launch, even if the old runtime missed its Quit.
class SteamVrSession {
  public:
    enum class Phase { Waiting, Starting, Connect, Attached, Finished };
    explicit SteamVrSession(std::filesystem::path proc = "/proc");
    Phase poll(double now);
    void attached();
    void retry(double now);
    bool connected() const { return phase_ == Phase::Attached; }

  private:
    std::filesystem::path proc_, server_;
    std::string started_;
    Phase phase_{Phase::Waiting};
    double next_{}, retry_at_{};
};
} // namespace framekeyboard::pc
