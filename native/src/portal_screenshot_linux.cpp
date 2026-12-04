// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#include "portal_screenshot_linux.hpp"
#include "nilwebview/provider_v1.h"
#include "nilwebview/screenshot_v1.h"
#include <cairo.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/x11/gdkx.h>
#endif
#if defined(GDK_WINDOWING_WAYLAND) && GTK_CHECK_VERSION(4, 12, 0)
#define NILWV_HAVE_WAYLAND_PARENT
#include <gdk/wayland/gdkwayland.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace nilwebview {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr char portal_name[] = "org.freedesktop.portal.Desktop";
constexpr char portal_path[] = "/org/freedesktop/portal/desktop";
constexpr char screenshot_interface[] = "org.freedesktop.portal.Screenshot";
constexpr char request_interface[] = "org.freedesktop.portal.Request";
constexpr char bus_name[] = "org.freedesktop.DBus";
constexpr char bus_path[] = "/org/freedesktop/DBus";
constexpr std::uint32_t screen_target = 1;
constexpr std::uint32_t window_target = 2;
constexpr auto selection_timeout = 90s;
constexpr auto result_retention = 15s;
constexpr auto capability_retention = 3s;
constexpr auto wayland_export_timeout = 3s;
constexpr int call_timeout_ms = 3000;
std::atomic<unsigned> active_probes{0};
std::atomic<unsigned> active_captures{0};
std::uint64_t next_ticket = 1; // The provider invokes commands on the GTK owner thread.

template <typename T> using Object = std::unique_ptr<T, decltype(&g_object_unref)>;
using Variant = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
using CString = std::unique_ptr<char, decltype(&g_free)>;
using Png = std::unique_ptr<GBytes, decltype(&g_bytes_unref)>;

class File {
public:
    explicit File(int fd = -1) noexcept : fd_(fd) {}
    ~File() { if (fd_ >= 0) close(fd_); }
    File(File &&other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    File &operator=(File &&other) noexcept {
        std::swap(fd_, other.fd_);
        return *this;
    }
    File(const File &) = delete;
    File &operator=(const File &) = delete;
    int get() const noexcept { return fd_; }
    explicit operator bool() const noexcept { return fd_ >= 0; }
private:
    int fd_;
};

std::optional<std::uint64_t> decimal(std::string_view text) noexcept {
    if (text.empty() || text.size() > 19 || (text.size() > 1 && text.front() == '0')) return {};
    std::uint64_t value = 0;
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value > std::numeric_limits<std::int64_t>::max()) return {};
    return value;
}

GdkSurface *mapped_surface(GtkWindow *owner) noexcept {
    if (!owner || !gtk_widget_get_mapped(GTK_WIDGET(owner))) return nullptr;
    auto *surface = gtk_native_get_surface(GTK_NATIVE(owner));
    if (!GDK_IS_TOPLEVEL(surface) || (gdk_toplevel_get_state(GDK_TOPLEVEL(surface)) & GDK_TOPLEVEL_STATE_MINIMIZED))
        return nullptr;
    return surface;
}

std::string x11_parent(GdkSurface *surface) {
#if defined(GDK_WINDOWING_X11) && defined(NILWV_HAVE_X11)
    if (GDK_IS_X11_SURFACE(surface)) {
        const auto xid = gdk_x11_surface_get_xid(surface);
        if (xid != 0) {
            std::array<char, 2 * sizeof(xid)> hex{};
            const auto written = std::to_chars(hex.data(), hex.data() + hex.size(), xid, 16);
            if (written.ec == std::errc{}) return "x11:" + std::string(hex.data(), written.ptr);
        }
    }
#else
    (void)surface;
#endif
    return {};
}

bool is_wayland_parent(GdkSurface *surface) noexcept {
#ifdef NILWV_HAVE_WAYLAND_PARENT
    return GDK_IS_WAYLAND_TOPLEVEL(surface);
#else
    (void)surface;
    return false;
#endif
}

Variant call(GDBusConnection *bus, const char *peer, const char *path, const char *interface,
             const char *method, GVariant *parameters, const GVariantType *result, GCancellable *cancel,
             int timeout = call_timeout_ms) {
    return {g_dbus_connection_call_sync(bus, peer, path, interface, method, parameters, result,
              G_DBUS_CALL_FLAGS_NO_AUTO_START, timeout, cancel, nullptr), g_variant_unref};
}

std::string portal_owner(GDBusConnection *bus, GCancellable *cancel) {
    const auto reply = call(bus, bus_name, bus_path, bus_name, "GetNameOwner",
        g_variant_new("(s)", portal_name), G_VARIANT_TYPE("(s)"), cancel);
    if (!reply) return {};
    const char *owner = nullptr;
    g_variant_get(reply.get(), "(&s)", &owner);
    return owner && g_dbus_is_unique_name(owner) ? owner : "";
}

bool supports_target(GDBusConnection *bus, const std::string &owner, std::uint32_t target, GCancellable *cancel) {
    const auto reply = call(bus, owner.c_str(), portal_path, "org.freedesktop.DBus.Properties", "GetAll",
        g_variant_new("(s)", screenshot_interface), G_VARIANT_TYPE("(a{sv})"), cancel);
    if (!reply) return false;
    const Variant fields(g_variant_get_child_value(reply.get(), 0), g_variant_unref);
    std::uint32_t version = 0;
    std::uint32_t targets = 0;
    return g_variant_lookup(fields.get(), "version", "u", &version) && version >= 3 &&
           g_variant_lookup(fields.get(), "AvailableTargets", "u", &targets) && (targets & target);
}

bool same_image_file(const struct stat &a, const struct stat &b) noexcept {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_uid == b.st_uid && a.st_mode == b.st_mode &&
           a.st_size == b.st_size && a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
           a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}

File open_file(const char *uri) {
    // A portal grants a local file through its authenticated reply. Never
    // hand its URI to a GVfs scheme handler or follow any path symlink.
    if (!uri || strnlen(uri, 4097) > 4096 || std::strncmp(uri, "file:///", 8) != 0 ||
        std::strpbrk(uri, "?#")) return File{};
    const CString decoded(g_filename_from_uri(uri, nullptr, nullptr), g_free);
    if (!decoded || decoded.get()[0] != '/') return File{};
    std::string_view remaining(decoded.get() + 1);
    File parent(open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
    while (parent) {
        const auto separator = remaining.find('/');
        const auto part = remaining.substr(0, separator);
        if (part.empty() || part == "." || part == ".." || part.size() > 255) return File{};
        const std::string name(part);
        if (separator == std::string_view::npos)
            return File(openat(parent.get(), name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        parent = File(openat(parent.get(), name.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        remaining.remove_prefix(separator + 1);
    }
    return File{};
}

std::vector<unsigned char> read_image_file(const char *uri, GCancellable *cancel) {
    auto file = open_file(uri);
    struct stat original{}, after{}, named{};
    if (!file || fstat(file.get(), &original) || !S_ISREG(original.st_mode) || original.st_uid != getuid() ||
        (original.st_mode & (S_IWGRP | S_IWOTH)) || original.st_size < 33 ||
        static_cast<std::uint64_t>(original.st_size) > NILWV_SCREENSHOT_MAX_PNG) return {};
    std::vector<unsigned char> bytes(static_cast<std::size_t>(original.st_size) + 1);
    std::size_t offset = 0;
    while (offset < bytes.size() && !g_cancellable_is_cancelled(cancel)) {
        const auto count = read(file.get(), bytes.data() + offset, std::min<std::size_t>(65536, bytes.size() - offset));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return {};
        if (count == 0) break;
        offset += static_cast<std::size_t>(count);
    }
    if (offset != static_cast<std::size_t>(original.st_size) || g_cancellable_is_cancelled(cancel) ||
        fstat(file.get(), &after) || !same_image_file(original, after)) return {};
    auto again = open_file(uri);
    if (!again || fstat(again.get(), &named) || !same_image_file(after, named)) return {};
    bytes.resize(offset);
    return bytes;
}

std::uint32_t big_endian(const unsigned char *bytes) noexcept {
    return (std::uint32_t(bytes[0]) << 24) | (std::uint32_t(bytes[1]) << 16) |
           (std::uint32_t(bytes[2]) << 8) | std::uint32_t(bytes[3]);
}

struct Image {
    Png png{nullptr, g_bytes_unref};
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

struct InputPng {
    const std::vector<unsigned char> &bytes;
    GCancellable *cancel;
    std::size_t offset = 0;
};

cairo_status_t read_png(void *object, unsigned char *bytes, unsigned int length) noexcept {
    auto &input = *static_cast<InputPng *>(object);
    if (g_cancellable_is_cancelled(input.cancel) || length > input.bytes.size() - input.offset)
        return CAIRO_STATUS_READ_ERROR;
    std::memcpy(bytes, input.bytes.data() + input.offset, length);
    input.offset += length;
    return CAIRO_STATUS_SUCCESS;
}

struct OutputPng {
    GByteArray *bytes;
    GCancellable *cancel;
};

cairo_status_t write_png(void *object, const unsigned char *bytes, unsigned int length) noexcept {
    auto &output = *static_cast<OutputPng *>(object);
    if (g_cancellable_is_cancelled(output.cancel) || length > NILWV_SCREENSHOT_MAX_PNG - output.bytes->len)
        return CAIRO_STATUS_WRITE_ERROR;
    g_byte_array_append(output.bytes, bytes, length);
    return CAIRO_STATUS_SUCCESS;
}

Image normalize_png(const char *uri, GCancellable *cancel) {
    const auto bytes = read_image_file(uri, cancel);
    static constexpr unsigned char prefix[]{137, 'P', 'N', 'G', 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
    if (bytes.size() < 33 || std::memcmp(bytes.data(), prefix, sizeof(prefix)) != 0) return {};
    const auto width = big_endian(bytes.data() + 16), height = big_endian(bytes.data() + 20);
    if (!width || !height || width > NILWV_SCREENSHOT_MAX_AXIS || height > NILWV_SCREENSHOT_MAX_AXIS ||
        std::uint64_t(width) * height > NILWV_SCREENSHOT_MAX_PIXELS || bytes[24] != 8 ||
        (bytes[25] != 2 && bytes[25] != 6) || bytes[26] != 0 || bytes[27] != 0 || bytes[28] != 0) return {};

    // A portal may return a PNG with metadata. Transfer a fresh bounded
    // RGB/RGBA raster so filenames, appended data, and metadata never leave here.
    InputPng input{bytes, cancel};
    const std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> surface(
        cairo_image_surface_create_from_png_stream(read_png, &input), cairo_surface_destroy);
    if (cairo_surface_status(surface.get()) != CAIRO_STATUS_SUCCESS ||
        cairo_image_surface_get_width(surface.get()) != static_cast<int>(width) ||
        cairo_image_surface_get_height(surface.get()) != static_cast<int>(height)) return {};
    const auto format = cairo_image_surface_get_format(surface.get());
    const std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> raster(
        cairo_image_surface_create(format, width, height), cairo_surface_destroy);
    const std::unique_ptr<cairo_t, decltype(&cairo_destroy)> paint(cairo_create(raster.get()), cairo_destroy);
    cairo_set_operator(paint.get(), CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(paint.get(), surface.get(), 0, 0);
    cairo_paint(paint.get());
    if (cairo_status(paint.get()) != CAIRO_STATUS_SUCCESS) return {};
    std::unique_ptr<GByteArray, decltype(&g_byte_array_unref)> data(g_byte_array_new(), g_byte_array_unref);
    OutputPng output{data.get(), cancel};
    if (cairo_surface_write_to_png_stream(raster.get(), write_png, &output) != CAIRO_STATUS_SUCCESS) return {};
    return {Png{g_byte_array_free_to_bytes(data.release()), g_bytes_unref}, width, height};
}

struct PortalResponse {
    Variant message{nullptr, g_variant_unref};
    bool duplicate = false;
    bool owner_changed = false;
};

void screenshot_response(GDBusConnection *, const gchar *, const gchar *, const gchar *, const gchar *,
                         GVariant *data, gpointer userdata) noexcept {
    auto &response = *static_cast<PortalResponse *>(userdata);
    if (response.message) response.duplicate = true;
    else response.message.reset(g_variant_ref(data));
}

void portal_owner_changed(GDBusConnection *, const gchar *, const gchar *, const gchar *, const gchar *,
                          GVariant *, gpointer userdata) noexcept {
    static_cast<PortalResponse *>(userdata)->owner_changed = true;
}

class PortalRequest {
public:
    PortalRequest(GDBusConnection *bus, std::string owner, std::string path) noexcept
        : bus_(bus), owner_(std::move(owner)), path_(std::move(path)) {
        response_subscription_ = g_dbus_connection_signal_subscribe(bus_, owner_.c_str(), request_interface,
            "Response", path_.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE, screenshot_response, &response, nullptr);
        owner_subscription_ = g_dbus_connection_signal_subscribe(bus_, bus_name, bus_name,
            "NameOwnerChanged", bus_path, portal_name, G_DBUS_SIGNAL_FLAGS_NONE, portal_owner_changed, &response, nullptr);
    }
    ~PortalRequest() {
        if (issued && !settled)
            call(bus_, owner_.c_str(), path_.c_str(), request_interface, "Close", nullptr, G_VARIANT_TYPE_UNIT, nullptr, 250);
        g_dbus_connection_signal_unsubscribe(bus_, response_subscription_);
        g_dbus_connection_signal_unsubscribe(bus_, owner_subscription_);
    }
    PortalRequest(const PortalRequest &) = delete;
    PortalRequest &operator=(const PortalRequest &) = delete;

    PortalResponse response;
    bool issued = false;
    bool settled = false;

private:
    GDBusConnection *bus_;
    std::string owner_;
    std::string path_;
    guint response_subscription_;
    guint owner_subscription_;
};

enum class Phase { pending, available, unavailable, ready, cancelled, refused };

struct Outcome {
    Phase phase;
    Image image{};
};

Outcome request_screenshot(GDBusConnection *bus, const std::string &owner, const std::string &parent, std::uint32_t target,
                           GMainContext *events, GCancellable *cancel, Clock::time_point deadline) {
    const char *unique = g_dbus_connection_get_unique_name(bus);
    if (!unique || unique[0] != ':' || g_cancellable_is_cancelled(cancel)) return {Phase::refused};
    const CString uuid(g_uuid_string_random(), g_free);
    std::string token("nilwv_");
    token += uuid.get();
    std::replace(token.begin(), token.end(), '-', '_');
    std::string sender(unique + 1);
    std::replace(sender.begin(), sender.end(), '.', '_');
    const std::string expected = "/org/freedesktop/portal/desktop/request/" + sender + "/" + token;
    PortalRequest request(bus, owner, expected);
    if (portal_owner(bus, cancel) != owner || Clock::now() >= deadline) return {Phase::refused};
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
    g_variant_builder_add(&options, "{sv}", "interactive", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&options, "{sv}", "modal", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&options, "{sv}", "target", g_variant_new_uint32(target));

    // The predictable path is subscribed before the call. Authenticate the
    // returned handle too, and never follow a foreign path.
    request.issued = true;
    const auto answer = call(bus, owner.c_str(), portal_path, screenshot_interface, "Screenshot",
        g_variant_new("(s@a{sv})", parent.c_str(), g_variant_builder_end(&options)), G_VARIANT_TYPE("(o)"), cancel);
    if (!answer) return {Phase::refused};
    const char *returned = nullptr;
    g_variant_get(answer.get(), "(&o)", &returned);
    if (expected != returned) return {Phase::refused};

    for (;;) {
        while (g_main_context_iteration(events, FALSE)) {
            if (Clock::now() >= deadline || g_cancellable_is_cancelled(cancel)) return {Phase::cancelled};
        }
        if (request.response.owner_changed || request.response.duplicate) return {Phase::refused};
        if (g_cancellable_is_cancelled(cancel) || Clock::now() >= deadline) return {Phase::cancelled};
        if (request.response.message) break;
        std::this_thread::sleep_for(20ms);
    }
    if (!g_variant_is_of_type(request.response.message.get(), G_VARIANT_TYPE("(ua{sv})"))) return {Phase::refused};
    std::uint32_t status = 2;
    GVariant *raw_fields = nullptr;
    g_variant_get(request.response.message.get(), "(u@a{sv})", &status, &raw_fields);
    const Variant fields(raw_fields, g_variant_unref);
    request.settled = true;
    if (status != 0) return {status == 1 ? Phase::cancelled : Phase::refused};
    if (portal_owner(bus, cancel) != owner || g_cancellable_is_cancelled(cancel)) return {Phase::refused};
    const char *uri = nullptr;
    if (!g_variant_lookup(fields.get(), "uri", "&s", &uri)) return {Phase::refused};
    auto image = normalize_png(uri, cancel);
    while (g_main_context_iteration(events, FALSE)) {
        if (Clock::now() >= deadline || g_cancellable_is_cancelled(cancel)) return {Phase::cancelled};
    }
    if (!image.png || request.response.owner_changed || request.response.duplicate ||
        Clock::now() >= deadline || portal_owner(bus, cancel) != owner) return {Phase::refused};
    return {Phase::ready, std::move(image)};
}

class Events {
public:
    Events() { g_main_context_push_thread_default(events); }
    ~Events() {
        g_main_context_pop_thread_default(events);
        g_main_context_unref(events);
    }
    GMainContext *const events = g_main_context_new();
};

Outcome run_portal(const std::string &address, const std::string &parent, std::uint32_t target, GCancellable *cancel,
                   Clock::time_point deadline) {
    Events loop;
    const auto flags = static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION);
    const Object<GDBusConnection> bus(
        g_dbus_connection_new_for_address_sync(address.c_str(), flags, nullptr, cancel, nullptr), g_object_unref);
    if (!bus) return {Phase::unavailable};
    const auto owner = portal_owner(bus.get(), cancel);
    if (owner.empty() || !supports_target(bus.get(), owner, target, cancel)) return {Phase::unavailable};
    return parent.empty() ? Outcome{portal_owner(bus.get(), cancel) == owner ? Phase::available : Phase::unavailable} :
                           request_screenshot(bus.get(), owner, parent, target, loop.events, cancel, deadline);
}

} // namespace

struct PortalScreenshot::WaylandParent {
    const Object<GdkSurface> surface;
    const Clock::time_point deadline = Clock::now() + wayland_export_timeout;
    std::string handle;
    bool pending = true;

    explicit WaylandParent(GdkSurface *native)
        : surface(GDK_SURFACE(g_object_ref(native)), g_object_unref) {}
    ~WaylandParent() {
#ifdef NILWV_HAVE_WAYLAND_PARENT
        drop(GDK_TOPLEVEL(surface.get()), handle.c_str());
#endif
    }

    void begin(const std::shared_ptr<WaylandParent> &parent) {
#ifdef NILWV_HAVE_WAYLAND_PARENT
        // GTK cannot cancel an export before its handle arrives. Hold at most
        // one outstanding export for this GDK surface, even across remapping.
        if (g_object_get_data(G_OBJECT(surface.get()), pending_key)) {
            pending = false;
            return;
        }
        auto weak = std::make_unique<std::weak_ptr<WaylandParent>>(parent);
        g_object_set_data(G_OBJECT(surface.get()), pending_key, weak.get());
        if (gdk_wayland_toplevel_export_handle(GDK_TOPLEVEL(surface.get()), exported, weak.get(), destroy_callback)) {
            weak.release();
            return;
        }
        g_object_set_data(G_OBJECT(surface.get()), pending_key, nullptr);
#else
        (void)parent;
#endif
        pending = false;
    }

#ifdef NILWV_HAVE_WAYLAND_PARENT
private:
    static constexpr char pending_key[] = "nilwv-screenshot-pending-export";

    static void drop(GdkToplevel *surface, const char *handle) noexcept {
        if (handle && handle[0] && !gdk_surface_is_destroyed(GDK_SURFACE(surface)))
            gdk_wayland_toplevel_drop_exported_handle(surface, handle);
    }

    static void exported(GdkToplevel *surface, const char *handle, gpointer data) noexcept {
        const auto parent = static_cast<std::weak_ptr<WaylandParent> *>(data)->lock();
        if (g_object_get_data(G_OBJECT(surface), pending_key) == data)
            g_object_set_data(G_OBJECT(surface), pending_key, nullptr);
        if (parent && parent->pending && parent->surface.get() == GDK_SURFACE(surface)) {
            parent->pending = false;
            if (handle && handle[0] && strnlen(handle, 1025) <= 1024 &&
                g_utf8_validate(handle, -1, nullptr) && Clock::now() < parent->deadline) {
                try {
                    parent->handle = handle;
                    return;
                } catch (...) {
                    // Report an unavailable parent and release this export.
                }
            }
        }
        drop(surface, handle);
    }

    static void destroy_callback(gpointer data) noexcept {
        delete static_cast<std::weak_ptr<WaylandParent> *>(data);
    }
#endif
};

struct PortalScreenshot::Request {
    GCancellable *const cancel = g_cancellable_new();
    const Clock::time_point deadline;
    const bool probing;
    const std::uint64_t ticket;
    const std::string address;
    const std::uint32_t target;
    bool reserved = false;
    bool started = false;
    std::mutex lock;
    Outcome outcome{Phase::pending};
    Clock::time_point completed{};

    Request(bool probe, std::uint64_t ticket, std::string address, std::uint32_t target)
        : deadline(Clock::now() + (probe ? 9s : selection_timeout)), probing(probe), ticket(ticket),
          address(std::move(address)), target(target) {}
    ~Request() {
        if (reserved && !started) release_slot();
        g_object_unref(cancel);
    }

    bool reserve() noexcept {
        if (slot().fetch_add(1, std::memory_order_relaxed) >= (probing ? 4u : 1u)) {
            release_slot();
            return false;
        }
        reserved = true;
        return true;
    }

    bool pending() {
        std::lock_guard<std::mutex> guard(lock);
        return outcome.phase == Phase::pending;
    }

    void complete(Outcome result) {
        std::lock_guard<std::mutex> guard(lock);
        if (!g_cancellable_is_cancelled(cancel)) {
            outcome = std::move(result);
            completed = Clock::now();
        }
    }

    void unavailable() {
        complete({Phase::unavailable});
        if (reserved && !started) {
            reserved = false;
            release_slot();
        }
    }

    void start(const std::shared_ptr<Request> &request, std::string parent) {
        std::thread([request, parent = std::move(parent)] {
            auto outcome = Outcome{Phase::refused};
            try {
                outcome = run_portal(request->address, parent, request->target, request->cancel, request->deadline);
            } catch (...) {
                // GTK remains responsive on a transport or allocation failure.
            }
            request->complete(std::move(outcome));
            request->release_slot();
        }).detach();
        started = true;
    }

private:
    std::atomic<unsigned> &slot() const noexcept { return probing ? active_probes : active_captures; }
    void release_slot() const noexcept { slot().fetch_sub(1, std::memory_order_relaxed); }
};

PortalScreenshot::~PortalScreenshot() { invalidate(); }

void PortalScreenshot::invalidate() noexcept {
    if (auto current = std::exchange(capture_, {})) g_cancellable_cancel(current->cancel);
    if (auto current = std::exchange(window_probe_, {})) g_cancellable_cancel(current->cancel);
    if (auto current = std::exchange(screen_probe_, {})) g_cancellable_cancel(current->cancel);
    wayland_parent_.reset();
    g_clear_object(&surface_);
}

void PortalScreenshot::release_unused_wayland_parent() noexcept {
    if (!wayland_parent_ || (capture_ && capture_->pending())) return;
    const auto awaiting_parent = [](const std::shared_ptr<Request> &request) {
        return request && !request->started && request->pending();
    };
    if (!awaiting_parent(window_probe_) && !awaiting_parent(screen_probe_)) wayland_parent_.reset();
}

void PortalScreenshot::check(GtkWindow *owner) noexcept {
    auto *surface = mapped_surface(owner);
    if (!surface || (surface_ && surface != surface_)) {
        invalidate();
        return;
    }
    auto expire = [](std::shared_ptr<Request> &held, Clock::duration retention) {
        if (!held) return;
        bool elapsed;
        {
            std::lock_guard<std::mutex> guard(held->lock);
            const auto now = Clock::now();
            elapsed = held->outcome.phase == Phase::pending ? now >= held->deadline : now >= held->completed + retention;
        }
        if (elapsed) {
            g_cancellable_cancel(held->cancel);
            held.reset();
        }
    };
    expire(window_probe_, capability_retention);
    expire(screen_probe_, capability_retention);
    expire(capture_, result_retention);

    if (!wayland_parent_) return;
    auto &parent = *wayland_parent_;
    if (parent.pending && Clock::now() >= parent.deadline) parent.pending = false;
    if (parent.pending) {
        release_unused_wayland_parent();
        return;
    }
    auto advance = [&parent](const std::shared_ptr<Request> &request) {
        if (!request || request->started || !request->pending()) return;
        if (!parent.handle.empty()) {
            try {
                request->start(request, request->probing ? std::string{} : "wayland:" + parent.handle);
                return;
            } catch (...) {
                // Finish the ticket without issuing an unparented request.
            }
        }
        request->unavailable();
    };
    advance(window_probe_);
    advance(screen_probe_);
    advance(capture_);
    release_unused_wayland_parent();
}

PortalScreenshotReply PortalScreenshot::command(GtkWindow *owner, std::int64_t command, std::string_view argument) {
    check(owner);
    const bool probe = command == NILWV_SCREENSHOT_PROBE;
    if (probe || command == NILWV_SCREENSHOT_BEGIN) {
        if (!argument.empty() && argument != "screen")
            return {NILWV_E_ARGUMENT, "Invalid interactive screenshot target"};
        const auto target = argument == "screen" ? screen_target : window_target;
        auto *surface = mapped_surface(owner);
        if (!surface) return {NILWV_E_NOT_READY, "Show the native parent before taking a screenshot"};
        auto parent = x11_parent(surface);
        const bool wayland = is_wayland_parent(surface);
        const char *address = g_getenv("DBUS_SESSION_BUS_ADDRESS");
        if ((!wayland && parent.empty()) || !address || !address[0] || strnlen(address, 4097) > 4096)
            return probe ? PortalScreenshotReply{0, "unavailable"} :
                           PortalScreenshotReply{NILWV_E_UNAVAILABLE, "No parented window screenshot portal"};
        auto &capability = target == screen_target ? screen_probe_ : window_probe_;
        auto &held = probe ? capability : capture_;
        if (held) {
            if (!probe) return {NILWV_E_BUSY, "A window screenshot is already held"};
            std::lock_guard<std::mutex> guard(held->lock);
            return {0, held->outcome.phase == Phase::pending ? "pending" :
                       held->outcome.phase == Phase::available ? "available" : "unavailable"};
        }
        if (!probe && next_ticket >= std::numeric_limits<std::int64_t>::max())
            return {NILWV_E_UNAVAILABLE, "Window screenshot tickets exhausted"};
        auto request = std::make_shared<Request>(probe, probe ? 0 : next_ticket++, address, target);
        if (!request->reserve()) return {NILWV_E_BUSY, "A native screenshot portal operation is still active"};
        if (wayland) {
            if (!wayland_parent_) {
                auto exported = std::make_shared<WaylandParent>(surface);
                exported->begin(exported);
                wayland_parent_ = std::move(exported);
            }
        } else {
            request->start(request, probe ? std::string{} : std::move(parent));
        }
        if (!surface_) surface_ = GDK_SURFACE(g_object_ref(surface));
        held = std::move(request);
        return {0, probe ? "pending" : std::to_string(held->ticket)};
    }
    if (command < NILWV_SCREENSHOT_POLL || command > NILWV_SCREENSHOT_CANCEL)
        return {NILWV_E_ARGUMENT, "Unknown interactive screenshot command"};
    const auto separator = argument.find(':');
    const auto ticket = decimal(argument.substr(0, separator));
    const auto offset = separator == std::string_view::npos ? std::nullopt : decimal(argument.substr(separator + 1));
    if (!ticket || !*ticket || (command == NILWV_SCREENSHOT_READ ? !offset : separator != std::string_view::npos))
        return {NILWV_E_ARGUMENT, "Invalid interactive screenshot ticket"};
    if (!capture_ || capture_->ticket != *ticket)
        return {NILWV_E_NOT_READY, "No current screenshot belongs to this native parent"};
    if (command == NILWV_SCREENSHOT_CANCEL) {
        auto current = std::exchange(capture_, {});
        g_cancellable_cancel(current->cancel);
        release_unused_wayland_parent();
        return {0, ""};
    }
    std::lock_guard<std::mutex> guard(capture_->lock);
    const auto &outcome = capture_->outcome;
    if (outcome.phase != Phase::ready) {
        if (command == NILWV_SCREENSHOT_POLL && outcome.phase == Phase::pending) return {0, "{\"status\":\"pending\"}"};
        if (command == NILWV_SCREENSHOT_POLL && outcome.phase == Phase::cancelled) return {0, "{\"status\":\"cancelled\"}"};
        return {NILWV_E_NOT_READY, "The window screenshot is unavailable"};
    }
    gsize size = 0;
    const auto *bytes = static_cast<const guchar *>(g_bytes_get_data(outcome.image.png.get(), &size));
    if (command == NILWV_SCREENSHOT_POLL) {
        return {0, "{\"status\":\"ready\",\"width\":" + std::to_string(outcome.image.width) +
                   ",\"height\":" + std::to_string(outcome.image.height) + ",\"bytes\":" + std::to_string(size) + "}"};
    }
    if (*offset >= size) return {NILWV_E_ARGUMENT, "Window screenshot offset exceeds the PNG"};
    const auto length = std::min<std::uint64_t>(size - *offset, NILWV_SCREENSHOT_CHUNK);
    const CString payload(g_base64_encode(bytes + *offset, length), g_free);
    return {0, payload.get()};
}

} // namespace nilwebview
