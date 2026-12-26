// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#include "owned_snapshot_linux.hpp"
#include "nilwebview/provider_v1.h"
#include "nilwebview/preview_v1.h"
#include <cairo.h>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <limits>
#include <optional>
#include <utility>

namespace nilwebview {
namespace {
using Clock = std::chrono::steady_clock;
constexpr auto snapshot_lifetime = std::chrono::seconds(10);
constexpr unsigned maximum_requests = 2;
std::atomic<unsigned> retained_requests{0};
std::int64_t next_ticket = 1; // The GTK main thread alone issues tickets.

std::optional<std::uint64_t> decimal(std::string_view text) noexcept {
    if (text.empty() || text.size() > 19 || (text.size() > 1 && text.front() == '0')) return {};
    std::uint64_t value = 0;
    auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value > std::numeric_limits<std::int64_t>::max()) return {};
    return value;
}

struct Viewport {
    int width;
    int height;
    int scale;
};

std::optional<Viewport> mapped_viewport(WebKitWebView *view) noexcept {
    if (!view || webkit_web_view_is_loading(view)) return {};
    auto *widget = GTK_WIDGET(view);
    if (!gtk_widget_get_mapped(widget)) return {};
    auto *root = gtk_widget_get_root(widget);
    if (!root || !GTK_IS_NATIVE(root)) return {};
    auto *surface = gtk_native_get_surface(GTK_NATIVE(root));
    if (!GDK_IS_TOPLEVEL(surface) || (gdk_toplevel_get_state(GDK_TOPLEVEL(surface)) & GDK_TOPLEVEL_STATE_MINIMIZED)) return {};
    const auto width = gtk_widget_get_width(widget);
    const auto height = gtk_widget_get_height(widget);
    const auto scale = gtk_widget_get_scale_factor(widget);
    if (width < 1 || height < 1 || scale < 1) return {};
    return Viewport{width, height, scale};
}

bool fits(std::uint64_t width, std::uint64_t height) noexcept {
    return width > 0 && height > 0 && width <= NILWV_PREVIEW_SNAPSHOT_MAX_AXIS &&
           height <= NILWV_PREVIEW_SNAPSHOT_MAX_AXIS && width * height <= NILWV_PREVIEW_SNAPSHOT_MAX_PIXELS;
}

struct PngOutput {
    GByteArray *bytes;
    GCancellable *cancel;
    bool limited = false;
};

cairo_status_t write_png(void *data, const unsigned char *bytes, unsigned int size) noexcept {
    auto &output = *static_cast<PngOutput *>(data);
    if (g_cancellable_is_cancelled(output.cancel)) return CAIRO_STATUS_WRITE_ERROR;
    if (size > NILWV_PREVIEW_SNAPSHOT_MAX_PNG - output.bytes->len) {
        output.limited = true;
        return CAIRO_STATUS_WRITE_ERROR;
    }
    g_byte_array_append(output.bytes, bytes, size);
    return CAIRO_STATUS_SUCCESS;
}

void encode_png(GTask *task, gpointer, gpointer input, GCancellable *cancel) noexcept {
    if (g_task_return_error_if_cancelled(task)) return;
    // GdkTexture is immutable and thread-safe. Download the checked pixels
    // into GTK's ARGB32 format and bound the PNG stream during compression.
    auto *texture = GDK_TEXTURE(input);
    const std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> image(
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, gdk_texture_get_width(texture), gdk_texture_get_height(texture)),
        cairo_surface_destroy);
    if (cairo_surface_status(image.get()) != CAIRO_STATUS_SUCCESS) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not allocate the Preview snapshot pixels");
        return;
    }
    gdk_texture_download(texture, cairo_image_surface_get_data(image.get()), cairo_image_surface_get_stride(image.get()));
    cairo_surface_mark_dirty(image.get());
    std::unique_ptr<GByteArray, decltype(&g_byte_array_unref)> storage(g_byte_array_new(), g_byte_array_unref);
    PngOutput output{storage.get(), cancel};
    const auto written = cairo_surface_write_to_png_stream(image.get(), write_png, &output);
    if (g_task_return_error_if_cancelled(task)) return;
    if (written != CAIRO_STATUS_SUCCESS) {
        g_task_return_new_error(task, G_IO_ERROR, output.limited ? G_IO_ERROR_NO_SPACE : G_IO_ERROR_FAILED,
            "Could not encode a bounded Preview PNG");
        return;
    }
    // Transfer the bounded output to the completion without copying its bytes.
    g_task_return_pointer(task, g_byte_array_free_to_bytes(storage.release()),
        reinterpret_cast<GDestroyNotify>(g_bytes_unref));
}
} // namespace

struct OwnedSnapshot::Request {
    GCancellable *cancel = g_cancellable_new();
    GBytes *png = nullptr;
    std::int64_t ticket = 0;
    Viewport viewport{};
    Clock::time_point deadline{};
    int width = 0;
    int height = 0;
    std::int32_t error = 0;
    bool reserved = false;

    ~Request() {
        g_clear_object(&cancel);
        g_clear_pointer(&png, g_bytes_unref);
        if (reserved) retained_requests.fetch_sub(1, std::memory_order_relaxed);
    }
};

OwnedSnapshot::~OwnedSnapshot() { invalidate(); }

void OwnedSnapshot::invalidate() noexcept {
    if (auto request = std::exchange(request_, {})) g_cancellable_cancel(request->cancel);
}

void OwnedSnapshot::check(WebKitWebView *view) noexcept {
    if (!request_) return;
    const auto area = mapped_viewport(view);
    const auto &held = request_->viewport;
    if (!area || Clock::now() >= request_->deadline ||
        area->width != held.width || area->height != held.height || area->scale != held.scale) invalidate();
}

SnapshotReply OwnedSnapshot::begin(WebKitWebView *view) {
    check(view);
    if (request_) return {NILWV_E_BUSY, "A Preview snapshot is already held"};
    const auto area = mapped_viewport(view);
    if (!area) return {NILWV_E_NOT_READY, "Show the loaded Preview pane before capturing it"};
    if (!fits(std::uint64_t(area->width) * area->scale, std::uint64_t(area->height) * area->scale))
        return {NILWV_E_LIMIT, "The Preview viewport exceeds the snapshot pixel limit"};
    if (next_ticket == std::numeric_limits<std::int64_t>::max())
        return {NILWV_E_LIMIT, "Preview snapshot tickets are exhausted"};
    auto request = std::make_shared<Request>();
    if (retained_requests.fetch_add(1, std::memory_order_relaxed) >= maximum_requests) {
        retained_requests.fetch_sub(1, std::memory_order_relaxed);
        return {NILWV_E_BUSY, "Native Preview snapshot capacity is occupied"};
    }
    request->reserved = true;
    request->ticket = next_ticket++;
    request->viewport = *area;
    request->deadline = Clock::now() + snapshot_lifetime;
    auto ticket = std::to_string(request->ticket);
    auto callback = std::make_unique<std::shared_ptr<Request>>(request);
    request_ = std::move(request);
    webkit_web_view_get_snapshot(view, WEBKIT_SNAPSHOT_REGION_VISIBLE, WEBKIT_SNAPSHOT_OPTIONS_NONE,
        request_->cancel, captured, callback.release());
    return {0, std::move(ticket)};
}

void OwnedSnapshot::captured(GObject *source, GAsyncResult *result, gpointer data) noexcept {
    const std::unique_ptr<std::shared_ptr<Request>> completion(static_cast<std::shared_ptr<Request> *>(data));
    auto &request = **completion;
    GError *error = nullptr;
    const std::unique_ptr<GdkTexture, decltype(&g_object_unref)> texture(
        webkit_web_view_get_snapshot_finish(WEBKIT_WEB_VIEW(source), result, &error), g_object_unref);
    g_clear_error(&error);
    if (g_cancellable_is_cancelled(request.cancel)) return;
    if (!texture) { request.error = NILWV_E_NATIVE; return; }
    request.width = gdk_texture_get_width(texture.get());
    request.height = gdk_texture_get_height(texture.get());
    if (!fits(request.width, request.height) ||
        request.width > std::int64_t(request.viewport.width) * request.viewport.scale ||
        request.height > std::int64_t(request.viewport.height) * request.viewport.scale) {
        request.error = NILWV_E_LIMIT;
        return;
    }
    // The asynchronous operations retain only their request and own toolkit
    // references. A destroyed preview never receives a callback or a PNG.
    try {
        auto next = std::make_unique<std::shared_ptr<Request>>(*completion);
        auto *task = g_task_new(nullptr, request.cancel, encoded, next.release());
        g_task_set_task_data(task, g_object_ref(texture.get()), g_object_unref);
        g_task_run_in_thread(task, encode_png);
        g_object_unref(task);
    } catch (...) {
        request.error = NILWV_E_NATIVE;
    }
}

void OwnedSnapshot::encoded(GObject *, GAsyncResult *result, gpointer data) noexcept {
    const std::unique_ptr<std::shared_ptr<Request>> completion(static_cast<std::shared_ptr<Request> *>(data));
    auto &request = **completion;
    GError *error = nullptr;
    auto *png = static_cast<GBytes *>(g_task_propagate_pointer(G_TASK(result), &error));
    if (g_cancellable_is_cancelled(request.cancel)) {
        g_clear_pointer(&png, g_bytes_unref);
    } else if (png && g_bytes_get_size(png) > 0) {
        request.png = png;
    } else {
        g_clear_pointer(&png, g_bytes_unref);
        request.error = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE) ? NILWV_E_LIMIT : NILWV_E_NATIVE;
    }
    g_clear_error(&error);
}

SnapshotReply OwnedSnapshot::command(WebKitWebView *view, std::int64_t command, std::string_view argument) {
    check(view);
    const auto separator = argument.find(':');
    const auto ticket = decimal(argument.substr(0, separator));
    const auto offset = separator == std::string_view::npos ? std::nullopt : decimal(argument.substr(separator + 1));
    if (!ticket || !*ticket || (command == NILWV_PREVIEW_SNAPSHOT_READ ? !offset : separator != std::string_view::npos))
        return {NILWV_E_ARGUMENT, "Invalid Preview snapshot ticket or offset"};
    if (!request_ || *ticket != static_cast<std::uint64_t>(request_->ticket))
        return {NILWV_E_HANDLE, "The Preview snapshot has expired or does not belong to this pane"};
    if (command == NILWV_PREVIEW_SNAPSHOT_CANCEL) {
        invalidate();
        return {0, {}};
    }
    auto &request = *request_;
    if (request.error) {
        const auto code = request.error;
        invalidate();
        return {code, code == NILWV_E_LIMIT ? "The Preview snapshot exceeds its size limit" : "Could not capture the Preview pane"};
    }
    if (command == NILWV_PREVIEW_SNAPSHOT_POLL) {
        if (!request.png) return {0, "{\"status\":\"pending\"}"};
        return {0, "{\"status\":\"ready\",\"width\":" + std::to_string(request.width) +
            ",\"height\":" + std::to_string(request.height) + ",\"bytes\":" + std::to_string(g_bytes_get_size(request.png)) + "}"};
    }
    if (!request.png) return {NILWV_E_NOT_READY, "The Preview snapshot is still pending"};
    gsize size = 0;
    const auto *bytes = static_cast<const guchar *>(g_bytes_get_data(request.png, &size));
    if (*offset >= size) return {NILWV_E_ARGUMENT, "The Preview snapshot offset is outside the PNG"};
    const auto count = std::min<std::uint64_t>(size - *offset, NILWV_PREVIEW_SNAPSHOT_CHUNK);
    const std::unique_ptr<gchar, decltype(&g_free)> wire(g_base64_encode(bytes + *offset, count), g_free);
    return {0, wire.get()};
}
} // namespace nilwebview
