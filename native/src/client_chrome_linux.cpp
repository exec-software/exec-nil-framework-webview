// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#include "client_chrome_linux.hpp"
#if defined(GDK_WINDOWING_WAYLAND)
#include <gdk/wayland/gdkwayland.h>
#endif
#if defined(GDK_WINDOWING_X11) && defined(NILWV_HAVE_X11)
#include <gdk/x11/gdkx.h>
#endif
#include <cmath>
#include <algorithm>
#include <utility>

namespace nilwebview {
namespace {
constexpr char script_world[] = "nilwebview-client-chrome";
constexpr char channel[] = "nilwebviewChrome";
constexpr char script[] = R"JS(
(() => {
  const selector = '[data-nil-webview-region="drag"],[data-nil-webview-region="no-drag"]';
  const send = window.webkit.messageHandlers.nilwebviewChrome;
  const targets = new Set();
  let scheduled = false;
  let previous = '';
  const resize = new ResizeObserver(() => schedule());
  function schedule() {
    if (scheduled) return;
    scheduled = true;
    requestAnimationFrame(() => {
      scheduled = false;
      const layout = [innerWidth, innerHeight];
      const current = new Set();
      for (const element of document.querySelectorAll(selector)) {
        if (current.size === 64) break;
        current.add(element);
      }
      for (const element of targets) {
        if (!current.has(element)) { resize.unobserve(element); targets.delete(element); }
      }
      for (const element of current) {
        if (!targets.has(element)) { targets.add(element); resize.observe(element); }
        const rect = element.getBoundingClientRect();
        if (!rect.width || !rect.height || getComputedStyle(element).visibility !== 'visible') continue;
        const left = Math.max(0, rect.left), right = Math.min(innerWidth, rect.right);
        const top = Math.max(0, rect.top), bottom = Math.min(innerHeight, rect.bottom);
        if (left >= right || top >= bottom) continue;
        layout.push(element.getAttribute('data-nil-webview-region') === 'drag' ? 1 : 0, left, top, right, bottom);
      }
      const snapshot = layout.join();
      if (snapshot !== previous) { previous = snapshot; send.postMessage(layout); }
    });
  }
  const containsRegion = node => node instanceof Element && (node.matches(selector) || node.querySelector(selector));
  new MutationObserver(records => {
    for (const record of records) {
      if (record.type === 'attributes' || Array.from(record.addedNodes).some(containsRegion)
          || Array.from(record.removedNodes).some(containsRegion)) { schedule(); break; }
    }
  }).observe(document, {subtree: true, childList: true, attributes: true, attributeFilter: ['data-nil-webview-region']});
  addEventListener('resize', schedule);
  addEventListener('scroll', event => {
    if (event.target === document) { schedule(); return; }
    if (!(event.target instanceof Element)) return;
    for (const element of targets) {
      if (event.target.contains(element)) { schedule(); break; }
    }
  }, true);
  schedule();
})();
)JS";

std::optional<double> array_number(JSCValue *array, unsigned index) noexcept {
    auto *property = jsc_value_object_get_property_at_index(array, index);
    if (!property) return std::nullopt;
    const auto value = jsc_value_is_number(property) ? jsc_value_to_double(property) : NAN;
    g_object_unref(property);
    return std::isfinite(value) ? std::optional<double>(value) : std::nullopt;
}

std::optional<GdkSurfaceEdge> resize_edge(int width, int height, double x, double y) noexcept {
    constexpr double inset = 6;
    if (x < inset) {
        if (y < inset) return GDK_SURFACE_EDGE_NORTH_WEST;
        if (y >= height - inset) return GDK_SURFACE_EDGE_SOUTH_WEST;
        return GDK_SURFACE_EDGE_WEST;
    }
    if (x >= width - inset) {
        if (y < inset) return GDK_SURFACE_EDGE_NORTH_EAST;
        if (y >= height - inset) return GDK_SURFACE_EDGE_SOUTH_EAST;
        return GDK_SURFACE_EDGE_EAST;
    }
    if (y < inset) return GDK_SURFACE_EDGE_NORTH;
    if (y >= height - inset) return GDK_SURFACE_EDGE_SOUTH;
    return std::nullopt;
}
} // namespace

bool client_chrome_supported(GtkWindow *window) noexcept {
    auto *display = gtk_widget_get_display(GTK_WIDGET(window));
#if defined(GDK_WINDOWING_WAYLAND)
    if (GDK_IS_WAYLAND_DISPLAY(display)) return true;
#endif
#if defined(GDK_WINDOWING_X11) && defined(NILWV_HAVE_X11)
    return GDK_IS_X11_DISPLAY(display) && gdk_x11_screen_supports_net_wm_hint(
        gdk_x11_display_get_screen(display), "_NET_WM_MOVERESIZE");
#else
    (void)display;
    return false;
#endif
}

ClientChrome::ClientChrome(GtkWindow *window, WebKitWebView *view, WebKitUserContentManager *manager, std::string uri)
    : window_(window), view_(view), manager_(manager), uri_(std::move(uri)) {}

ClientChrome::~ClientChrome() {
    if (controller_) gtk_widget_remove_controller(GTK_WIDGET(window_), controller_);
    if (registered_) webkit_user_content_manager_unregister_script_message_handler(manager_, channel, script_world);
    if (message_handler_) g_signal_handler_disconnect(manager_, message_handler_);
}

bool ClientChrome::install() {
    message_handler_ = g_signal_connect(manager_, "script-message-received::nilwebviewChrome",
        G_CALLBACK(+[](WebKitUserContentManager *, JSCValue *value, gpointer data) {
            static_cast<ClientChrome *>(data)->update_regions(value);
        }), this);
    registered_ = webkit_user_content_manager_register_script_message_handler(manager_, channel, script_world);
    if (!registered_) return false;
    auto *injection = webkit_user_script_new_for_world(script, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, script_world, nullptr, nullptr);
    if (!injection) return false;
    webkit_user_content_manager_add_script(manager_, injection);
    webkit_user_script_unref(injection);
    g_object_get(gtk_widget_get_settings(GTK_WIDGET(window_)), "gtk-double-click-time", &double_time_,
        "gtk-double-click-distance", &double_distance_, nullptr);
    controller_ = gtk_event_controller_legacy_new();
    gtk_event_controller_set_propagation_phase(controller_, GTK_PHASE_CAPTURE);
    g_signal_connect(controller_, "event",
        G_CALLBACK(+[](GtkEventControllerLegacy *, GdkEvent *event, gpointer data) {
            return static_cast<ClientChrome *>(data)->handle_input(event);
        }), this);
    gtk_widget_add_controller(GTK_WIDGET(window_), controller_);
    return true;
}

bool ClientChrome::trusted_document() const noexcept {
    const auto *current = webkit_web_view_get_uri(view_);
    return current && uri_ == current;
}

void ClientChrome::document_changed() noexcept {
    region_count_ = 0;
    press_.reset();
    last_click_.reset();
    set_resize_cursor(std::nullopt);
    gtk_window_set_decorated(window_, TRUE);
}

void ClientChrome::document_uri_changed() noexcept {
    if (!trusted_document()) document_changed();
}

void ClientChrome::update_regions(JSCValue *value) noexcept {
    if (!trusted_document() || !jsc_value_is_array(value)) return;
    auto *length_property = jsc_value_object_get_property(value, "length");
    if (!length_property) return;
    const auto length = jsc_value_to_int32(length_property);
    g_object_unref(length_property);
    if (length < 2 || length > static_cast<int>(2 + 5 * max_regions) || (length - 2) % 5 != 0) return;
    const auto width = array_number(value, 0), height = array_number(value, 1);
    if (!width || !height || *width <= 0 || *height <= 0 || *width > 16384 || *height > 16384) return;
    std::array<Region, max_regions> regions{};
    for (int i = 2; i < length; i += 5) {
        const auto drag = array_number(value, i), left = array_number(value, i + 1), top = array_number(value, i + 2);
        const auto right = array_number(value, i + 3), bottom = array_number(value, i + 4);
        if (!drag || !left || !top || !right || !bottom || (*drag != 0 && *drag != 1)
            || *left < 0 || *top < 0 || *right > *width || *bottom > *height || *left >= *right || *top >= *bottom) return;
        regions[(i - 2) / 5] = {*left, *top, *right, *bottom, *drag == 1};
    }
    regions_ = regions;
    width_ = static_cast<int>(*width);
    height_ = static_cast<int>(*height);
    region_count_ = (length - 2) / 5;
    const auto end = regions_.begin() + region_count_;
    const bool has_title = std::any_of(regions_.begin(), end, [](const Region &region) { return region.draggable; });
    if (gtk_window_get_decorated(window_) == has_title) gtk_window_set_decorated(window_, !has_title);
}

bool ClientChrome::draggable(double x, double y) const noexcept {
    if (width_ != gtk_widget_get_width(GTK_WIDGET(view_)) || height_ != gtk_widget_get_height(GTK_WIDGET(view_))) return false;
    // A nested no-drag region follows its ancestor in document order.
    for (auto index = region_count_; index > 0; --index) {
        const auto &region = regions_[index - 1];
        if (x >= region.left && x < region.right && y >= region.top && y < region.bottom) return region.draggable;
    }
    return false;
}

void ClientChrome::set_resize_cursor(std::optional<GdkSurfaceEdge> edge) noexcept {
    if (edge == cursor_) return;
    cursor_ = edge;
    constexpr const char *names[] = {"nw-resize", "n-resize", "ne-resize", "w-resize",
                                     "e-resize", "sw-resize", "s-resize", "se-resize"};
    gtk_widget_set_cursor_from_name(GTK_WIDGET(view_), edge ? names[*edge] : nullptr);
}

gboolean ClientChrome::handle_input(GdkEvent *event) noexcept {
    if (!trusted_document() || gtk_window_get_decorated(window_)) return FALSE;
    auto *surface = gtk_native_get_surface(GTK_NATIVE(window_));
    if (!GDK_IS_TOPLEVEL(surface) || gdk_event_get_surface(event) != surface) return FALSE;
    const auto kind = gdk_event_get_event_type(event);
    if (kind == GDK_GRAB_BROKEN || kind == GDK_LEAVE_NOTIFY) {
        press_.reset();
        set_resize_cursor(std::nullopt);
        return FALSE;
    }
    if (kind != GDK_BUTTON_PRESS && kind != GDK_BUTTON_RELEASE && kind != GDK_MOTION_NOTIFY) return FALSE;
    const auto toplevel = GDK_TOPLEVEL(surface);
    const auto observed = gdk_toplevel_get_state(toplevel);
    if (observed & GDK_TOPLEVEL_STATE_FULLSCREEN) {
        press_.reset();
        last_click_.reset();
        set_resize_cursor(std::nullopt);
        return FALSE;
    }
    const bool maximized = (observed & GDK_TOPLEVEL_STATE_MAXIMIZED) != 0;
    double x = 0, y = 0;
    if (!gdk_event_get_position(event, &x, &y)) return FALSE;
    const bool resizable = gtk_window_get_resizable(window_);
    const auto edge = resizable && !maximized
        ? resize_edge(gdk_surface_get_width(surface), gdk_surface_get_height(surface), x, y) : std::nullopt;
    if (kind == GDK_MOTION_NOTIFY) {
        if (!press_) { set_resize_cursor(edge); return FALSE; }
        if (!(gdk_event_get_modifier_state(event) & GDK_BUTTON1_MASK)) { press_.reset(); return FALSE; }
        double start_x = 0, start_y = 0;
        gdk_event_get_position(press_.get(), &start_x, &start_y);
        if (gtk_drag_check_threshold(GTK_WIDGET(window_), start_x, start_y, x, y)) {
            auto press = std::move(press_);
            last_click_.reset();
            gdk_toplevel_begin_move(toplevel, gdk_event_get_device(press.get()), GDK_BUTTON_PRIMARY,
                start_x, start_y, gdk_event_get_time(press.get()));
        }
        return TRUE;
    }
    if (gdk_button_event_get_button(event) != GDK_BUTTON_PRIMARY) return FALSE;
    if (kind == GDK_BUTTON_RELEASE) {
        if (!press_) return FALSE;
        double start_x = 0, start_y = 0;
        gdk_event_get_position(press_.get(), &start_x, &start_y);
        last_click_ = Click{start_x, start_y, gdk_event_get_time(press_.get())};
        press_.reset();
        return TRUE;
    }
    press_.reset();
    if (!gdk_event_get_device(event)) return FALSE;
    if (edge) {
        last_click_.reset();
        gdk_toplevel_begin_resize(toplevel, *edge, gdk_event_get_device(event), GDK_BUTTON_PRIMARY,
            x, y, gdk_event_get_time(event));
        return TRUE;
    }
    if (!draggable(x, y)) { last_click_.reset(); return FALSE; }
    const auto stamp = gdk_event_get_time(event);
    if (resizable && last_click_ && stamp - last_click_->time <= static_cast<guint32>(double_time_)
        && std::abs(x - last_click_->x) <= double_distance_ && std::abs(y - last_click_->y) <= double_distance_) {
        last_click_.reset();
        if (maximized) gtk_window_unmaximize(window_);
        else gtk_window_maximize(window_);
        return TRUE;
    }
    press_.reset(gdk_event_ref(event));
    return TRUE;
}
} // namespace nilwebview
