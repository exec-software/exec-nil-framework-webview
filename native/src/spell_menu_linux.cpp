// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#include "spell_menu_linux.hpp"
#include "provider_shared.hpp"
#include <gtk/gtk.h>
#include <dlfcn.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <optional>
#include <utility>

namespace nilwebview {
namespace {
constexpr char world[] = "nilwebview-spelling";
constexpr char channel[] = "nilwebviewSpelling";
constexpr std::size_t max_word_bytes = 128;
constexpr unsigned max_suggestions = 8;
constexpr char script[] = R"JS(
(() => {
    const send = window.webkit.messageHandlers.nilwebviewSpelling;
    const address = location.href;
    const isEditor = target => location.href === address && target instanceof HTMLTextAreaElement &&
        target.hasAttribute('data-nil-webview-spelling') && target.spellcheck &&
        !target.disabled && !target.readOnly;
    let pending, generation = 0;
    addEventListener('contextmenu', event => {
        pending = undefined;
        const target = event.target;
        if (!event.isTrusted || event.button !== 2 || !isEditor(target) ||
            document.activeElement !== target) return;
        const snapshot = target.value;
        const {selectionStart, selectionEnd} = target;
        const offset = Math.max(0, selectionStart - 128);
        const limit = Math.min(snapshot.length, selectionEnd + 128);
        if (selectionEnd - selectionStart > 128) return;
        const sample = snapshot.slice(offset, limit);
        for (const part of sample.matchAll(/[\p{L}\p{M}]+(?:['’][\p{L}\p{M}]+)*/gu)) {
            const word = part[0], start = offset + part.index, end = start + word.length;
            if (start > selectionStart || end < selectionEnd || word.length > 64 ||
                (start === offset && offset > 0) || (end === limit && limit < snapshot.length)) continue;
            if (selectionStart !== selectionEnd && (start !== selectionStart || end !== selectionEnd)) continue;
            const id = ++generation;
            pending = {id, target, snapshot, start, end};
            send.postMessage([id, event.clientX, event.clientY, word]);
            break;
        }
    }, true);
    // GTK WebKit can deliver these keys without binding them to its editing
    // commands. Use the editor's existing history after page handlers run.
    addEventListener('keydown', event => {
        if (!event.isTrusted || event.defaultPrevented || event.isComposing ||
            !event.ctrlKey || event.altKey || event.metaKey || !isEditor(event.target) ||
            document.activeElement !== event.target) return;
        const key = event.key.toLowerCase();
        const command = key === 'z' ? (event.shiftKey ? 'redo' : 'undo') :
            key === 'y' && !event.shiftKey ? 'redo' : '';
        if (command && document.execCommand(command)) event.preventDefault();
    });
    globalThis.nilwebviewApplySpelling = (id, correction) => {
        const current = pending;
        pending = undefined;
        if (!current || current.id !== id || !isEditor(current.target) ||
            current.target !== document.activeElement || current.target.value !== current.snapshot) return;
        current.target.setSelectionRange(current.start, current.end);
        document.execCommand('insertText', false, correction);
    };
})();
)JS";

// The Hunspell C ABI is optional at runtime. Opening explicit system aff/dic
// files avoids loading any personal dictionaries or changing WebKit settings.
class Dictionary {
public:
    ~Dictionary() {
        if (handle_) destroy_(handle_);
        if (library_) dlclose(library_);
    }

    bool open() {
        library_ = dlopen("libhunspell-1.7.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!library_) return false;
        create_ = symbol<decltype(create_)>("Hunspell_create");
        destroy_ = symbol<decltype(destroy_)>("Hunspell_destroy");
        encoding_ = symbol<decltype(encoding_)>("Hunspell_get_dic_encoding");
        spell_ = symbol<decltype(spell_)>("Hunspell_spell");
        suggest_ = symbol<decltype(suggest_)>("Hunspell_suggest");
        free_list_ = symbol<decltype(free_list_)>("Hunspell_free_list");
        if (!create_ || !destroy_ || !encoding_ || !spell_ || !suggest_ || !free_list_) return false;
        const auto *languages = g_get_language_names();
        for (; *languages; ++languages) {
            std::string locale(*languages);
            locale.resize(std::min(locale.size(), locale.find_first_of(".@")));
            if (locale == "C" || locale == "POSIX") continue;
            if (open_locale(locale)) return true;
        }
        const auto *session = g_get_language_names()[0];
        return session && (!std::strncmp(session, "C.", 2) || !std::strcmp(session, "C") || !std::strcmp(session, "POSIX")) &&
               open_locale("en_US");
    }

    std::optional<std::vector<std::string>> corrections(const std::string &word) {
        if (spell_(handle_, word.c_str())) return std::nullopt;
        char **raw = nullptr;
        const int count = suggest_(handle_, &raw, word.c_str());
        struct List {
            decltype(free_list_) release;
            void *handle;
            char **raw;
            int count;
            ~List() { if (raw) release(handle, &raw, count); }
        } list{free_list_, handle_, raw, count};
        std::vector<std::string> items;
        for (int index = 0; raw && index < count && items.size() < max_suggestions; ++index) {
            if (!raw[index]) continue;
            const auto size = strnlen(raw[index], max_word_bytes + 1);
            if (!size || size > max_word_bytes || !g_utf8_validate(raw[index], size, nullptr)) continue;
            std::string value(raw[index], size);
            if (value != word && std::none_of(value.begin(), value.end(), [](unsigned char c) { return c < 0x20; }) &&
                std::find(items.begin(), items.end(), value) == items.end()) items.push_back(std::move(value));
        }
        return items;
    }

private:
    template <typename Pointer> Pointer symbol(const char *name) { return reinterpret_cast<Pointer>(dlsym(library_, name)); }
    bool open_locale(const std::string &locale) {
        if (locale.empty() || locale.size() > 32 || !std::all_of(locale.begin(), locale.end(), [](unsigned char c) {
            return g_ascii_isalnum(c) || c == '_';
        })) return false;
        const auto base = std::filesystem::path(NILWV_SPELL_DICTIONARY_DIR) / locale;
        const auto aff = base.string() + ".aff", dic = base.string() + ".dic";
        std::error_code failure;
        if (!std::filesystem::is_regular_file(aff, failure) || !std::filesystem::is_regular_file(dic, failure)) return false;
        handle_ = create_(aff.c_str(), dic.c_str());
        if (!handle_) return false;
        const auto *encoding = encoding_(handle_);
        if (encoding && g_ascii_strcasecmp(encoding, "UTF-8") == 0) return true;
        destroy_(handle_);
        handle_ = nullptr;
        return false;
    }

    void *library_ = nullptr;
    void *handle_ = nullptr;
    void *(*create_)(const char *, const char *) = nullptr;
    void (*destroy_)(void *) = nullptr;
    char *(*encoding_)(void *) = nullptr;
    int (*spell_)(void *, const char *) = nullptr;
    int (*suggest_)(void *, char ***, const char *) = nullptr;
    void (*free_list_)(void *, char ***, int) = nullptr;
};

using JavaScriptValue = std::unique_ptr<JSCValue, decltype(&g_object_unref)>;
std::optional<double> number_at(JSCValue *array, unsigned index) {
    const JavaScriptValue value(jsc_value_object_get_property_at_index(array, index), g_object_unref);
    if (!value || !jsc_value_is_number(value.get())) return std::nullopt;
    const auto number = jsc_value_to_double(value.get());
    return std::isfinite(number) ? std::optional<double>(number) : std::nullopt;
}
} // namespace

struct SpellMenu::State : std::enable_shared_from_this<State> {
    struct Target {
        std::int64_t id;
        double x, y;
        Clock::time_point time;
        std::string word;
    };
    struct Action {
        std::weak_ptr<State> state;
        std::int64_t id;
        std::uint64_t serial;
        std::string replacement;
    };
    WebKitWebView *view;
    std::string uri;
    Dictionary dictionary;
    std::optional<Target> pending;
    std::uint64_t serial = 0, active = 0;

    State(WebKitWebView *view, std::string uri) : view(view), uri(std::move(uri)) {}

    bool trusted_document() const noexcept {
        const auto *current = webkit_web_view_get_uri(view);
        return current && uri == current && !webkit_web_view_is_loading(view);
    }

    void receive(JSCValue *message) {
        pending.reset();
        if (!trusted_document() || !jsc_value_is_array(message)) return;
        const auto id = number_at(message, 0), x = number_at(message, 1), y = number_at(message, 2);
        if (!id || *id < 1 || *id > 9007199254740991.0 || std::trunc(*id) != *id || !x || !y) return;
        const JavaScriptValue word(jsc_value_object_get_property_at_index(message, 3), g_object_unref);
        if (!word || !jsc_value_is_string(word.get())) return;
        const std::unique_ptr<GBytes, decltype(&g_bytes_unref)> bytes(jsc_value_to_string_as_bytes(word.get()), g_bytes_unref);
        if (!bytes) return;
        gsize size = 0;
        const auto *text = static_cast<const char *>(g_bytes_get_data(bytes.get(), &size));
        if (!size || size > max_word_bytes || !text || !g_utf8_validate(text, size, nullptr)) return;
        pending = Target{static_cast<std::int64_t>(*id), *x, *y, Clock::now(), std::string(text, size)};
    }

    void append_corrections(WebKitContextMenu *menu, WebKitHitTestResult *hit) {
        active = 0;
        const auto target = std::exchange(pending, std::nullopt);
        if (!target || !trusted_document() || !webkit_hit_test_result_context_is_editable(hit) ||
            Clock::now() - target->time > std::chrono::milliseconds(250)) return;
        auto *event = webkit_context_menu_get_event(menu);
        double x, y;
        if (!event || gdk_event_get_event_type(event) != GDK_BUTTON_PRESS ||
            gdk_button_event_get_button(event) != GDK_BUTTON_SECONDARY || !gdk_event_get_position(event, &x, &y)) return;
        auto *widget = GTK_WIDGET(view);
        auto *native = gtk_widget_get_native(widget);
        graphene_point_t position = GRAPHENE_POINT_INIT(static_cast<float>(x), static_cast<float>(y)), local{};
        const auto zoom = webkit_web_view_get_zoom_level(view);
        if (!native || !gtk_widget_compute_point(GTK_WIDGET(native), widget, &position, &local) ||
            std::abs(local.x - target->x * zoom) > 2 || std::abs(local.y - target->y * zoom) > 2) return;
        const auto choices = dictionary.corrections(target->word);
        if (!choices) return;
        active = ++serial;
        webkit_context_menu_prepend(menu, webkit_context_menu_item_new_separator());
        if (choices->empty()) {
            webkit_context_menu_prepend(menu, webkit_context_menu_item_new_from_stock_action(
                WEBKIT_CONTEXT_MENU_ACTION_NO_GUESSES_FOUND));
            return;
        }
        unsigned index = 0;
        for (auto word = choices->rbegin(); word != choices->rend(); ++word) {
            auto action = std::make_unique<Action>(Action{weak_from_this(), target->id, active, *word});
            const auto name = "nilwebview-correct-spelling-" + std::to_string(index++);
            const std::unique_ptr<GSimpleAction, decltype(&g_object_unref)> native_action(
                g_simple_action_new(name.c_str(), nullptr), g_object_unref);
            g_signal_connect_data(native_action.get(), "activate",
                G_CALLBACK(+[](GSimpleAction *, GVariant *, gpointer data) {
                    const auto &action = *static_cast<Action *>(data);
                    if (const auto state = action.state.lock()) {
                        try { state->apply(action); } catch (...) { state->active = 0; }
                    }
                }), action.get(), +[](gpointer data, GClosure *) { delete static_cast<Action *>(data); }, GConnectFlags(0));
            action.release();
            webkit_context_menu_prepend(menu, webkit_context_menu_item_new_from_gaction(
                G_ACTION(native_action.get()), word->c_str(), nullptr));
        }
    }

    void apply(const Action &action) {
        if (active != action.serial || !trusted_document() || !gtk_widget_get_mapped(GTK_WIDGET(view))) return;
        active = 0;
        const auto call = "globalThis.nilwebviewApplySpelling?.(" + std::to_string(action.id) + "," +
            json_string(action.replacement) + ");";
        webkit_web_view_evaluate_javascript(view, call.c_str(), call.size(), world, nullptr, nullptr, nullptr, nullptr);
    }
};

SpellMenu::SpellMenu(WebKitWebView *view, WebKitUserContentManager *manager, std::string uri)
    : state_(std::make_shared<State>(view, std::move(uri))), manager_(manager) {}

SpellMenu::~SpellMenu() {
    if (menu_handler_) g_signal_handler_disconnect(state_->view, menu_handler_);
    if (message_handler_) g_signal_handler_disconnect(manager_, message_handler_);
    if (registered_) webkit_user_content_manager_unregister_script_message_handler(manager_, channel, world);
}

bool SpellMenu::install() {
    if (!state_->dictionary.open()) return false;
    message_handler_ = g_signal_connect(manager_, "script-message-received::nilwebviewSpelling",
        G_CALLBACK(+[](WebKitUserContentManager *, JSCValue *value, gpointer data) {
            auto &state = *static_cast<State *>(data);
            try { state.receive(value); } catch (...) { state.pending.reset(); }
        }), state_.get());
    registered_ = webkit_user_content_manager_register_script_message_handler(manager_, channel, world);
    if (!registered_) return false;
    const auto source = "if (location.href === " + json_string(state_->uri) + ") {" + script + "}";
    auto *injection = webkit_user_script_new_for_world(source.c_str(), WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, world, nullptr, nullptr);
    if (!injection) return false;
    webkit_user_content_manager_add_script(manager_, injection);
    webkit_user_script_unref(injection);
    menu_handler_ = g_signal_connect(state_->view, "context-menu",
        G_CALLBACK(+[](WebKitWebView *, WebKitContextMenu *menu, WebKitHitTestResult *hit, gpointer data) -> gboolean {
            auto &state = *static_cast<State *>(data);
            try { state.append_corrections(menu, hit); } catch (...) { state.active = 0; }
            return FALSE;
        }), state_.get());
    return true;
}

void SpellMenu::document_changed() noexcept {
    state_->pending.reset();
    state_->active = 0;
}
} // namespace nilwebview
