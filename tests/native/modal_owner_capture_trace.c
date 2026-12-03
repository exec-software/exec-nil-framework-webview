#define _GNU_SOURCE
#include <dlfcn.h>
#include <gtk/gtk.h>
#include <stdio.h>
#include <string.h>
#include <webkit/webkit.h>

static const char *fixture_title(GtkWindow *window)
{
    const char *title = gtk_window_get_title(window);
    return title && g_str_has_prefix(title, "NIL Owner Fixture ") ? title : NULL;
}

static const char *view_title(WebKitWebView *view)
{
    GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(view));
    return GTK_IS_WINDOW(root) ? fixture_title(GTK_WINDOW(root)) : NULL;
}

static void unmapped(GtkWidget *window, gpointer data)
{
    (void)data;
    const char *title = fixture_title(GTK_WINDOW(window));
    if (title) fprintf(stderr, "fixture unmap %s\n", title);
}

static void state_changed(GdkToplevel *surface, GParamSpec *property, GtkWindow *window)
{
    (void)property;
    const char *title = fixture_title(window);
    if (title && (gdk_toplevel_get_state(surface) & GDK_TOPLEVEL_STATE_MINIMIZED))
        fprintf(stderr, "fixture state minimized %s\n", title);
}

static void mapped(GtkWidget *widget, gpointer data)
{
    (void)data;
    GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(widget));
    if (GDK_IS_TOPLEVEL(surface) && !g_object_get_data(G_OBJECT(surface), "nil-fixture-toplevel")) {
        g_object_set_data(G_OBJECT(surface), "nil-fixture-toplevel", GINT_TO_POINTER(1));
        g_signal_connect_object(surface, "notify::state", G_CALLBACK(state_changed), widget, 0);
    }
}

void gtk_window_set_title(GtkWindow *window, const char *title)
{
    typedef void (*original)(GtkWindow *, const char *);
    ((original)dlsym(RTLD_NEXT, "gtk_window_set_title"))(window, title);
    if (fixture_title(window) && !g_object_get_data(G_OBJECT(window), "nil-fixture-unmap")) {
        g_signal_connect(window, "unmap", G_CALLBACK(unmapped), NULL);
        g_signal_connect(window, "map", G_CALLBACK(mapped), NULL);
        g_object_set_data(G_OBJECT(window), "nil-fixture-unmap", GINT_TO_POINTER(1));
    }
}

void gtk_window_minimize(GtkWindow *window)
{
    typedef void (*original)(GtkWindow *);
    const char *title = fixture_title(window);
    if (title) fprintf(stderr, "fixture minimize %s\n", title);
    ((original)dlsym(RTLD_NEXT, "gtk_window_minimize"))(window);
}

void gtk_widget_set_visible(GtkWidget *widget, gboolean visible)
{
    typedef void (*original)(GtkWidget *, gboolean);
    const char *title = GTK_IS_WINDOW(widget) ? fixture_title(GTK_WINDOW(widget)) : NULL;
    if (title && !visible) fprintf(stderr, "fixture hide %s\n", title);
    ((original)dlsym(RTLD_NEXT, "gtk_widget_set_visible"))(widget, visible);
}

void gtk_window_destroy(GtkWindow *window)
{
    typedef void (*original)(GtkWindow *);
    const char *title = fixture_title(window);
    if (title) fprintf(stderr, "fixture destroy %s\n", title);
    ((original)dlsym(RTLD_NEXT, "gtk_window_destroy"))(window);
}

static void finalized(gpointer title, GObject *retired)
{
    (void)retired;
    fprintf(stderr, "fixture finalize %s\n", (const char *)title);
    g_free(title);
}

static void observe_capture(WebKitWebView *view)
{
    const char *title = view_title(view);
    if (title && !g_object_get_data(G_OBJECT(view), "nil-fixture-capture")) {
        g_object_set_data(G_OBJECT(view), "nil-fixture-capture", GINT_TO_POINTER(1));
        g_object_weak_ref(G_OBJECT(view), finalized, g_strdup(title));
    }
}

static void *webkit_symbol(const char *name)
{
    void *library = dlopen("libwebkitgtk-6.0.so.4", RTLD_NOW | RTLD_NOLOAD);
    void *symbol = dlsym(library, name);
    if (library) dlclose(library);
    return symbol;
}

WebKitSettings *webkit_web_view_get_settings(WebKitWebView *view)
{
    typedef WebKitSettings *(*original)(WebKitWebView *);
    observe_capture(view);
    return ((original)webkit_symbol("webkit_web_view_get_settings"))(view);
}

WebKitMediaCaptureState webkit_web_view_get_microphone_capture_state(WebKitWebView *view)
{
    typedef WebKitMediaCaptureState (*original)(WebKitWebView *);
    observe_capture(view);
    return ((original)webkit_symbol("webkit_web_view_get_microphone_capture_state"))(view);
}

void webkit_web_view_set_microphone_capture_state(WebKitWebView *view, WebKitMediaCaptureState state)
{
    typedef void (*original)(WebKitWebView *, WebKitMediaCaptureState);
    const char *title = view_title(view);
    if (title) fprintf(stderr, "fixture setter %s\n", title);
    ((original)webkit_symbol("webkit_web_view_set_microphone_capture_state"))(view, state);
}
