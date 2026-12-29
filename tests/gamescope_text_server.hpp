#pragma once
#include "gamescope-input-method-server.h"
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>
#include <wayland-server.h>

namespace {
// An isolated protocol peer, pumped explicitly so sync replies can be delayed.
struct TextServer {
    wl_display* display{wl_display_create()};
    wl_resource* input{};
    std::string pending;
    std::uint32_t action{};
    std::vector<std::string> commits; // A delete_left action commit is recorded as "\b".
    unsigned connections{};
    explicit TextServer(const std::filesystem::path& socket) {
        if (!display || wl_display_add_socket(display, socket.c_str()) != 0) {
            throw std::runtime_error("isolated Wayland socket");
        }
        wl_global_create(display, &wl_seat_interface, 1, this,
                         [](wl_client* client, void*, std::uint32_t, std::uint32_t id) {
                             wl_resource_create(client, &wl_seat_interface, 1, id);
                         });
        wl_global_create(
            display, &gamescope_input_method_manager_interface, 1, this,
            [](wl_client* client, void* data, std::uint32_t, std::uint32_t id) {
                auto* resource =
                    wl_resource_create(client, &gamescope_input_method_manager_interface, 1, id);
                static const struct gamescope_input_method_manager_interface implementation{
                    [](wl_client*, wl_resource* resource) { wl_resource_destroy(resource); },
                    [](wl_client* client, wl_resource* manager, wl_resource*, std::uint32_t id) {
                        auto& self = *static_cast<TextServer*>(wl_resource_get_user_data(manager));
                        ++self.connections;
                        self.input =
                            wl_resource_create(client, &gamescope_input_method_interface, 1, id);
                        static const struct gamescope_input_method_interface implementation{
                            [](wl_client*, wl_resource* resource) { wl_resource_destroy(resource); },
                            [](wl_client*, wl_resource* resource, std::uint32_t) {
                                auto& self =
                                    *static_cast<TextServer*>(wl_resource_get_user_data(resource));
                                self.commits.push_back(self.action ==
                                                               GAMESCOPE_INPUT_METHOD_ACTION_DELETE_LEFT
                                                           ? "\b"
                                                           : self.pending);
                                self.pending.clear();
                                self.action = 0;
                            },
                            [](wl_client*, wl_resource* resource, const char* text) {
                                static_cast<TextServer*>(wl_resource_get_user_data(resource))->pending =
                                    text;
                            },
                            [](wl_client*, wl_resource* resource, std::uint32_t action) {
                                static_cast<TextServer*>(wl_resource_get_user_data(resource))->action =
                                    action;
                            },
                            nullptr,
                            nullptr,
                            nullptr,
                            nullptr};
                        wl_resource_set_implementation(
                            self.input, &implementation, &self, [](wl_resource* resource) {
                                auto& self =
                                    *static_cast<TextServer*>(wl_resource_get_user_data(resource));
                                if (self.input == resource) {
                                    self.input = nullptr;
                                }
                            });
                        gamescope_input_method_send_done(self.input, 1);
                    }};
                wl_resource_set_implementation(resource, &implementation, data, nullptr);
            });
    }
    ~TextServer() {
        wl_display_destroy_clients(display);
        wl_display_destroy(display);
    }
    void pump() {
        wl_event_loop_dispatch(wl_display_get_event_loop(display), 0);
        wl_display_flush_clients(display);
    }
};
} // namespace
