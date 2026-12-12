// SPDX-License-Identifier: MIT
#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <set>
#include <string>
#include <vector>
#include <linux/input-event-codes.h>
#include <unistd.h>

#include <wayfire/core.hpp>
#include <wayfire/output.hpp>
#include <wayfire/output-layout.hpp>
#include <wayfire/plugin.hpp>
#include <wayfire/signal-definitions.hpp>

#include "pico-input-capture-v1-server-protocol.h"

namespace
{
struct barrier_t
{
    uint32_t id;
    int32_t x1, y1, x2, y2;
};

struct session_t
{
    wl_resource *resource;
    std::vector<barrier_t> barriers;
    bool armed = false;
};

class pico_inputcapture_t : public wf::plugin_interface_t
{
    wl_global *global = nullptr;
    std::vector<wl_resource*> resources;
    session_t *active = nullptr;
    wf::output_t *grab_output = nullptr;
    wf::pointf_t safe_position{};
    std::chrono::steady_clock::time_point rearm_after{};
    std::set<uint32_t> keys_down, buttons_down, swallowed_keys, swallowed_buttons;

    wf::plugin_activation_data_t grab{
        .name = "pico-inputcapture",
        .capabilities = wf::CAPABILITY_GRAB_INPUT,
        .cancel = [this] { release(true); },
    };

    struct resource_t : session_t
    {
        pico_inputcapture_t *owner;
    };

    static resource_t& resource_data(wl_resource *resource)
    {
        return *static_cast<resource_t*>(wl_resource_get_user_data(resource));
    }

    void release(bool notify)
    {
        if (!active)
        {
            return;
        }

        auto *old = active;
        active = nullptr;
        rearm_after = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
        auto *output = grab_output;
        grab_output = nullptr;
        output->deactivate_plugin(&grab);
        wf::get_core().unhide_cursor();
        if (notify)
        {
            auto cursor = wf::get_core().get_cursor_position();
            pico_input_capture_v1_send_deactivated(old->resource,
                wl_fixed_from_double(cursor.x), wl_fixed_from_double(cursor.y));
        }
    }

    static bool contains(wf::geometry_t box, wf::pointf_t point)
    {
        return point.x >= box.x && point.x < double(box.x) + box.width &&
            point.y >= box.y && point.y < double(box.y) + box.height;
    }

    // Test the segment before wlroots clamps it to the output layout. Only
    // accept outward motion from an actual desktop boundary.
    void try_capture(wf::pointf_t from, double dx, double dy)
    {
        if (!buttons_down.empty() || !keys_down.empty() ||
            std::chrono::steady_clock::now() < rearm_after)
        {
            return;
        }

        auto outputs = wf::get_core().output_layout->get_outputs();
        auto origin = std::find_if(outputs.begin(), outputs.end(), [from] (auto *output)
        {
            return contains(output->get_layout_geometry(), from);
        });
        if (origin == outputs.end())
        {
            return;
        }

        auto box = (*origin)->get_layout_geometry();
        session_t *target = nullptr;
        uint32_t barrier_id = 0;
        wf::pointf_t point{};
        double nearest = 2.0;
        for (auto *resource : resources)
        {
            auto& candidate = resource_data(resource);
            if (!candidate.armed)
            {
                continue;
            }
            for (const auto& barrier : candidate.barriers)
            {
                const bool vertical = barrier.x1 == barrier.x2;
                const double across = vertical ? dx : dy;
                const double edge = vertical ? barrier.x1 : barrier.y1;
                if (across == 0)
                {
                    continue;
                }
                const double outer = vertical ?
                    box.x + (across > 0 ? box.width : 0.0) :
                    box.y + (across > 0 ? box.height : 0.0);
                if (edge != outer)
                {
                    continue;
                }
                const double t = (edge - (vertical ? from.x : from.y)) / across;
                if (t < 0 || t > 1 || t >= nearest)
                {
                    continue;
                }
                const double along = vertical ? from.y + t * dy : from.x + t * dx;
                const double lo = vertical ? std::min(barrier.y1, barrier.y2) :
                    std::min(barrier.x1, barrier.x2);
                const double hi = vertical ? std::max(barrier.y1, barrier.y2) :
                    std::max(barrier.x1, barrier.x2);
                if (along < lo || along >= hi + 1)
                {
                    continue;
                }
                wf::pointf_t outside = vertical ?
                    wf::pointf_t{edge + std::copysign(0.5, across), along} :
                    wf::pointf_t{along, edge + std::copysign(0.5, across)};
                if (std::any_of(outputs.begin(), outputs.end(), [outside] (auto *output)
                {
                    return contains(output->get_layout_geometry(), outside);
                }))
                {
                    continue;
                }
                nearest = t;
                target = &candidate;
                barrier_id = barrier.id;
                point = vertical ? wf::pointf_t{edge, along} : wf::pointf_t{along, edge};
            }
        }
        if (target && (*origin)->activate_plugin(&grab))
        {
            active = target;
            grab_output = *origin;
            safe_position = from;
            wf::get_core().hide_cursor();
            pico_input_capture_v1_send_activated(active->resource, barrier_id,
                wl_fixed_from_double(point.x), wl_fixed_from_double(point.y));
        }
    }

    wf::signal::connection_t<wf::input_event_signal<wlr_pointer_motion_event>> motion =
        [this] (auto *signal)
    {
        if (!active && signal->mode == wf::input_event_processing_mode_t::FULL)
        {
            try_capture(wf::get_core().get_cursor_position(), signal->event->delta_x,
                signal->event->delta_y);
        }
        if (active)
        {
            signal->mode = wf::input_event_processing_mode_t::IGNORE;
            pico_input_capture_v1_send_motion(active->resource,
                wl_fixed_from_double(signal->event->delta_x),
                wl_fixed_from_double(signal->event->delta_y));
        }
    };

    wf::signal::connection_t<wf::input_event_signal<wlr_pointer_button_event>> button =
        [this] (auto *signal)
    {
        const auto code = signal->event->button;
        const bool down = signal->event->state == WL_POINTER_BUTTON_STATE_PRESSED;
        if (down)
        {
            buttons_down.insert(code);
            if (active)
            {
                swallowed_buttons.insert(code);
            }
        } else
        {
            buttons_down.erase(code);
            if (!active && swallowed_buttons.erase(code))
            {
                signal->mode = wf::input_event_processing_mode_t::IGNORE;
            }
            swallowed_buttons.erase(code);
        }
        if (active)
        {
            signal->mode = wf::input_event_processing_mode_t::IGNORE;
            pico_input_capture_v1_send_button(active->resource, code, down);
        }
    };

    wf::signal::connection_t<wf::input_event_signal<wlr_pointer_axis_event>> axis =
        [this] (auto *signal)
    {
        if (active)
        {
            signal->mode = wf::input_event_processing_mode_t::IGNORE;
            pico_input_capture_v1_send_scroll(active->resource, signal->event->orientation,
                wl_fixed_from_double(signal->event->delta), signal->event->delta_discrete);
        }
    };

    wf::signal::connection_t<wf::input_event_signal<wlr_pointer_motion_absolute_event>> absolute =
        [this] (auto *signal)
    {
        if (active)
        {
            signal->mode = wf::input_event_processing_mode_t::IGNORE;
        }
    };

    wf::signal::connection_t<wf::input_event_signal<wlr_keyboard_key_event>> key =
        [this] (auto *signal)
    {
        const auto code = signal->event->keycode;
        const bool down = signal->event->state == WL_KEYBOARD_KEY_STATE_PRESSED;
        if (down)
        {
            keys_down.insert(code);
            if (active)
            {
                swallowed_keys.insert(code);
            }
        } else
        {
            keys_down.erase(code);
            if (!active && swallowed_keys.erase(code))
            {
                signal->mode = wf::input_event_processing_mode_t::IGNORE;
            }
            swallowed_keys.erase(code);
        }
        if (!active)
        {
            return;
        }
        signal->mode = wf::input_event_processing_mode_t::IGNORE;
        if (down && code == KEY_ESC &&
            (keys_down.contains(KEY_LEFTCTRL) || keys_down.contains(KEY_RIGHTCTRL)) &&
            (keys_down.contains(KEY_LEFTALT) || keys_down.contains(KEY_RIGHTALT)))
        {
            release(true);
            return;
        }
        pico_input_capture_v1_send_key(active->resource, code, down);
    };

    wf::signal::connection_t<wf::output_layout_configuration_changed_signal> layout_changed =
        [this] (auto*) { release(true); };

    static void bind(wl_client *client, void *data, uint32_t version, uint32_t id)
    {
        pid_t pid;
        uid_t uid;
        wl_client_get_credentials(client, &pid, &uid, nullptr);
        const auto path = "/proc/" + std::to_string(pid) + "/exe";
        char exe[256];
        const ssize_t length = readlink(path.c_str(), exe, sizeof(exe));
        if (uid != getuid() || length < 0 ||
            std::string(exe, length) != "/usr/lib/xdg-desktop-portal-wlr")
        {
            wl_client_post_implementation_error(client, "input capture bridge is reserved for the wlr portal");
            return;
        }

        auto *self = static_cast<pico_inputcapture_t*>(data);
        auto *resource = wl_resource_create(client, &pico_input_capture_v1_interface, version, id);
        if (!resource)
        {
            wl_client_post_no_memory(client);
            return;
        }
        auto *state = new resource_t{{resource, {}, false}, self};
        self->resources.push_back(resource);
        wl_resource_set_implementation(resource, &requests, state, [] (wl_resource *resource)
        {
            auto& state = resource_data(resource);
            auto *owner = state.owner;
            if (owner->active == &state)
            {
                owner->release(false);
            }
            std::erase(owner->resources, resource);
            delete &state;
        });
    }

    static constexpr struct pico_input_capture_v1_interface requests = {
        .destroy = [] (wl_client*, wl_resource *resource)
        {
            wl_resource_destroy(resource);
        },
        .add_barrier = [] (wl_client*, wl_resource *resource, uint32_t id,
            int32_t x1, int32_t y1, int32_t x2, int32_t y2)
        {
            auto& session = resource_data(resource);
            if (!session.armed && session.barriers.size() < 256 && ((x1 == x2) != (y1 == y2)))
            {
                session.barriers.push_back({id, x1, y1, x2, y2});
            }
        },
        .arm = [] (wl_client*, wl_resource *resource)
        {
            resource_data(resource).armed = true;
        },
        .release = [] (wl_client*, wl_resource *resource, uint32_t has_position,
            wl_fixed_t x, wl_fixed_t y)
        {
            auto& state = resource_data(resource);
            auto *self = state.owner;
            if (self->active == &state)
            {
                auto position = has_position ?
                    wf::pointf_t{wl_fixed_to_double(x), wl_fixed_to_double(y)} : self->safe_position;
                wf::get_core().warp_cursor(position);
                self->release(true);
            }
        },
    };

  public:
    void init() override
    {
        auto& core = wf::get_core();
        global = wl_global_create(core.display, &pico_input_capture_v1_interface, 1, this, bind);
        core.connect(&motion);
        core.connect(&button);
        core.connect(&axis);
        core.connect(&absolute);
        core.connect(&key);
        core.output_layout->connect(&layout_changed);
    }

    void fini() override
    {
        release(false);
        while (!resources.empty())
        {
            wl_resource_destroy(resources.back());
        }
        if (global)
        {
            wl_global_destroy(global);
        }
    }
};
}

DECLARE_WAYFIRE_PLUGIN(pico_inputcapture_t);
