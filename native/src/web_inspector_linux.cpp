// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#include "web_inspector_linux.hpp"
#include <utility>

namespace nilwebview {

WebInspector::WebInspector(WebKitWebView *view, std::string uri, bool dock_shortcuts)
    : view_(view), inspector_(webkit_web_view_get_inspector(view)), keys_(gtk_event_controller_key_new()),
      focus_(gtk_event_controller_focus_new()), uri_(std::move(uri)), dock_shortcuts_(dock_shortcuts) {
    g_signal_connect(inspector_, "closed", G_CALLBACK(+[](WebKitWebInspector *, gpointer data) {
        static_cast<WebInspector *>(data)->did_close();
    }), this);
    g_signal_connect(inspector_, "notify::can-attach", G_CALLBACK(+[](WebKitWebInspector *, GParamSpec *, gpointer data) {
        static_cast<WebInspector *>(data)->attach_if_possible();
    }), this);

    // The inspected view owns this controller. An overlay, native dialog,
    // detached panel or another application never routes its keys here.
    gtk_event_controller_set_propagation_phase(keys_, GTK_PHASE_CAPTURE);
    g_signal_connect(keys_, "key-pressed",
        G_CALLBACK(+[](GtkEventControllerKey *, guint key, guint code, GdkModifierType modifiers, gpointer data) -> gboolean {
            return static_cast<WebInspector *>(data)->pressed(key, code, modifiers);
        }), this);
    g_signal_connect(keys_, "key-released",
        G_CALLBACK(+[](GtkEventControllerKey *, guint, guint code, GdkModifierType, gpointer data) {
            auto &owner = *static_cast<WebInspector *>(data);
            if (owner.handled_key_ == code) owner.handled_key_.reset();
        }), this);
    gtk_widget_add_controller(GTK_WIDGET(view_), keys_);
    g_signal_connect(focus_, "leave", G_CALLBACK(+[](GtkEventControllerFocus *, gpointer data) {
        static_cast<WebInspector *>(data)->handled_key_.reset();
    }), this);
    gtk_widget_add_controller(GTK_WIDGET(view_), focus_);
}

WebInspector::~WebInspector() {
    close();
    g_signal_handlers_disconnect_by_data(inspector_, this);
    gtk_widget_remove_controller(GTK_WIDGET(view_), focus_);
    gtk_widget_remove_controller(GTK_WIDGET(view_), keys_);
}

bool WebInspector::trusted_document() const noexcept {
    const auto *current = webkit_web_view_get_uri(view_);
    return current && uri_ == current && !webkit_web_view_is_loading(view_);
}

void WebInspector::document_uri_changed() noexcept {
    if (!trusted_document()) close();
}

void WebInspector::close() noexcept {
    if (!open_) return;
    want_dock_ = false;
    webkit_web_inspector_close(inspector_);
    did_close();
}

void WebInspector::did_close() noexcept {
    open_ = false;
    want_dock_ = false;
    webkit_settings_set_enable_developer_extras(webkit_web_view_get_settings(view_), FALSE);
}

void WebInspector::attach_if_possible() noexcept {
    if (!want_dock_ || !webkit_web_inspector_get_can_attach(inspector_)) return;
    want_dock_ = false;
    webkit_web_inspector_attach(inspector_);
}

bool WebInspector::pressed(guint key, guint code, GdkModifierType modifiers) noexcept {
    if (!trusted_document() || !gtk_widget_get_mapped(GTK_WIDGET(view_))) return false;
    const auto held = modifiers & (GDK_SHIFT_MASK | GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK |
                                   GDK_HYPER_MASK | GDK_META_MASK);
    const bool control_shift = held == (GDK_CONTROL_MASK | GDK_SHIFT_MASK);
    const bool alt_shift = held == (GDK_ALT_MASK | GDK_SHIFT_MASK);
    const auto letter = gdk_keyval_to_lower(key);
    const bool toggle = (key == GDK_KEY_F12 && held == 0) || (control_shift && letter == GDK_KEY_i);
    const bool dock = dock_shortcuts_ && ((control_shift && letter == GDK_KEY_j) || (alt_shift && letter == GDK_KEY_d));
    if (!toggle && !dock) return false;
    if (handled_key_ == code) return true;
    handled_key_ = code;
    if (toggle && open_) {
        close();
        return true;
    }
    if (!open_) {
        webkit_settings_set_enable_developer_extras(webkit_web_view_get_settings(view_), TRUE);
        open_ = true;
    }
    want_dock_ = dock;
    webkit_web_inspector_show(inspector_);
    attach_if_possible();
    return true;
}

} // namespace nilwebview
