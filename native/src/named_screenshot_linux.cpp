// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#include "named_screenshot_linux.hpp"
#include "nilwebview/provider_v1.h"
#include "nilwebview/named_screenshot_v1.h"
#include "nilwebview/screenshot_v1.h"

#if defined(GDK_WINDOWING_X11) && defined(NILWV_HAVE_NAMED_SCREENSHOT)
#include <gdk/x11/gdkx.h>
#include <xcb/composite.h>
#include <xcb/render.h>
#include <xcb/res.h>
#include <xcb/shape.h>
#include <xcb/xcbext.h>
#include <poll.h>
#include <sys/socket.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>
#define NILWV_NAMED_X11_AVAILABLE
#endif

namespace nilwebview {
#ifdef NILWV_NAMED_X11_AVAILABLE
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr auto proof_timeout = 250ms;
constexpr auto capture_timeout = 1200ms;
constexpr auto approval_timeout = 90s;
constexpr auto result_timeout = 15s;
constexpr unsigned max_windows = 512;
constexpr unsigned max_ancestry = 16;
constexpr unsigned max_selections = 4;
std::atomic<unsigned> retained_selections{0};

template <class T> using Free = std::unique_ptr<T, decltype(&std::free)>;
using Connection = std::unique_ptr<xcb_connection_t, decltype(&xcb_disconnect)>;
using Text = std::unique_ptr<char, decltype(&g_free)>;

struct Refusal {
    std::int32_t code;
    const char *reason;
};

[[noreturn]] void unproven() {
    throw Refusal{NILWV_E_UNAVAILABLE, "A visible and unobscured named window could not be verified"};
}
[[noreturn]] void stale() {
    throw Refusal{NILWV_E_NOT_READY, "The approved named window changed or is no longer available"};
}

GdkSurface *mapped_surface(GtkWindow *owner) noexcept {
    if (!owner || !gtk_widget_get_mapped(GTK_WIDGET(owner))) return nullptr;
    auto *surface = gtk_native_get_surface(GTK_NATIVE(owner));
    if (!GDK_IS_X11_SURFACE(surface) || !GDK_IS_TOPLEVEL(surface) ||
        (gdk_toplevel_get_state(GDK_TOPLEVEL(surface)) & GDK_TOPLEVEL_STATE_MINIMIZED)) return nullptr;
    return surface;
}

bool registered_target(GdkSurface *owner, xcb_window_t target, const std::vector<GdkSurface *> &registered) {
    return std::any_of(registered.begin(), registered.end(), [=](GdkSurface *candidate) {
        return GDK_IS_X11_SURFACE(candidate) && gdk_surface_get_display(candidate) == gdk_surface_get_display(owner) &&
            gdk_surface_get_mapped(candidate) && gdk_x11_surface_get_xid(candidate) == target;
    });
}

bool local_display(std::string_view display) {
    if (display.size() < 2 || display.front() != ':') return false;
    display.remove_prefix(1);
    const auto dot = display.find('.');
    const auto number = [](std::string_view part) {
        return !part.empty() && part.size() <= 5 &&
            part.find_first_not_of("0123456789") == std::string_view::npos;
    };
    return number(display.substr(0, dot)) && (dot == display.npos || number(display.substr(dot + 1)));
}

std::string lower(std::string_view value) {
    if (value.empty()) return {};
    const Text folded(g_utf8_strdown(value.data(), value.size()), g_free);
    if (!folded) unproven();
    return folded.get();
}

std::string query_text(std::string_view value) {
    if (value.empty() || value.size() > NILWV_NAMED_SCREENSHOT_QUERY_MAX ||
        !g_utf8_validate(value.data(), value.size(), nullptr)) return {};
    auto first = value.data();
    auto last = first + value.size();
    while (first != last && g_unichar_isspace(g_utf8_get_char(first))) first = g_utf8_next_char(first);
    while (first != last) {
        const auto *character = g_utf8_find_prev_char(first, last);
        if (!character || !g_unichar_isspace(g_utf8_get_char(character))) break;
        last = character;
    }
    for (auto *cursor = first; cursor != last; cursor = g_utf8_next_char(cursor)) {
        const auto character = g_utf8_get_char(cursor);
        if (g_unichar_iscntrl(character) || g_unichar_type(character) == G_UNICODE_FORMAT) return {};
    }
    return lower(std::string_view(first, last - first));
}

std::string quoted_title(std::string_view title) {
    std::string json = "\"";
    const auto *end = title.data() + title.size();
    for (auto *cursor = title.data(); cursor != end;) {
        const auto *next = g_utf8_next_char(cursor);
        const auto value = g_utf8_get_char(cursor);
        if (value == '\"' || value == '\\') json += '\\';
        if (g_unichar_iscntrl(value) || g_unichar_type(value) == G_UNICODE_FORMAT || g_unichar_isspace(value))
            json += ' ';
        else json.append(cursor, next);
        cursor = next;
    }
    return json + "\"";
}

// A dedicated local X connection owns the lifecycle watch. A bounded grab
// covers the tree/property proof and the GetImage request in server order.
class Desktop {
public:
    explicit Desktop(GdkSurface *surface) {
        const char *display = gdk_display_get_name(gdk_surface_get_display(surface));
        if (!display || !local_display(display)) unproven();
        connection.reset(xcb_connect(display, &screen_index));
        if (!connection || xcb_connection_has_error(get())) unproven();
        fd = xcb_get_file_descriptor(get());
        sockaddr_storage peer{};
        socklen_t length = sizeof(peer);
        if (getpeername(fd, reinterpret_cast<sockaddr *>(&peer), &length) || peer.ss_family != AF_UNIX) unproven();
        setup = xcb_get_setup(get());
        auto screens = xcb_setup_roots_iterator(setup);
        for (auto index = 0; index < screen_index && screens.rem; ++index) xcb_screen_next(&screens);
        if (!screens.rem) unproven();
        screen = screens.data;
    }

    xcb_connection_t *get() const { return connection.get(); }

    class Grab {
    public:
        explicit Grab(Desktop &desktop) : desktop_(desktop) {
            desktop_.deadline = Clock::now() + proof_timeout;
            xcb_grab_server(desktop_.get());
        }
        ~Grab() { release(); }
        void release() noexcept {
            if (!active_) return;
            active_ = false;
            xcb_ungrab_server(desktop_.get());
            xcb_flush(desktop_.get());
        }
    private:
        Desktop &desktop_;
        bool active_ = true;
    };

    template <class Reply, class Cookie>
    Free<Reply> receive(Cookie cookie) {
        if (xcb_flush(get()) <= 0 && xcb_connection_has_error(get())) unproven();
        while (Clock::now() < deadline && !xcb_connection_has_error(get())) {
            void *reply = nullptr;
            xcb_generic_error_t *error = nullptr;
            if (xcb_poll_for_reply(get(), cookie.sequence, &reply, &error)) {
                const Free<xcb_generic_error_t> consumed(error, std::free);
                Free<Reply> result(static_cast<Reply *>(reply), std::free);
                if (error || !result) unproven();
                return result;
            }
            pollfd io{fd, POLLIN, 0};
            const auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (wait <= 0 || (poll(&io, 1, static_cast<int>(wait)) < 0 && errno != EINTR)) break;
        }
        unproven();
    }

    xcb_atom_t atom(const char *name) {
        return receive<xcb_intern_atom_reply_t>(
            xcb_intern_atom(get(), 0, std::char_traits<char>::length(name), name))->atom;
    }

    void initialize() {
        deadline = Clock::now() + proof_timeout;
        wm_check = atom("_NET_SUPPORTING_WM_CHECK");
        clients = atom("_NET_CLIENT_LIST");
        net_name = atom("_NET_WM_NAME");
        utf8 = atom("UTF8_STRING");
        current_desktop = atom("_NET_CURRENT_DESKTOP");
        wm_desktop = atom("_NET_WM_DESKTOP");
        wm_state = atom("_NET_WM_STATE");
        hidden = atom("_NET_WM_STATE_HIDDEN");
        const auto selection = "_NET_WM_CM_S" + std::to_string(screen_index);
        compositor = atom(selection.c_str());
        // The shape proof and independent client ownership checks are required.
        if (!receive<xcb_shape_query_version_reply_t>(xcb_shape_query_version(get())) ||
            !receive<xcb_res_query_version_reply_t>(xcb_res_query_version(get(), 1, 0))) unproven();
        const char composite_name[] = "Composite";
        const auto composite = receive<xcb_query_extension_reply_t>(
            xcb_query_extension(get(), sizeof(composite_name) - 1, composite_name));
        composite_present = composite->present;
        if (composite_present) {
            const auto version = receive<xcb_composite_query_version_reply_t>(xcb_composite_query_version(get(), 0, 2));
            if (version->major_version == 0 && version->minor_version < 2) unproven();
        }
    }

    struct Window {
        xcb_window_t id = XCB_NONE;
        std::string title;
    };

    void verify_environment(xcb_window_t owner) {
        const auto geometry = receive<xcb_get_geometry_reply_t>(xcb_get_geometry(get(), owner));
        if (geometry->root != screen->root || attrs(owner)->map_state != XCB_MAP_STATE_VIEWABLE) unproven();
        const auto manager = values(property(screen->root, wm_check, XCB_ATOM_WINDOW, 1), XCB_ATOM_WINDOW, 1);
        if (manager.size() != 1 || manager.front() == XCB_NONE) unproven();
        const auto confirms = values(property(manager.front(), wm_check, XCB_ATOM_WINDOW, 1), XCB_ATOM_WINDOW, 1);
        if (confirms != manager) unproven();
        window_manager = manager.front();
        const auto compositing = receive<xcb_get_selection_owner_reply_t>(xcb_get_selection_owner(get(), compositor));
        if (compositing->owner != XCB_NONE) unproven();
    }

    Window match(const std::string &query) {
        const auto all = values(property(screen->root, clients, XCB_ATOM_WINDOW, max_windows), XCB_ATOM_WINDOW, max_windows);
        const auto current = values(property(screen->root, current_desktop, XCB_ATOM_CARDINAL, 1), XCB_ATOM_CARDINAL, 1);
        if (current.size() != 1) unproven();
        Window result;
        std::vector<xcb_window_t> checked;
        for (auto id : all) {
            if (id == screen->root || id == XCB_NONE || std::find(checked.begin(), checked.end(), id) != checked.end())
                unproven();
            checked.push_back(id);
            const auto attributes = attrs(id);
            if (attributes->map_state != XCB_MAP_STATE_VIEWABLE || attributes->_class != XCB_WINDOW_CLASS_INPUT_OUTPUT)
                continue;
            const auto workspace = values(property(id, wm_desktop, XCB_ATOM_CARDINAL, 1), XCB_ATOM_CARDINAL, 1);
            if (!workspace.empty() && workspace.front() != current.front() && workspace.front() != UINT32_MAX) continue;
            const auto states = values(property(id, wm_state, XCB_ATOM_ATOM, 64), XCB_ATOM_ATOM, 64);
            if (std::find(states.begin(), states.end(), hidden) != states.end()) continue;
            auto title = window_title(id);
            if (lower(title).find(query) == std::string::npos) continue;
            if (result.id != XCB_NONE)
                throw Refusal{NILWV_E_ARGUMENT, "More than one visible window matches. Use a more specific title and try again."};
            result = {id, std::move(title)};
        }
        if (result.id == XCB_NONE)
            throw Refusal{NILWV_E_ARGUMENT, "No visible window matches. Check its title and try again."};
        return result;
    }

    struct Rect {
        int x, y, width, height;
        int right() const { return x + width; }
        int bottom() const { return y + height; }
        bool contains(const Rect &other) const {
            return x <= other.x && y <= other.y && right() >= other.right() && bottom() >= other.bottom();
        }
        bool overlaps(const Rect &other) const {
            return x < other.right() && right() > other.x && y < other.bottom() && bottom() > other.y;
        }
    };
    struct Drawable {
        Rect bounds;
        int r_shift, g_shift, b_shift, alpha_shift;
        xcb_visualid_t visual;
        std::uint8_t depth;
        std::vector<xcb_window_t> ancestry;
    };

    Drawable verify_window(xcb_window_t target, bool registered) {
        const auto target_bounds = bounds(target);
        const auto visual_id = attrs(target)->visual;
        const auto [visual, depth] = true_color(visual_id, registered);
        const auto clients = client_resources();
        const auto target_client = resource_owner(target, clients);
        if (!target_client) unproven();
        const auto manager = depth == 32 ? resource_owner(window_manager, clients) : std::nullopt;
        const auto root_bounds = bounds(screen->root);
        if (root_bounds.width > INT16_MAX || root_bounds.height > INT16_MAX || !root_bounds.contains(target_bounds))
            unproven();
        if (target_bounds.width > static_cast<int>(NILWV_SCREENSHOT_MAX_AXIS) ||
            target_bounds.height > static_cast<int>(NILWV_SCREENSHOT_MAX_AXIS) ||
            std::uint64_t(target_bounds.width) * target_bounds.height > NILWV_SCREENSHOT_MAX_PIXELS) unproven();
        verify_shape(screen->root, target_bounds, root_bounds);
        std::vector<xcb_window_t> ancestry;
        unsigned inspected = 0;
        for (auto window = target; window != screen->root;) {
            if (ancestry.size() == max_ancestry || window == XCB_NONE) unproven();
            ancestry.push_back(window);
            const auto tree = receive<xcb_query_tree_reply_t>(xcb_query_tree(get(), window));
            const auto parent = tree->parent;
            if (tree->root != screen->root || parent == XCB_NONE) unproven();
            const auto parent_bounds = bounds(parent);
            if (!parent_bounds.contains(target_bounds)) unproven();
            const auto relative = relative_bounds(window, parent_bounds, false);
            const auto translated = bounds(window);
            if (relative.x != translated.x || relative.y != translated.y) unproven();
            verify_shape(window, target_bounds, translated);
            // Xorg can redirect the immediate 32-bit decoration frame onto a
            // 24-bit root. Admit that frame only if it belongs to the current
            // EWMH window manager. The capture still reads the client drawable.
            const bool managed_frame = manager && ancestry.size() == 2 &&
                has_resource(window, *manager) && geometry(window)->depth == depth;
            if ((window != target || depth != 32) && !managed_frame) verify_not_redirected(window);
            const auto stack = receive<xcb_query_tree_reply_t>(xcb_query_tree(get(), parent));
            if (stack->children_len > max_windows) unproven();
            const auto *bottom = xcb_query_tree_children(stack.get());
            const auto *top = bottom + stack->children_len;
            const auto *position = std::find(bottom, top, window);
            if (position == top) unproven();
            for (auto sibling = position + 1; sibling != top; ++sibling) {
                if (++inspected > max_windows) unproven();
                const auto attributes = attrs(*sibling);
                if (attributes->_class == XCB_WINDOW_CLASS_INPUT_OUTPUT &&
                    attributes->map_state == XCB_MAP_STATE_VIEWABLE && target_bounds.overlaps(relative_bounds(*sibling, parent_bounds, true)))
                    unproven();
            }
            window = parent;
        }
        verify_children(target, visual_id, *target_client);
        const auto alpha = depth == 32 ? alpha_channel(visual) : -1;
        return {target_bounds, channel_shift(visual.red_mask), channel_shift(visual.green_mask),
                channel_shift(visual.blue_mask), alpha, visual_id, depth, std::move(ancestry)};
    }

    void watch(const Drawable &drawable) {
        std::vector<xcb_void_cookie_t> changes;
        for (auto window : drawable.ancestry) {
            std::uint32_t mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
            if (window == drawable.ancestry.front()) mask |= XCB_EVENT_MASK_PROPERTY_CHANGE;
            changes.push_back(xcb_change_window_attributes_checked(get(), window, XCB_CW_EVENT_MASK, &mask));
        }
        synchronize();
        for (auto change : changes) {
            const Free<xcb_generic_error_t> error(xcb_request_check(get(), change), std::free);
            if (error) unproven();
        }
    }

    void verify_lifetime() {
        // A reply after the grab has collected every queued lifecycle event,
        // including events produced before an XID was destroyed and reused.
        synchronize();
        unsigned checked = 0;
        while (auto *event = xcb_poll_for_queued_event(get())) {
            const Free<xcb_generic_event_t> consumed(event, std::free);
            if (++checked > 1024 || Clock::now() >= deadline) stale();
            switch (event->response_type & 0x7f) {
                case XCB_DESTROY_NOTIFY: case XCB_UNMAP_NOTIFY: case XCB_REPARENT_NOTIFY: stale();
                case XCB_PROPERTY_NOTIFY: {
                    const auto atom = reinterpret_cast<xcb_property_notify_event_t *>(event)->atom;
                    if (atom == net_name || atom == XCB_ATOM_WM_NAME) stale();
                    break;
                }
                default: break;
            }
        }
    }

    std::vector<std::uint32_t> pixels(Grab &grab, xcb_window_t target, const Drawable &drawable) {
        unsigned bytes_per_pixel = 0, pad = 0;
        for (auto formats = xcb_setup_pixmap_formats_iterator(setup); formats.rem; xcb_format_next(&formats)) {
            if (formats.data->depth != drawable.depth) continue;
            bytes_per_pixel = formats.data->bits_per_pixel / 8;
            pad = formats.data->scanline_pad / 8;
            break;
        }
        if ((bytes_per_pixel != 3 && bytes_per_pixel != 4) || (drawable.depth == 32 && bytes_per_pixel != 4) ||
            (pad != 1 && pad != 2 && pad != 4)) unproven();
        const auto width = static_cast<unsigned>(drawable.bounds.width);
        const auto height = static_cast<unsigned>(drawable.bounds.height);
        // The server can back an owned 32-bit GTK surface with a pixmap
        // even on a non-composited desktop. Reference that exact storage
        // without redirecting any window or reading the root drawable.
        const auto backing = drawable.depth == 32 ? reference_backing_pixmap(target) : XCB_NONE;
        unsigned border = 0;
        if (backing != XCB_NONE) {
            border = geometry(target)->border_width;
            const auto storage = geometry(backing);
            if (border > INT16_MAX || storage->depth != drawable.depth || storage->width != width + 2 * border ||
                storage->height != height + 2 * border) unproven();
        }
        const auto cookie = xcb_get_image(get(), XCB_IMAGE_FORMAT_Z_PIXMAP, backing != XCB_NONE ? backing : target,
                                          border, border, width, height, UINT32_MAX);
        if (backing != XCB_NONE) xcb_free_pixmap(get(), backing);
        grab.release();
        deadline = Clock::now() + capture_timeout;
        const auto image = receive<xcb_get_image_reply_t>(cookie);
        const auto stride = ((width * bytes_per_pixel + pad - 1) / pad) * pad;
        if (image->depth != drawable.depth || image->visual != (backing == XCB_NONE ? drawable.visual : XCB_NONE) || xcb_get_image_data_length(image.get()) < 0 ||
            static_cast<unsigned>(xcb_get_image_data_length(image.get())) != ((height * stride + 3) & ~3u)) unproven();
        const auto *data = xcb_get_image_data(image.get());
        const bool little = setup->image_byte_order == XCB_IMAGE_ORDER_LSB_FIRST;
        std::vector<std::uint32_t> result(width * height);
        for (unsigned y = 0; y < height; ++y) {
            const auto *row = data + y * stride;
            for (unsigned x = 0; x < width; ++x) {
                const auto *pixel = row + x * bytes_per_pixel;
                std::uint32_t value = 0;
                for (unsigned byte = 0; byte < bytes_per_pixel; ++byte) {
                    const auto shift = little ? byte * 8 : (bytes_per_pixel - 1 - byte) * 8;
                    value |= std::uint32_t(pixel[byte]) << shift;
                }
                // Do not publish RGB data from transparent regions in a
                // 32-bit native surface. Ordinary opaque GTK surfaces pass.
                if (drawable.alpha_shift >= 0 && ((value >> drawable.alpha_shift) & 255) != 255) unproven();
                const auto red = (value >> drawable.r_shift) & 255;
                const auto green = (value >> drawable.g_shift) & 255;
                const auto blue = (value >> drawable.b_shift) & 255;
                result[y * width + x] = (red << 16) | (green << 8) | blue;
            }
        }
        return result;
    }

private:
    using Property = Free<xcb_get_property_reply_t>;

    Free<xcb_get_window_attributes_reply_t> attrs(xcb_window_t window) {
        return receive<xcb_get_window_attributes_reply_t>(xcb_get_window_attributes(get(), window));
    }
    void synchronize() {
        receive<xcb_get_input_focus_reply_t>(xcb_get_input_focus(get()));
    }
    Property property(xcb_window_t window, xcb_atom_t name, xcb_atom_t type, unsigned words) {
        auto result = receive<xcb_get_property_reply_t>(xcb_get_property(get(), 0, window, name, type, 0, words));
        if (result->bytes_after || (result->type != XCB_NONE && result->type != type)) unproven();
        return result;
    }
    static std::vector<std::uint32_t> values(Property reply, xcb_atom_t type, unsigned max) {
        if (reply->type == XCB_NONE) return {};
        if (reply->type != type || reply->format != 32 || reply->value_len > max) unproven();
        const auto *values = static_cast<const std::uint32_t *>(xcb_get_property_value(reply.get()));
        return {values, values + reply->value_len};
    }
    std::string window_title(xcb_window_t window) {
        auto reply = property(window, net_name, utf8, NILWV_NAMED_SCREENSHOT_TITLE_MAX / 4);
        if (reply->type == XCB_NONE || reply->value_len == 0)
            reply = property(window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, NILWV_NAMED_SCREENSHOT_TITLE_MAX / 4);
        if (reply->type == XCB_NONE || reply->value_len == 0) return {};
        if (reply->format != 8 || reply->value_len > NILWV_NAMED_SCREENSHOT_TITLE_MAX) unproven();
        const auto *bytes = static_cast<const char *>(xcb_get_property_value(reply.get()));
        if (std::char_traits<char>::find(bytes, reply->value_len, '\0')) unproven();
        if (reply->type == utf8) {
            if (!g_utf8_validate(bytes, reply->value_len, nullptr)) unproven();
            return {bytes, reply->value_len};
        }
        gsize written = 0;
        const Text converted(g_convert(bytes, reply->value_len, "UTF-8", "ISO-8859-1", nullptr, &written, nullptr), g_free);
        if (!converted || written > NILWV_NAMED_SCREENSHOT_TITLE_MAX) unproven();
        return {converted.get(), written};
    }
    Free<xcb_get_geometry_reply_t> geometry(xcb_window_t window) {
        auto result = receive<xcb_get_geometry_reply_t>(xcb_get_geometry(get(), window));
        if (result->root != screen->root || !result->width || !result->height) unproven();
        return result;
    }
    Rect relative_bounds(xcb_window_t window, const Rect &parent, bool border) {
        const auto size = geometry(window);
        const auto x = parent.x + size->x;
        const auto y = parent.y + size->y;
        const auto edge = size->border_width;
        if (border) return {x, y, size->width + 2 * edge, size->height + 2 * edge};
        return {x + edge, y + edge, size->width, size->height};
    }
    Rect bounds(xcb_window_t window) {
        const auto size = geometry(window);
        const auto origin = receive<xcb_translate_coordinates_reply_t>(
            xcb_translate_coordinates(get(), window, screen->root, 0, 0));
        if (!origin->same_screen) unproven();
        return {origin->dst_x, origin->dst_y, size->width, size->height};
    }
    void verify_shape(xcb_window_t window, const Rect &target, const Rect &window_bounds) {
        const auto extents = receive<xcb_shape_query_extents_reply_t>(xcb_shape_query_extents(get(), window));
        const cairo_rectangle_int_t requested{
            target.x - window_bounds.x, target.y - window_bounds.y, target.width, target.height
        };
        if (extents->bounding_shaped) verify_region(window, XCB_SHAPE_SK_BOUNDING, requested);
        if (extents->clip_shaped) verify_region(window, XCB_SHAPE_SK_CLIP, requested);
    }
    void verify_region(xcb_window_t window, xcb_shape_kind_t kind, const cairo_rectangle_int_t &requested) {
        const auto shape = receive<xcb_shape_get_rectangles_reply_t>(xcb_shape_get_rectangles(get(), window, kind));
        if (shape->rectangles_len > max_windows || shape->length != shape->rectangles_len * 2) unproven();
        std::vector<cairo_rectangle_int_t> rectangles;
        for (auto rect = xcb_shape_get_rectangles_rectangles_iterator(shape.get()); rect.rem; xcb_rectangle_next(&rect)) {
            rectangles.push_back({rect.data->x, rect.data->y, rect.data->width, rect.data->height});
        }
        const std::unique_ptr<cairo_region_t, decltype(&cairo_region_destroy)> region(
            cairo_region_create_rectangles(rectangles.data(), rectangles.size()), cairo_region_destroy);
        if (cairo_region_status(region.get()) != CAIRO_STATUS_SUCCESS ||
            cairo_region_contains_rectangle(region.get(), &requested) != CAIRO_REGION_OVERLAP_IN) unproven();
    }
    xcb_pixmap_t reference_backing_pixmap(xcb_window_t window) {
        if (!composite_present) return XCB_NONE;
        // NameWindowPixmap references existing storage. BadMatch means the
        // mapped window has no redirected backing pixmap.
        const auto pixmap = xcb_generate_id(get());
        const auto name = xcb_composite_name_window_pixmap_checked(get(), window, pixmap);
        synchronize();
        const Free<xcb_generic_error_t> error(xcb_request_check(get(), name), std::free);
        if (!error) return pixmap;
        if (error->error_code != XCB_MATCH) unproven();
        return XCB_NONE;
    }
    void verify_not_redirected(xcb_window_t window) {
        const auto pixmap = reference_backing_pixmap(window);
        if (pixmap == XCB_NONE) return;
        xcb_free_pixmap(get(), pixmap);
        unproven();
    }
    std::pair<xcb_visualtype_t, std::uint8_t> true_color(xcb_visualid_t id, bool registered) {
        for (auto depths = xcb_screen_allowed_depths_iterator(screen); depths.rem; xcb_depth_next(&depths)) {
            const auto depth = depths.data->depth;
            if (depth != 24 && !(registered && depth == 32)) continue;
            for (auto visual = xcb_depth_visuals_iterator(depths.data); visual.rem; xcb_visualtype_next(&visual)) {
                const auto &v = *visual.data;
                if (v.visual_id == id && v._class == XCB_VISUAL_CLASS_TRUE_COLOR &&
                    (depth == 32 || (v.red_mask | v.green_mask | v.blue_mask) == 0xffffff)) return {v, depth};
            }
        }
        unproven();
    }
    int alpha_channel(const xcb_visualtype_t &visual) {
        const auto formats = receive<xcb_render_query_pict_formats_reply_t>(xcb_render_query_pict_formats(get()));
        auto screens = xcb_render_query_pict_formats_screens_iterator(formats.get());
        for (auto index = 0; index < screen_index && screens.rem; ++index) xcb_render_pictscreen_next(&screens);
        if (!screens.rem) unproven();
        xcb_render_pictformat_t type = 0;
        for (auto depths = xcb_render_pictscreen_depths_iterator(screens.data); depths.rem; xcb_render_pictdepth_next(&depths)) {
            if (depths.data->depth != 32) continue;
            for (auto visuals = xcb_render_pictdepth_visuals_iterator(depths.data); visuals.rem; xcb_render_pictvisual_next(&visuals)) {
                if (visuals.data->visual == visual.visual_id) type = visuals.data->format;
            }
        }
        for (auto format = xcb_render_query_pict_formats_formats_iterator(formats.get()); format.rem;
             xcb_render_pictforminfo_next(&format)) {
            const auto &info = *format.data;
            if (info.id != type || info.type != XCB_RENDER_PICT_TYPE_DIRECT || info.depth != 32) continue;
            const auto &channel = info.direct;
            if (channel.red_mask != 255 || channel.green_mask != 255 || channel.blue_mask != 255 ||
                channel.alpha_mask != 255 || channel.alpha_shift > 24 ||
                channel.red_shift != channel_shift(visual.red_mask) ||
                channel.green_shift != channel_shift(visual.green_mask) ||
                channel.blue_shift != channel_shift(visual.blue_mask)) unproven();
            const auto packed = visual.red_mask | visual.green_mask | visual.blue_mask | (255u << channel.alpha_shift);
            if (packed == UINT32_MAX) return channel.alpha_shift;
        }
        unproven();
    }
    static int channel_shift(std::uint32_t mask) {
        for (int shift = 0; shift <= 24; ++shift) {
            if (mask == (255u << shift)) return shift;
        }
        unproven();
    }
    std::vector<xcb_res_client_t> client_resources() {
        const auto resources = receive<xcb_res_query_clients_reply_t>(xcb_res_query_clients(get()));
        if (resources->num_clients > max_windows || resources->length != resources->num_clients * 2) unproven();
        const auto *clients = xcb_res_query_clients_clients(resources.get());
        return {clients, clients + resources->num_clients};
    }
    static bool has_resource(xcb_window_t window, const xcb_res_client_t &client) {
        return (window & ~client.resource_mask) == client.resource_base;
    }
    static std::optional<xcb_res_client_t> resource_owner(xcb_window_t window, const std::vector<xcb_res_client_t> &clients) {
        std::optional<xcb_res_client_t> owner;
        for (const auto &client : clients) {
            if (!has_resource(window, client)) continue;
            if (owner) unproven();
            owner = client;
        }
        return owner;
    }
    void verify_children(xcb_window_t target, xcb_visualid_t visual, const xcb_res_client_t &owner) {
        std::vector<xcb_window_t> pending{target};
        unsigned checked = 0;
        while (!pending.empty()) {
            const auto window = pending.back();
            pending.pop_back();
            const auto tree = receive<xcb_query_tree_reply_t>(xcb_query_tree(get(), window));
            checked += tree->children_len;
            if (checked > max_windows) unproven();
            const auto *children = xcb_query_tree_children(tree.get());
            for (unsigned i = 0; i < tree->children_len; ++i) {
                const auto child = children[i];
                const auto attributes = attrs(child);
                if (attributes->map_state != XCB_MAP_STATE_VIEWABLE ||
                    attributes->_class != XCB_WINDOW_CLASS_INPUT_OUTPUT) continue;
                if (!has_resource(child, owner) || attributes->visual != visual) unproven();
                verify_not_redirected(child);
                pending.push_back(child);
            }
        }
    }

    Connection connection{nullptr, xcb_disconnect};
    int fd = -1;
    int screen_index = 0;
    const xcb_setup_t *setup = nullptr;
    xcb_screen_t *screen = nullptr;
    Clock::time_point deadline;
    xcb_atom_t wm_check = XCB_NONE, clients = XCB_NONE, net_name = XCB_NONE, utf8 = XCB_NONE;
    xcb_atom_t current_desktop = XCB_NONE, wm_desktop = XCB_NONE, wm_state = XCB_NONE, hidden = XCB_NONE;
    xcb_atom_t compositor = XCB_NONE;
    xcb_window_t window_manager = XCB_NONE;
    bool composite_present = false;
};

std::vector<unsigned char> encode(std::vector<std::uint32_t> pixels, int width, int height) {
    using Surface = std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)>;
    const Surface surface(cairo_image_surface_create_for_data(reinterpret_cast<unsigned char *>(pixels.data()),
                          CAIRO_FORMAT_RGB24, width, height, width * 4), cairo_surface_destroy);
    std::vector<unsigned char> png;
    const auto append = [](void *destination, const unsigned char *data, unsigned length) noexcept {
        auto &bytes = *static_cast<std::vector<unsigned char> *>(destination);
        if (length > NILWV_SCREENSHOT_MAX_PNG - bytes.size()) return CAIRO_STATUS_WRITE_ERROR;
        try { bytes.insert(bytes.end(), data, data + length); }
        catch (...) { return CAIRO_STATUS_NO_MEMORY; }
        return CAIRO_STATUS_SUCCESS;
    };
    if (cairo_surface_write_to_png_stream(surface.get(), append, &png) != CAIRO_STATUS_SUCCESS || png.empty())
        throw Refusal{NILWV_E_NATIVE, "The selected window could not be encoded"};
    return png;
}

} // namespace

struct NamedScreenshot::Selection {
    explicit Selection(GdkSurface *surface, std::string value)
        : desktop(std::make_unique<Desktop>(surface)), query(std::move(value)) {
        if (retained_selections.fetch_add(1) >= max_selections) {
            retained_selections.fetch_sub(1);
            throw Refusal{NILWV_E_NOT_READY, "Too many named screenshot selections are active"};
        }
    }
    ~Selection() { retained_selections.fetch_sub(1); }

    std::unique_ptr<Desktop> desktop;
    std::string query;
    Desktop::Window target;
    std::string ticket;
    std::vector<unsigned char> png;
    int width = 0, height = 0;
    Clock::time_point expiry;
};
#else
struct NamedScreenshot::Selection {};
#endif

NamedScreenshot::NamedScreenshot() = default;
NamedScreenshot::~NamedScreenshot() = default;

void NamedScreenshot::invalidate() noexcept {
    selected_.reset();
    surface_ = nullptr;
}

void NamedScreenshot::check(GtkWindow *owner) noexcept {
#ifdef NILWV_NAMED_X11_AVAILABLE
    if (selected_ && (surface_ != mapped_surface(owner) || Clock::now() >= selected_->expiry)) invalidate();
#else
    (void)owner;
#endif
}

NamedScreenshotReply NamedScreenshot::command(GtkWindow *owner, std::int64_t operation, std::string_view argument,
                                               const std::vector<GdkSurface *> &owned) {
#ifdef NILWV_NAMED_X11_AVAILABLE
    check(owner);
    auto *surface = mapped_surface(owner);
    if (operation == NILWV_NAMED_SCREENSHOT_PROBE) {
        if (!argument.empty()) return {NILWV_E_ARGUMENT, "Invalid named screenshot probe"};
        if (!surface) return {0, "unavailable"};
        try {
            Desktop desktop(surface);
            desktop.initialize();
            desktop.verify_environment(static_cast<xcb_window_t>(gdk_x11_surface_get_xid(surface)));
            return {0, "available"};
        } catch (const Refusal &) {
            return {0, "unavailable"};
        }
    }
    if (!surface) return {NILWV_E_UNAVAILABLE, "Named-window capture requires a mapped local X11 owner"};
    const auto owner_xid = static_cast<xcb_window_t>(gdk_x11_surface_get_xid(surface));
    try {
        if (operation == NILWV_NAMED_SCREENSHOT_PREPARE) {
            if (selected_) return {NILWV_E_NOT_READY, "Release the previous named screenshot first"};
            auto query = query_text(argument);
            if (query.empty()) return {NILWV_E_ARGUMENT, "Enter a window title to match"};
            auto selection = std::make_unique<Selection>(surface, std::move(query));
            auto &desktop = *selection->desktop;
            desktop.initialize();
            {
                Desktop::Grab grab(desktop);
                desktop.verify_environment(owner_xid);
                selection->target = desktop.match(selection->query);
                const auto registered = registered_target(surface, selection->target.id, owned);
                desktop.watch(desktop.verify_window(selection->target.id, registered));
            }
            selection->expiry = Clock::now() + approval_timeout;
            const Text receipt(g_uuid_string_random(), g_free);
            if (!receipt) unproven();
            selection->ticket = "x11-" + std::string(receipt.get());
            auto reply = "{\"ticket\":\"" + selection->ticket + "\",\"title\":" + quoted_title(selection->target.title) + "}";
            selected_ = std::move(selection);
            surface_ = surface;
            return {0, std::move(reply)};
        }

        const auto delimiter = argument.find(':');
        if (!selected_ || argument.substr(0, delimiter) != selected_->ticket) stale();
        if (operation != NILWV_NAMED_SCREENSHOT_READ && delimiter != argument.npos)
            return {NILWV_E_ARGUMENT, "Invalid named screenshot ticket"};
        auto &selection = *selected_;
        switch (operation) {
        case NILWV_NAMED_SCREENSHOT_CHECK_OWNED:
            if (!selection.desktop) stale();
            return {0, registered_target(surface, selection.target.id, owned) ? "owned" : "external"};
        case NILWV_NAMED_SCREENSHOT_BEGIN:
        case NILWV_NAMED_SCREENSHOT_BEGIN_OWNED: {
            if (!selection.desktop) stale();
            auto desktop = std::move(selection.desktop);
            Desktop::Grab grab(*desktop);
            desktop->verify_lifetime();
            desktop->verify_environment(owner_xid);
            const auto target = desktop->match(selection.query);
            if (target.id != selection.target.id || target.title != selection.target.title) stale();
            const auto registered = registered_target(surface, target.id, owned);
            if (operation == NILWV_NAMED_SCREENSHOT_BEGIN_OWNED && !registered)
                throw Refusal{NILWV_E_NOT_READY, "The selected native window is not owned by this application context"};
            const auto drawable = desktop->verify_window(target.id, registered);
            auto pixels = desktop->pixels(grab, target.id, drawable);
            selection.width = drawable.bounds.width;
            selection.height = drawable.bounds.height;
            selection.png = encode(std::move(pixels), selection.width, selection.height);
            selection.expiry = Clock::now() + result_timeout;
            return {0, selection.ticket};
        }
        case NILWV_NAMED_SCREENSHOT_POLL:
            if (selection.png.empty()) return {NILWV_E_NOT_READY, "The named screenshot has no approved image"};
            return {0, "{\"status\":\"ready\",\"width\":" + std::to_string(selection.width) + ",\"height\":" +
                       std::to_string(selection.height) + ",\"bytes\":" + std::to_string(selection.png.size()) + "}"};
        case NILWV_NAMED_SCREENSHOT_READ: {
            if (delimiter == argument.npos || selection.png.empty()) return {NILWV_E_ARGUMENT, "Invalid named screenshot offset"};
            const auto input = argument.substr(delimiter + 1);
            std::size_t offset = 0;
            const auto parsed = std::from_chars(input.data(), input.data() + input.size(), offset);
            if (parsed.ec != std::errc{} || parsed.ptr != input.data() + input.size() || offset >= selection.png.size())
                return {NILWV_E_ARGUMENT, "Invalid named screenshot offset"};
            const auto size = std::min<std::size_t>(NILWV_SCREENSHOT_CHUNK, selection.png.size() - offset);
            const Text data(g_base64_encode(selection.png.data() + offset, size), g_free);
            return {0, data.get()};
        }
        case NILWV_NAMED_SCREENSHOT_CANCEL:
            invalidate();
            return {0, ""};
        default:
            return {NILWV_E_ARGUMENT, "Invalid named screenshot operation"};
        }
    } catch (const Refusal &failure) {
        if ((operation == NILWV_NAMED_SCREENSHOT_BEGIN || operation == NILWV_NAMED_SCREENSHOT_BEGIN_OWNED) &&
            selected_ && !selected_->desktop && selected_->png.empty()) invalidate();
        return {failure.code, failure.reason};
    }
#else
    (void)owner;
    (void)owned;
    if (operation == NILWV_NAMED_SCREENSHOT_PROBE && argument.empty()) return {0, "unavailable"};
    return {NILWV_E_UNAVAILABLE, "Named-window capture is unavailable on this desktop"};
#endif
}

} // namespace nilwebview
