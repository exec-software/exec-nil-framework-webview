// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
// GTK4 / WebKitGTK 6 only. Message provenance is deliberately unavailable.
#include "provider_shared.hpp"
#include "client_chrome_linux.hpp"
#include "desktop_tray_linux.hpp"
#include "graphics_linux.hpp"
#include "isolated_preview_linux.hpp"
#include "portal_screenshot_linux.hpp"
#include "named_screenshot_linux.hpp"
#include "web_inspector_linux.hpp"
#include "spell_menu_linux.hpp"
#include "nilwebview/preview_v1.h"
#include "nilwebview/screenshot_v1.h"
#include "nilwebview/named_screenshot_v1.h"
#include "nilwebview/tray_v1.h"
#include "nilwebview/window_control_v1.h"
#include "nilwebview/microphone_v1.h"
#include "nilwebview/spelling_v1.h"
#include "nilwebview/clipboard_v1.h"
#include "nilwebview/graphics_v1.h"
#include "nilwebview/gtk4_v1.h"
#include <gtk/gtk.h>
#if defined(GDK_WINDOWING_X11) && defined(NILWV_HAVE_X11)
#include <X11/Xatom.h>
#include <gdk/x11/gdkx.h>
#endif
#include <webkit/webkit.h>
#include <jsc/jsc.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
using namespace nilwebview;
struct LinuxContext;
enum class MicrophoneRenewal { idle, pending, confirmed };

#if defined(NILWV_TEST_MOCK_CAPTURE) && defined(NILWV_TEST_MICROPHONE_SESSION_MS)
static_assert(NILWV_TEST_MICROPHONE_SESSION_MS >= 1000 &&
              NILWV_TEST_MICROPHONE_SESSION_MS <= NILWV_MICROPHONE_SESSION_MS);
constexpr auto session_microphone_duration = std::chrono::milliseconds(NILWV_TEST_MICROPHONE_SESSION_MS);
#else
constexpr auto session_microphone_duration = std::chrono::milliseconds(NILWV_MICROPHONE_SESSION_MS);
#endif

// Revoking this provider must never replace the desktop selection. GDK learns
// about an external owner's write asynchronously, on both X11 and Wayland.
struct NilwvClipboardText {
    GdkContentProvider parent;
    char *contents;
};

struct NilwvClipboardTextClass {
    GdkContentProviderClass parent;
};

G_DEFINE_TYPE(NilwvClipboardText, nilwv_clipboard_text, GDK_TYPE_CONTENT_PROVIDER)

void nilwv_clipboard_text_init(NilwvClipboardText *) {}

void nilwv_clipboard_text_class_init(NilwvClipboardTextClass *klass) {
    G_OBJECT_CLASS(klass)->finalize = [](GObject *object) {
        auto *text = reinterpret_cast<NilwvClipboardText *>(object);
        g_free(text->contents);
        G_OBJECT_CLASS(nilwv_clipboard_text_parent_class)->finalize(object);
    };
    auto *provider_class = GDK_CONTENT_PROVIDER_CLASS(klass);
    provider_class->ref_formats = [](GdkContentProvider *) {
        return gdk_content_formats_new_for_gtype(G_TYPE_STRING);
    };
    provider_class->get_value = [](GdkContentProvider *provider, GValue *value, GError **error) -> gboolean {
        if (!G_VALUE_HOLDS_STRING(value)) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Clipboard content is text");
            return false;
        }
        const auto *text = reinterpret_cast<NilwvClipboardText *>(provider);
        g_value_set_string(value, text->contents ? text->contents : "");
        return true;
    };
}

void cancel_download(WebKitNetworkSession *, WebKitDownload *download, gpointer) noexcept {
    // WebKit's unhandled default writes to the personal Downloads directory.
    // Downloads are outside this ABI; cancel before a destination is selected.
    webkit_download_cancel(download);
}

struct LinuxWindow final : nilwebview::Window {
    std::weak_ptr<LinuxContext> context;
    GtkWindow *shell = nullptr;
    GtkOverlay *overlay = nullptr;
    int minimum_width = 0;
    int minimum_height = 0;
    WebKitWebView *view = nullptr;
    WebKitUserContentManager *manager = nullptr;
    GtkCssProvider *transparent_style = nullptr;
    GdkRGBA original_background{};
    GWeakRef clipboard_content;
    std::unique_ptr<ClientChrome> client_chrome;
    std::unique_ptr<WebInspector> inspector;
    std::unique_ptr<SpellMenu> spelling;
    std::unique_ptr<IsolatedPreview> preview;
    PortalScreenshot screenshot;
    NamedScreenshot named_screenshot;
    GtkFileChooserNative *chooser_dialog = nullptr;
    GCancellable *script_cancel = nullptr;
    GCancellable *fragment_cancel = nullptr;
    std::int64_t fragment_dispatch_operation = 0;
    std::int64_t script_operation = 0;
    std::int64_t navigation_operation = 0;
    std::int64_t chooser_operation = 0;
    std::int64_t presentation_generation = 1;
    void withdraw_presentation() noexcept {
        if (presentation_generation > 0)
            presentation_generation = presentation_generation < std::numeric_limits<std::int64_t>::max()
                ? presentation_generation + 1 : 0;
    }
    bool initializing = true;
    bool initial_policy = false;
    bool policy_cancelled = false;
    bool load_started = false;
    bool fragment_navigation = false;
    bool fragment_dispatch_complete = false;
    bool stopped = false;
    bool close_on_owner_hide = false;
    bool watch_modal_children = false;
    std::string requested_uri;
    std::string microphone_uri;
    Clock::time_point microphone_deadline;
    std::chrono::milliseconds microphone_duration{NILWV_MICROPHONE_RECORD_MS};
    std::int64_t microphone_state = NILWV_MICROPHONE_IDLE;
    std::int64_t microphone_presentation = 0;
    std::vector<std::pair<std::weak_ptr<LinuxWindow>, std::int64_t>> microphone_owners;
    bool microphone_capturing = false;
    MicrophoneRenewal microphone_renewal = MicrophoneRenewal::idle;

    LinuxWindow() { g_weak_ref_init(&clipboard_content, nullptr); }

    bool has_microphone_lease() const noexcept {
        return microphone_state == NILWV_MICROPHONE_ARMED || microphone_state == NILWV_MICROPHONE_GRANTED;
    }
    std::int64_t current_presentation() const noexcept {
        if (!shell || !gtk_widget_get_mapped(GTK_WIDGET(shell))) return 0;
        auto *surface = gtk_native_get_surface(GTK_NATIVE(shell));
        return GDK_IS_TOPLEVEL(surface) && gdk_surface_get_mapped(surface) &&
               !(gdk_toplevel_get_state(GDK_TOPLEVEL(surface)) & GDK_TOPLEVEL_STATE_MINIMIZED)
            ? presentation_generation : 0;
    }
    bool microphone_owners_current() const noexcept {
        if (!microphone_presentation || current_presentation() != microphone_presentation) return false;
        auto *ancestor = gtk_window_get_transient_for(shell);
        for (const auto &[weak, presentation] : microphone_owners) {
            const auto owner = weak.lock();
            if (!owner || owner->failed || !ancestor || ancestor != owner->shell ||
                owner->current_presentation() != presentation) return false;
            ancestor = gtk_window_get_transient_for(ancestor);
        }
        return !ancestor;
    }
    bool microphone_document_visible() const noexcept {
        if (!view || !shell || !gtk_widget_get_mapped(GTK_WIDGET(shell)) || webkit_web_view_is_loading(view))
            return false;
        auto *surface = gtk_native_get_surface(GTK_NATIVE(shell));
        const auto *uri = webkit_web_view_get_uri(view);
        return surface && GDK_IS_TOPLEVEL(surface) &&
               !(gdk_toplevel_get_state(GDK_TOPLEVEL(surface)) & GDK_TOPLEVEL_STATE_MINIMIZED) &&
               uri && microphone_uri == uri;
    }
    void invalidate_microphone_lease() noexcept {
        microphone_uri.clear();
        microphone_presentation = 0;
        microphone_owners.clear();
        microphone_capturing = false;
        microphone_renewal = MicrophoneRenewal::idle;
        microphone_state = NILWV_MICROPHONE_ENDED;
    }
    void revoke_microphone() noexcept {
        const bool revoke = has_microphone_lease() && view;
        invalidate_microphone_lease();
        if (revoke) {
            if (webkit_web_view_get_microphone_capture_state(view) != WEBKIT_MEDIA_CAPTURE_STATE_NONE)
                webkit_web_view_set_microphone_capture_state(view, WEBKIT_MEDIA_CAPTURE_STATE_NONE);
            webkit_settings_set_enable_media_stream(webkit_web_view_get_settings(view), FALSE);
        }
    }
    void check_microphone() noexcept {
        if (has_microphone_lease() && (Clock::now() >= microphone_deadline || !microphone_document_visible() ||
                                      (microphone_presentation && !microphone_owners_current())))
            revoke_microphone();
    }
    bool active_renewable_microphone() const noexcept {
        return microphone_presentation && microphone_capturing && microphone_state == NILWV_MICROPHONE_GRANTED &&
               webkit_web_view_get_microphone_capture_state(view) == WEBKIT_MEDIA_CAPTURE_STATE_ACTIVE;
    }
    void observe_microphone_capture() noexcept {
        if (!microphone_presentation || microphone_state != NILWV_MICROPHONE_GRANTED || !view) return;
        const auto capture = webkit_web_view_get_microphone_capture_state(view);
        if (capture == WEBKIT_MEDIA_CAPTURE_STATE_ACTIVE) microphone_capturing = true;
        else if (capture == WEBKIT_MEDIA_CAPTURE_STATE_NONE && microphone_capturing) revoke_microphone();
    }

    void cancel_fragment_dispatch() noexcept {
        fragment_dispatch_operation = 0;
        if (fragment_cancel) {
            g_cancellable_cancel(fragment_cancel);
            g_object_unref(fragment_cancel);
            fragment_cancel = nullptr;
        }
    }
    void close_chooser_dialog() noexcept {
        auto *dialog = std::exchange(chooser_dialog, nullptr);
        chooser_operation = 0;
        if (dialog) {
            gtk_native_dialog_destroy(GTK_NATIVE_DIALOG(dialog));
            g_object_unref(dialog);
        }
    }
    void invalidate_screenshots() noexcept {
        screenshot.invalidate();
        named_screenshot.invalidate();
    }
    void cancel_native() noexcept {
        if (stopped) return;
        stopped = true;
        if (inspector) inspector->close();
        if (spelling) spelling->document_changed();
        if (preview) preview->cancel_observations();
        invalidate_screenshots();
        revoke_microphone();
        initial_policy = false;
        fragment_navigation = false;
        cancel_fragment_dispatch();
        close_chooser_dialog();
        if (script_cancel) g_cancellable_cancel(script_cancel);
        if (view) webkit_web_view_stop_loading(view);
    }
    void shutdown() noexcept {
        // Disposing the view stops its page's capture. Requesting a separate
        // asynchronous stop here queues a notification for the destroyed view.
        invalidate_microphone_lease();
        cancel_native();
        g_clear_object(&transparent_style);
        client_chrome.reset();
        inspector.reset();
        spelling.reset();
        preview.reset();
        if (manager) {
            webkit_user_content_manager_unregister_script_message_handler(manager, "nilwebview", nullptr);
            webkit_user_content_manager_remove_all_scripts(manager);
        }
        if (shell) {
            gtk_window_destroy(shell);
        } else if (view) {
            // The host owns the box. Consult the retained child instead of
            // keeping a pointer that could outlive its parent.
            auto *widget = GTK_WIDGET(view);
            auto *parent = gtk_widget_get_parent(widget);
            if (parent && GTK_IS_BOX(parent)) gtk_box_remove(GTK_BOX(parent), widget);
        }
        if (script_cancel) { g_object_unref(script_cancel); script_cancel = nullptr; }
        if (view) { g_object_unref(view); view = nullptr; }
        if (shell) { g_object_unref(shell); shell = nullptr; }
        if (manager) { g_object_unref(manager); manager = nullptr; }
    }
    ~LinuxWindow() override {
        shutdown();
        g_weak_ref_clear(&clipboard_content);
    }
};

struct LinuxContext final : Context {
    WebKitNetworkSession *network = nullptr;
    std::array<std::weak_ptr<LinuxWindow>, NILWV_MAX_WINDOWS> native_windows;
    std::shared_ptr<DesktopTray> tray;
    std::int64_t tray_window = 0;
    bool window_created = false;
    bool disable_acceleration = false;

    LinuxContext() : network(webkit_network_session_new_ephemeral()) {
        if (!network) throw std::runtime_error("WebKit ephemeral session creation failed");
        g_signal_connect(network, "download-started", G_CALLBACK(cancel_download), nullptr);
    }
    ~LinuxContext() override {
        tray.reset();
        if (network) g_object_unref(network);
    }
    void remember(const std::shared_ptr<LinuxWindow> &window) {
        for (auto &entry : native_windows) {
            if (entry.expired()) { entry = window; return; }
        }
        throw std::runtime_error("WebKit window inventory exhausted");
    }
    bool bind_microphone_presentation(LinuxWindow &window) const {
        const auto presentation = window.current_presentation();
        if (!presentation) return false;
        decltype(window.microphone_owners) owners;
        for (auto *ancestor = gtk_window_get_transient_for(window.shell); ancestor;
             ancestor = gtk_window_get_transient_for(ancestor)) {
            if (owners.size() == native_windows.size()) return false;
            bool matched = false;
            for (const auto &entry : native_windows) {
                const auto owner = entry.lock();
                if (!owner || owner->shell != ancestor || owner->failed || !live(owner)) continue;
                const auto visible = owner->current_presentation();
                if (!visible) return false;
                owners.emplace_back(owner, visible);
                matched = true;
                break;
            }
            if (!matched) return false;
        }
        window.microphone_owners = std::move(owners);
        window.microphone_presentation = presentation;
        return true;
    }
    void close_modal_children(const std::shared_ptr<LinuxWindow> &owner, bool before_capture_revoke = false) {
        for (const auto &entry : native_windows) {
            const auto child = entry.lock();
            if (!child || !live(child) || child->failed || !child->close_on_owner_hide || !child->shell ||
                gtk_window_get_transient_for(child->shell) != owner->shell) continue;
            if (before_capture_revoke && (!child->has_microphone_lease() || !child->microphone_document_visible())) continue;
            close_modal_children(child, before_capture_revoke);
            close_requested(child);
            // The caller can poll the close request and release the logical handle.
            // Native operations and callbacks must see a terminal view immediately.
            child->failed = true;
            child->operation = 0;
            child->operation_kind = Operation::none;
            if (tray_window == child->id) {
                tray.reset();
                tray_window = 0;
            }
            child->shutdown();
        }
    }
    void cancel_failed() noexcept {
        for (auto &entry : native_windows) {
            if (auto window = entry.lock()) {
                if (window->failed || fatal()) window->cancel_native();
                else {
                    window->check_microphone();
                    if (window->shell) {
                        window->screenshot.check(window->shell);
                        window->named_screenshot.check(window->shell);
                    }
                    if (window->preview) window->preview->check_observations();
                    if (window->chooser_dialog && window->operation != window->chooser_operation)
                        window->close_chooser_dialog();
                }
            }
        }
    }
};

bool process_main_thread() noexcept {
    return static_cast<pid_t>(syscall(SYS_gettid)) == getpid();
}

// A native engine allocation may precede this conversion; provider-owned text
// copies and retained events are always capped and UTF-8 checked.
bool copy_native(const char *value, std::string &out) {
    if (!value) { out.clear(); return true; }
    const auto length = strnlen(value, static_cast<std::size_t>(NILWV_MAX_TEXT_BYTES) + 1);
    if (length > NILWV_MAX_TEXT_BYTES) return false;
    std::string copy(value, length);
    if (!utf8(copy)) return false;
    out = std::move(copy);
    return true;
}

std::string native_detail(const GError *error, const char *fallback) {
    std::string text;
    if (error && copy_native(error->message, text) && !text.empty()) return text;
    return fallback;
}

bool copy_script_string(JSCValue *value, std::string &out,
                        std::uint64_t maximum = NILWV_MAX_TEXT_BYTES) {
    if (!value || !jsc_value_is_string(value)) return false;
    GBytes *bytes = jsc_value_to_string_as_bytes(value);
    if (!bytes) return false;
    std::unique_ptr<GBytes, decltype(&g_bytes_unref)> held(bytes, g_bytes_unref);
    gsize size = 0;
    const auto *data = static_cast<const char *>(g_bytes_get_data(bytes, &size));
    if (size > maximum || (!data && size)) return false;
    out.assign(data ? data : "", size);
    return utf8(out);
}

using WeakWindow = std::weak_ptr<LinuxWindow>;
void delete_signal_state(gpointer data, GClosure *) noexcept {
    delete static_cast<WeakWindow *>(data);
}

// Toolkit callbacks retain a weak window state, never a raw context pointer.
// Every handler catches allocation/validation failures before returning to C.
template <typename Function>
void callback(gpointer data, Function &&function) noexcept {
    auto window = static_cast<WeakWindow *>(data)->lock();
    if (!window) return;
    auto state = window->context.lock();
    if (!state || !state->owner_thread() || !state->live(window) || window->failed) return;
    try { function(*state, window); }
    catch (...) { state->callback_failed(); }
}

void connect_signal(gpointer object, const char *name, GCallback function,
                    const std::shared_ptr<LinuxWindow> &window) {
    auto state = std::make_unique<WeakWindow>(window);
    const auto id = g_signal_connect_data(object, name, function, state.get(), delete_signal_state,
                                         static_cast<GConnectFlags>(0));
    if (!id) throw std::runtime_error("WebKit signal connection failed");
    state.release();
}

void presentation_state_changed(GdkToplevel *surface, GParamSpec *, gpointer data) noexcept {
    callback(data, [&](LinuxContext &, const auto &window) {
        if (window->shell && gtk_native_get_surface(GTK_NATIVE(window->shell)) == GDK_SURFACE(surface) &&
            (gdk_toplevel_get_state(surface) & GDK_TOPLEVEL_STATE_MINIMIZED))
            window->withdraw_presentation();
    });
}

void window_mapped(GtkWidget *, gpointer data) noexcept {
    callback(data, [](LinuxContext &, const auto &window) {
        auto *surface = gtk_native_get_surface(GTK_NATIVE(window->shell));
        if (!GDK_IS_TOPLEVEL(surface) || g_object_get_data(G_OBJECT(surface), "nilwv-presentation-observer")) return;
        connect_signal(surface, "notify::state", G_CALLBACK(presentation_state_changed), window);
        g_object_set_data(G_OBJECT(surface), "nilwv-presentation-observer", GINT_TO_POINTER(1));
    });
}

void modal_owner_state_changed(GdkToplevel *surface, GParamSpec *, gpointer data) noexcept {
    callback(data, [&](LinuxContext &state, const auto &owner) {
        if (owner->shell && gtk_native_get_surface(GTK_NATIVE(owner->shell)) == GDK_SURFACE(surface) &&
            (gdk_toplevel_get_state(surface) & GDK_TOPLEVEL_STATE_MINIMIZED)) {
            owner->invalidate_screenshots();
            // GTK and the window manager can report the child first. Never replace
            // that child's immediate revocation with a later native destruction.
            state.close_modal_children(owner, true);
        }
    });
}

void observe_modal_owner_surface(const std::shared_ptr<LinuxWindow> &owner) {
    auto *surface = gtk_native_get_surface(GTK_NATIVE(owner->shell));
    if (!GDK_IS_TOPLEVEL(surface) || g_object_get_data(G_OBJECT(surface), "nilwv-modal-owner-observer")) return;
    connect_signal(surface, "notify::state", G_CALLBACK(modal_owner_state_changed), owner);
    g_object_set_data(G_OBJECT(surface), "nilwv-modal-owner-observer", GINT_TO_POINTER(1));
}

void modal_owner_mapped(GtkWidget *, gpointer data) noexcept {
    callback(data, [](LinuxContext &, const auto &owner) { observe_modal_owner_surface(owner); });
}

bool observe_modal_owner(LinuxContext &state, GtkWindow *shell) {
    for (const auto &entry : state.native_windows) {
        const auto owner = entry.lock();
        if (!owner || owner->shell != shell || owner->failed || !state.live(owner)) continue;
        if (!owner->watch_modal_children) {
            connect_signal(shell, "map", G_CALLBACK(modal_owner_mapped), owner);
            owner->watch_modal_children = true;
        }
        observe_modal_owner_surface(owner);
        return true;
    }
    return false;
}

// GtkFileChooserNative preserves the provider's GTK 4.0 compatibility.
G_GNUC_BEGIN_IGNORE_DEPRECATIONS
void chooser_dialog_response(GtkNativeDialog *dialog, int response, gpointer data) noexcept {
    callback(data, [&](LinuxContext &state, const auto &window) {
        if (!window->chooser_dialog || GTK_NATIVE_DIALOG(window->chooser_dialog) != dialog) return;
        const auto operation = window->chooser_operation;
        if (Clock::now() >= window->deadline) {
            window->close_chooser_dialog();
            state.selection_failed(window, operation, "Native selection timed out", NILWV_FAILURE_TIMEOUT);
            return;
        }
        if (response == GTK_RESPONSE_ACCEPT) {
            std::unique_ptr<GFile, decltype(&g_object_unref)> file(
                gtk_file_chooser_get_file(GTK_FILE_CHOOSER(dialog)), g_object_unref);
            std::unique_ptr<char, decltype(&g_free)> native_path(
                file ? g_file_get_path(file.get()) : nullptr, g_free);
            std::string path;
            const bool selected = native_path && g_path_is_absolute(native_path.get()) &&
                                  copy_native(native_path.get(), path);
            window->close_chooser_dialog();
            if (selected) state.selection_finished(window, operation, path);
            else state.selection_failed(window, operation, "Selection has no absolute local UTF-8 path");
            return;
        }
        window->close_chooser_dialog();
        if (response == GTK_RESPONSE_CANCEL || response == GTK_RESPONSE_DELETE_EVENT || response == GTK_RESPONSE_CLOSE)
            state.selection_finished(window, operation, "");
        else state.selection_failed(window, operation, "Native chooser returned an unexpected response");
    });
}
G_GNUC_END_IGNORE_DEPRECATIONS

void load_changed(WebKitWebView *, WebKitLoadEvent event, gpointer data) noexcept {
    callback(data, [&](LinuxContext &state, const auto &window) {
        if (event == WEBKIT_LOAD_STARTED) {
            window->invalidate_screenshots();
            if (window->has_microphone_lease()) window->revoke_microphone();
            if (window->client_chrome) window->client_chrome->document_changed();
            if (window->inspector) window->inspector->close();
            if (window->spelling) window->spelling->document_changed();
            window->load_started = true;
            window->fragment_navigation = false;
            return;
        }
        if (event != WEBKIT_LOAD_FINISHED || !window->load_started) return;
        window->load_started = false;
        window->fragment_navigation = false;
        window->cancel_fragment_dispatch();
        window->initial_policy = false;
        if (window->initializing) {
            window->initializing = false;
            state.initialized(window);
        } else if (window->navigation_operation) {
            const auto operation = window->navigation_operation;
            window->navigation_operation = 0;
            std::string uri;
            if (!copy_native(webkit_web_view_get_uri(window->view), uri)) {
                state.navigation_finished(window, operation, false, {}, "Navigation URL exceeds the provider text bound");
            } else {
                state.navigation_finished(window, operation, !window->policy_cancelled, uri,
                    window->policy_cancelled ? "Navigation requires explicit application authorization" : "",
                    window->policy_cancelled ? NILWV_FAILURE_CANCELLED : NILWV_FAILURE_NATIVE);
            }
        }
    });
}

gboolean permission_request(WebKitWebView *, WebKitPermissionRequest *request, gpointer data) noexcept {
    if (!WEBKIT_IS_USER_MEDIA_PERMISSION_REQUEST(request)) return FALSE;
    auto *media = WEBKIT_USER_MEDIA_PERMISSION_REQUEST(request);
    bool allow = false;
    callback(data, [&](LinuxContext &, const auto &window) {
        window->check_microphone();
        if (window->microphone_state != NILWV_MICROPHONE_ARMED ||
            !webkit_user_media_permission_is_for_audio_device(media) ||
            webkit_user_media_permission_is_for_video_device(media) ||
            webkit_user_media_permission_is_for_display_device(media)) return;
        window->microphone_state = NILWV_MICROPHONE_GRANTED;
        window->microphone_deadline = Clock::now() + window->microphone_duration;
        allow = true;
    });
    if (allow) webkit_permission_request_allow(request);
    else webkit_permission_request_deny(request);
    return TRUE;
}

void microphone_capture_changed(WebKitWebView *, GParamSpec *, gpointer data) noexcept {
    callback(data, [](LinuxContext &, const auto &window) { window->observe_microphone_capture(); });
}

void microphone_renewal_checked(GObject *object, GAsyncResult *result, gpointer data) noexcept {
    std::unique_ptr<WeakWindow> requested(static_cast<WeakWindow *>(data));
    GError *error = nullptr;
    auto *proof = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(object), result, &error);
    const bool live_track = proof && jsc_value_is_boolean(proof) && jsc_value_to_boolean(proof);
    if (proof) g_object_unref(proof);
    if (error) g_error_free(error);
    callback(requested.get(), [&](LinuxContext &, const auto &window) {
        window->check_microphone();
        if (window->microphone_renewal != MicrophoneRenewal::pending || G_OBJECT(window->view) != object) return;
        if (!live_track) { window->revoke_microphone(); return; }
        if (!window->active_renewable_microphone()) {
            window->microphone_renewal = MicrophoneRenewal::idle;
            return;
        }
        window->microphone_deadline = Clock::now() + window->microphone_duration;
        window->microphone_renewal = MicrophoneRenewal::confirmed;
    });
}

void document_uri_changed(WebKitWebView *, GParamSpec *, gpointer data) noexcept {
    callback(data, [](LinuxContext &, const auto &window) {
        window->invalidate_screenshots();
        window->check_microphone();
        if (window->client_chrome) window->client_chrome->document_uri_changed();
        if (window->inspector) window->inspector->document_uri_changed();
        if (window->spelling) window->spelling->document_changed();
    });
}

void window_unmapped(GtkWidget *, gpointer data) noexcept {
    callback(data, [](LinuxContext &, const auto &window) {
        window->withdraw_presentation();
        window->invalidate_screenshots();
        if (window->has_microphone_lease()) window->revoke_microphone();
        if (window->inspector) window->inspector->close();
    });
}

gboolean load_failed(WebKitWebView *, WebKitLoadEvent, const char *, GError *error, gpointer data) noexcept {
    callback(data, [&](LinuxContext &state, const auto &window) {
        window->load_started = false;
        window->fragment_navigation = false;
        window->cancel_fragment_dispatch();
        window->initial_policy = false;
        const auto detail = native_detail(error, "WebKit navigation failed");
        if (window->initializing) {
            window->initializing = false;
            state.initialization_failed(window, detail);
        } else if (window->navigation_operation) {
            const auto operation = window->navigation_operation;
            window->navigation_operation = 0;
            state.navigation_finished(window, operation, false, {}, detail,
                window->policy_cancelled ? NILWV_FAILURE_CANCELLED : NILWV_FAILURE_NATIVE);
        }
    });
    return TRUE; // Suppress WebKit's alternate error-page navigation.
}

gboolean decide_policy(WebKitWebView *, WebKitPolicyDecision *decision,
                       WebKitPolicyDecisionType type, gpointer data) noexcept {
    if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) return FALSE;
    if (type != WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION &&
        type != WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION) {
        webkit_policy_decision_ignore(decision);
        return TRUE;
    }
    bool allowed = false;
    bool cancel_active_navigation = false;
    callback(data, [&](LinuxContext &state, const auto &window) {
        auto *action = webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
        auto *request = action ? webkit_navigation_action_get_request(action) : nullptr;
        std::string uri;
        if (!request || !copy_native(webkit_uri_request_get_uri(request), uri)) {
            state.provider_failed(window, "Navigation request has invalid or oversized text");
            return;
        }
        if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION) {
            if (window->initial_policy && uri == window->requested_uri) {
                window->initial_policy = false;
                allowed = true;
            }
        }
        if (!allowed) {
            // GTK6's baseline action API cannot reliably identify the target
            // frame. Cancel uninitiated child-frame actions too; frame remains
            // unknown. Target URL is a request, never sender provenance.
            state.navigation_requested(window, uri);
            if (window->navigation_operation) {
                window->policy_cancelled = true;
                const bool fragment = window->fragment_navigation;
                window->fragment_navigation = false;
                window->initial_policy = false;
                if (fragment) {
                    const auto operation = window->navigation_operation;
                    window->navigation_operation = 0;
                    window->cancel_fragment_dispatch();
                    state.navigation_finished(window, operation, false, {},
                        "Navigation requires explicit application authorization", NILWV_FAILURE_CANCELLED);
                }
                cancel_active_navigation = true;
            }
        }
    });
    if (allowed) webkit_policy_decision_use(decision);
    else webkit_policy_decision_ignore(decision);
    if (cancel_active_navigation) {
        callback(data, [](LinuxContext &, const auto &window) { webkit_web_view_stop_loading(window->view); });
    }
    return TRUE;
}

void page_message(WebKitUserContentManager *, JSCValue *value, gpointer data) noexcept {
    callback(data, [&](LinuxContext &state, const auto &window) {
        std::string json;
        if (!copy_script_string(value, json)) {
            state.provider_failed(window, "Page message must be bounded UTF-8 JSON text");
            return;
        }
        // No sender URL/origin/frame is exposed by this native GTK6 signal.
        state.message(window, json, {});
    });
}

gboolean script_dialog(WebKitWebView *, WebKitScriptDialog *dialog, gpointer) noexcept {
    // Do not enter WebKitGTK's default native-dialog handler. These synchronous
    // defaults match the other providers and cannot block the host poll loop.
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
    // No extra reference is retained; WebKit closes the dialog when signal
    // emission releases it. Returning TRUE suppresses its native default UI.
    return TRUE;
}

gboolean close_requested(GtkWindow *, gpointer data) noexcept {
    callback(data, [&](LinuxContext &state, const auto &window) {
        if (window->has_microphone_lease()) window->revoke_microphone();
        state.close_requested(window);
    });
    return TRUE; // The application decides when to invalidate its window.
}

void script_close(WebKitWebView *, gpointer data) noexcept {
    callback(data, [&](LinuxContext &state, const auto &window) {
        if (window->has_microphone_lease()) window->revoke_microphone();
        state.close_requested(window);
    });
}

void web_process_terminated(WebKitWebView *, WebKitWebProcessTerminationReason, gpointer data) noexcept {
    callback(data, [&](LinuxContext &state, const auto &window) {
        if (window->initializing) {
            window->initializing = false;
            state.initialization_failed(window, "WebKit process terminated during initialization");
        } else {
            state.provider_failed(window, "WebKit web process terminated");
        }
        window->cancel_native();
    });
}

struct ScriptCompletion {
    WeakWindow window;
    std::int64_t operation;
};

void fragment_dispatched(GObject *object, GAsyncResult *result, gpointer data) noexcept {
    std::unique_ptr<ScriptCompletion> completion(static_cast<ScriptCompletion *>(data));
    GError *error = nullptr;
    JSCValue *value = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(object), result, &error);
    auto window = completion->window.lock();
    auto state = window ? window->context.lock() : nullptr;
    if (state && state->owner_thread() && state->live(window)) {
        if (window->fragment_dispatch_operation == completion->operation) {
            window->fragment_dispatch_operation = 0;
            if (window->fragment_cancel) { g_object_unref(window->fragment_cancel); window->fragment_cancel = nullptr; }
        }
        try {
            if (!window->failed && window->fragment_navigation &&
                window->navigation_operation == completion->operation &&
                window->operation == completion->operation && window->operation_kind == Operation::navigation) {
                if (error || !value) {
                    window->fragment_navigation = false;
                    window->initial_policy = false;
                    window->navigation_operation = 0;
                    state->navigation_finished(window, completion->operation, false, {},
                        native_detail(error, "WebKit same-document navigation dispatch failed"));
                } else window->fragment_dispatch_complete = true;
            }
        } catch (...) { state->callback_failed(); }
    }
    if (value) g_object_unref(value);
    if (error) g_error_free(error);
}

void script_completed(GObject *object, GAsyncResult *result, gpointer data) noexcept {
    std::unique_ptr<ScriptCompletion> completion(static_cast<ScriptCompletion *>(data));
    GError *error = nullptr;
    JSCValue *value = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(object), result, &error);
    auto window = completion->window.lock();
    auto state = window ? window->context.lock() : nullptr;
    if (state && state->owner_thread() && state->live(window)) {
        if (window->script_operation == completion->operation) {
            window->script_operation = 0;
            if (window->script_cancel) { g_object_unref(window->script_cancel); window->script_cancel = nullptr; }
        }
        try {
            if (error || !value) {
                state->script_failed(window, completion->operation,
                    native_detail(error, "WebKit script evaluation failed"));
            } else {
                std::string encoded;
                if (!copy_script_string(value, encoded, NILWV_MAX_TEXT_BYTES + 2)) {
                    state->script_failed(window, completion->operation,
                        "Script result violates the provider envelope bound", NILWV_FAILURE_PAYLOAD_LIMIT);
                } else {
                    state->script_finished(window, completion->operation, encoded);
                }
            }
        } catch (...) { state->callback_failed(); }
    }
    if (value) g_object_unref(value);
    if (error) g_error_free(error);
}

std::shared_ptr<LinuxWindow> get_window(LinuxContext &state, std::int64_t id,
                                     nilwv_result_v1 *out, bool ready = true) {
    return std::static_pointer_cast<LinuxWindow>(state.window(id, out, ready));
}

// Mounted views borrow their slot. Desktop extensions must never use the
// enclosing UI window as a provider-owned shell or overlay.
std::shared_ptr<LinuxWindow> get_standalone_window(LinuxContext &state, std::int64_t id,
                                                  nilwv_result_v1 *out) {
    auto window = get_window(state, id, out);
    if (window && !window->shell) {
        state.fail(out, NILWV_E_UNAVAILABLE, "This operation requires a standalone WebView window");
        return {};
    }
    return window;
}
} // namespace

struct nilwv_context_v1 {
    std::shared_ptr<LinuxContext> state;
};

namespace {
void NILWV_CALL probe(nilwv_result_v1 *out) noexcept {
    success(out); // Linking already resolved the GTK4/WebKitGTK6 ABI; no display is touched.
}

void NILWV_CALL context_create(nilwv_context_v1 **created, nilwv_result_v1 *out) noexcept {
    if (!out || out->size != sizeof(nilwv_result_v1)) return;
    if (created) *created = nullptr;
    if (!created) { static_error(out, NILWV_E_ARGUMENT, "Missing WebView context output"); return; }
    if (!process_main_thread()) { static_error(out, NILWV_E_THREAD, "GTK WebView requires the process main thread"); return; }
    if (g_main_context_get_thread_default() && g_main_context_get_thread_default() != g_main_context_default()) {
        static_error(out, NILWV_E_THREAD, "GTK WebView requires the default UI main context"); return;
    }
    if (!gtk_is_initialized()) {
        const auto *application_id = g_getenv("NILWEBVIEW_APP_ID");
        if (application_id && g_application_id_is_valid(application_id))
            g_set_prgname(application_id);
    }
    if (!gtk_init_check()) { static_error(out, NILWV_E_UNAVAILABLE, "GTK4 display initialization failed"); return; }
    try {
        auto context = std::make_unique<nilwv_context_v1>();
        context->state = std::make_shared<LinuxContext>();
        *created = context.release();
        success(out);
    } catch (...) { static_error(out, NILWV_E_NATIVE, "WebKit context initialization failed"); }
}

void NILWV_CALL context_destroy(nilwv_context_v1 *context) noexcept {
    if (!context || !context->state || !context->state->owner_thread()) return;
    auto state = context->state;
    for (auto &base : state->clear()) if (base) std::static_pointer_cast<LinuxWindow>(base)->shutdown();
    delete context;
}

// A logical window is either a standalone shell or the sole WebKit child of
// an existing host slot. Both share the same context, queue and policy.
void create_view(nilwv_context_v1 *context, const nilwv_text_v1 *title, std::int64_t width,
                 std::int64_t height, void *parent_box, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        std::string copied_title;
        if (title) {
            if (!state.read_text(*title, copied_title, out)) return;
            if (width < 1 || height < 1 || width > 16384 || height > 16384) {
                state.fail(out, NILWV_E_ARGUMENT, "Window dimensions must be between 1 and 16384"); return;
            }
        } else {
            // Only the native runtime resolves a live host slot. GTK type
            // checks apply to trusted objects, never to caller-supplied IDs.
            if (!parent_box || !GTK_IS_BOX(parent_box)) {
                state.fail(out, NILWV_E_ARGUMENT, "A mounted WebView requires a GTK4 box"); return;
            }
            if (gtk_widget_get_first_child(GTK_WIDGET(parent_box))) {
                state.fail(out, NILWV_E_BUSY, "The GTK4 WebView slot is occupied"); return;
            }
        }
        auto window = std::make_shared<LinuxWindow>();
        window->context = context->state;
        if (!state.add_window(window, out)) return;
        state.window_created = true;
        try {
            state.remember(window);
            if (title) {
                window->shell = GTK_WINDOW(gtk_window_new());
                if (!window->shell) throw std::runtime_error("GTK window creation failed");
                g_object_ref_sink(window->shell);
                gtk_window_set_title(window->shell, copied_title.c_str());
                gtk_window_set_default_size(window->shell, static_cast<int>(width), static_cast<int>(height));
            }
            window->manager = webkit_user_content_manager_new();
            if (!window->manager) throw std::runtime_error("WebKit message manager creation failed");
            connect_signal(window->manager, "script-message-received::nilwebview", G_CALLBACK(page_message), window);
            if (!webkit_user_content_manager_register_script_message_handler(window->manager, "nilwebview", nullptr))
                throw std::runtime_error("WebKit message channel registration failed");
            auto *script = webkit_user_script_new(message_script().c_str(), WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
                                                  WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
            if (!script) throw std::runtime_error("WebKit message bridge creation failed");
            webkit_user_content_manager_add_script(window->manager, script);
            webkit_user_script_unref(script);
            const auto settings = software_graphics_settings(state.disable_acceleration);
            window->view = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "network-session", state.network,
                "user-content-manager", window->manager, "settings", settings.get(), nullptr));
            if (!window->view) throw std::runtime_error("WebKit view creation failed");
            g_object_ref_sink(window->view);
            // A different view or a previously authorized origin cannot start
            // a stream through WebKit's internal permission cache.
            webkit_settings_set_enable_media_stream(webkit_web_view_get_settings(window->view), FALSE);
            auto *widget = GTK_WIDGET(window->view);
            if (window->shell) {
                window->overlay = GTK_OVERLAY(gtk_overlay_new());
                gtk_overlay_set_child(window->overlay, widget);
                gtk_window_set_child(window->shell, GTK_WIDGET(window->overlay));
                connect_signal(window->shell, "close-request", G_CALLBACK(close_requested), window);
                connect_signal(window->shell, "map", G_CALLBACK(window_mapped), window);
                connect_signal(window->shell, "unmap", G_CALLBACK(window_unmapped), window);
            } else {
                gtk_widget_set_visible(widget, FALSE);
                gtk_widget_set_hexpand(widget, TRUE);
                gtk_widget_set_vexpand(widget, TRUE);
                gtk_box_append(GTK_BOX(parent_box), widget);
            }
            connect_signal(window->view, "close", G_CALLBACK(script_close), window);
            connect_signal(window->view, "script-dialog", G_CALLBACK(script_dialog), window);
            connect_signal(window->view, "permission-request", G_CALLBACK(permission_request), window);
            connect_signal(window->view, "notify::microphone-capture-state", G_CALLBACK(microphone_capture_changed), window);
            connect_signal(window->view, "load-changed", G_CALLBACK(load_changed), window);
            connect_signal(window->view, "notify::uri", G_CALLBACK(document_uri_changed), window);
            connect_signal(window->view, "load-failed", G_CALLBACK(load_failed), window);
            connect_signal(window->view, "decide-policy", G_CALLBACK(decide_policy), window);
            connect_signal(window->view, "web-process-terminated", G_CALLBACK(web_process_terminated), window);
            window->requested_uri = "about:blank";
            window->initial_policy = true;
            webkit_web_view_load_html(window->view, "<!doctype html><meta charset=utf-8><title></title>", nullptr);
        } catch (...) {
            state.initialization_failed(window, "GTK4/WebKitGTK6 window initialization failed");
            window->shutdown();
        }
        success(out, window->id);
    });
}

void present_window(GtkWindow *window) {
    auto *widget = GTK_WIDGET(window);
    // GTK remembers an explicit minimize across hides even when the window
    // manager restored the mapped window. Clear it before mapping again.
    if (gtk_widget_get_realized(widget) && !gtk_widget_get_visible(widget))
        gtk_window_unminimize(window);

#if defined(GDK_WINDOWING_X11) && defined(NILWV_HAVE_X11)
    auto *display = gtk_widget_get_display(widget);
    if (GDK_IS_X11_DISPLAY(display) && gtk_widget_get_realized(widget) && !gtk_widget_get_visible(widget) &&
        gdk_x11_screen_supports_net_wm_hint(gdk_x11_display_get_screen(display), "_NET_ACTIVE_WINDOW")) {
        // GTK uses the display's last interaction for already visible windows
        // but passes CurrentTime when remapping a hidden window.
        G_GNUC_BEGIN_IGNORE_DEPRECATIONS
        const auto timestamp = gdk_x11_display_get_user_time(display);
        if (timestamp != GDK_CURRENT_TIME) {
            gtk_window_present_with_time(window, timestamp);
            return;
        }
        G_GNUC_END_IGNORE_DEPRECATIONS
    }
#endif
    gtk_window_present(window);
}

void NILWV_CALL window_create(nilwv_context_v1 *context, nilwv_text_v1 title,
                             std::int64_t width, std::int64_t height, nilwv_result_v1 *out) noexcept {
    create_view(context, &title, width, height, nullptr, out);
}

void NILWV_CALL show(nilwv_context_v1 *context, std::int64_t id, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        if (auto window = get_window(state, id, out)) {
            if (window->shell) {
                if (state.tray_window == id && state.tray) {
                    const auto token = state.tray->take_activation_token();
                    if (!token.empty()) gtk_window_set_startup_id(window->shell, token.c_str());
                }
                present_window(window->shell);
            } else if (gtk_widget_get_parent(GTK_WIDGET(window->view))) {
                gtk_widget_set_visible(GTK_WIDGET(window->view), TRUE);
            } else {
                state.fail(out, NILWV_E_HANDLE, "The mounted WebView has lost its host slot"); return;
            }
            success(out);
        }
    });
}

void NILWV_CALL navigate(nilwv_context_v1 *context, std::int64_t id,
                        nilwv_text_v1 input, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_window(state, id, out);
        std::string uri;
        if (!window || !state.read_text(input, uri, out, false)) return;
        if (!navigation_uri(uri)) { state.fail(out, NILWV_E_ARGUMENT, "Unsupported navigation URI"); return; }
        // Encode non-ASCII UTF-8 octets and spaces while preserving URI syntax
        // and existing escapes. The engine then canonicalizes the same request
        // object used for both authorization matching and the actual load.
        gchar *escaped = g_uri_escape_string(uri.c_str(), ":/?#[]@!$&'()*+,;=%", FALSE);
        if (!escaped) { state.fail(out, NILWV_E_NATIVE, "URI encoding failed"); return; }
        auto *request = webkit_uri_request_new(escaped);
        g_free(escaped);
        if (!request) { state.fail(out, NILWV_E_NATIVE, "URI request creation failed"); return; }
        std::unique_ptr<WebKitURIRequest, decltype(&g_object_unref)> held(request, g_object_unref);
        if (!copy_native(webkit_uri_request_get_uri(request), uri) || uri.empty()) {
            state.fail(out, NILWV_E_ARGUMENT, "Navigation URI cannot be represented within the text bound"); return;
        }
        std::string current_uri;
        const auto fragment = uri.find('#');
        const bool fragment_navigation = !webkit_web_view_is_loading(window->view) &&
            copy_native(webkit_web_view_get_uri(window->view), current_uri) &&
            fragment != std::string::npos &&
            current_uri.compare(0, current_uri.find('#'), uri, 0, fragment) == 0;
        const bool repeated_fragment = fragment_navigation && current_uri == uri;
        std::string fragment_script;
        std::unique_ptr<ScriptCompletion> completion;
        std::unique_ptr<GCancellable, decltype(&g_object_unref)> cancel(nullptr, g_object_unref);
        if (fragment_navigation && !repeated_fragment) {
            fragment_script = "window.location.assign(" + json_string(uri) + "); void 0;";
            completion = std::make_unique<ScriptCompletion>();
            completion->window = window;
            cancel.reset(g_cancellable_new());
            if (!cancel) { state.fail(out, NILWV_E_NATIVE, "Navigation cancellation state creation failed"); return; }
        }
        const auto operation = state.start(window, Operation::navigation, out);
        if (!operation) return;
        if (repeated_fragment) {
            // Repeating an exact settled fragment URI is an API-level no-op;
            // engine versions disagree on whether their load API reloads it.
            state.navigation_finished(window, operation, true, uri);
            return;
        }
        window->navigation_operation = operation;
        window->requested_uri = std::move(uri);
        window->initial_policy = true;
        window->policy_cancelled = false;
        window->load_started = false;
        window->fragment_navigation = fragment_navigation;
        window->fragment_dispatch_complete = false;
        if (fragment_navigation) {
            // load_request may replace the document even for a fragment URI.
            // Location.assign preserves the native document and still passes
            // through the exact host navigation policy above.
            completion->operation = operation;
            window->fragment_dispatch_operation = operation;
            window->fragment_cancel = cancel.release();
            webkit_web_view_evaluate_javascript(window->view, fragment_script.c_str(),
                static_cast<gssize>(fragment_script.size()), nullptr, nullptr, window->fragment_cancel,
                fragment_dispatched, completion.release());
        } else webkit_web_view_load_request(window->view, request);
    });
}

void NILWV_CALL load_html(nilwv_context_v1 *context, std::int64_t id,
                         nilwv_text_v1 input, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_window(state, id, out);
        std::string html;
        if (!window || !state.read_text(input, html, out)) return;
        std::string requested_uri = "about:blank";
        const auto operation = state.start(window, Operation::navigation, out);
        if (!operation) return;
        window->navigation_operation = operation;
        window->requested_uri = std::move(requested_uri);
        window->initial_policy = true;
        window->policy_cancelled = false;
        window->load_started = false;
        window->fragment_navigation = false;
        webkit_web_view_load_html(window->view, html.c_str(), nullptr);
    });
}

void NILWV_CALL evaluate_function(nilwv_context_v1 *context, std::int64_t id,
                                 nilwv_text_v1 input, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_window(state, id, out);
        std::string body;
        if (!window || !state.read_text(input, body, out)) return;
        auto script = evaluation_script(body);
        auto completion = std::make_unique<ScriptCompletion>();
        completion->window = window;
        auto *cancel = g_cancellable_new();
        if (!cancel) { state.fail(out, NILWV_E_NATIVE, "Script cancellation state creation failed"); return; }
        std::unique_ptr<GCancellable, decltype(&g_object_unref)> held(cancel, g_object_unref);
        const auto operation = state.start(window, Operation::script, out);
        if (!operation) return;
        completion->operation = operation;
        window->script_operation = operation;
        window->script_cancel = held.release();
        webkit_web_view_evaluate_javascript(window->view, script.c_str(), static_cast<gssize>(script.size()),
                                           nullptr, nullptr, window->script_cancel, script_completed, completion.release());
    });
}

void NILWV_CALL poll(nilwv_context_v1 *context, std::int64_t id, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        if (!get_window(state, id, out, false)) return;
        const auto until = Clock::now() + std::chrono::milliseconds(2);
        for (unsigned iteration = 0; iteration < 64 && Clock::now() < until; ++iteration) {
            if (!g_main_context_iteration(nullptr, FALSE)) break;
            if (state.fatal()) break;
        }
        state.expire_operations();
        // A fragment navigation has no load-changed finish. Wait for the native
        // dispatch callback and exact policy admission as well as a settled
        // native URI; URI notification alone could describe a provisional URL.
        for (const auto &weak : state.native_windows) {
            auto window = weak.lock();
            if (!window || !state.live(window) || window->failed || window->initializing ||
                !window->fragment_navigation || window->navigation_operation <= 0 ||
                !window->fragment_dispatch_complete ||
                window->operation_kind != Operation::navigation || window->operation != window->navigation_operation ||
                window->initial_policy || window->policy_cancelled || window->load_started ||
                webkit_web_view_is_loading(window->view)) continue;
            std::string uri;
            if (!copy_native(webkit_web_view_get_uri(window->view), uri)) {
                state.provider_failed(window, "Navigation URL exceeds the provider text bound");
            } else if (uri == window->requested_uri) {
                const auto operation = window->navigation_operation;
                window->navigation_operation = 0;
                window->fragment_navigation = false;
                state.navigation_finished(window, operation, true, uri);
            }
        }
        state.cancel_failed();
        state.poll(id, out);
    });
}

void NILWV_CALL event_number(nilwv_context_v1 *context, std::int64_t id,
                            nilwv_text_v1 field, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        std::string name;
        if (state.read_text(field, name, out, false)) state.event_number(id, name, out);
    }, true);
}

void NILWV_CALL event_text(nilwv_context_v1 *context, std::int64_t id,
                          nilwv_text_v1 field, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        std::string name;
        if (state.read_text(field, name, out, false)) state.event_text(id, name, out);
    }, true);
}

void NILWV_CALL release_event(nilwv_context_v1 *context, std::int64_t id, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) { state.release_event(id, out); }, true);
}

void NILWV_CALL close(nilwv_context_v1 *context, std::int64_t id, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        if (auto window = state.close(id, out)) {
            if (state.tray_window == id) {
                state.tray.reset();
                state.tray_window = 0;
            }
            std::static_pointer_cast<LinuxWindow>(window)->shutdown();
        }
    }, true);
}

const nilwv_api_v1 api = {
    NILWV_ABI_V1, sizeof(nilwv_api_v1), 0, "gtk4-webkitgtk6", "1",
    probe, context_create, context_destroy, window_create, show, navigate, load_html,
    evaluate_function, poll, event_number, event_text, release_event, close
};

bool keep_above_supported(GtkWindow *shell) noexcept {
#if defined(GDK_WINDOWING_X11) && defined(NILWV_HAVE_X11)
    auto *display = gtk_widget_get_display(GTK_WIDGET(shell));
    return GDK_IS_X11_DISPLAY(display) &&
        gdk_x11_screen_supports_net_wm_hint(gdk_x11_display_get_screen(display), "_NET_WM_STATE_ABOVE");
#else
    (void)shell;
    return false;
#endif
}

bool window_is_above(GdkSurface *surface, bool fallback) noexcept {
#if defined(GDK_WINDOWING_X11) && defined(NILWV_HAVE_X11)
    if (GDK_IS_X11_SURFACE(surface)) {
        // GTK4 may omit ABOVE in its X11 toplevel flags. The WM maintains the
        // authoritative property on the client window.
        auto *gdk_display = gdk_surface_get_display(surface);
        auto *display = gdk_x11_display_get_xdisplay(gdk_display);
        gdk_x11_display_error_trap_push(gdk_display);
        const auto state_atom = XInternAtom(display, "_NET_WM_STATE", False);
        const auto above_atom = XInternAtom(display, "_NET_WM_STATE_ABOVE", False);
        Atom actual_type = None;
        int format = 0;
        unsigned long count = 0, remaining = 0;
        unsigned char *storage = nullptr;
        const auto status = XGetWindowProperty(display, gdk_x11_surface_get_xid(surface), state_atom,
            0, 64, False, XA_ATOM, &actual_type, &format, &count, &remaining, &storage);
        const auto error = gdk_x11_display_error_trap_pop(gdk_display);
        bool above = fallback;
        if (!error && status == Success) {
            if (actual_type == None) above = false;
            else if (actual_type == XA_ATOM && format == 32 && storage && count <= 64) {
                const auto *atoms = reinterpret_cast<const Atom *>(storage);
                above = std::find(atoms, atoms + count, above_atom) != atoms + count;
            }
        }
        if (storage) XFree(storage);
        return above;
    }
#else
    (void)surface;
#endif
    return fallback;
}

std::int64_t window_state(GtkWindow *shell) noexcept {
    auto *surface = gtk_native_get_surface(GTK_NATIVE(shell));
    const auto observed = GDK_IS_TOPLEVEL(surface) ? gdk_toplevel_get_state(GDK_TOPLEVEL(surface))
                                                   : GdkToplevelState{};
    std::int64_t state = 0;
    if (observed & GDK_TOPLEVEL_STATE_MINIMIZED) state |= NILWV_WINDOW_STATE_MINIMIZED;
    if (observed & GDK_TOPLEVEL_STATE_MAXIMIZED) state |= NILWV_WINDOW_STATE_MAXIMIZED;
    if (observed & GDK_TOPLEVEL_STATE_FULLSCREEN) state |= NILWV_WINDOW_STATE_FULLSCREEN;
    const bool can_keep_above = keep_above_supported(shell);
    bool above = (observed & GDK_TOPLEVEL_STATE_ABOVE) != 0;
    if (can_keep_above) above = window_is_above(surface, above);
    if (above) state |= NILWV_WINDOW_STATE_ABOVE;
    if (can_keep_above) state |= NILWV_WINDOW_STATE_CAN_KEEP_ABOVE;
    if (gtk_window_get_decorated(shell)) state |= NILWV_WINDOW_STATE_DECORATED;
    return state;
}

void request_keep_above(LinuxContext &state, GtkWindow *shell, bool enabled, nilwv_result_v1 *out) {
#if defined(GDK_WINDOWING_X11) && defined(NILWV_HAVE_X11)
    if (keep_above_supported(shell)) {
        auto *surface = gtk_native_get_surface(GTK_NATIVE(shell));
        if (!GDK_IS_X11_SURFACE(surface) || !gtk_widget_get_visible(GTK_WIDGET(shell))) {
            state.fail(out, NILWV_E_NOT_READY, "Show the WebView before changing always-on-top");
            return;
        }
        auto *gdk_display = gdk_surface_get_display(surface);
        auto *display = gdk_x11_display_get_xdisplay(gdk_display);
        const auto root = RootWindowOfScreen(gdk_x11_screen_get_xscreen(gdk_x11_display_get_screen(gdk_display)));
        gdk_x11_display_error_trap_push(gdk_display);
        XEvent request{};
        request.xclient.type = ClientMessage;
        request.xclient.window = gdk_x11_surface_get_xid(surface);
        request.xclient.message_type = XInternAtom(display, "_NET_WM_STATE", False);
        request.xclient.format = 32;
        request.xclient.data.l[0] = enabled ? 1 : 0; // EWMH add/remove action.
        request.xclient.data.l[1] = XInternAtom(display, "_NET_WM_STATE_ABOVE", False);
        request.xclient.data.l[3] = 1; // Request from a normal application.
        const auto queued = XSendEvent(display, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &request);
        const auto error = gdk_x11_display_error_trap_pop(gdk_display);
        if (queued && !error) success(out);
        else state.fail(out, NILWV_E_NATIVE, "The X11 always-on-top request could not be sent");
        return;
    }
#else
    (void)shell;
    (void)enabled;
#endif
    state.fail(out, NILWV_E_UNAVAILABLE, "Always-on-top requires an X11 window manager with EWMH support");
}

void apply_window_minimum(const LinuxWindow &window, const GdkRectangle &available) noexcept {
    const auto floor = [](int requested, int space) {
        return requested == 0 ? -1 : (space > 0 ? std::min(requested, space) : requested);
    };
    gtk_widget_set_size_request(GTK_WIDGET(window.shell),
        floor(window.minimum_width, available.width), floor(window.minimum_height, available.height));
}

#if defined(GDK_WINDOWING_X11) && defined(NILWV_HAVE_X11)
GdkRectangle monitor_work_area(GdkMonitor *monitor) noexcept {
    GdkRectangle rectangle{};
    if (monitor) {
        G_GNUC_BEGIN_IGNORE_DEPRECATIONS
        gdk_x11_monitor_get_workarea(monitor, &rectangle);
        G_GNUC_END_IGNORE_DEPRECATIONS
    }
    return rectangle;
}

GdkRectangle work_area(GdkSurface *surface, int x, int y) noexcept {
    auto *display = gdk_surface_get_display(surface);
    auto *monitors = gdk_display_get_monitors(display);
    // Prefer the monitor where the saved panel starts. If it is gone, use
    // the monitor chosen by the window manager when the panel was presented.
    for (guint index = 0; index < g_list_model_get_n_items(monitors); ++index) {
        const std::unique_ptr<GdkMonitor, decltype(&g_object_unref)> monitor(
            GDK_MONITOR(g_list_model_get_item(monitors, index)), g_object_unref);
        GdkRectangle monitor_rect{};
        gdk_monitor_get_geometry(monitor.get(), &monitor_rect);
        if (x < monitor_rect.x || y < monitor_rect.y || x >= monitor_rect.x + monitor_rect.width ||
            y >= monitor_rect.y + monitor_rect.height) continue;
        return monitor_work_area(monitor.get());
    }
    return monitor_work_area(gdk_display_get_monitor_at_surface(display, surface));
}

void report_work_area(LinuxContext &state, GtkWindow *shell, GdkDisplay *display, nilwv_result_v1 *out) {
    auto *surface = gtk_native_get_surface(GTK_NATIVE(shell));
    auto *monitor = surface && gtk_widget_get_mapped(GTK_WIDGET(shell))
        ? gdk_display_get_monitor_at_surface(display, surface) : nullptr;
    const std::unique_ptr<GdkMonitor, decltype(&g_object_unref)> fallback(monitor ? nullptr :
        GDK_MONITOR(g_list_model_get_item(gdk_display_get_monitors(display), 0)), g_object_unref);
    const auto area = monitor_work_area(monitor ? monitor : fallback.get());
    if (area.width < 1 || area.height < 1) {
        state.fail(out, NILWV_E_UNAVAILABLE, "No monitor work area is available");
        return;
    }
    state.text(out, "{\"x\":" + std::to_string(area.x) + ",\"y\":" + std::to_string(area.y) +
        ",\"width\":" + std::to_string(area.width) + ",\"height\":" + std::to_string(area.height) + "}");
}

void x11_window_bounds(LinuxContext &state, const LinuxWindow &window, GdkSurface *surface,
                       GdkRectangle requested, bool query, nilwv_result_v1 *out) {
    auto *gdk = gdk_surface_get_display(surface);
    auto *screen = gdk_x11_display_get_screen(gdk);
    auto *display = gdk_x11_display_get_xdisplay(gdk);
    const auto root = RootWindowOfScreen(gdk_x11_screen_get_xscreen(screen));
    const auto xid = gdk_x11_surface_get_xid(surface);
    const int scale = gdk_surface_get_scale_factor(surface);
    if (query) {
        int x = 0, y = 0;
        ::Window child{};
        gdk_x11_display_error_trap_push(gdk);
        const auto translated = XTranslateCoordinates(display, xid, root, 0, 0, &x, &y, &child);
        const auto error = gdk_x11_display_error_trap_pop(gdk);
        if (error || !translated) { state.fail(out, NILWV_E_NATIVE, "Could not read the X11 window position"); return; }
        state.text(out, "{\"x\":" + std::to_string(x / scale) + ",\"y\":" + std::to_string(y / scale) +
            ",\"width\":" + std::to_string(gdk_surface_get_width(surface)) +
            ",\"height\":" + std::to_string(gdk_surface_get_height(surface)) + "}");
        return;
    }
    if (!gdk_x11_screen_supports_net_wm_hint(screen, "_NET_MOVERESIZE_WINDOW")) {
        state.fail(out, NILWV_E_UNAVAILABLE, "The X11 window manager does not accept saved window rectangles");
        return;
    }
    const auto area = work_area(surface, requested.x, requested.y);
    if (area.width < 1 || area.height < 1) {
        state.fail(out, NILWV_E_UNAVAILABLE, "No monitor is available for the saved window");
        return;
    }
    if (window.minimum_width || window.minimum_height) apply_window_minimum(window, area);
    requested.width = std::min(std::max(requested.width, window.minimum_width), area.width);
    requested.height = std::min(std::max(requested.height, window.minimum_height), area.height);
    requested.x = std::clamp(requested.x, area.x, area.x + area.width - requested.width);
    requested.y = std::clamp(requested.y, area.y, area.y + area.height - requested.height);
    gdk_x11_display_error_trap_push(gdk);
    XEvent event{};
    event.xclient.type = ClientMessage;
    event.xclient.window = xid;
    event.xclient.message_type = XInternAtom(display, "_NET_MOVERESIZE_WINDOW", False);
    event.xclient.format = 32;
    // Static gravity uses the same client origin as XTranslateCoordinates.
    event.xclient.data.l[0] = StaticGravity | (0xf << 8) | (1 << 12);
    event.xclient.data.l[1] = requested.x * scale;
    event.xclient.data.l[2] = requested.y * scale;
    event.xclient.data.l[3] = requested.width * scale;
    event.xclient.data.l[4] = requested.height * scale;
    const auto queued = XSendEvent(display, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &event);
    const auto error = gdk_x11_display_error_trap_pop(gdk);
    if (queued && !error) state.text(out, "");
    else state.fail(out, NILWV_E_NATIVE, "The saved window rectangle could not be sent");
}
#endif

void set_transparent_background(LinuxContext &state, LinuxWindow &window, bool enabled, nilwv_result_v1 *out) {
    auto *display = gtk_widget_get_display(GTK_WIDGET(window.shell));
    if (enabled && (!gdk_display_is_composited(display) || !gdk_display_is_rgba(display))) {
        state.fail(out, NILWV_E_UNAVAILABLE, "Transparent WebView windows require an alpha-composited display");
        return;
    }
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    auto *shell_style = gtk_widget_get_style_context(GTK_WIDGET(window.shell));
    auto *overlay_style = gtk_widget_get_style_context(GTK_WIDGET(window.overlay));
    if (enabled && !window.transparent_style) {
        window.transparent_style = gtk_css_provider_new();
        gtk_css_provider_load_from_data(window.transparent_style,
            "* { background-color: transparent; background-image: none; box-shadow: none; }", -1);
        gtk_style_context_add_provider(shell_style, GTK_STYLE_PROVIDER(window.transparent_style), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        gtk_style_context_add_provider(overlay_style, GTK_STYLE_PROVIDER(window.transparent_style), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        webkit_web_view_get_background_color(window.view, &window.original_background);
        const GdkRGBA transparent{};
        webkit_web_view_set_background_color(window.view, &transparent);
    } else if (!enabled && window.transparent_style) {
        gtk_style_context_remove_provider(shell_style, GTK_STYLE_PROVIDER(window.transparent_style));
        gtk_style_context_remove_provider(overlay_style, GTK_STYLE_PROVIDER(window.transparent_style));
        webkit_web_view_set_background_color(window.view, &window.original_background);
        g_clear_object(&window.transparent_style);
    }
    G_GNUC_END_IGNORE_DEPRECATIONS
    success(out);
}

void apply_x11_presentation(LinuxContext &state, GtkWindow *shell, std::int64_t command, nilwv_result_v1 *out) {
#if defined(GDK_WINDOWING_X11) && defined(NILWV_HAVE_X11)
    auto *display = gtk_widget_get_display(GTK_WIDGET(shell));
    if (GDK_IS_X11_DISPLAY(display)) {
        const bool inactive = command == NILWV_WINDOW_SHOW_INACTIVE;
        auto *screen = gdk_x11_display_get_screen(display);
        const auto *hint = inactive ? "_NET_WM_USER_TIME" : "_NET_WM_STATE_SKIP_TASKBAR";
        if (gdk_x11_screen_supports_net_wm_hint(screen, hint)) {
            gtk_widget_realize(GTK_WIDGET(shell));
            auto *surface = gtk_native_get_surface(GTK_NATIVE(shell));
            if (GDK_IS_X11_SURFACE(surface)) {
                if (inactive) {
                    gdk_x11_surface_set_user_time(surface, 0);
                    gtk_widget_set_visible(GTK_WIDGET(shell), TRUE);
                } else {
                    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
                    gdk_x11_surface_set_skip_taskbar_hint(surface, command == NILWV_WINDOW_SKIP_TASKBAR);
                    G_GNUC_END_IGNORE_DEPRECATIONS
                }
                success(out);
                return;
            }
        }
    }
#else
    (void)shell;
    (void)command;
#endif
    state.fail(out, NILWV_E_UNAVAILABLE, "This window presentation option requires a supporting X11 window manager");
}
} // namespace

extern "C" NILWV_EXPORT const nilwv_api_v1 *NILWV_CALL
nilwebview_provider_v1_get_api(std::uint32_t version, std::uint32_t minimum_size) {
    if (version != NILWV_ABI_V1 || minimum_size > sizeof(nilwv_api_v1)) return nullptr;
    return &api;
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_mount_gtk4(nilwv_context_v1 *context, void *parent_box, nilwv_result_v1 *out) {
    create_view(context, nullptr, 0, 0, parent_box, out);
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_disable_graphics_acceleration(nilwv_context_v1 *context, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        if (state.window_created) {
            state.fail(out, NILWV_E_BUSY, "WebView graphics policy requires configuration before the first window");
            return;
        }
        state.disable_acceleration = true;
        success(out);
    });
}

#ifdef NILWV_TEST_MOCK_CAPTURE
// Native fixtures check this symbol before starting the renderer.
extern "C" NILWV_EXPORT int NILWV_CALL nilwebview_fixture_uses_mock_capture() { return 1; }
#endif

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_microphone(nilwv_context_v1 *context, std::int64_t id,
                                 std::int64_t command, nilwv_text_v1 argument, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        if (!window) return;
        if (command == NILWV_MICROPHONE_QUERY || command == NILWV_MICROPHONE_REVOKE) {
            if (argument.size) { state.fail(out, NILWV_E_ARGUMENT, "Microphone query and revoke take no argument"); return; }
            if (command == NILWV_MICROPHONE_REVOKE) window->revoke_microphone();
            else window->check_microphone();
            success(out, window->microphone_state);
            return;
        }
        if (command == NILWV_MICROPHONE_RENEWAL_SUPPORTED) {
            if (argument.size) { state.fail(out, NILWV_E_ARGUMENT, "Microphone capability query takes no argument"); return; }
            success(out, 1);
            return;
        }
        if (command == NILWV_MICROPHONE_RENEW_SESSION) {
            if (argument.size) { state.fail(out, NILWV_E_ARGUMENT, "Microphone renewal takes no argument"); return; }
            window->check_microphone();
            window->observe_microphone_capture();
            if (!window->active_renewable_microphone()) {
                state.fail(out, NILWV_E_NOT_READY, "Only an active, continuously presented microphone session can be renewed");
                return;
            }
            if (window->microphone_renewal == MicrophoneRenewal::confirmed) {
                window->microphone_renewal = MicrophoneRenewal::idle;
                success(out, NILWV_MICROPHONE_GRANTED);
                return;
            }
            if (window->microphone_renewal == MicrophoneRenewal::idle) {
                // WebKitGTK's public capture getter is a debounced display
                // indicator. A fresh exact-document check rejects a stopped
                // track even while that indicator still reports ACTIVE.
                constexpr char script[] = "typeof window.nilwebviewMicrophoneTrackLive === 'function' && "
                    "window.nilwebviewMicrophoneTrackLive() === true";
                auto pending = std::make_unique<WeakWindow>(window);
                window->microphone_renewal = MicrophoneRenewal::pending;
                webkit_web_view_evaluate_javascript(window->view, script, sizeof(script) - 1, nullptr, nullptr, nullptr,
                                                    microphone_renewal_checked, pending.release());
            }
            success(out, NILWV_MICROPHONE_RENEW_PENDING);
            return;
        }
        const bool renewable = command == NILWV_MICROPHONE_ARM_RENEWABLE_SESSION;
        if ((!renewable && command != NILWV_MICROPHONE_ARM && command != NILWV_MICROPHONE_ARM_SESSION) ||
            argument.size > NILWV_MICROPHONE_URI_MAX_BYTES) {
            state.fail(out, NILWV_E_ARGUMENT, "Invalid microphone lease action or document");
            return;
        }
        std::string uri;
        if (!state.read_text(argument, uri, out, false)) return;
        const std::unique_ptr<GUri, decltype(&g_uri_unref)> parsed(
            g_uri_parse(uri.c_str(), G_URI_FLAGS_NONE, nullptr), g_uri_unref);
        const auto *scheme = parsed ? g_uri_get_scheme(parsed.get()) : nullptr;
        const auto *host = parsed ? g_uri_get_host(parsed.get()) : nullptr;
        if (!scheme || !host || !*host || g_uri_get_userinfo(parsed.get()) || g_uri_get_fragment(parsed.get()) ||
            !(std::strcmp(scheme, "https") == 0 ||
              (std::strcmp(scheme, "http") == 0 && std::strcmp(host, "127.0.0.1") == 0))) {
            state.fail(out, NILWV_E_ARGUMENT, "Microphone use needs an exact HTTPS or numeric-loopback HTTP document");
            return;
        }
        if (window->microphone_state != NILWV_MICROPHONE_IDLE) {
            state.fail(out, NILWV_E_ARGUMENT, "A microphone lease may be used only once on a WebView");
            return;
        }
        window->microphone_uri = std::move(uri);
        if (!window->microphone_document_visible() || (renewable && !state.bind_microphone_presentation(*window))) {
            window->microphone_uri.clear();
            state.fail(out, NILWV_E_NOT_READY, "Show the trusted recording document before arming the microphone");
            return;
        }
        auto *settings = webkit_web_view_get_settings(window->view);
#ifdef NILWV_TEST_MOCK_CAPTURE
        webkit_settings_set_enable_mock_capture_devices(settings, TRUE);
#endif
        webkit_settings_set_enable_media_stream(settings, TRUE);
        window->microphone_duration = command == NILWV_MICROPHONE_ARM
            ? std::chrono::milliseconds(NILWV_MICROPHONE_RECORD_MS) : session_microphone_duration;
        window->microphone_state = NILWV_MICROPHONE_ARMED;
        window->microphone_deadline = Clock::now() + std::chrono::milliseconds(NILWV_MICROPHONE_PROMPT_MS);
        success(out, window->microphone_state);
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_window_control(nilwv_context_v1 *context, std::int64_t id,
                                    std::int64_t command, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        if (!window) return;
        auto *shell = window->shell;
        switch (command) {
        case NILWV_WINDOW_QUERY_STATE: success(out, window_state(shell)); return;
        case NILWV_WINDOW_QUERY_CLIENT_CHROME: success(out, client_chrome_supported(shell) ? 1 : 0); return;
        case NILWV_WINDOW_QUERY_PRESENTATION: success(out, window->current_presentation()); return;
        case NILWV_WINDOW_MINIMIZE:
            state.close_modal_children(window);
            if (window->has_microphone_lease()) window->revoke_microphone();
            gtk_window_minimize(shell);
            break;
        case NILWV_WINDOW_MAXIMIZE: gtk_window_maximize(shell); break;
        case NILWV_WINDOW_UNMAXIMIZE: gtk_window_unmaximize(shell); break;
        case NILWV_WINDOW_FULLSCREEN: gtk_window_fullscreen(shell); break;
        case NILWV_WINDOW_UNFULLSCREEN: gtk_window_unfullscreen(shell); break;
        case NILWV_WINDOW_DECORATE: gtk_window_set_decorated(shell, TRUE); break;
        case NILWV_WINDOW_UNDECORATE: gtk_window_set_decorated(shell, FALSE); break;
        case NILWV_WINDOW_HIDE:
            state.close_modal_children(window);
            if (window->has_microphone_lease()) window->revoke_microphone();
            gtk_widget_set_visible(GTK_WIDGET(shell), FALSE);
            break;
        case NILWV_WINDOW_FIX_SIZE: gtk_window_set_resizable(shell, FALSE); break;
        case NILWV_WINDOW_ALLOW_RESIZE: gtk_window_set_resizable(shell, TRUE); break;
        case NILWV_WINDOW_MODAL_CLOSE_ON_OWNER_HIDE:
            if (gtk_widget_get_visible(GTK_WIDGET(shell)) || !gtk_window_get_modal(shell) ||
                !gtk_window_get_transient_for(shell) || !observe_modal_owner(state, gtk_window_get_transient_for(shell))) {
                state.fail(out, NILWV_E_ARGUMENT, "Configure a modal child before opting into owner-hide closure");
                return;
            }
            window->close_on_owner_hide = true;
            break;
        case NILWV_WINDOW_CLEAR_BACKGROUND:
        case NILWV_WINDOW_RESTORE_BACKGROUND:
            set_transparent_background(state, *window, command == NILWV_WINDOW_CLEAR_BACKGROUND, out);
            return;
        case NILWV_WINDOW_SKIP_TASKBAR:
        case NILWV_WINDOW_USE_TASKBAR:
        case NILWV_WINDOW_SHOW_INACTIVE:
            apply_x11_presentation(state, shell, command, out);
            return;
        case NILWV_WINDOW_KEEP_ABOVE:
        case NILWV_WINDOW_CLEAR_ABOVE:
            request_keep_above(state, shell, command == NILWV_WINDOW_KEEP_ABOVE, out);
            return;
        default: state.fail(out, NILWV_E_ARGUMENT, "Invalid WebView window control command"); return;
        }
        success(out);
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_tray(nilwv_context_v1 *context, std::int64_t id, std::int64_t command,
                            nilwv_text_v1 input, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        if (!get_standalone_window(state, id, out)) return;
        std::string config;
        if (!state.read_text(input, config, out)) return;
        if (config.size() > NILWV_TRAY_MAX_CONFIG_BYTES ||
            (command == NILWV_TRAY_CREATE ? config.empty() : !config.empty())) {
            state.fail(out, NILWV_E_ARGUMENT, "Invalid desktop tray configuration");
            return;
        }
        if (command == NILWV_TRAY_CREATE) {
            if (state.tray) { state.fail(out, NILWV_E_BUSY, "A desktop tray already exists"); return; }
            std::string error;
            state.tray = create_desktop_tray(config, error);
            if (!state.tray) { state.fail(out, NILWV_E_UNAVAILABLE, error); return; }
            state.tray_window = id;
            success(out);
            return;
        }
        if (state.tray_window != id || !state.tray) {
            state.fail(out, NILWV_E_NOT_READY, "Window has no desktop tray");
            return;
        }
        switch (command) {
        case NILWV_TRAY_AVAILABLE: success(out, state.tray->available() ? 1 : 0); return;
        case NILWV_TRAY_TAKE_ACTION: success(out, state.tray->take_action()); return;
        case NILWV_TRAY_DESTROY:
            state.tray.reset();
            state.tray_window = 0;
            success(out);
            return;
        default: state.fail(out, NILWV_E_ARGUMENT, "Unknown desktop tray command"); return;
        }
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_configure_modal(nilwv_context_v1 *context, std::int64_t child_id,
                                     std::int64_t parent_id, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto child = get_standalone_window(state, child_id, out);
        if (!child) return;
        auto parent = get_standalone_window(state, parent_id, out);
        if (!parent) return;
        if (gtk_widget_get_visible(GTK_WIDGET(child->shell))) {
            state.fail(out, NILWV_E_ARGUMENT, "Configure a modal WebView before showing it");
            return;
        }
        for (auto *ancestor = parent->shell; ancestor; ancestor = gtk_window_get_transient_for(ancestor)) {
            if (ancestor == child->shell) {
                state.fail(out, NILWV_E_ARGUMENT, "A modal WebView cannot be its own ancestor");
                return;
            }
        }
        // GTK otherwise applies a modal grab to every ungrouped top-level window.
        // Keep the grab within the native transient tree, including nested modals.
        auto *group = gtk_window_get_group(parent->shell);
        if (!gtk_window_has_group(parent->shell)) {
            group = gtk_window_group_new();
            gtk_window_group_add_window(group, parent->shell);
            g_object_unref(group); // The grouped windows hold their own references.
        }
        gtk_window_set_transient_for(child->shell, parent->shell);
        gtk_window_group_add_window(group, child->shell);
        for (const auto &entry : state.native_windows) {
            const auto descendant = entry.lock();
            if (!descendant || !state.live(descendant) || !descendant->shell) continue;
            for (auto *ancestor = gtk_window_get_transient_for(descendant->shell); ancestor;
                 ancestor = gtk_window_get_transient_for(ancestor)) {
                if (ancestor == child->shell) {
                    gtk_window_group_add_window(group, descendant->shell);
                    break;
                }
            }
        }
        gtk_window_set_modal(child->shell, TRUE);
        gtk_window_set_resizable(child->shell, FALSE);
        child->close_on_owner_hide = false;
        success(out);
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_configure_chrome(nilwv_context_v1 *context, std::int64_t id,
                                      nilwv_text_v1 document, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        std::string uri;
        if (!window || !state.read_text(document, uri, out, false)) return;
        if (!navigation_uri(uri) || uri.find('#') != std::string::npos ||
            gtk_widget_get_visible(GTK_WIDGET(window->shell)) || window->client_chrome) {
            state.fail(out, NILWV_E_ARGUMENT, "Configure a trusted WebView document before showing it");
            return;
        }
        if (!client_chrome_supported(window->shell)) {
            state.fail(out, NILWV_E_UNAVAILABLE, "Client chrome requires a supported native window manager");
            return;
        }
        auto chrome = std::make_unique<ClientChrome>(window->shell, window->view, window->manager, std::move(uri));
        if (!chrome->install()) {
            state.fail(out, NILWV_E_NATIVE, "Could not install the isolated WebView client chrome");
            return;
        }
        window->client_chrome = std::move(chrome);
        success(out);
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_configure_inspector(nilwv_context_v1 *context, std::int64_t id, std::int64_t mode,
                                          nilwv_text_v1 document, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        std::string uri;
        if (!window || !state.read_text(document, uri, out, false)) return;
        if ((mode != NILWV_WINDOW_INSPECTOR_TOGGLE && mode != NILWV_WINDOW_INSPECTOR_TOGGLE_AND_DOCK) ||
            uri.size() > 2048 || !navigation_uri(uri) || uri.find('#') != std::string::npos ||
            gtk_widget_get_visible(GTK_WIDGET(window->shell)) || window->inspector || window->preview) {
            state.fail(out, NILWV_E_ARGUMENT, "Configure inspector shortcuts once for a trusted document before showing it");
            return;
        }
        window->inspector = std::make_unique<WebInspector>(window->view, std::move(uri),
                                                           mode == NILWV_WINDOW_INSPECTOR_TOGGLE_AND_DOCK);
        success(out);
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_configure_spelling(nilwv_context_v1 *context, std::int64_t id,
                                         nilwv_text_v1 document, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        std::string uri;
        if (!window || !state.read_text(document, uri, out, false)) return;
        if (uri.size() > 2048 || !navigation_uri(uri) || uri.find('#') != std::string::npos ||
            gtk_widget_get_visible(GTK_WIDGET(window->shell)) || window->spelling) {
            state.fail(out, NILWV_E_ARGUMENT, "Configure native spelling once for a trusted document before showing it");
            return;
        }
        auto spelling = std::make_unique<SpellMenu>(window->view, window->manager, std::move(uri));
        if (!spelling->install()) {
            state.fail(out, NILWV_E_NATIVE, "Could not configure the native editor menu");
            return;
        }
        window->spelling = std::move(spelling);
        success(out);
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_clipboard(nilwv_context_v1 *context, std::int64_t id, std::int64_t command,
                                 nilwv_text_v1 argument, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        if (!window) return;
        if ((command != NILWV_CLIPBOARD_SUPPORTED && command != NILWV_CLIPBOARD_SET_TEXT) ||
            (command == NILWV_CLIPBOARD_SUPPORTED && argument.size != 0) ||
            argument.size > NILWV_CLIPBOARD_MAX_TEXT_BYTES) {
            state.fail(out, NILWV_E_ARGUMENT, "Invalid clipboard command or text length");
            return;
        }
        auto *widget = GTK_WIDGET(window->shell);
        auto *surface = gtk_widget_get_mapped(widget) ? gtk_native_get_surface(GTK_NATIVE(window->shell)) : nullptr;
        auto *display = surface && !gdk_surface_is_destroyed(surface) ? gdk_surface_get_display(surface) : nullptr;
        auto *clipboard = display ? gdk_display_get_clipboard(display) : nullptr;
        if (command == NILWV_CLIPBOARD_SUPPORTED) {
            success(out, clipboard ? 1 : 0);
            return;
        }
        std::string contents;
        if (!state.read_text(argument, contents, out)) return;
        if (!clipboard) {
            state.fail(out, NILWV_E_NOT_READY, "Show the owner window before writing to the native clipboard");
            return;
        }
        auto *provider = static_cast<NilwvClipboardText *>(g_object_new(nilwv_clipboard_text_get_type(), nullptr));
        provider->contents = g_strdup(contents.c_str());
        const bool accepted = gdk_clipboard_set_content(clipboard, GDK_CONTENT_PROVIDER(provider));
        if (accepted) g_weak_ref_set(&window->clipboard_content, G_OBJECT(provider));
        g_object_unref(provider);
        if (!accepted) {
            state.fail(out, NILWV_E_NATIVE, "The native clipboard could not accept the text");
            return;
        }
        success(out);
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_clear_clipboard_text(nilwv_context_v1 *context, std::int64_t id,
                                            nilwv_text_v1 expected, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        if (!window) return;
        if (expected.size > NILWV_CLIPBOARD_MAX_TEXT_BYTES) {
            state.fail(out, NILWV_E_ARGUMENT, "Invalid clipboard text length");
            return;
        }
        std::string contents;
        if (!state.read_text(expected, contents, out)) return;
        // A live GTK window retains its display when hidden, even if its
        // native surface has been dropped by the compositor.
        auto *display = gtk_widget_get_display(GTK_WIDGET(window->shell));
        auto *clipboard = display && !gdk_display_is_closed(display) ? gdk_display_get_clipboard(display) : nullptr;
        auto *current = clipboard ? gdk_clipboard_get_content(clipboard) : nullptr;
        auto *owned = static_cast<GObject *>(g_weak_ref_get(&window->clipboard_content));
        bool cleared = false;
        if (owned && current && G_OBJECT(current) == owned) {
            auto *text = reinterpret_cast<NilwvClipboardText *>(owned);
            if (text->contents && contents == text->contents) {
                g_clear_pointer(&text->contents, g_free);
                g_weak_ref_set(&window->clipboard_content, nullptr);
                cleared = true;
            }
        }
        g_clear_object(&owned);
        success(out, cleared ? 1 : 0);
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_spelling_words(nilwv_context_v1 *context, std::int64_t id, std::int64_t command,
                                     nilwv_text_v1 argument, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        if (!window) return;
        if (!window->spelling) {
            state.fail(out, NILWV_E_UNAVAILABLE, "Configure native spelling before installing a wordlist");
            return;
        }
        if (command == NILWV_SPELLING_WORDS_TAKE && !argument.size) {
            state.text(out, window->spelling->take_learned_word());
            return;
        }
        if (command != NILWV_SPELLING_WORDS_REPLACE || argument.size > NILWV_SPELLING_WORDS_MAX_BYTES) {
            state.fail(out, NILWV_E_ARGUMENT, "Invalid spelling wordlist command or argument");
            return;
        }
        std::string words;
        if (!state.read_text(argument, words, out)) return;
        if (!window->spelling->replace_words(words)) {
            state.fail(out, NILWV_E_ARGUMENT, "A spelling wordlist must contain at most 1024 plain words");
            return;
        }
        success(out, 0);
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_window_bounds(nilwv_context_v1 *context, std::int64_t id, std::int64_t x, std::int64_t y,
                                   std::int64_t width, std::int64_t height, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        if (!window) return;
        if (!x && !y && width == -1 && height == -1) {
#if defined(GDK_WINDOWING_X11) && defined(NILWV_HAVE_X11)
            auto *display = gtk_widget_get_display(GTK_WIDGET(window->shell));
            if (GDK_IS_X11_DISPLAY(display)) {
                report_work_area(state, window->shell, display, out);
                return;
            }
#endif
            state.fail(out, NILWV_E_UNAVAILABLE, "Native monitor work areas are available on X11");
            return;
        }
        const bool query = !x && !y && !width && !height;
        if (!query && (x < -100000 || x > 100000 || y < -100000 || y > 100000 ||
                       width < 1 || width > 16384 || height < 1 || height > 16384)) {
            state.fail(out, NILWV_E_ARGUMENT, "Invalid WebView rectangle");
            return;
        }
        if (!gtk_widget_get_mapped(GTK_WIDGET(window->shell))) {
            state.fail(out, NILWV_E_NOT_READY, "Show the WebView before using window bounds");
            return;
        }
#if defined(GDK_WINDOWING_X11) && defined(NILWV_HAVE_X11)
        auto *surface = gtk_native_get_surface(GTK_NATIVE(window->shell));
        if (GDK_IS_X11_SURFACE(surface)) {
            x11_window_bounds(state, *window, surface, {static_cast<int>(x), static_cast<int>(y),
                static_cast<int>(width), static_cast<int>(height)}, query, out);
            return;
        }
#endif
        state.fail(out, NILWV_E_UNAVAILABLE, "Native screen coordinates are available on X11");
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_set_minimum_window_size(nilwv_context_v1 *context, std::int64_t id,
                                               std::int64_t width, std::int64_t height, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        if (!window) return;
        if (width < 0 || width > 16384 || height < 0 || height > 16384) {
            state.fail(out, NILWV_E_ARGUMENT, "Invalid WebView minimum dimensions");
            return;
        }
        auto *widget = GTK_WIDGET(window->shell);
        auto *display = gtk_widget_get_display(widget);
        auto *surface = gtk_native_get_surface(GTK_NATIVE(window->shell));
        auto *mapped = surface && gtk_widget_get_mapped(widget) ? gdk_display_get_monitor_at_surface(display, surface) : nullptr;
        const std::unique_ptr<GdkMonitor, decltype(&g_object_unref)> fallback(mapped ? nullptr :
            GDK_MONITOR(g_list_model_get_item(gdk_display_get_monitors(display), 0)), g_object_unref);
        auto *monitor = mapped ? mapped : fallback.get();
        GdkRectangle available{};
        if (monitor) {
#if defined(GDK_WINDOWING_X11) && defined(NILWV_HAVE_X11)
            if (GDK_IS_X11_DISPLAY(display)) available = monitor_work_area(monitor);
            else
#endif
                gdk_monitor_get_geometry(monitor, &available);
        }
        window->minimum_width = static_cast<int>(width);
        window->minimum_height = static_cast<int>(height);
        apply_window_minimum(*window, available);
        success(out);
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_screenshot(nilwv_context_v1 *context, std::int64_t id, std::int64_t command,
                                  nilwv_text_v1 input, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        if (!window) return;
        if (input.size > 40) {
            state.fail(out, NILWV_E_ARGUMENT, "Invalid interactive screenshot argument");
            return;
        }
        std::string argument;
        if (!state.read_text(input, argument, out)) return;
        if (command == NILWV_SCREENSHOT_BEGIN) {
            if (window->initializing || window->load_started ||
                (window->view && webkit_web_view_is_loading(window->view))) {
                state.fail(out, NILWV_E_NOT_READY, "Show a loaded native window before requesting a screenshot");
                return;
            }
            if (!observe_modal_owner(state, window->shell)) {
                state.fail(out, NILWV_E_NOT_READY, "No live native screenshot parent");
                return;
            }
        }
        const auto result = window->screenshot.command(window->shell, command, argument);
        if (result.code) state.fail(out, result.code, result.text);
        else state.text(out, result.text);
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_named_screenshot(nilwv_context_v1 *context, std::int64_t id, std::int64_t command,
                                        nilwv_text_v1 input, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        if (!window) return;
        if (input.size > NILWV_NAMED_SCREENSHOT_QUERY_MAX) {
            state.fail(out, NILWV_E_ARGUMENT, "Invalid named screenshot argument");
            return;
        }
        std::string argument;
        if (!state.read_text(input, argument, out)) return;
        if (command == NILWV_NAMED_SCREENSHOT_PREPARE || command == NILWV_NAMED_SCREENSHOT_BEGIN ||
            command == NILWV_NAMED_SCREENSHOT_BEGIN_OWNED) {
            if (window->initializing || window->load_started ||
                (window->view && webkit_web_view_is_loading(window->view)) ||
                !observe_modal_owner(state, window->shell)) {
                state.fail(out, NILWV_E_NOT_READY, "Show a loaded native window before requesting a named screenshot");
                return;
            }
        }
        std::vector<GdkSurface *> owned;
        if (command == NILWV_NAMED_SCREENSHOT_PREPARE || command == NILWV_NAMED_SCREENSHOT_BEGIN ||
            command == NILWV_NAMED_SCREENSHOT_CHECK_OWNED || command == NILWV_NAMED_SCREENSHOT_BEGIN_OWNED) {
            for (const auto &entry : state.native_windows) {
                const auto member = entry.lock();
                if (member && state.live(member) && !member->failed && member->shell &&
                    gtk_widget_get_mapped(GTK_WIDGET(member->shell))) {
                    if (auto *surface = gtk_native_get_surface(GTK_NATIVE(member->shell))) owned.push_back(surface);
                }
            }
        }
        const auto result = window->named_screenshot.command(window->shell, command, argument, owned);
        if (result.code) state.fail(out, result.code, result.text);
        else state.text(out, result.text);
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_preview(nilwv_context_v1 *context, std::int64_t id, std::int64_t command,
                              nilwv_text_v1 input, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        std::string argument;
        if (!window || !state.read_text(input, argument, out)) return;
        if (command >= NILWV_PREVIEW_SNAPSHOT_BEGIN && command <= NILWV_PREVIEW_SNAPSHOT_CANCEL) {
            if (argument.size() > 40 || (command == NILWV_PREVIEW_SNAPSHOT_BEGIN && !argument.empty())) {
                state.fail(out, NILWV_E_ARGUMENT, "Invalid Preview snapshot argument");
                return;
            }
            if (!window->preview) {
                state.fail(out, NILWV_E_NOT_READY, "Open an owned Preview before capturing it");
                return;
            }
            const auto result = window->preview->snapshot(command, argument);
            if (result.code) state.fail(out, result.code, result.text);
            else state.text(out, result.text);
            return;
        }
        if (command >= NILWV_PREVIEW_INSPECT_BEGIN && command <= NILWV_PREVIEW_INSPECT_CANCEL) {
            const bool beginning = command == NILWV_PREVIEW_INSPECT_BEGIN;
            if (beginning ? !argument.empty() :
                argument.empty() || argument.size() > 19 || argument.front() == '0' ||
                argument.find_first_not_of("0123456789") != std::string::npos) {
                state.fail(out, NILWV_E_ARGUMENT, "Invalid Preview inspection ticket");
                return;
            }
            if (!window->preview) {
                state.fail(out, NILWV_E_NOT_READY, "Open an owned Preview before inspecting it");
                return;
            }
            const auto result = window->preview->inspect(command, argument);
            if (result.code) state.fail(out, result.code, result.text);
            else state.text(out, result.text);
            return;
        }
        if (argument.size() > 4096 || (command > NILWV_PREVIEW_BOUNDS && !argument.empty())) {
            state.fail(out, NILWV_E_ARGUMENT, "Invalid preview command argument");
            return;
        }
        if (!window->preview)
            window->preview = std::make_unique<IsolatedPreview>(window->overlay, state.disable_acceleration);
        auto &preview = *window->preview;
        switch (command) {
        case NILWV_PREVIEW_OPEN: {
            std::string failure;
            if (!preview.open(argument, webkit_web_view_get_uri(window->view), failure)) {
                state.fail(out, NILWV_E_ARGUMENT, failure);
                return;
            }
            break;
        }
        case NILWV_PREVIEW_BOUNDS:
            if (!preview.layout(argument)) { state.fail(out, NILWV_E_ARGUMENT, "Invalid preview rectangle"); return; }
            break;
        case NILWV_PREVIEW_BACK: preview.back(); break;
        case NILWV_PREVIEW_FORWARD: preview.forward(); break;
        case NILWV_PREVIEW_RELOAD: preview.reload(); break;
        case NILWV_PREVIEW_CLOSE: preview.close(); break;
        case NILWV_PREVIEW_STATE: state.text(out, preview.state()); return;
        default: state.fail(out, NILWV_E_ARGUMENT, "Unknown isolated preview command"); return;
        }
        state.text(out, "");
    });
}

G_GNUC_BEGIN_IGNORE_DEPRECATIONS
namespace {
template<class T> using Object = std::unique_ptr<T, decltype(&g_object_unref)>;

struct FileFilter { std::string name; std::vector<std::string> extensions; };

bool display_label(const std::string &label) noexcept {
    return std::none_of(label.begin(), label.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

bool extension_name(const std::string &extension) noexcept {
    if (extension == "*") return true;
    return !extension.empty() && extension.front() != '.' &&
        std::all_of(extension.begin(), extension.end(), [](unsigned char c) {
            return g_ascii_isalnum(c) || c == '.' || c == '_' || c == '-' || c == '+';
        });
}

int array_length(JSCValue *array) {
    if (!array || !jsc_value_is_array(array)) return -1;
    const Object<JSCValue> length(jsc_value_object_get_property(array, "length"), g_object_unref);
    return length ? jsc_value_to_int32(length.get()) : -1;
}

std::optional<std::vector<FileFilter>> read_filters(const std::string &json) {
    if (json == "[]") return std::vector<FileFilter>{};
    const Object<JSCContext> context(jsc_context_new(), g_object_unref);
    if (!context) return std::nullopt;
    const Object<JSCValue> root(jsc_value_new_from_json(context.get(), json.c_str()), g_object_unref);
    const auto groups = array_length(root.get());
    if (groups < 0 || groups > 16) return std::nullopt;
    std::vector<FileFilter> filters;
    for (int i = 0; i < groups; ++i) {
        const Object<JSCValue> filter(jsc_value_object_get_property_at_index(root.get(), i), g_object_unref);
        if (!filter || !jsc_value_is_object(filter.get())) return std::nullopt;
        const Object<JSCValue> name(jsc_value_object_get_property(filter.get(), "name"), g_object_unref);
        const Object<JSCValue> extensions(jsc_value_object_get_property(filter.get(), "extensions"), g_object_unref);
        const auto count = array_length(extensions.get());
        FileFilter parsed;
        if (count < 1 || count > 32 || !copy_script_string(name.get(), parsed.name, 128) ||
            parsed.name.empty() || !display_label(parsed.name)) return std::nullopt;
        for (int j = 0; j < count; ++j) {
            const Object<JSCValue> value(jsc_value_object_get_property_at_index(extensions.get(), j), g_object_unref);
            std::string extension;
            if (!copy_script_string(value.get(), extension, 32) || !extension_name(extension)) return std::nullopt;
            parsed.extensions.push_back(std::move(extension));
        }
        filters.push_back(std::move(parsed));
    }
    return filters;
}

void add_file_filters(GtkFileChooser *chooser, const std::vector<FileFilter> &filters) {
    for (const auto &item : filters) {
        const Object<GtkFileFilter> filter(gtk_file_filter_new(), g_object_unref);
        if (g_object_is_floating(filter.get())) g_object_ref_sink(filter.get());
        gtk_file_filter_set_name(filter.get(), item.name.c_str());
        for (const auto &extension : item.extensions) {
            if (extension == "*") gtk_file_filter_add_pattern(filter.get(), "*");
#if GTK_CHECK_VERSION(4, 4, 0)
            else gtk_file_filter_add_suffix(filter.get(), extension.c_str());
#else
            else gtk_file_filter_add_pattern(filter.get(), ("*." + extension).c_str());
#endif
        }
        gtk_file_chooser_add_filter(chooser, filter.get());
    }
}

void open_chooser(LinuxContext &state, const std::shared_ptr<LinuxWindow> &window, Operation kind,
                  const std::string &label, const std::vector<FileFilter> &filters, nilwv_result_v1 *out,
                  const std::string &suggested_name = {}) {
    if (!gtk_widget_get_visible(GTK_WIDGET(window->shell))) {
        state.fail(out, NILWV_E_NOT_READY, "Show the parent WebView before selecting a path");
        return;
    }
    const auto operation = state.start(window, kind, out);
    if (!operation) return;
    auto action = kind == Operation::file_selection ? GTK_FILE_CHOOSER_ACTION_OPEN : GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER;
    if (!suggested_name.empty()) action = GTK_FILE_CHOOSER_ACTION_SAVE;
    Object<GtkFileChooserNative> dialog(gtk_file_chooser_native_new(label.empty() ? nullptr : label.c_str(),
        window->shell, action, nullptr, nullptr), g_object_unref);
    if (!dialog) { state.reject(window, operation, out, "GTK chooser creation failed"); return; }
    try {
        auto *chooser = GTK_FILE_CHOOSER(dialog.get());
        if (!suggested_name.empty()) gtk_file_chooser_set_current_name(chooser, suggested_name.c_str());
        add_file_filters(chooser, filters);
        connect_signal(dialog.get(), "response", G_CALLBACK(chooser_dialog_response), window);
    } catch (...) {
        state.reject(window, operation, out, "GTK chooser configuration failed");
        return;
    }
    window->chooser_dialog = dialog.release();
    window->chooser_operation = operation;
    gtk_native_dialog_set_modal(GTK_NATIVE_DIALOG(window->chooser_dialog), TRUE);
    gtk_native_dialog_show(GTK_NATIVE_DIALOG(window->chooser_dialog));
}
} // namespace

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_select_folder(nilwv_context_v1 *context, std::int64_t id,
                                    nilwv_text_v1 title, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        std::string label;
        if (!window || !state.read_text(title, label, out)) return;
        open_chooser(state, window, Operation::folder_selection, label, {}, out);
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_select_file(nilwv_context_v1 *context, std::int64_t id,
                                  nilwv_text_v1 title, nilwv_text_v1 filters, nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        if (!window) return;
        if (title.size > NILWV_FILE_TITLE_MAX_BYTES || filters.size > NILWV_FILE_FILTERS_MAX_BYTES) {
            state.fail(out, NILWV_E_ARGUMENT, "File chooser title or filters exceed their bounds");
            return;
        }
        std::string label, json;
        if (!state.read_text(title, label, out) || !state.read_text(filters, json, out, false)) return;
        const auto parsed = read_filters(json);
        if (!parsed || !display_label(label)) {
            state.fail(out, NILWV_E_ARGUMENT, "Invalid file chooser title or filters");
            return;
        }
        open_chooser(state, window, Operation::file_selection, label, *parsed, out);
    });
}

extern "C" NILWV_EXPORT void NILWV_CALL
nilwebview_provider_v1_save_file(nilwv_context_v1 *context, std::int64_t id,
                                nilwv_text_v1 title, nilwv_text_v1 name, nilwv_text_v1 filters,
                                nilwv_result_v1 *out) noexcept {
    invoke(context ? context->state : nullptr, out, [&](LinuxContext &state) {
        auto window = get_standalone_window(state, id, out);
        if (!window) return;
        if (title.size > NILWV_FILE_TITLE_MAX_BYTES || name.size > NILWV_FILE_NAME_MAX_BYTES ||
            filters.size > NILWV_FILE_FILTERS_MAX_BYTES) {
            state.fail(out, NILWV_E_ARGUMENT, "Save As title, filename, or filters exceed their bounds");
            return;
        }
        std::string label, suggested_name, json;
        if (!state.read_text(title, label, out) || !state.read_text(name, suggested_name, out, false) ||
            !state.read_text(filters, json, out, false)) return;
        const auto parsed = read_filters(json);
        if (!parsed || !display_label(label) || !display_label(suggested_name) ||
            suggested_name == "." || suggested_name == ".." ||
            suggested_name.find_first_of("/\\:") != std::string::npos) {
            state.fail(out, NILWV_E_ARGUMENT, "Invalid Save As title, filename, or filters");
            return;
        }
        open_chooser(state, window, Operation::file_selection, label, *parsed, out, suggested_name);
    });
}
G_GNUC_END_IGNORE_DEPRECATIONS
