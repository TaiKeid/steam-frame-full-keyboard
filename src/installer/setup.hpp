#pragma once
// First-install settings and user-session operations shared by the package
// and the graphical installer. No package download or removal here.
#include "backend.hpp"
#include <functional>

namespace framekeyboard::installer {
inline constexpr const char* unit = "framekeyboard-autostart.service";
fs::path install_root();
int run(const std::vector<std::string>& arguments,
        const std::function<void(const std::string&)>& line = {});
int manager(std::vector<std::string> arguments);
bool wait_for_keyboard(bool running, double seconds);
void save_choices(const Choices& choices);
void start_and_show();
void install_defaults(std::string_view version);
} // namespace framekeyboard::installer
