#pragma once
namespace framekeyboard::pc {
// Private child entry. Requires the parent-owned session socket on fd 3.
int run_desktop_guard();
} // namespace framekeyboard::pc
