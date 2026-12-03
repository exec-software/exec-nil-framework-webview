// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#include "desktop_tray_linux.hpp"
#include "nilwebview/provider_v1.h"
#include "nilwebview/tray_v1.h"
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <iterator>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>
#include <unistd.h>

namespace nilwebview {
namespace {

constexpr const char *item_path = "/StatusNotifierItem";
constexpr const char *menu_path = "/MenuBar";
constexpr const char *watcher_path = "/StatusNotifierWatcher";
constexpr const char *kde_item = "org.kde.StatusNotifierItem";
constexpr const char *fd_item = "org.freedesktop.StatusNotifierItem";
constexpr const char *kde_watcher = "org.kde.StatusNotifierWatcher";
constexpr const char *fd_watcher = "org.freedesktop.StatusNotifierWatcher";
constexpr char item_members[] = R"(
    <method name='Activate'><arg direction='in' type='i'/><arg direction='in' type='i'/></method>
    <method name='ContextMenu'><arg direction='in' type='i'/><arg direction='in' type='i'/></method>
    <method name='SecondaryActivate'><arg direction='in' type='i'/><arg direction='in' type='i'/></method>
    <method name='ProvideXdgActivationToken'><arg direction='in' type='s'/></method>
    <method name='Scroll'><arg direction='in' type='i'/><arg direction='in' type='s'/></method>
    <property name='Category' type='s' access='read'/>
    <property name='Id' type='s' access='read'/>
    <property name='Title' type='s' access='read'/>
    <property name='Status' type='s' access='read'/>
    <property name='IconThemePath' type='s' access='read'/>
    <property name='IconName' type='s' access='read'/>
    <property name='IconPixmap' type='a(iiay)' access='read'/>
    <property name='OverlayIconName' type='s' access='read'/>
    <property name='OverlayIconPixmap' type='a(iiay)' access='read'/>
    <property name='AttentionIconName' type='s' access='read'/>
    <property name='AttentionIconPixmap' type='a(iiay)' access='read'/>
    <property name='AttentionMovieName' type='s' access='read'/>
    <property name='ToolTip' type='(sa(iiay)ss)' access='read'/>
    <property name='Menu' type='o' access='read'/>
    <property name='ItemIsMenu' type='b' access='read'/>
)";
constexpr char menu_xml[] = R"(
<node><interface name='com.canonical.dbusmenu'>
    <property name='Version' type='u' access='read'/>
    <property name='Status' type='s' access='read'/>
    <property name='TextDirection' type='s' access='read'/>
    <property name='IconThemePath' type='as' access='read'/>
    <method name='GetLayout'>
        <arg direction='in' type='i'/><arg direction='in' type='i'/><arg direction='in' type='as'/>
        <arg direction='out' type='u'/><arg direction='out' type='(ia{sv}av)'/>
    </method>
    <method name='GetGroupProperties'>
        <arg direction='in' type='ai'/><arg direction='in' type='as'/><arg direction='out' type='a(ia{sv})'/>
    </method>
    <method name='GetProperty'>
        <arg direction='in' type='i'/><arg direction='in' type='s'/><arg direction='out' type='v'/>
    </method>
    <method name='AboutToShow'><arg direction='in' type='i'/><arg direction='out' type='b'/></method>
    <method name='AboutToShowGroup'>
        <arg direction='in' type='ai'/><arg direction='out' type='ai'/><arg direction='out' type='ai'/>
    </method>
    <method name='Event'>
        <arg direction='in' type='i'/><arg direction='in' type='s'/><arg direction='in' type='v'/><arg direction='in' type='u'/>
    </method>
    <method name='EventGroup'><arg direction='in' type='a(isvu)'/><arg direction='out' type='ai'/></method>
</interface></node>
)";

using Variant = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
using Node = std::unique_ptr<GDBusNodeInfo, decltype(&g_dbus_node_info_unref)>;

struct Configuration {
    std::string title;
    std::vector<std::string> labels;
    std::vector<guchar> argb;
    int width = 0;
    int height = 0;
};

bool configure(std::string_view source, Configuration &configuration) {
    std::vector<std::string> lines;
    while (true) {
        const auto stop = source.find('\n');
        lines.emplace_back(source.substr(0, stop));
        if (lines.size() > NILWV_TRAY_MAX_ENTRIES + 2) return false;
        if (stop == std::string_view::npos) break;
        source.remove_prefix(stop + 1);
    }
    if (lines.size() < 3 || lines[0].empty() || lines[0].size() > 192 || lines[2].empty()) return false;
    auto no_controls = [](const std::string &text) {
        return std::none_of(text.begin(), text.end(), [](unsigned char character) {
            return character < 32 || character == 127;
        });
    };
    if (!no_controls(lines[0])) return false;
    for (auto row = lines.begin() + 2; row != lines.end(); ++row)
        if (row->size() > 192 || !no_controls(*row)) return false;
    if (lines[1].empty() || lines[1].size() > 12000 || lines[1].size() % 4 != 0 ||
        lines[1].find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=")
            != std::string::npos) return false;

    gsize size = 0;
    std::unique_ptr<guchar, decltype(&g_free)> png(g_base64_decode(lines[1].c_str(), &size), g_free);
    if (!png || size < 24 || std::memcmp(png.get(), "\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16) != 0) return false;
    const auto width = (static_cast<unsigned>(png.get()[16]) << 24) |
        (static_cast<unsigned>(png.get()[17]) << 16) | (png.get()[18] << 8) | png.get()[19];
    const auto height = (static_cast<unsigned>(png.get()[20]) << 24) |
        (static_cast<unsigned>(png.get()[21]) << 16) | (png.get()[22] << 8) | png.get()[23];
    if (width == 0 || width > 64 || height == 0 || height > 64) return false;

    std::unique_ptr<GdkPixbufLoader, decltype(&g_object_unref)> loader(
        gdk_pixbuf_loader_new_with_type("png", nullptr), g_object_unref);
    if (!loader) return false;
    const auto written = gdk_pixbuf_loader_write(loader.get(), png.get(), size, nullptr);
    const auto closed = gdk_pixbuf_loader_close(loader.get(), nullptr);
    auto *image = written && closed ? gdk_pixbuf_loader_get_pixbuf(loader.get()) : nullptr;
    if (!image || gdk_pixbuf_get_width(image) != static_cast<int>(width) ||
        gdk_pixbuf_get_height(image) != static_cast<int>(height)) return false;
    const auto channels = gdk_pixbuf_get_n_channels(image);
    if (channels != 3 && channels != 4) return false;
    const auto stride = gdk_pixbuf_get_rowstride(image);
    const auto *pixels = gdk_pixbuf_read_pixels(image);
    configuration.argb.reserve(width * height * 4);
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            const auto *pixel = pixels + y * stride + x * channels;
            configuration.argb.insert(configuration.argb.end(),
                {channels == 4 ? pixel[3] : static_cast<guchar>(255), pixel[0], pixel[1], pixel[2]});
        }
    }
    configuration.width = static_cast<int>(width);
    configuration.height = static_cast<int>(height);
    configuration.title = std::move(lines[0]);
    configuration.labels.assign(std::make_move_iterator(lines.begin() + 2), std::make_move_iterator(lines.end()));
    return true;
}

std::string session_address() {
    if (const auto *address = g_getenv("DBUS_SESSION_BUS_ADDRESS"); address && *address) return address;
    const std::unique_ptr<char, decltype(&g_free)> path(g_build_filename(g_get_user_runtime_dir(), "bus", nullptr), g_free);
    if (!g_file_test(path.get(), G_FILE_TEST_EXISTS)) return {};
    const std::unique_ptr<char, decltype(&g_free)> escaped(g_dbus_address_escape_value(path.get()), g_free);
    return std::string("unix:path=") + escaped.get();
}

class StatusNotifierTray final : public DesktopTray, public std::enable_shared_from_this<StatusNotifierTray> {
    struct Watcher {
        const char *interface;
        std::string owner;
        guint watch = 0;
        bool host = false;
        bool registered = false;
        bool probing = false;
        bool registering = false;
        gint64 retry_after = 0;
        unsigned probe_generation = 0;
    };
    struct Request {
        std::weak_ptr<StatusNotifierTray> tray;
        std::size_t watcher = 0;
        std::string owner;
        unsigned generation = 0;
    };
    struct Activation {
        std::int64_t action = 0;
        std::string token;
    };
    using Weak = std::weak_ptr<StatusNotifierTray>;

    Configuration config_;
    std::string service_;
    std::array<Watcher, 2> watchers_{{{kde_watcher, {}}, {fd_watcher, {}}}};
    GCancellable *cancel_ = g_cancellable_new();
    GDBusConnection *bus_ = nullptr;
    Node item_{nullptr, g_dbus_node_info_unref};
    Node menu_{nullptr, g_dbus_node_info_unref};
    std::array<guint, 3> objects_{};
    guint name_ = 0, signal_ = 0, tick_ = 0;
    bool name_owned_ = false;
    std::array<Activation, 32> actions_{};
    std::size_t next_ = 0, size_ = 0;
    std::string token_, token_sender_, presentation_token_;
    gint64 token_deadline_ = 0;

public:
    explicit StatusNotifierTray(Configuration config) : config_(std::move(config)) {
        static std::atomic<unsigned> sequence{0};
        service_ = "org.freedesktop.StatusNotifierItem-" + std::to_string(getpid()) + "-" +
            std::to_string(++sequence);
    }

    ~StatusNotifierTray() override {
        g_cancellable_cancel(cancel_);
        if (tick_) g_source_remove(tick_);
        if (signal_) g_dbus_connection_signal_unsubscribe(bus_, signal_);
        for (const auto &watcher : watchers_) if (watcher.watch) g_bus_unwatch_name(watcher.watch);
        if (name_) g_bus_unown_name(name_);
        if (bus_) {
            for (auto object : objects_) if (object) g_dbus_connection_unregister_object(bus_, object);
            g_dbus_connection_close(bus_, nullptr, nullptr, nullptr);
            g_object_unref(bus_);
        }
        g_object_unref(cancel_);
    }

    void start(const std::string &address) {
        auto request = std::make_unique<Weak>(weak_from_this());
        g_dbus_connection_new_for_address(address.c_str(),
            static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                              G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
            nullptr, cancel_, connected, request.release());
    }

    bool available() const noexcept override {
        return name_owned_ && bus_ && !g_dbus_connection_is_closed(bus_) &&
            std::any_of(watchers_.begin(), watchers_.end(), [](const Watcher &watcher) {
                return watcher.host && watcher.registered;
            });
    }

    std::int64_t take_action() noexcept override {
        if (!size_) return 0;
        auto &activation = actions_[next_];
        const auto action = activation.action;
        presentation_token_ = std::move(activation.token);
        next_ = (next_ + 1) % actions_.size();
        --size_;
        return action;
    }

    std::string take_activation_token() noexcept override {
        return std::exchange(presentation_token_, {});
    }

private:
    static void delete_weak(gpointer data) noexcept { delete static_cast<Weak *>(data); }

    static std::shared_ptr<StatusNotifierTray> retained(gpointer data) noexcept {
        return static_cast<Weak *>(data)->lock();
    }

    static void connected(GObject *, GAsyncResult *result, gpointer data) noexcept {
        std::unique_ptr<Weak> held(static_cast<Weak *>(data));
        auto *bus = g_dbus_connection_new_for_address_finish(result, nullptr);
        if (!bus) return;
        if (auto tray = held->lock()) {
            tray->bus_ = bus;
            try { tray->publish(); } catch (...) { tray->name_owned_ = false; }
        } else {
            g_dbus_connection_close(bus, nullptr, nullptr, nullptr);
            g_object_unref(bus);
        }
    }

    void publish() {
        const std::string xml = std::string("<node><interface name='") + kde_item +
            "'><property name='WindowId' type='i' access='read'/>" + item_members +
            "</interface><interface name='" + fd_item +
            "'><property name='WindowId' type='u' access='read'/>" + item_members + "</interface></node>";
        item_.reset(g_dbus_node_info_new_for_xml(xml.c_str(), nullptr));
        menu_.reset(g_dbus_node_info_new_for_xml(menu_xml, nullptr));
        if (!item_ || !menu_) return;
        static const GDBusInterfaceVTable item_methods{item_call, item_property, nullptr, {nullptr}};
        static const GDBusInterfaceVTable menu_methods{menu_call, menu_property, nullptr, {nullptr}};
        auto register_object = [&](const gchar *path, GDBusInterfaceInfo *interface,
                                   const GDBusInterfaceVTable *methods) {
            auto data = std::make_unique<Weak>(weak_from_this());
            const auto id = g_dbus_connection_register_object(bus_, path, interface,
                methods, data.get(), delete_weak, nullptr);
            if (id) data.release();
            return id;
        };
        objects_[0] = register_object(item_path, item_->interfaces[0], &item_methods);
        objects_[1] = register_object(item_path, item_->interfaces[1], &item_methods);
        objects_[2] = register_object(menu_path, menu_->interfaces[0], &menu_methods);
        if (std::find(objects_.begin(), objects_.end(), 0) != objects_.end()) return;
        name_ = g_bus_own_name_on_connection(bus_, service_.c_str(), G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
            acquired, lost, new Weak(weak_from_this()), delete_weak);
        for (auto &watcher : watchers_)
            watcher.watch = g_bus_watch_name_on_connection(bus_, watcher.interface, G_BUS_NAME_WATCHER_FLAGS_NONE,
                watcher_appeared, watcher_disappeared, new Weak(weak_from_this()), delete_weak);
        signal_ = g_dbus_connection_signal_subscribe(bus_, nullptr, nullptr, nullptr, watcher_path, nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE, watcher_signal, new Weak(weak_from_this()), delete_weak);
        tick_ = g_timeout_add_seconds_full(G_PRIORITY_DEFAULT, 1, refresh_timer,
            new Weak(weak_from_this()), delete_weak);
    }

    static void acquired(GDBusConnection *, const gchar *, gpointer data) noexcept {
        if (auto tray = retained(data)) {
            tray->name_owned_ = true;
            try { tray->register_item(); } catch (...) { tray->name_owned_ = false; }
        }
    }

    static void lost(GDBusConnection *, const gchar *, gpointer data) noexcept {
        if (auto tray = retained(data)) tray->name_owned_ = false;
    }

    static void watcher_appeared(GDBusConnection *, const gchar *name, const gchar *owner, gpointer data) noexcept {
        const auto held = retained(data);
        if (!held) return;
        auto &tray = *held;
        try {
            for (std::size_t index = 0; index < tray.watchers_.size(); ++index) {
                auto &watcher = tray.watchers_[index];
                if (std::strcmp(watcher.interface, name) != 0) continue;
                watcher.owner = owner;
                tray.probe(index);
            }
        } catch (...) {}
    }

    static void watcher_disappeared(GDBusConnection *, const gchar *name, gpointer data) noexcept {
        const auto held = retained(data);
        if (!held) return;
        auto &tray = *held;
        for (auto &watcher : tray.watchers_) {
            if (std::strcmp(watcher.interface, name) != 0) continue;
            watcher.owner.clear();
            watcher.host = watcher.registered = watcher.probing = watcher.registering = false;
            watcher.retry_after = 0;
            ++watcher.probe_generation;
        }
        try { tray.register_item(); } catch (...) {}
    }

    static void watcher_signal(GDBusConnection *, const gchar *sender, const gchar *,
        const gchar *interface, const gchar *member, GVariant *parameters, gpointer data) noexcept {
        const auto held = retained(data);
        if (!held) return;
        auto &tray = *held;
        try {
            for (std::size_t index = 0; index < tray.watchers_.size(); ++index) {
                auto &watcher = tray.watchers_[index];
                if (!sender || watcher.owner != sender) continue;
                if (std::strcmp(interface, watcher.interface) == 0) {
                    if (std::strcmp(member, "StatusNotifierHostUnregistered") == 0)
                        tray.mark_host_lost(watcher);
                    tray.probe(index);
                } else if (std::strcmp(interface, "org.freedesktop.DBus.Properties") == 0 &&
                           std::strcmp(member, "PropertiesChanged") == 0 &&
                           g_variant_is_of_type(parameters, G_VARIANT_TYPE("(sa{sv}as)"))) {
                    const char *changed_interface = nullptr;
                    g_variant_get_child(parameters, 0, "&s", &changed_interface);
                    if (std::strcmp(changed_interface, watcher.interface) != 0) continue;
                    const Variant changes(g_variant_get_child_value(parameters, 1), g_variant_unref);
                    gboolean ready = TRUE;
                    if (g_variant_lookup(changes.get(), "IsStatusNotifierHostRegistered", "b", &ready) && !ready)
                        tray.mark_host_lost(watcher);
                    tray.probe(index);
                }
            }
        } catch (...) {}
    }

    static gboolean refresh_timer(gpointer data) noexcept {
        const auto held = retained(data);
        if (!held) return G_SOURCE_REMOVE;
        auto &tray = *held;
        try {
            for (std::size_t index = 0; index < tray.watchers_.size(); ++index) tray.probe(index);
        } catch (...) {}
        return G_SOURCE_CONTINUE;
    }

    void mark_host_lost(Watcher &watcher) noexcept {
        watcher.host = false;
        watcher.probing = false;
        ++watcher.probe_generation;
    }

    void probe(std::size_t index) {
        auto &watcher = watchers_[index];
        if (watcher.owner.empty() || watcher.probing || g_dbus_connection_is_closed(bus_)) return;
        auto request = std::make_unique<Request>(Request {
            weak_from_this(), index, watcher.owner, watcher.probe_generation});
        watcher.probing = true;
        g_dbus_connection_call(bus_, watcher.owner.c_str(), watcher_path, "org.freedesktop.DBus.Properties",
            "Get", g_variant_new("(ss)", watcher.interface, "IsStatusNotifierHostRegistered"),
            G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 850, cancel_, probed, request.release());
    }

    static void probed(GObject *object, GAsyncResult *result, gpointer data) noexcept {
        std::unique_ptr<Request> request(static_cast<Request *>(data));
        const Variant reply(g_dbus_connection_call_finish(G_DBUS_CONNECTION(object), result, nullptr), g_variant_unref);
        auto tray = request->tray.lock();
        if (!tray) return;
        auto &watcher = tray->watchers_[request->watcher];
        if (watcher.owner != request->owner || watcher.probe_generation != request->generation) return;
        watcher.probing = false;
        watcher.host = false;
        if (reply) {
            const Variant boxed(g_variant_get_child_value(reply.get(), 0), g_variant_unref);
            const Variant value(g_variant_get_variant(boxed.get()), g_variant_unref);
            watcher.host = g_variant_is_of_type(value.get(), G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(value.get());
        }
        try { tray->register_item(); } catch (...) {}
    }

    void register_item() {
        if (!name_owned_ || g_dbus_connection_is_closed(bus_) || available()) return;
        if (std::any_of(watchers_.begin(), watchers_.end(), [](const Watcher &watcher) { return watcher.registering; })) return;
        for (std::size_t index = 0; index < watchers_.size(); ++index) {
            auto &watcher = watchers_[index];
            if (!watcher.host || g_get_monotonic_time() < watcher.retry_after) continue;
            auto request = std::make_unique<Request>(Request{weak_from_this(), index, watcher.owner});
            watcher.registering = true;
            g_dbus_connection_call(bus_, watcher.owner.c_str(), watcher_path, watcher.interface,
                "RegisterStatusNotifierItem", g_variant_new("(s)", service_.c_str()), G_VARIANT_TYPE("()"),
                G_DBUS_CALL_FLAGS_NO_AUTO_START, 850, cancel_, registered, request.release());
            return;
        }
    }

    static void registered(GObject *object, GAsyncResult *result, gpointer data) noexcept {
        std::unique_ptr<Request> request(static_cast<Request *>(data));
        const Variant reply(g_dbus_connection_call_finish(G_DBUS_CONNECTION(object), result, nullptr), g_variant_unref);
        if (auto tray = request->tray.lock()) {
            auto &watcher = tray->watchers_[request->watcher];
            if (watcher.owner == request->owner) {
                watcher.registering = false;
                watcher.registered = static_cast<bool>(reply);
                if (!reply) {
                    watcher.retry_after = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
                    try { tray->register_item(); } catch (...) {}
                }
            }
        }
    }

    bool valid_row(gint32 row) const noexcept {
        return row >= 0 && static_cast<std::size_t>(row) <= config_.labels.size();
    }

    void activate(gint32 row, const char *sender) noexcept {
        if (!available() || row <= 0 || !valid_row(row) || config_.labels[row - 1].empty() ||
            size_ == actions_.size()) return;
        auto &action = actions_[(next_ + size_) % actions_.size()];
        action.action = row;
        action.token.clear();
        if (sender && token_sender_ == sender) {
            if (g_get_monotonic_time() < token_deadline_) action.token = std::move(token_);
            token_.clear();
            token_sender_.clear();
        }
        ++size_;
    }

    void activation_token(const char *sender, const char *token) {
        if (!available() || !sender || !token || strnlen(token, 1025) > 1024) return;
        token_ = token;
        token_sender_ = sender;
        token_deadline_ = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
    }

    GVariant *icon(bool present) const {
        GVariantBuilder pixels;
        g_variant_builder_init(&pixels, G_VARIANT_TYPE("a(iiay)"));
        if (present)
            g_variant_builder_add(&pixels, "(ii@ay)", config_.width, config_.height,
                g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, config_.argb.data(), config_.argb.size(), 1));
        return g_variant_builder_end(&pixels);
    }

    static GVariant *item_property(GDBusConnection *, const gchar *, const gchar *,
        const gchar *interface, const gchar *name, GError **, gpointer data) noexcept {
        const auto held = retained(data);
        if (!held) return nullptr;
        const auto &tray = *held;
        const std::string_view key(name);
        if (key == "Category") return g_variant_new_string("ApplicationStatus");
        if (key == "Id" || key == "Title") return g_variant_new_string(tray.config_.title.c_str());
        if (key == "Status") return g_variant_new_string("Active");
        if (key == "WindowId") return std::strcmp(interface, kde_item) == 0
            ? g_variant_new_int32(0) : g_variant_new_uint32(0);
        if (key == "ItemIsMenu") return g_variant_new_boolean(false);
        if (key == "Menu") return g_variant_new_object_path(menu_path);
        if (key == "ToolTip") return g_variant_new("(s@a(iiay)ss)", "", tray.icon(true), tray.config_.title.c_str(), "");
        if (key == "IconPixmap") return tray.icon(true);
        if (key == "OverlayIconPixmap" || key == "AttentionIconPixmap") return tray.icon(false);
        return g_variant_new_string("");
    }

    static void item_call(GDBusConnection *, const gchar *sender, const gchar *, const gchar *,
        const gchar *method, GVariant *parameters, GDBusMethodInvocation *invocation, gpointer data) noexcept {
        if (auto tray = retained(data)) {
            if (std::strcmp(method, "Activate") == 0) tray->activate(1, sender);
            else if (std::strcmp(method, "ProvideXdgActivationToken") == 0) {
                const char *token = nullptr;
                g_variant_get(parameters, "(&s)", &token);
                try { tray->activation_token(sender, token); } catch (...) {}
            }
        }
        g_dbus_method_invocation_return_value(invocation, nullptr);
    }

    static GVariant *menu_property(GDBusConnection *, const gchar *, const gchar *,
        const gchar *, const gchar *name, GError **, gpointer) noexcept {
        const std::string_view key(name);
        if (key == "Version") return g_variant_new_uint32(3);
        if (key == "TextDirection") return g_variant_new_string("ltr");
        if (key == "IconThemePath") return g_variant_new_strv(nullptr, 0);
        return g_variant_new_string("normal");
    }

    GVariant *property(gint32 row, std::string_view name) const {
        if (row == 0 && name == "children-display") return g_variant_new_string("submenu");
        if (row <= 0 || !valid_row(row)) return nullptr;
        const auto &label = config_.labels[row - 1];
        if (name == "type") return g_variant_new_string(label.empty() ? "separator" : "standard");
        if (name == "label" && !label.empty()) return g_variant_new_string(label.c_str());
        if (name == "enabled" || name == "visible") return g_variant_new_boolean(true);
        return nullptr;
    }

    GVariant *properties(gint32 row, GVariant *names) const {
        GVariantBuilder fields;
        g_variant_builder_init(&fields, G_VARIANT_TYPE("a{sv}"));
        if (g_variant_n_children(names) == 0) {
            for (const auto *name : {"children-display", "type", "label", "enabled", "visible"})
                if (auto *value = property(row, name)) g_variant_builder_add(&fields, "{sv}", name, value);
        } else {
            GVariantIter wanted;
            g_variant_iter_init(&wanted, names);
            const char *name = nullptr;
            while (g_variant_iter_next(&wanted, "&s", &name))
                if (auto *value = property(row, name)) g_variant_builder_add(&fields, "{sv}", name, value);
        }
        return g_variant_builder_end(&fields);
    }

    GVariant *layout(gint32 row, gint32 levels, GVariant *names) const {
        GVariantBuilder children;
        g_variant_builder_init(&children, G_VARIANT_TYPE("av"));
        if (row == 0 && levels != 0)
            for (gint32 index = 1; valid_row(index); ++index)
                g_variant_builder_add(&children, "v", layout(index, 0, names));
        return g_variant_new("(i@a{sv}@av)", row, properties(row, names), g_variant_builder_end(&children));
    }

    bool menu_event(GVariant *parameters, const char *sender) noexcept {
        gint32 row = 0;
        const char *event = nullptr;
        g_variant_get_child(parameters, 0, "i", &row);
        g_variant_get_child(parameters, 1, "&s", &event);
        if (std::strcmp(event, "clicked") == 0) activate(row, sender);
        return valid_row(row);
    }

    static void menu_call(GDBusConnection *, const gchar *sender, const gchar *, const gchar *,
        const gchar *method, GVariant *parameters, GDBusMethodInvocation *invocation, gpointer data) noexcept {
        const auto held = retained(data);
        if (!held) {
            g_dbus_method_invocation_return_dbus_error(invocation, "org.freedesktop.DBus.Error.Disconnected", "The tray has closed");
            return;
        }
        auto &tray = *held;
        const std::string_view call(method);
        GVariant *response = nullptr;
        if (call == "GetLayout") {
            gint32 row = 0, levels = 0;
            g_variant_get_child(parameters, 0, "i", &row);
            g_variant_get_child(parameters, 1, "i", &levels);
            if (tray.valid_row(row)) {
                const Variant names(g_variant_get_child_value(parameters, 2), g_variant_unref);
                response = g_variant_new("(u@(ia{sv}av))", 1u, tray.layout(row, levels, names.get()));
            } else {
                g_dbus_method_invocation_return_dbus_error(invocation, "com.canonical.dbusmenu.Error.InvalidMenuItem", "No such tray entry");
                return;
            }
        } else if (call == "GetProperty") {
            gint32 row = 0;
            const char *name = nullptr;
            g_variant_get(parameters, "(i&s)", &row, &name);
            if (auto *value = tray.property(row, name)) response = g_variant_new("(v)", value);
            else {
                g_dbus_method_invocation_return_dbus_error(invocation, "com.canonical.dbusmenu.Error.InvalidProperty", "No such tray property");
                return;
            }
        } else if (call == "GetGroupProperties") {
            const Variant ids(g_variant_get_child_value(parameters, 0), g_variant_unref);
            const Variant names(g_variant_get_child_value(parameters, 1), g_variant_unref);
            GVariantBuilder rows;
            g_variant_builder_init(&rows, G_VARIANT_TYPE("a(ia{sv})"));
            if (g_variant_n_children(ids.get()) == 0) {
                for (gint32 row = 0; tray.valid_row(row); ++row)
                    g_variant_builder_add(&rows, "(i@a{sv})", row, tray.properties(row, names.get()));
            } else {
                GVariantIter iteration;
                g_variant_iter_init(&iteration, ids.get());
                gint32 row = 0;
                while (g_variant_iter_next(&iteration, "i", &row))
                    if (tray.valid_row(row)) g_variant_builder_add(&rows, "(i@a{sv})", row, tray.properties(row, names.get()));
            }
            response = g_variant_new("(@a(ia{sv}))", g_variant_builder_end(&rows));
        } else if (call == "AboutToShow") {
            response = g_variant_new("(b)", false);
        } else if (call == "AboutToShowGroup") {
            const Variant ids(g_variant_get_child_value(parameters, 0), g_variant_unref);
            GVariantBuilder invalid;
            g_variant_builder_init(&invalid, G_VARIANT_TYPE("ai"));
            GVariantIter iteration;
            g_variant_iter_init(&iteration, ids.get());
            gint32 row = 0;
            while (g_variant_iter_next(&iteration, "i", &row))
                if (!tray.valid_row(row)) g_variant_builder_add(&invalid, "i", row);
            response = g_variant_new("(@ai@ai)", g_variant_new_array(G_VARIANT_TYPE_INT32, nullptr, 0),
                                     g_variant_builder_end(&invalid));
        } else if (call == "Event") {
            tray.menu_event(parameters, sender);
        } else if (call == "EventGroup") {
            const Variant events(g_variant_get_child_value(parameters, 0), g_variant_unref);
            GVariantBuilder invalid;
            g_variant_builder_init(&invalid, G_VARIANT_TYPE("ai"));
            GVariantIter iteration;
            g_variant_iter_init(&iteration, events.get());
            while (GVariant *entry = g_variant_iter_next_value(&iteration)) {
                const Variant held(entry, g_variant_unref);
                if (!tray.menu_event(entry, sender)) {
                    gint32 row = 0;
                    g_variant_get_child(entry, 0, "i", &row);
                    g_variant_builder_add(&invalid, "i", row);
                }
            }
            response = g_variant_new("(@ai)", g_variant_builder_end(&invalid));
        }
        g_dbus_method_invocation_return_value(invocation, response);
    }
};

} // namespace

std::shared_ptr<DesktopTray> create_desktop_tray(const std::string &description, std::string &error) {
    Configuration config;
    if (!configure(description, config)) {
        error = "Invalid desktop tray title, PNG icon or menu";
        return {};
    }
    const auto address = session_address();
    if (address.empty()) {
        error = "No desktop session bus is available";
        return {};
    }
    auto tray = std::make_shared<StatusNotifierTray>(std::move(config));
    tray->start(address);
    return tray;
}

} // namespace nilwebview
