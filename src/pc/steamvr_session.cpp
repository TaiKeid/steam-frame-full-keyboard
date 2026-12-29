#include "steamvr_session.hpp"
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace framekeyboard::pc {
namespace {
// Linux proc stat field 22 is the process start time in clock ticks. A PID
// by itself could already refer to another session. Ignore dead processes.
std::string identity(const std::filesystem::path& directory, const char* expected) {
    std::ifstream file(directory / "stat");
    std::string pid, name, field;
    char state{};
    if (!(file >> pid >> name >> state) || name != expected || state == 'Z' || state == 'X') {
        return {};
    }
    for (int i = 4; i <= 22; ++i) {
        if (!(file >> field)) {
            return {};
        }
    }
    return field;
}
} // namespace
SteamVrSession::SteamVrSession(std::filesystem::path proc) : proc_(std::move(proc)) {
}
SteamVrSession::Phase SteamVrSession::poll(double now) {
    if (phase_ == Phase::Finished || now < next_) {
        return phase_;
    }
    next_ = now + .75;
    if (retiring_) {
        // OpenVR can announce Quit while both processes are still alive.
        // Do not attach again until the old server identity is gone.
        if (!server_.empty() && identity(server_, "(vrserver)") == started_) {
            return Phase::Waiting;
        }
        server_.clear();
        started_.clear();
        retiring_ = false;
    } else if (!server_.empty() && identity(server_, "(vrserver)") != started_) {
        return phase_ = Phase::Finished;
    }
    if (connected() || now < retry_at_) {
        return phase_;
    }
    bool compositor = false;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(proc_, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& dir = it->path();
        if (dir.filename().string().find_first_not_of("0123456789") != std::string::npos) {
            continue;
        }
        struct stat info{};
        if (stat(dir.c_str(), &info) != 0 || info.st_uid != getuid()) {
            continue;
        }
        std::ifstream comm(dir / "comm");
        std::string name;
        std::getline(comm, name);
        if (name == "vrserver" && server_.empty()) {
            auto start = identity(dir, "(vrserver)");
            if (!start.empty()) {
                started_ = std::move(start);
                server_ = dir;
            }
        } else if (name == "vrcompositor" && !identity(dir, "(vrcompositor)").empty()) {
            compositor = true;
        }
        if (!server_.empty() && compositor) {
            break;
        }
    }
    if (server_.empty()) {
        return phase_ = Phase::Waiting;
    }
    return phase_ = compositor ? Phase::Connect : Phase::Starting;
}
void SteamVrSession::wait_for_restart() {
    retiring_ = true;
    phase_ = Phase::Waiting;
    next_ = retry_at_ = 0;
}
void SteamVrSession::attached() {
    phase_ = Phase::Attached;
    next_ = 0;
}
void SteamVrSession::retry(double now) {
    // A compositor can appear before its OpenVR socket is ready.
    phase_ = Phase::Starting;
    next_ = 0;
    retry_at_ = now + 2;
}
} // namespace framekeyboard::pc
