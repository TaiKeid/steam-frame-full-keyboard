#include "tray.hpp"
#include "app_icon.hpp"
#include <arpa/inet.h>
#include <cerrno>
#include <string_view>
#include <systemd/sd-bus.h>
#include <utility>

namespace framekeyboard::pc {
namespace {
constexpr auto item = "/StatusNotifierItem";
constexpr auto menu = "/Menu";
constexpr auto watcher = "org.kde.StatusNotifierWatcher";
constexpr auto watcher_path = "/StatusNotifierWatcher";
constexpr auto item_type = "org.kde.StatusNotifierItem";
constexpr auto menu_type = "com.canonical.dbusmenu";
constexpr auto unprivileged = SD_BUS_VTABLE_UNPRIVILEGED;
constexpr auto constant = SD_BUS_VTABLE_PROPERTY_CONST;

// Supply the pixels directly. Tray hosts can run outside the app's icon
// search path and may choose a different size when the panel moves.
int icon_pixmaps(sd_bus_message* reply) {
    int result = sd_bus_message_open_container(reply, 'a', "(iiay)");
    if (result < 0) {
        return result;
    }
    for (int size : {16, 22, 32, 44, 64}) {
        auto image = app_icon::pixels(size);
        if (!image) {
            return -ENOMEM;
        }
        // StatusNotifierItem expects packed ARGB32 in network byte order.
        auto* pixels = reinterpret_cast<std::uint32_t*>(cairo_image_surface_get_data(image.get()));
        for (int i = 0; i < size * size; ++i) {
            pixels[i] = htonl(pixels[i]);
        }
        if ((result = sd_bus_message_open_container(reply, 'r', "iiay")) < 0 ||
            (result = sd_bus_message_append(reply, "ii", size, size)) < 0 ||
            (result = sd_bus_message_append_array(reply, 'y', pixels, sizeof(*pixels) * size * size)) <
                0 ||
            (result = sd_bus_message_close_container(reply)) < 0) {
            return result;
        }
    }
    return sd_bus_message_close_container(reply);
}
} // namespace

struct Tray::State {
    sd_bus* bus{};
    std::string show, quit;
    bool registered{}, hosted{};
    Action action{};

    ~State() { sd_bus_close_unref(bus); }
    void register_item() {
        registered = hosted = false;
        sd_bus_call_method_async(bus, nullptr, watcher, watcher_path, watcher,
                                 "RegisterStatusNotifierItem", registered_reply, this, "s", item);
    }
    static int registered_reply(sd_bus_message* msg, void* data, sd_bus_error*) {
        auto& self = *static_cast<State*>(data);
        self.registered = !sd_bus_message_is_method_error(msg, nullptr);
        if (self.registered) {
            sd_bus_call_method_async(self.bus, nullptr, watcher, watcher_path,
                                     "org.freedesktop.DBus.Properties", "Get", host_reply, data, "ss",
                                     watcher, "IsStatusNotifierHostRegistered");
        }
        return 1;
    }
    static int host_reply(sd_bus_message* msg, void* data, sd_bus_error*) {
        int active{};
        if (sd_bus_message_read(msg, "v", "b", &active) > 0) {
            static_cast<State*>(data)->hosted = active;
        }
        return 1;
    }
    static int watcher_change(sd_bus_message* msg, void* data, sd_bus_error*) {
        auto& self = *static_cast<State*>(data);
        const char *name{}, *old{}, *owner{};
        if (sd_bus_message_read(msg, "sss", &name, &old, &owner) > 0) {
            self.registered = self.hosted = false;
            if (*owner) {
                self.register_item();
            }
        }
        return 0;
    }
    static int host_change(sd_bus_message* msg, void* data, sd_bus_error*) {
        const std::string_view member(sd_bus_message_get_member(msg));
        if (member == "StatusNotifierHostRegistered" || member == "StatusNotifierHostUnregistered") {
            static_cast<State*>(data)->hosted = member == "StatusNotifierHostRegistered";
        }
        return 0;
    }
    static int property(sd_bus*, const char*, const char*, const char* name, sd_bus_message* reply,
                        void*, sd_bus_error*) {
        std::string_view key(name);
        if (key == "IconPixmap") {
            return icon_pixmaps(reply);
        }
        if (key == "Menu") {
            return sd_bus_message_append(reply, "o", menu);
        }
        if (key == "ItemIsMenu") {
            return sd_bus_message_append(reply, "b", 0);
        }
        if (key == "Version") {
            return sd_bus_message_append(reply, "u", 3u);
        }
        const char* value = key == "Category"        ? "ApplicationStatus"
                            : key == "Id"            ? "framekeyboard-pc"
                            : key == "Status"        ? "Active"
                            : key == "IconName"      ? ""
                            : key == "TextDirection" ? "ltr"
                                                     : "Full Keyboard";
        return sd_bus_message_append(reply, "s", value);
    }
    void choose(int32_t id) {
        if (id == 2) {
            action = Action::Quit;
        }
        if (id == 1 && action != Action::Quit) {
            action = Action::Show;
        }
    }
    static int activate(sd_bus_message* msg, void* data, sd_bus_error*) {
        static_cast<State*>(data)->choose(1);
        return sd_bus_reply_method_return(msg, "");
    }
    static int event(sd_bus_message* msg, void* data, sd_bus_error*) {
        int32_t id{};
        const char* event_name{};
        if (sd_bus_message_read(msg, "is", &id, &event_name) > 0 &&
            std::string_view(event_name) == "clicked") {
            static_cast<State*>(data)->choose(id);
        }
        return sd_bus_reply_method_return(msg, "");
    }
    static int about(sd_bus_message* msg, void*, sd_bus_error*) {
        return sd_bus_reply_method_return(msg, "b", 0);
    }
    static int layout(sd_bus_message* msg, void* data, sd_bus_error*) {
        auto& self = *static_cast<State*>(data);
        // A static root with two leaf nodes. Labels are supplied by the
        // app's locale at registration, including on a language change.
        return sd_bus_reply_method_return(
            msg, "u(ia{sv}av)", 1u, 0, 1, "children-display", "s", "submenu", 2, "(ia{sv}av)", 1, 1,
            "label", "s", self.show.c_str(), 0, "(ia{sv}av)", 2, 1, "label", "s", self.quit.c_str(), 0);
    }
    static int group(sd_bus_message* msg, void* data, sd_bus_error*) {
        auto& self = *static_cast<State*>(data);
        return sd_bus_reply_method_return(msg, "a(ia{sv})", 2, 1, 1, "label", "s", self.show.c_str(), 2,
                                          1, "label", "s", self.quit.c_str());
    }
    void start() {
        static const sd_bus_vtable item_table[] = {
            SD_BUS_VTABLE_START(0),
            SD_BUS_PROPERTY("Category", "s", property, 0, constant),
            SD_BUS_PROPERTY("Id", "s", property, 0, constant),
            SD_BUS_PROPERTY("Title", "s", property, 0, constant),
            SD_BUS_PROPERTY("Status", "s", property, 0, constant),
            SD_BUS_PROPERTY("IconName", "s", property, 0, constant),
            SD_BUS_PROPERTY("IconPixmap", "a(iiay)", property, 0, constant),
            SD_BUS_PROPERTY("Menu", "o", property, 0, constant),
            SD_BUS_PROPERTY("ItemIsMenu", "b", property, 0, constant),
            SD_BUS_METHOD("Activate", "ii", "", activate, unprivileged),
            SD_BUS_METHOD("SecondaryActivate", "ii", "", activate, unprivileged),
            SD_BUS_VTABLE_END};
        static const sd_bus_vtable menu_table[] = {
            SD_BUS_VTABLE_START(0),
            SD_BUS_PROPERTY("Version", "u", property, 0, constant),
            SD_BUS_PROPERTY("TextDirection", "s", property, 0, constant),
            SD_BUS_METHOD("GetLayout", "iias", "u(ia{sv}av)", layout, unprivileged),
            SD_BUS_METHOD("GetGroupProperties", "aias", "a(ia{sv})", group, unprivileged),
            SD_BUS_METHOD("Event", "isvu", "", event, unprivileged),
            SD_BUS_METHOD("AboutToShow", "i", "b", about, unprivileged),
            SD_BUS_VTABLE_END};
        if (sd_bus_open_user(&bus) < 0 ||
            sd_bus_add_object_vtable(bus, nullptr, item, item_type, item_table, this) < 0 ||
            sd_bus_add_object_vtable(bus, nullptr, menu, menu_type, menu_table, this) < 0 ||
            sd_bus_add_match_async(bus, nullptr,
                                   "type='signal',sender='org.freedesktop.DBus',"
                                   "interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='"
                                   "org.kde.StatusNotifierWatcher'",
                                   watcher_change, nullptr, this) < 0 ||
            sd_bus_match_signal_async(bus, nullptr, watcher, watcher_path, watcher, nullptr, host_change,
                                      nullptr, this) < 0) {
            bus = sd_bus_close_unref(bus);
            return;
        }
        register_item();
    }
};

Tray::Tray(std::string show, std::string quit) : state_(std::make_unique<State>()) {
    state_->show = std::move(show);
    state_->quit = std::move(quit);
    state_->start();
}
Tray::~Tray() = default;
bool Tray::available() const {
    return state_->registered && state_->hosted;
}
Tray::Action Tray::poll() {
    for (int i = 0; i < 32 && state_->bus; ++i) {
        const int result = sd_bus_process(state_->bus, nullptr);
        if (result < 0) {
            state_->registered = state_->hosted = false;
            state_->bus = sd_bus_close_unref(state_->bus);
        }
        if (result <= 0) {
            break;
        }
    }
    return std::exchange(state_->action, Action::None);
}
} // namespace framekeyboard::pc
