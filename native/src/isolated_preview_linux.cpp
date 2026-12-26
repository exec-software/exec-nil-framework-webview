// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#include "isolated_preview_linux.hpp"
#include "graphics_linux.hpp"
#include "provider_shared.hpp"
#include "nilwebview/preview_v1.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <memory>

namespace nilwebview {
namespace {
template<class T> using Object = std::unique_ptr<T, decltype(&g_object_unref)>;
using Uri = std::unique_ptr<GUri, decltype(&g_uri_unref)>;

Uri parse_http(const char *address) {
    Uri uri(nullptr, g_uri_unref);
    if (!address || strnlen(address, 4097) > 4096) return uri;
    uri.reset(g_uri_parse(address, G_URI_FLAGS_ENCODED, nullptr));
    if (!uri || g_uri_get_userinfo(uri.get()) || !g_uri_get_host(uri.get()) || !*g_uri_get_host(uri.get()) ||
        (g_strcmp0(g_uri_get_scheme(uri.get()), "http") && g_strcmp0(g_uri_get_scheme(uri.get()), "https")) ||
        g_uri_get_port(uri.get()) == 0) uri.reset();
    return uri;
}

int loopback_port(const char *address) {
    const auto uri = parse_http(address);
    if (!uri || g_strcmp0(g_uri_get_scheme(uri.get()), "http") ||
        g_strcmp0(g_uri_get_host(uri.get()), "127.0.0.1")) return -1;
    const auto port = g_uri_get_port(uri.get());
    return port < 0 ? 80 : port;
}

std::string bounded(const char *value, std::size_t maximum) {
    if (!value) return {};
    const auto length = strnlen(value, maximum + 1);
    if (length > maximum || !g_utf8_validate(value, length, nullptr)) return {};
    return {value, length};
}
} // namespace

IsolatedPreview::IsolatedPreview(GtkOverlay *overlay, bool disable_acceleration)
    : overlay_(overlay), disable_acceleration_(disable_acceleration) {
    layout_handler_ = g_signal_connect(overlay_, "get-child-position",
        G_CALLBACK(+[](GtkOverlay *, GtkWidget *child, GdkRectangle *allocation, gpointer self) -> gboolean {
            return static_cast<IsolatedPreview *>(self)->position(child, allocation);
        }), this);
}

IsolatedPreview::~IsolatedPreview() {
    close();
    g_signal_handler_disconnect(overlay_, layout_handler_);
    if (blocked_proxy_) g_object_unref(blocked_proxy_);
}

bool IsolatedPreview::reserve_blocked_proxy() {
    if (blocked_proxy_) return true;
    Object<GSocket> socket(g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, nullptr), g_object_unref);
    const Object<GInetAddress> address(g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4), g_object_unref);
    const Object<GSocketAddress> local(g_inet_socket_address_new(address.get(), 0), g_object_unref);
    if (!socket || !g_socket_bind(socket.get(), local.get(), FALSE, nullptr)) return false;
    const Object<GSocketAddress> actual(g_socket_get_local_address(socket.get(), nullptr), g_object_unref);
    if (!G_IS_INET_SOCKET_ADDRESS(actual.get())) return false;
    blocked_port_ = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(actual.get()));
    if (!blocked_port_) return false;
    // Keep the exclusive TCP bind for the preview owner's lifetime. Never
    // listen, so requests routed here receive a connection refusal.
    blocked_proxy_ = socket.release();
    return true;
}

bool IsolatedPreview::permits(const char *address) const {
    if (public_page_) return static_cast<bool>(parse_http(address));
    return loopback_port(address) == port_;
}

bool IsolatedPreview::create_view(int port, bool public_page) {
    if (!public_page && !reserve_blocked_proxy()) return false;
    const Object<WebKitNetworkSession> network(webkit_network_session_new_ephemeral(), g_object_unref);
    const Object<WebKitWebContext> context(webkit_web_context_new(), g_object_unref);
    const Object<WebKitUserContentManager> content(webkit_user_content_manager_new(), g_object_unref);
    if (!network || !context || !content) return false;
    inspection_available_ = configure_preview_inspection(context.get());
    const auto allowed = "127.0.0.1:" + std::to_string(port);
    const auto blocked = public_page ? network_.start(port > 0 ? port : 0)
                                    : "http://127.0.0.1:" + std::to_string(blocked_port_);
    if (blocked.empty()) return false;
    const char *direct[] = {allowed.c_str(), nullptr};
    const std::unique_ptr<WebKitNetworkProxySettings, decltype(&webkit_network_proxy_settings_free)> proxy(
        webkit_network_proxy_settings_new(blocked.c_str(), public_page ? nullptr : direct), webkit_network_proxy_settings_free);
    if (!proxy) return false;
    webkit_network_session_set_proxy_settings(network.get(), WEBKIT_NETWORK_PROXY_MODE_CUSTOM, proxy.get());
    webkit_network_session_set_tls_errors_policy(network.get(), WEBKIT_TLS_ERRORS_POLICY_FAIL);
    g_signal_connect(network.get(), "download-started", G_CALLBACK(+[](WebKitNetworkSession *, WebKitDownload *download, gpointer) {
        webkit_download_cancel(download);
    }), nullptr);
    const auto graphics = software_graphics_settings(disable_acceleration_);
    view_ = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", context.get(),
        "network-session", network.get(), "user-content-manager", content.get(), "settings", graphics.get(), nullptr));
    if (!view_) return false;
    port_ = port;
    public_page_ = public_page;
    auto *settings = webkit_web_view_get_settings(view_);
    webkit_settings_set_enable_webrtc(settings, FALSE);
    webkit_settings_set_enable_media_stream(settings, FALSE);
    webkit_settings_set_enable_fullscreen(settings, FALSE);
    webkit_settings_set_allow_modal_dialogs(settings, FALSE);
    webkit_settings_set_allow_file_access_from_file_urls(settings, FALSE);
    webkit_settings_set_allow_universal_access_from_file_urls(settings, FALSE);
    // WebTransport can use a datagram path outside the preview's TCP proxy.
    const std::unique_ptr<WebKitFeatureList, decltype(&webkit_feature_list_unref)> features(
        webkit_settings_get_all_features(), webkit_feature_list_unref);
    for (gsize index = 0; index < webkit_feature_list_get_length(features.get()); ++index) {
        auto *feature = webkit_feature_list_get(features.get(), index);
        if (!g_strcmp0(webkit_feature_get_identifier(feature), "WebTransportEnabled"))
            webkit_settings_set_feature_enabled(settings, feature, FALSE);
    }
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    webkit_settings_set_enable_dns_prefetching(settings, FALSE);
    G_GNUC_END_IGNORE_DEPRECATIONS

    g_signal_connect(view_, "decide-policy", G_CALLBACK(+[](WebKitWebView *, WebKitPolicyDecision *decision,
        WebKitPolicyDecisionType type, gpointer data) -> gboolean {
        auto &preview = *static_cast<IsolatedPreview *>(data);
        if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) {
            auto *response = WEBKIT_RESPONSE_POLICY_DECISION(decision);
            auto *request = webkit_response_policy_decision_get_request(response);
            if (request && preview.permits(webkit_uri_request_get_uri(request))
                && webkit_response_policy_decision_is_mime_type_supported(response)) return FALSE;
            webkit_policy_decision_ignore(decision);
            if (webkit_response_policy_decision_is_main_frame_main_resource(response))
                preview.error_ = "The preview could not display this response.";
            return TRUE;
        }
        if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION) {
            auto *action = webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
            auto *request = webkit_navigation_action_get_request(action);
            if (request && preview.permits(webkit_uri_request_get_uri(request))) return FALSE;
            if (webkit_navigation_action_is_redirect(action)) preview.error_ = preview.public_page_
                ? "Preview redirects must use HTTP or HTTPS." : "Preview redirects must stay on the selected local server.";
        }
        webkit_policy_decision_ignore(decision);
        return TRUE;
    }), this);
    g_signal_connect(view_, "load-changed", G_CALLBACK(+[](WebKitWebView *view, WebKitLoadEvent event, gpointer data) {
        auto &preview = *static_cast<IsolatedPreview *>(data);
        if (event == WEBKIT_LOAD_STARTED) {
            preview.cancel_observations();
            preview.snapshot_document_ = false;
            preview.error_ = nullptr;
        } else if (event == WEBKIT_LOAD_COMMITTED) {
            preview.snapshot_document_ = true;
            if (preview.public_page_)
                preview.committed_address_ = bounded(webkit_web_view_get_uri(view), 4096);
        }
    }), this);
    g_signal_connect(view_, "notify::uri", G_CALLBACK(+[](WebKitWebView *, GParamSpec *, gpointer data) {
        static_cast<IsolatedPreview *>(data)->cancel_observations();
    }), this);
    g_signal_connect(view_, "unmap", G_CALLBACK(+[](GtkWidget *, gpointer data) {
        static_cast<IsolatedPreview *>(data)->cancel_observations();
    }), this);
    g_signal_connect(view_, "load-failed", G_CALLBACK(+[](WebKitWebView *, WebKitLoadEvent, const char *,
        GError *failure, gpointer data) -> gboolean {
        auto &preview = *static_cast<IsolatedPreview *>(data);
        preview.cancel_observations();
        preview.snapshot_document_ = false;
        if (!preview.error_ && !g_error_matches(failure, WEBKIT_NETWORK_ERROR, WEBKIT_NETWORK_ERROR_CANCELLED))
            preview.error_ = preview.public_page_ ? "Could not load this public web page."
                                                 : "Could not load the page from the selected local server.";
        return TRUE;
    }), this);
    g_signal_connect(view_, "web-process-terminated", G_CALLBACK(+[](WebKitWebView *, WebKitWebProcessTerminationReason, gpointer data) {
        auto &preview = *static_cast<IsolatedPreview *>(data);
        preview.cancel_observations();
        preview.snapshot_document_ = false;
        preview.error_ = "The isolated browser stopped.";
    }), this);
    g_signal_connect(view_, "permission-request", G_CALLBACK(+[](WebKitWebView *, WebKitPermissionRequest *request, gpointer) -> gboolean {
        webkit_permission_request_deny(request);
        return TRUE;
    }), this);
    g_signal_connect(view_, "authenticate", G_CALLBACK(+[](WebKitWebView *, WebKitAuthenticationRequest *request, gpointer) -> gboolean {
        webkit_authentication_request_cancel(request);
        return TRUE;
    }), this);
    g_signal_connect(view_, "run-file-chooser", G_CALLBACK(+[](WebKitWebView *, WebKitFileChooserRequest *request, gpointer) -> gboolean {
        webkit_file_chooser_request_cancel(request);
        return TRUE;
    }), this);
    g_signal_connect(view_, "script-dialog", G_CALLBACK(+[](WebKitWebView *, WebKitScriptDialog *dialog, gpointer) -> gboolean {
        switch (webkit_script_dialog_get_dialog_type(dialog)) {
        case WEBKIT_SCRIPT_DIALOG_CONFIRM:
        case WEBKIT_SCRIPT_DIALOG_BEFORE_UNLOAD_CONFIRM:
            webkit_script_dialog_confirm_set_confirmed(dialog, FALSE);
            break;
        case WEBKIT_SCRIPT_DIALOG_PROMPT:
            webkit_script_dialog_prompt_set_text(dialog, nullptr);
            break;
        case WEBKIT_SCRIPT_DIALOG_ALERT:
            break;
        }
        return TRUE;
    }), this);
    auto *widget = GTK_WIDGET(view_);
    gtk_overlay_add_overlay(overlay_, widget);
    gtk_overlay_set_clip_overlay(overlay_, widget, TRUE);
    place();
    return true;
}

bool IsolatedPreview::open(const std::string &address, const char *owner, std::string &failure) {
    const auto port = loopback_port(address.c_str());
    const auto parent_port = loopback_port(owner);
    const auto uri = parse_http(address.c_str());
    if (!uri || parent_port < 1 || port == parent_port) {
        failure = "Use a public HTTP or HTTPS address, or an HTTP address on 127.0.0.1 with a separate development-server port.";
        return false;
    }
    const bool public_page = port < 1;
    if (!view_ || public_page || public_page_ || port != port_) {
        close();
        if (!create_view(public_page ? g_uri_get_port(uri.get()) : port, public_page)) {
            network_.stop();
            failure = "Could not create the isolated preview browser.";
            return false;
        }
    }
    cancel_observations();
    snapshot_document_ = false;
    error_ = nullptr;
    webkit_web_view_load_uri(view_, address.c_str());
    return true;
}

bool IsolatedPreview::layout(const std::string &rectangle) {
    if (rectangle.empty()) {
        if (bounds_) cancel_observations();
        bounds_.reset();
        place();
        return true;
    }
    const std::unique_ptr<GVariant, decltype(&g_variant_unref)> parsed(
        g_variant_parse(G_VARIANT_TYPE("ai"), rectangle.c_str(), nullptr, nullptr, nullptr), g_variant_unref);
    if (!parsed || g_variant_n_children(parsed.get()) != 4) return false;
    std::array<int, 4> edges{};
    for (std::size_t index = 0; index < edges.size(); ++index)
        g_variant_get_child(parsed.get(), index, "i", &edges[index]);
    if (edges[2] <= 0 || edges[3] <= 0) return false;
    const GdkRectangle next{edges[0], edges[1], edges[2], edges[3]};
    if (!bounds_ || !gdk_rectangle_equal(&*bounds_, &next)) cancel_observations();
    bounds_ = next;
    place();
    return true;
}

bool IsolatedPreview::position(GtkWidget *child, GdkRectangle *allocation) const noexcept {
    if (!view_ || child != GTK_WIDGET(view_) || !bounds_) return false;
    const auto &rect = *bounds_;
    const auto width = static_cast<std::int64_t>(gtk_widget_get_width(GTK_WIDGET(overlay_)));
    const auto height = static_cast<std::int64_t>(gtk_widget_get_height(GTK_WIDGET(overlay_)));
    const auto left = std::clamp<std::int64_t>(rect.x, 0, width);
    const auto top = std::clamp<std::int64_t>(rect.y, 0, height);
    const auto right = std::clamp<std::int64_t>(static_cast<std::int64_t>(rect.x) + rect.width, left, width);
    const auto bottom = std::clamp<std::int64_t>(static_cast<std::int64_t>(rect.y) + rect.height, top, height);
    *allocation = {static_cast<int>(left), static_cast<int>(top), static_cast<int>(right - left), static_cast<int>(bottom - top)};
    return true;
}

void IsolatedPreview::place() noexcept {
    if (!view_) return;
    gtk_widget_set_visible(GTK_WIDGET(view_), bounds_.has_value());
    gtk_widget_queue_allocate(GTK_WIDGET(overlay_));
}

void IsolatedPreview::close() noexcept {
    cancel_observations();
    if (view_) {
        g_signal_handlers_disconnect_by_data(view_, this);
        webkit_web_view_stop_loading(view_);
        gtk_overlay_remove_overlay(overlay_, GTK_WIDGET(view_));
        view_ = nullptr;
    }
    network_.stop();
    port_ = 0;
    public_page_ = false;
    snapshot_document_ = false;
    inspection_available_ = false;
    committed_address_.clear();
    error_ = nullptr;
}

void IsolatedPreview::back() noexcept {
    if (view_ && webkit_web_view_can_go_back(view_)) {
        cancel_observations();
        webkit_web_view_go_back(view_);
    }
}
void IsolatedPreview::forward() noexcept {
    if (view_ && webkit_web_view_can_go_forward(view_)) {
        cancel_observations();
        webkit_web_view_go_forward(view_);
    }
}
void IsolatedPreview::reload() noexcept {
    if (view_) {
        cancel_observations();
        webkit_web_view_reload(view_);
    }
}

SnapshotReply IsolatedPreview::snapshot(std::int64_t command, const std::string &argument) {
    auto *eligible = snapshot_document_ && !error_ && bounds_ ? view_ : nullptr;
    return command == NILWV_PREVIEW_SNAPSHOT_BEGIN ? snapshot_.begin(eligible) : snapshot_.command(eligible, command, argument);
}

SnapshotReply IsolatedPreview::inspect(std::int64_t command, const std::string &argument) {
    if (!inspection_available_) return {NILWV_E_UNAVAILABLE, "The Preview inspection component is unavailable"};
    auto *eligible = snapshot_document_ && !error_ && bounds_ ? view_ : nullptr;
    return command == NILWV_PREVIEW_INSPECT_BEGIN ? inspection_.begin(eligible) : inspection_.command(eligible, command, argument);
}

void IsolatedPreview::check_observations() noexcept {
    auto *eligible = snapshot_document_ && !error_ && bounds_ ? view_ : nullptr;
    snapshot_.check(eligible);
    inspection_.check(eligible);
}

void IsolatedPreview::cancel_observations() noexcept {
    snapshot_.invalidate();
    inspection_.invalidate();
}

std::string IsolatedPreview::state() const {
    return "{\"url\":" + json_string(public_page_ ? committed_address_ : (view_ ? bounded(webkit_web_view_get_uri(view_), 4096) : "")) +
        ",\"title\":" + json_string(view_ ? bounded(webkit_web_view_get_title(view_), 512) : "") +
        ",\"loading\":" + (view_ && webkit_web_view_is_loading(view_) ? "true" : "false") +
        ",\"canGoBack\":" + (view_ && webkit_web_view_can_go_back(view_) ? "true" : "false") +
        ",\"canGoForward\":" + (view_ && webkit_web_view_can_go_forward(view_) ? "true" : "false") +
        ",\"error\":" + (error_ ? json_string(error_) : "null") + "}";
}
} // namespace nilwebview
