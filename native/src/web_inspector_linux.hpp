// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#pragma once

#include <gtk/gtk.h>
#include <webkit/webkit.h>
#include <optional>
#include <string>

namespace nilwebview {

class WebInspector {
public:
    WebInspector(WebKitWebView *view, std::string uri, bool dock_shortcuts);
    ~WebInspector();
    WebInspector(const WebInspector &) = delete;
    WebInspector &operator=(const WebInspector &) = delete;

    void close() noexcept;
    void document_uri_changed() noexcept;

private:
    bool trusted_document() const noexcept;
    bool pressed(guint key, guint code, GdkModifierType modifiers) noexcept;
    void attach_if_possible() noexcept;
    void did_close() noexcept;

    WebKitWebView *view_;
    WebKitWebInspector *inspector_;
    GtkEventController *keys_;
    GtkEventController *focus_;
    std::string uri_;
    bool dock_shortcuts_;
    bool open_ = false;
    bool want_dock_ = false;
    std::optional<guint> handled_key_;
};

} // namespace nilwebview
