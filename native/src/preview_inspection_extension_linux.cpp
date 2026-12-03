// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#include "preview_inspection_protocol.hpp"
#include <webkit/webkit-web-process-extension.h>
#include <gmodule.h>
#include <algorithm>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <string>

namespace {
using namespace nilwebview::preview_inspection;

template <typename T> using Object = std::unique_ptr<T, decltype(&g_object_unref)>;
constexpr char page_data[] = "nilwebview-preview-inspection-state";

struct Line {
    unsigned level;
    std::string text;
    std::string source;
    unsigned number;
};

struct Document {
    std::deque<Line> lines;
    unsigned messages = 0;
    bool collects_script_messages = false;
};

struct PageState {
    std::shared_ptr<Document> document = std::make_shared<Document>();
};

std::string bounded_text(const char *value, std::size_t maximum) {
    if (!value) return {};
    const char *end = nullptr;
    const auto length = strnlen(value, maximum + 1);
    const auto limit = std::min(length, maximum);
    g_utf8_validate(value, limit, &end);
    std::string result(value, static_cast<std::size_t>(end - value));
    for (char &byte : result) {
        const auto octet = static_cast<unsigned char>(byte);
        if ((octet < 32 && byte != '\n' && byte != '\t') || octet == 127) byte = ' ';
    }
    return result;
}

std::string read_property(JSCValue *value, const char *key, std::size_t limit, bool *truncated = nullptr) {
    const Object<JSCValue> entry(jsc_value_object_get_property(value, key), g_object_unref);
    if (!entry || !jsc_value_is_string(entry.get())) return {};
    const std::unique_ptr<char, decltype(&g_free)> string(jsc_value_to_string(entry.get()), g_free);
    if (truncated) *truncated = string && strnlen(string.get(), limit + 1) > limit;
    return bounded_text(string.get(), limit);
}

void record(Document &document, unsigned level, const char *text, const char *source, unsigned number) noexcept {
    if (document.messages < std::numeric_limits<unsigned>::max()) ++document.messages;
    if (level > 1) return;
    try {
        if (document.lines.size() == max_logs) document.lines.pop_front();
        document.lines.push_back({level, bounded_text(text, max_line), bounded_text(source, max_source), number});
    } catch (...) {
        // An occasional failed allocation must not bring down the web process.
    }
}

void record_message(WebKitWebPage *, WebKitConsoleMessage *message, gpointer data) noexcept {
    auto &document = *static_cast<PageState *>(data)->document;
    const auto source = webkit_console_message_get_source(message);
    if (document.collects_script_messages &&
        (source == WEBKIT_CONSOLE_MESSAGE_SOURCE_CONSOLE_API || source == WEBKIT_CONSOLE_MESSAGE_SOURCE_JAVASCRIPT)) return;
    const auto level = webkit_console_message_get_level(message);
    record(document, level == WEBKIT_CONSOLE_MESSAGE_LEVEL_ERROR ? 1u :
        level == WEBKIT_CONSOLE_MESSAGE_LEVEL_WARNING ? 0u : 2u,
        webkit_console_message_get_text(message), webkit_console_message_get_source_id(message),
        webkit_console_message_get_line(message));
}

void record_script_message(unsigned level, const char *message, const char *source, unsigned line, gpointer state) noexcept {
    if (auto document = static_cast<std::weak_ptr<Document> *>(state)->lock())
        record(*document, level, message, source, line);
}

bool collect_script_messages(WebKitFrame *frame, const std::shared_ptr<Document> &document) {
    const Object<JSCContext> global(webkit_frame_get_js_context(frame), g_object_unref);
    if (!global) return false;
    auto lifetime = std::make_unique<std::weak_ptr<Document>>(document);
    const Object<JSCValue> callback(jsc_value_new_function(global.get(), nullptr, G_CALLBACK(record_script_message), lifetime.release(),
        +[](gpointer state) { delete static_cast<std::weak_ptr<Document> *>(state); },
        G_TYPE_NONE, 4, G_TYPE_UINT, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_UINT), g_object_unref);
    if (!callback) return false;

    // Some WebKitGTK builds omit script-originated messages from the extension
    // signal. Retain the common application calls without exposing a script
    // channel or a global native function to the observed document.
    constexpr char collect[] = R"JS((push => {
        const apply = Reflect.apply;
        const stringify = String;
        const abbreviate = item => {
            if (item === null) return 'null';
            const type = typeof item;
            if (type === 'object' || type === 'function') return '[' + type + ']';
            return stringify(item).slice(0, 160);
        };
        for (const [method, level] of [['warn', 0], ['error', 1], ['log', 2], ['info', 2], ['debug', 2]]) {
            const original = console[method];
            if (typeof original !== 'function') continue;
            console[method] = function (...args) {
                try {
                    const message = args.slice(0, 5).map(abbreviate).join(' ').slice(0, 320);
                    push(level, message, '', 0);
                } catch {}
                return apply(original, this, args);
            };
        }
        addEventListener('error', event => {
            if (typeof event.message === 'string')
                push(1, event.message.slice(0, 320), (event.filename || '').slice(0, 160), event.lineno >>> 0);
        });
        addEventListener('unhandledrejection', event => {
            push(1, ('Unhandled rejection: ' + abbreviate(event.reason)).slice(0, 320), '', 0);
        });
        return true;
    }))JS";
    const Object<JSCValue> setup(jsc_context_evaluate(global.get(), collect, -1), g_object_unref);
    if (!setup || !jsc_value_is_function(setup.get())) return false;
    JSCValue *args[] = {callback.get()};
    const Object<JSCValue> accepted(jsc_value_function_callv(setup.get(), 1, args), g_object_unref);
    return accepted && jsc_value_is_boolean(accepted.get()) && jsc_value_to_boolean(accepted.get());
}

gboolean observe_document(WebKitWebPage *page, WebKitUserMessage *request, gpointer data) noexcept {
    if (g_strcmp0(webkit_user_message_get_name(request), name)) return FALSE;
    const auto &document = *static_cast<PageState *>(data)->document;
    try {
        G_GNUC_BEGIN_IGNORE_DEPRECATIONS
        auto *frame = webkit_web_page_get_main_frame(page);
        G_GNUC_END_IGNORE_DEPRECATIONS
        if (!frame) return FALSE;
        auto *world = static_cast<WebKitScriptWorld *>(g_object_get_data(G_OBJECT(page), "nilwebview-inspection-world"));
        const Object<JSCContext> scope(webkit_frame_get_js_context_for_script_world(frame, world), g_object_unref);
        if (!scope) return FALSE;
        constexpr char read_document[] = R"JS((() => {
            const body = document.body;
            const rendered = body ? body.innerText : '';
            return {
                title: document.title.slice(0, 513).replaceAll('\u0000', ' '),
                text: rendered.slice(0, 12001).replaceAll('\u0000', ' '),
                truncated: rendered.length > 12000,
            };
        })())JS";
        const Object<JSCValue> value(jsc_context_evaluate(scope.get(), read_document, -1), g_object_unref);
        if (!value || !jsc_value_is_object(value.get())) return FALSE;
        const auto uri = bounded_text(webkit_web_page_get_uri(page), max_uri);
        const auto title = read_property(value.get(), "title", max_title);
        bool text_truncated = false;
        const auto text = read_property(value.get(), "text", max_rendered, &text_truncated);
        const Object<JSCValue> truncated(jsc_value_object_get_property(value.get(), "truncated"), g_object_unref);
        GVariantBuilder lines;
        g_variant_builder_init(&lines, G_VARIANT_TYPE("a(ussu)"));
        for (const auto &line : document.lines)
            g_variant_builder_add(&lines, "(ussu)", line.level, line.text.c_str(), line.source.c_str(), line.number);
        auto *reply = webkit_user_message_new(name, g_variant_new("(sssbu@a(ussu))",
            uri.c_str(), title.c_str(), text.c_str(),
            text_truncated || (truncated && jsc_value_to_boolean(truncated.get())),
            document.messages, g_variant_builder_end(&lines)));
        webkit_user_message_send_reply(request, reply);
        return TRUE;
    } catch (...) {
        return FALSE;
    }
}

void reset_document(WebKitScriptWorld *, WebKitWebPage *page, WebKitFrame *frame, gpointer) noexcept {
    if (!webkit_frame_is_main_frame(frame)) return;
    auto *state = static_cast<PageState *>(g_object_get_data(G_OBJECT(page), page_data));
    if (!state) return;
    try {
        state->document = std::make_shared<Document>();
        state->document->collects_script_messages = collect_script_messages(frame, state->document);
    } catch (...) {
        state->document->lines.clear();
        state->document->messages = 0;
    }
}
}

extern "C" G_MODULE_EXPORT void webkit_web_process_extension_initialize(WebKitWebProcessExtension *extension) {
    auto *world = webkit_script_world_new_with_name(name);
    g_object_set_data_full(G_OBJECT(extension), "nilwebview-inspection-world", world, g_object_unref);
    g_signal_connect_object(webkit_script_world_get_default(), "window-object-cleared", G_CALLBACK(reset_document), extension, G_CONNECT_DEFAULT);
    g_signal_connect(extension, "page-created", G_CALLBACK(+[](WebKitWebProcessExtension *owner, WebKitWebPage *page, gpointer) noexcept {
        try {
            auto state = std::make_unique<PageState>();
            g_signal_connect(page, "console-message-sent", G_CALLBACK(record_message), state.get());
            g_signal_connect(page, "user-message-received", G_CALLBACK(observe_document), state.get());
            g_object_set_data_full(G_OBJECT(page), page_data, state.release(), +[](gpointer value) { delete static_cast<PageState *>(value); });
            auto *world = g_object_get_data(G_OBJECT(owner), "nilwebview-inspection-world");
            g_object_set_data_full(G_OBJECT(page), "nilwebview-inspection-world", g_object_ref(world), g_object_unref);
        } catch (...) {
            // Other Preview behavior continues if no inspection state could be created.
        }
    }), nullptr);
}
