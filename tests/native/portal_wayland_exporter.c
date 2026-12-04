/* Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT */
/* Test-only Weston module. Real desktop dialogs and pixels are never accessed. */
#include <libweston/libweston.h>
#include <wayland-server-core.h>
#include <stdio.h>
#include <stdlib.h>
#include "xdg-foreign-server.h"

struct fixture_export {
    struct wl_resource *resource;
    struct wl_event_source *timer;
    char handle[48];
};

static unsigned sequence;

static void destroy_request(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void destroy_export(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    struct fixture_export *ticket = wl_resource_get_user_data(resource);
    fprintf(stderr, "foreign-fixture retired %s\n", ticket->handle);
    wl_resource_destroy(resource);
}

static const struct zxdg_exported_v2_interface exported = { destroy_export };

static void released(struct wl_resource *resource) {
    struct fixture_export *ticket = wl_resource_get_user_data(resource);
    if (ticket->timer)
        wl_event_source_remove(ticket->timer);
    fprintf(stderr, "foreign-fixture dropped %s\n", ticket->handle);
    free(ticket);
}

static int ready(void *data) {
    struct fixture_export *ticket = data;
    wl_event_source_remove(ticket->timer);
    ticket->timer = NULL;
    zxdg_exported_v2_send_handle(ticket->resource, ticket->handle);
    fprintf(stderr, "foreign-fixture sent %s\n", ticket->handle);
    return 0;
}

static void export_toplevel(struct wl_client *client, struct wl_resource *exporter,
                            uint32_t id, struct wl_resource *surface) {
    struct fixture_export *ticket = calloc(1, sizeof *ticket);
    if (!ticket) {
        wl_client_post_no_memory(client);
        return;
    }
    ticket->resource = wl_resource_create(client, &zxdg_exported_v2_interface, 1, id);
    if (!ticket->resource) {
        free(ticket);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(ticket->resource, &exported, ticket, released);
    snprintf(ticket->handle, sizeof ticket->handle, "nilwv-portal-fixture-%u", ++sequence);
    struct wl_display *display = wl_resource_get_user_data(exporter);
    ticket->timer = wl_event_loop_add_timer(wl_display_get_event_loop(display), ready, ticket);
    if (!ticket->timer || wl_event_source_timer_update(ticket->timer, 130) < 0) {
        wl_client_post_no_memory(client);
        wl_resource_destroy(ticket->resource);
        return;
    }
    fprintf(stderr, "foreign-fixture requested %s surface %u\n", ticket->handle, wl_resource_get_id(surface));
}

static const struct zxdg_exporter_v2_interface exporter = { destroy_request, export_toplevel };

static void bind_exporter(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)version;
    struct wl_resource *resource = wl_resource_create(client, &zxdg_exporter_v2_interface, 1, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &exporter, data, NULL);
}

WL_EXPORT int wet_module_init(struct weston_compositor *compositor, int *argc, char *argv[]) {
    (void)argc;
    (void)argv;
    struct wl_display *display = compositor->wl_display;
    return wl_global_create(display, &zxdg_exporter_v2_interface, 1, display, bind_exporter) ? 0 : -1;
}
