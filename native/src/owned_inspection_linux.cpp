// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#include "owned_inspection_linux.hpp"
#include "nilwebview/provider_v1.h"
#include "nilwebview/preview_v1.h"
#include "preview_inspection_protocol.hpp"
#include "provider_shared.hpp"
#include <atomic>
#include <chrono>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <limits>

namespace nilwebview {
namespace {
using namespace preview_inspection;
using Clock = std::chrono::steady_clock;
using Message = std::unique_ptr<WebKitUserMessage, decltype(&g_object_unref)>;
constexpr auto lifetime = std::chrono::seconds(6);
constexpr unsigned capacity = 4;
unsigned retained = 0; // Preview requests and completions stay on GTK's main thread.
std::uint64_t next_ticket = 1;

bool visible(WebKitWebView *view) noexcept {
    if (!view || webkit_web_view_is_loading(view) || !gtk_widget_get_mapped(GTK_WIDGET(view))) return false;
    auto *root = gtk_widget_get_root(GTK_WIDGET(view));
    if (!root || !GTK_IS_NATIVE(root)) return false;
    auto *surface = gtk_native_get_surface(GTK_NATIVE(root));
    return GDK_IS_TOPLEVEL(surface) && !(gdk_toplevel_get_state(GDK_TOPLEVEL(surface)) & GDK_TOPLEVEL_STATE_MINIMIZED);
}

bool within(const char *value, std::size_t limit) noexcept {
    return value && strnlen(value, limit + 1) <= limit;
}

std::string encode_result(WebKitUserMessage *reply, const std::string &requested_uri) {
    if (g_strcmp0(webkit_user_message_get_name(reply), name)) return {};
    auto *parameters = webkit_user_message_get_parameters(reply);
    if (!parameters || !g_variant_is_of_type(parameters, G_VARIANT_TYPE(response_shape))) return {};
    const char *uri = nullptr, *title = nullptr, *text = nullptr;
    gboolean truncated = FALSE;
    guint32 messages = 0;
    GVariant *logs_result = nullptr;
    g_variant_get(parameters, "(&s&s&sbu@a(ussu))", &uri, &title, &text, &truncated, &messages, &logs_result);
    const std::unique_ptr<GVariant, decltype(&g_variant_unref)> logs(logs_result, g_variant_unref);
    if (!within(uri, max_uri) || uri != requested_uri || !within(title, max_title) || !within(text, max_rendered)) return {};
    const auto count = g_variant_n_children(logs.get());
    if (count > max_logs || count > messages) return {};

    std::string encoded = "{\"status\":\"ready\",\"url\":" + json_string(uri) +
        ",\"title\":" + json_string(title) + ",\"text\":" + json_string(text) + ",\"truncated\":" +
        (truncated ? "true" : "false") + ",\"messages\":" + std::to_string(messages) + ",\"problems\":[";
    for (gsize i = 0; i < count; ++i) {
        guint32 severity = 0, number = 0;
        const char *line = nullptr, *source = nullptr;
        g_variant_get_child(logs.get(), i, "(u&s&su)", &severity, &line, &source, &number);
        if (severity > 1 || !within(line, max_line) || !within(source, max_source)) return {};
        if (i) encoded += ",";
        encoded += "{\"level\":" + json_string(severity ? "error" : "warning") +
            ",\"text\":" + json_string(line) + ",\"source\":" + json_string(source) +
            ",\"line\":" + std::to_string(number) + "}";
    }
    encoded += "]}";
    return encoded.size() <= NILWV_PREVIEW_INSPECT_MAX_REPLY ? encoded : std::string{};
}
}

bool configure_preview_inspection(WebKitWebContext *context) {
    Dl_info module{};
    if (!dladdr(reinterpret_cast<const void *>(&configure_preview_inspection), &module) || !module.dli_fname) return false;
    std::error_code error;
    const auto provider = std::filesystem::canonical(module.dli_fname, error);
    if (error) return false;
    const auto folder = provider.parent_path() / preview_inspection::directory;
    if (!std::filesystem::is_regular_file(folder / preview_inspection::library, error) || error) return false;
    webkit_web_context_set_web_process_extensions_directory(context, folder.c_str());
    return true;
}

struct OwnedInspection::Request {
    std::string ticket;
    std::string uri;
    Clock::time_point deadline = Clock::now() + lifetime;
    GCancellable *cancel = g_cancellable_new();
    std::string response;
    bool finished = false;
    bool retired = false;
    ~Request() { g_object_unref(cancel); --retained; }
};

OwnedInspection::~OwnedInspection() { invalidate(); }

void OwnedInspection::invalidate() noexcept {
    if (!request_) return;
    request_->retired = true;
    g_cancellable_cancel(request_->cancel);
    request_.reset();
}

void OwnedInspection::check(WebKitWebView *view) noexcept {
    if (request_ && (!visible(view) || Clock::now() >= request_->deadline ||
                    g_strcmp0(webkit_web_view_get_uri(view), request_->uri.c_str())))
        invalidate();
}

SnapshotReply OwnedInspection::begin(WebKitWebView *view) {
    check(view);
    if (!visible(view)) return {NILWV_E_NOT_READY, "Open a visible Preview page before inspecting it"};
    if (request_ || retained >= capacity || next_ticket > std::numeric_limits<std::int64_t>::max())
        return {NILWV_E_LIMIT, "A Preview inspection is already pending"};
    const char *uri = webkit_web_view_get_uri(view);
    if (!within(uri, max_uri)) return {NILWV_E_NOT_READY, "The Preview has no usable page address"};
    auto request = std::make_shared<Request>();
    ++retained;
    request->ticket = std::to_string(next_ticket++);
    request->uri = uri;
    auto user_data = std::make_unique<std::shared_ptr<Request>>(request);
    auto *message = webkit_user_message_new(name, nullptr);
    webkit_web_view_send_message_to_page(view, message, request->cancel, completed, user_data.release());
    request_ = request;
    return {0, request->ticket};
}

SnapshotReply OwnedInspection::command(WebKitWebView *view, std::int64_t operation, std::string_view ticket) {
    check(view);
    if (!request_ || request_->ticket != ticket) return {NILWV_E_HANDLE, "The Preview inspection is no longer available"};
    if (operation == NILWV_PREVIEW_INSPECT_CANCEL) {
        invalidate();
        return {0, {}};
    }
    if (!request_->finished) return {0, "{\"status\":\"pending\"}"};
    if (request_->response.empty()) return {NILWV_E_UNAVAILABLE, "The Preview could not return a bounded document observation"};
    return {0, request_->response};
}

void OwnedInspection::completed(GObject *view, GAsyncResult *result, gpointer context) noexcept {
    std::unique_ptr<std::shared_ptr<Request>> held(static_cast<std::shared_ptr<Request> *>(context));
    const auto &request = **held;
    GError *failure = nullptr;
    const Message message(webkit_web_view_send_message_to_page_finish(WEBKIT_WEB_VIEW(view), result, &failure), g_object_unref);
    if (failure) g_error_free(failure);
    auto &active = **held;
    if (request.retired || Clock::now() >= request.deadline || !message) {
        active.finished = true;
        return;
    }
    try { active.response = encode_result(message.get(), request.uri); }
    catch (...) { active.response.clear(); }
    active.finished = true;
}
}
