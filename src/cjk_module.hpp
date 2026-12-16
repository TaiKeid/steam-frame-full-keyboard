#pragma once
// Helpers for the standalone Chinese model module.
#include <cerrno>
#include <cstddef>
#include <dlfcn.h>
#include <filesystem>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <vector>

namespace framekeyboard {
// The engines' libraries and data sit in chinese/ beside the module:
// engines/chinese in a build tree, lib/framekeyboard/chinese in a package
// The build and package copy the verified release packs here. No machine
// path is compiled into the module.
inline std::filesystem::path engine_data_dir() {
    static const auto dir = [] {
        Dl_info info{};
        // Any symbol of this module tells where it was loaded from.
        dladdr(reinterpret_cast<void*>(&engine_data_dir), &info);
        return std::filesystem::path(info.dli_fname ? info.dli_fname : "").parent_path() / "chinese";
    }();
    return dir;
}
// Makes the engine's learning folder and the shared chinese/ one above it,
// each the owner's alone; the config folder itself already exists.
inline bool make_learning_dir(const std::filesystem::path& dir) {
    for (const auto& folder : {dir.parent_path(), dir}) {
        if (mkdir(folder.c_str(), 0700) != 0 && errno != EEXIST) {
            return false;
        }
    }
    return true;
}
// Characters in UTF-8 text; the engines count positions in characters.
inline std::size_t utf8_length(std::string_view text) {
    std::size_t count = 0;
    for (const char byte : text) {
        count += (static_cast<unsigned char>(byte) & 0xC0) != 0x80;
    }
    return count;
}
// Bytes of the first `characters` code points of UTF-8 text.
inline std::size_t utf8_prefix(std::string_view text, std::size_t characters) {
    std::size_t at = 0;
    for (std::size_t seen = 0; at < text.size(); ++at) {
        if ((static_cast<unsigned char>(text[at]) & 0xC0) != 0x80 && seen++ == characters) {
            break;
        }
    }
    return at;
}
} // namespace framekeyboard
