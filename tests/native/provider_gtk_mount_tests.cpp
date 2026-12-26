// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#include "nilwebview/provider_v1.h"
#include "nilwebview/gtk4_v1.h"
#include "nilwebview/window_control_v1.h"
#include "nilwebview/preview_v1.h"
#include <dlfcn.h>
#include <gtk/gtk.h>
#include <webkit/webkit.h>
#include <cstdio>
#include <cstdlib>

namespace {
void check(bool ok, const char *step) {
    if (ok) return;
    std::fprintf(stderr, "GTK4 child mount failed at %s\n", step);
    std::exit(EXIT_FAILURE);
}

template <class Predicate>
void wait_for(Predicate done, const char *step) {
    const auto deadline = g_get_monotonic_time() + 15 * G_TIME_SPAN_SECOND;
    while (!done()) {
        check(g_get_monotonic_time() < deadline, step);
        g_main_context_iteration(nullptr, FALSE);
        g_usleep(1000);
    }
}
} // namespace

int main() {
    auto *api = nilwebview_provider_v1_get_api(NILWV_ABI_V1, sizeof(nilwv_api_v1));
    check(api && api->size == sizeof(nilwv_api_v1), "base ABI");
    nilwv_context_v1 *context = nullptr;
    nilwv_result_v1 result{sizeof(nilwv_result_v1), 0, 0, {}};
    api->context_create(&context, &result);
    check(!result.code && context, "desktop context");

    auto *host = GTK_WINDOW(gtk_window_new());
    auto *slot = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_child(host, slot);
    gtk_window_set_default_size(host, 640, 400);
    gtk_window_present(host);
    auto *tops = gtk_window_get_toplevels();
    const auto count = g_list_model_get_n_items(tops);

    nilwebview_provider_v1_mount_gtk4(context, nullptr, &result);
    check(result.code == NILWV_E_ARGUMENT, "null slot");
    nilwebview_provider_v1_mount_gtk4(context, host, &result);
    check(result.code == NILWV_E_ARGUMENT, "wrong widget type");
    auto *label = gtk_label_new("host content");
    gtk_box_append(GTK_BOX(slot), label);
    nilwebview_provider_v1_mount_gtk4(context, slot, &result);
    check(result.code == NILWV_E_BUSY && gtk_widget_get_first_child(slot) == label, "occupied slot");
    gtk_box_remove(GTK_BOX(slot), label);

    nilwebview_provider_v1_mount_gtk4(context, slot, &result);
    const auto id = result.number;
    check(!result.code && id > 0, "mount");
    auto *child = gtk_widget_get_first_child(slot);
    check(WEBKIT_IS_WEB_VIEW(child) && !gtk_widget_get_next_sibling(child), "single WebKit child");
    check(!gtk_widget_get_visible(child) && gtk_widget_get_hexpand(child) &&
          gtk_widget_get_vexpand(child), "hidden expanding child");
    nilwebview_provider_v1_mount_gtk4(context, slot, &result);
    check(result.code == NILWV_E_BUSY && gtk_widget_get_first_child(slot) == child, "second mount");
    api->show(context, id, &result);
    check(result.code == NILWV_E_NOT_READY && !gtk_widget_get_visible(child), "show before Ready");

    const auto expect_ready = [&](int64_t window) {
        wait_for([&] {
            api->poll(context, window, &result);
            check(!result.code, "poll");
            return result.number != 0;
        }, "readiness timeout");
        const auto event = result.number;
        api->event_number(context, event, {"kind", 4}, &result);
        check(!result.code && result.number == NILWV_EVENT_READY, "Ready event");
        api->release_event(context, event, &result);
        check(!result.code, "release Ready event");
    };
    expect_ready(id);
    check(!gtk_widget_get_visible(child), "hidden until show");
    api->show(context, id, &result);
    check(!result.code && gtk_widget_get_visible(child), "show");
    const auto fills_slot = [&] {
        return gtk_widget_get_mapped(child) && gtk_widget_get_width(child) > 0 &&
               gtk_widget_get_width(child) == gtk_widget_get_width(slot) &&
               gtk_widget_get_height(child) == gtk_widget_get_height(slot);
    };
    wait_for(fills_slot, "initial allocation");
    check(g_list_model_get_n_items(tops) == count, "no new toplevel");

    // The UI owns the enclosing shell. A child must neither hide the
    // host nor attach a preview to its content.
    auto control = reinterpret_cast<nilwv_window_control_v1_fn>(
        dlsym(RTLD_DEFAULT, NILWV_WINDOW_CONTROL_V1_SYMBOL));
    auto preview = reinterpret_cast<nilwv_preview_v1_fn>(
        dlsym(RTLD_DEFAULT, NILWV_PREVIEW_V1_SYMBOL));
    check(control && preview, "desktop extension exports");
    control(context, id, NILWV_WINDOW_HIDE, &result);
    check(result.code == NILWV_E_UNAVAILABLE && gtk_widget_get_visible(GTK_WIDGET(host)) &&
          fills_slot(), "mounted window control preserves host");
    preview(context, id, NILWV_PREVIEW_STATE, {}, &result);
    check(result.code == NILWV_E_UNAVAILABLE && gtk_widget_get_first_child(slot) == child &&
          !gtk_widget_get_next_sibling(child), "mounted preview preserves slot");

    gtk_widget_set_size_request(slot, 720, 480);
    wait_for([&] { return fills_slot() && gtk_widget_get_width(child) >= 720 &&
                          gtk_widget_get_height(child) >= 480; }, "resize");
    gtk_widget_set_visible(slot, FALSE);
    check(!gtk_widget_get_mapped(child), "hide slot");
    gtk_widget_set_visible(slot, TRUE);
    wait_for(fills_slot, "restore slot");

    api->evaluate_function(context, id, {"return 1;", 9}, &result);
    check(!result.code && result.number > 0, "start pending script");
    api->close(context, id, &result);
    check(!result.code && gtk_window_get_child(host) == slot &&
          !gtk_widget_get_first_child(slot), "close preserves host");
    api->show(context, id, &result);
    check(result.code == NILWV_E_HANDLE, "stale handle");

    // Standalone windows still own a shell and leave the host slot alone.
    api->window(context, {"ordinary", 8}, 320, 200, &result);
    const auto standalone = result.number;
    check(!result.code && standalone > 0 && g_list_model_get_n_items(tops) == count + 1 &&
          !gtk_widget_get_first_child(slot), "standalone window");
    expect_ready(standalone);
    control(context, standalone, NILWV_WINDOW_QUERY_STATE, &result);
    check(!result.code, "standalone window control");
    api->close(context, standalone, &result);
    check(!result.code && g_list_model_get_n_items(tops) == count, "standalone close");

    nilwebview_provider_v1_mount_gtk4(context, slot, &result);
    check(!result.code && result.number > 0 && result.number != id, "reuse slot");
    api->context_destroy(context);
    check(!gtk_widget_get_first_child(slot), "destroy during initialization");
    gtk_window_destroy(host);
    for (int i = 0; i < 64; ++i) g_main_context_iteration(nullptr, FALSE);
    return EXIT_SUCCESS;
}
