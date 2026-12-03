// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#pragma once

#include <gtk/gtk.h>
#include <webkit/webkit.h>
#include <array>
#include <memory>
#include <optional>
#include <string>

namespace nilwebview {

bool client_chrome_supported(GtkWindow *window) noexcept;

// The isolated WebKit world declares layout. Only GTK's event controller can
// initiate a compositor operation, using the original native mouse event.
class ClientChrome {
public:
    ClientChrome(GtkWindow *window, WebKitWebView *view, WebKitUserContentManager *manager, std::string uri);
    ~ClientChrome();
    bool install();
    void document_changed() noexcept;
    void document_uri_changed() noexcept;

private:
    struct Region { double left, top, right, bottom; bool draggable; };
    struct Click { double x, y; guint32 time; };
    static constexpr std::size_t max_regions = 64;
    using Event = std::unique_ptr<GdkEvent, decltype(&gdk_event_unref)>;

    GtkWindow *window_;
    WebKitWebView *view_;
    WebKitUserContentManager *manager_;
    std::string uri_;
    gulong message_handler_ = 0;
    GtkEventController *controller_ = nullptr;
    bool registered_ = false;
    int width_ = 0, height_ = 0;
    int double_time_ = 250, double_distance_ = 5;
    std::array<Region, max_regions> regions_{};
    std::size_t region_count_ = 0;
    Event press_{nullptr, gdk_event_unref};
    std::optional<Click> last_click_;
    std::optional<GdkSurfaceEdge> cursor_;

    bool trusted_document() const noexcept;
    bool draggable(double x, double y) const noexcept;
    void update_regions(JSCValue *value) noexcept;
    gboolean handle_input(GdkEvent *event) noexcept;
    void set_resize_cursor(std::optional<GdkSurfaceEdge> edge) noexcept;
};
} // namespace nilwebview
