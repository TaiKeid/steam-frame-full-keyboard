#include "framekeyboard/placement_store.hpp"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <json-c/json.h>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <utility>

namespace framekeyboard {
namespace {
using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;
void require(bool valid) {
    if (!valid) {
        throw std::runtime_error("Invalid saved keyboard placement");
    }
}
json_object* field(json_object* object, const char* name, json_type type) {
    json_object* value{};
    require(json_object_object_get_ex(object, name, &value) && json_object_is_type(value, type));
    return value;
}
double number(json_object* value) {
    require(value &&
            (json_object_is_type(value, json_type_double) || json_object_is_type(value, json_type_int)));
    const double result = json_object_get_double(value);
    require(std::isfinite(result));
    return result;
}
void validate_transform(const Transform& m) {
    for (const auto& row : m) {
        for (double value : row) {
            require(std::isfinite(value));
        }
    }
    for (std::size_t a = 0; a < 3; ++a) {
        require(std::abs(m[a][3]) < 1000);
        for (std::size_t b = 0; b < 3; ++b) {
            double dot = 0;
            for (std::size_t r = 0; r < 3; ++r) {
                dot += m[r][a] * m[r][b];
            }
            require(std::abs(dot - (a == b ? 1 : 0)) < .001);
        }
    }
    const double determinant = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                               m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                               m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    require(std::abs(determinant - 1) < .001);
}
void validate(const SavedPlacement& saved) {
    require(std::isfinite(saved.width) && saved.width >= .45 && saved.width <= 2);
    require(std::isfinite(saved.curvature) && saved.curvature >= 0 &&
            saved.curvature <= maximum_curvature);
    validate_transform(saved.transform);
    if (saved.dashboard) {
        validate_transform(*saved.dashboard);
    }
    if (saved.dashboard_bar) {
        require(saved.dashboard.has_value());
        validate_transform(*saved.dashboard_bar);
    }
    for (const auto* offset : {&saved.tabs.desktop, &saved.tabs.steam}) {
        if (*offset) {
            require(saved.dashboard.has_value());
            validate_transform(**offset);
        }
    }
}
Transform read_transform(json_object* rows) {
    require(json_object_is_type(rows, json_type_array) && json_object_array_length(rows) == 3);
    Transform result{};
    for (std::size_t r = 0; r < 3; ++r) {
        auto* row = json_object_array_get_idx(rows, r);
        require(json_object_is_type(row, json_type_array) && json_object_array_length(row) == 4);
        for (std::size_t c = 0; c < 4; ++c) {
            result[r][c] = number(json_object_array_get_idx(row, c));
        }
    }
    return result;
}
json_object* write_transform(const Transform& transform) {
    auto* rows = json_object_new_array();
    for (const auto& values : transform) {
        auto* row = json_object_new_array();
        for (double value : values) {
            json_object_array_add(row, json_object_new_double(value));
        }
        json_object_array_add(rows, row);
    }
    return rows;
}
Transform viewer_origin(const Transform& head) {
    // Preserve the original wire reference: the recentered scene keyboard.
    PanelPlacement base;
    base.recenter(head);
    return base.transform();
}
std::optional<Transform> aligned_bar(const Transform& bar, const Transform& eye) {
    // In PC dashboard coordinates the two centerlines coincide and the bar
    // tilts about the dashboard's right axis. The initial viewer samples
    // may disagree in heading. Undo that turn about the eye before taking
    // the depth, otherwise a sideways glance also pulls the keyboard closer.
    const double horizontal = std::hypot(bar[0][0], bar[2][0]);
    const double vertical = std::hypot(bar[1][1], bar[1][2]);
    if (horizontal < .001 || vertical < .001) {
        return {}; // No usable heading. Keep the viewer fallback.
    }
    const double dx = bar[0][3] - eye[0][3], dz = bar[2][3] - eye[2][3];
    const double depth = eye[2][3] + (bar[0][0] * dz - bar[2][0] * dx) / horizontal;
    const double c = bar[1][1] / vertical, s = bar[1][2] / vertical;
    return Transform{{{1, 0, 0, 0}, {0, c, s, bar[1][3]}, {0, -s, c, depth}}};
}
std::optional<Transform> bounded_offset(const Transform& reference, const Transform& pose) {
    auto offset = relative_to(reference, pose);
    if (std::hypot(offset[0][3], offset[1][3], offset[2][3]) <= 5) {
        return offset;
    }
    return {};
}
std::optional<Transform> read_offset(std::istream& in) {
    Transform m{};
    for (auto& row : m) {
        for (auto& value : row) {
            if (!(in >> value)) {
                return {};
            }
        }
    }
    if (std::hypot(m[0][3], m[1][3], m[2][3]) > 5) {
        return {};
    }
    try {
        validate_transform(m);
    } catch (const std::runtime_error&) {
        return {};
    }
    return m;
}
} // namespace
bool panel_pose_changed(const SavedPlacement& before, const SavedPlacement& after) {
    if (before.width != after.width || before.curvature != after.curvature ||
        before.universe != after.universe) {
        return true;
    }
    // Tolerate submillimetre jitter from the compositor's float transforms.
    for (std::size_t r = 0; r < before.transform.size(); ++r) {
        for (std::size_t c = 0; c < before.transform[r].size(); ++c) {
            if (std::abs(before.transform[r][c] - after.transform[r][c]) > .0005) {
                return true;
            }
        }
    }
    return false;
}
PanelSnapshot panel_snapshot(bool open, const SavedPlacement& pose,
                             const std::optional<Transform>& fallback) {
    PanelSnapshot result{open, pose.width, pose.curvature};
    const auto& reference = pose.dashboard ? pose.dashboard : fallback;
    if (reference) {
        result.offset = bounded_offset(*reference, pose.transform);
        result.dashboard = result.offset && pose.dashboard;
    }
    return result;
}
std::optional<Transform> PanelHandoff::reference(const std::optional<Transform>& dashboard,
                                                 const std::optional<Transform>& bar) const {
    if (!dashboard) {
        return {};
    }
    if (!pc_) {
        return bar;
    }
    if (bar_in_pc_) {
        return compose(*dashboard, *bar_in_pc_);
    }
    return {};
}
PanelSnapshot PanelHandoff::snapshot(bool open, const SavedPlacement& pose,
                                     const Transform& head) const {
    PanelSnapshot result{open, pose.width, pose.curvature,
                         bounded_offset(viewer_origin(head), pose.transform)};
    if (const auto mount = reference(pose.dashboard, pose.dashboard_bar); mount && result.offset) {
        result.bar_offset = bounded_offset(*mount, pose.transform);
    }
    return result;
}
std::optional<Transform> PanelHandoff::restore(const PanelSnapshot& panel,
                                               const std::optional<Transform>& dashboard,
                                               const std::optional<Transform>& bar,
                                               const std::optional<Transform>& head) {
    if (!panel.offset) {
        return {};
    }
    if (panel.dashboard) {
        if (dashboard) {
            return compose(*dashboard, *panel.offset);
        }
        return {};
    }
    if (panel.bar_offset) {
        if (auto mount = reference(dashboard, bar)) {
            return compose(*mount, *panel.bar_offset);
        }
    }
    if (!head) {
        return {};
    }
    const auto keyboard = compose(viewer_origin(*head), *panel.offset);
    if (pc_ && dashboard && panel.bar_offset) {
        // Both offsets describe the same keyboard. Invert bar-to-keyboard
        // once to locate the bar in this dashboard's coordinate system.
        constexpr Transform identity{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
        const auto estimate =
            compose(relative_to(*dashboard, keyboard), relative_to(*panel.bar_offset, identity));
        bar_in_pc_ = aligned_bar(estimate, relative_to(*dashboard, *head));
        if (bar_in_pc_) {
            // Apply the user's full offset to the aligned bar on this very
            // frame, including any deliberate sideways drag or rotation.
            return compose(compose(*dashboard, *bar_in_pc_), *panel.bar_offset);
        }
    }
    return keyboard;
}
std::string PanelSnapshot::encode() const {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << open;
    if (width > 0) {
        out << std::fixed << std::setprecision(6) << ' ' << width << ' ' << curvature;
        if (offset) {
            auto write_offset = [&](char kind, const Transform& transform) {
                out << ' ' << kind;
                for (const auto& row : transform) {
                    for (double value : row) {
                        out << ' ' << value;
                    }
                }
            };
            write_offset(dashboard ? 'd' : 'h', *offset);
            if (!dashboard && bar_offset) {
                write_offset('d', *bar_offset);
            }
        }
    }
    return out.str();
}
std::optional<PanelSnapshot> PanelSnapshot::decode(const std::string& wire) {
    std::istringstream in(wire);
    in.imbue(std::locale::classic());
    PanelSnapshot result;
    if (!(in >> result.open)) {
        return {};
    }
    if (!in.eof()) {
        if (!(in >> result.width >> result.curvature) ||
            !(result.width >= PanelPlacement::minimum_width &&
              result.width <= PanelPlacement::maximum_width && result.curvature >= 0 &&
              result.curvature <= maximum_curvature)) {
            return {};
        }
        if (!in.eof()) {
            char kind{};
            if (!(in >> kind) || (kind != 'd' && kind != 'h')) {
                return {};
            }
            result.dashboard = kind == 'd';
            result.offset = read_offset(in);
            if (!result.offset) {
                return {};
            }
            if (!in.eof()) {
                if (result.dashboard || !(in >> kind) || kind != 'd') {
                    return {};
                }
                result.bar_offset = read_offset(in);
                if (!result.bar_offset || !in.eof()) {
                    return {};
                }
            }
        }
    }
    return result;
}
std::optional<SavedPlacement> load_placement(const std::filesystem::path& path) {
    if (!std::filesystem::exists(path)) {
        return {};
    }
    require(std::filesystem::file_size(path) <= 16384);
    Json document(json_object_from_file(path.c_str()), json_object_put);
    require(document != nullptr);
    require(json_object_get_int(field(document.get(), "schema_version", json_type_int)) == 1);
    require(std::string(json_object_get_string(field(document.get(), "space", json_type_string))) ==
            "standing");
    const std::string universe =
        json_object_get_string(field(document.get(), "universe", json_type_string));
    require(!universe.empty() && universe.find_first_not_of("0123456789") == std::string::npos);
    SavedPlacement saved{};
    saved.universe = std::stoull(universe);
    json_object* width{};
    require(json_object_object_get_ex(document.get(), "width_m", &width));
    saved.width = number(width);
    saved.transform = read_transform(field(document.get(), "transform", json_type_array));
    json_object* dashboard{};
    if (json_object_object_get_ex(document.get(), "dashboard_anchor", &dashboard)) {
        saved.dashboard = read_transform(dashboard);
    }
    json_object* bar{};
    if (json_object_object_get_ex(document.get(), "dashboard_bar", &bar)) {
        saved.dashboard_bar = read_transform(bar);
    }
    json_object* offset{};
    if (json_object_object_get_ex(document.get(), "desktop_mount", &offset)) {
        saved.tabs.desktop = read_transform(offset);
    }
    if (json_object_object_get_ex(document.get(), "steam_mount", &offset)) {
        saved.tabs.steam = read_transform(offset);
    }
    json_object* full_rotation{};
    if (json_object_object_get_ex(document.get(), "dashboard_full_rotation", &full_rotation)) {
        require(json_object_is_type(full_rotation, json_type_boolean));
        saved.dashboard_full_rotation = json_object_get_boolean(full_rotation);
    }
    // Optional: files from before the curved keyboard have none, and are flat.
    json_object* curvature{};
    if (json_object_object_get_ex(document.get(), "curvature", &curvature)) {
        saved.curvature = number(curvature);
    }
    validate(saved);
    return saved;
}
void save_placement(const std::filesystem::path& path, const SavedPlacement& saved) {
    validate(saved);
    Json document(json_object_new_object(), json_object_put);
    json_object_object_add(document.get(), "schema_version", json_object_new_int(1));
    json_object_object_add(document.get(), "space", json_object_new_string("standing"));
    json_object_object_add(document.get(), "universe",
                           json_object_new_string(std::to_string(saved.universe).c_str()));
    json_object_object_add(document.get(), "width_m", json_object_new_double(saved.width));
    json_object_object_add(document.get(), "transform", write_transform(saved.transform));
    if (saved.dashboard) {
        json_object_object_add(document.get(), "dashboard_anchor", write_transform(*saved.dashboard));
    }
    if (saved.dashboard_bar) {
        json_object_object_add(document.get(), "dashboard_bar", write_transform(*saved.dashboard_bar));
    }
    if (saved.tabs.desktop) {
        json_object_object_add(document.get(), "desktop_mount", write_transform(*saved.tabs.desktop));
    }
    if (saved.tabs.steam) {
        json_object_object_add(document.get(), "steam_mount", write_transform(*saved.tabs.steam));
    }
    json_object_object_add(document.get(), "dashboard_full_rotation",
                           json_object_new_boolean(saved.dashboard_full_rotation));
    json_object_object_add(document.get(), "curvature", json_object_new_double(saved.curvature));
    const std::string data =
        std::string(json_object_to_json_string_ext(document.get(), JSON_C_TO_STRING_PRETTY)) + '\n';
    std::filesystem::create_directories(path.parent_path());
    // A partial write must never replace the last usable position. Close-on-exec:
    // this runs on the writer thread while the app runs, and a process started
    // meanwhile, such as the Mozc server, must not inherit the file (R302).
    std::string temporary = (path.parent_path() / ".placement-XXXXXX").string();
    const int fd = mkostemp(temporary.data(), O_CLOEXEC);
    if (fd < 0) {
        throw std::runtime_error("Cannot create placement temporary file");
    }
    try {
        std::size_t offset = 0;
        while (offset < data.size()) {
            const auto written = write(fd, data.data() + offset, data.size() - offset);
            if (written < 0 && errno == EINTR) {
                continue;
            }
            if (written <= 0) {
                throw std::runtime_error("Cannot write keyboard placement");
            }
            offset += static_cast<std::size_t>(written);
        }
        if (fsync(fd) != 0) {
            throw std::runtime_error("Cannot flush keyboard placement");
        }
        std::filesystem::rename(temporary, path);
        close(fd);
    } catch (...) {
        close(fd);
        unlink(temporary.c_str());
        throw;
    }
}

bool PlacementSettle::due(const SavedPlacement& now, double time) {
    if (!saved_) {
        saved_ = seen_ = now;
        seen_since_ = time;
        return false;
    }
    if (now != *seen_) {
        seen_ = now;
        seen_since_ = time;
        return false;
    }
    if (time - seen_since_ < quiet_) {
        return false;
    }
    // The placement last asked for is on disk unless its save failed: then it
    // waits for the retry, also after a brief change and back. Any other
    // placement is saved once it settles (R307).
    if (now == *saved_ && (!retrying_ || time < retry_at_)) {
        return false;
    }
    retrying_ = false;
    saved_ = now;
    return true;
}

void PlacementSettle::retry(double time) {
    retry_delay_ = retry_delay_ > 0 ? std::min(retry_delay_ * 2, 300.0) : 5;
    retry_at_ = time + retry_delay_;
    retrying_ = true;
}

PlacementWriter::PlacementWriter(std::filesystem::path path)
    : path_(std::move(path)), worker_([this] { run(); }) {
}

PlacementWriter::~PlacementWriter() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    changed_.notify_all();
    worker_.join();
}

void PlacementWriter::save(const SavedPlacement& placement) {
    {
        std::lock_guard lock(mutex_);
        pending_ = placement;
    }
    changed_.notify_all();
}

void PlacementWriter::flush() {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return !pending_ && !writing_; });
}

void PlacementWriter::run() {
    std::unique_lock lock(mutex_);
    for (;;) {
        changed_.wait(lock, [this] { return pending_ || stopping_; });
        if (!pending_) {
            return; // Stopping with nothing left to write.
        }
        const auto placement = *std::exchange(pending_, std::nullopt);
        writing_ = true;
        lock.unlock();
        try {
            save_placement(path_, placement);
            result_ = Result::Worked;
        } catch (const std::exception& error) {
            result_ = Result::Failed;
            std::cerr << "Could not save keyboard placement: " << error.what() << '\n';
        }
        lock.lock();
        writing_ = false;
        changed_.notify_all();
    }
}
} // namespace framekeyboard
