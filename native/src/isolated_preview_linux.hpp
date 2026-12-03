// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#pragma once

#include <gtk/gtk.h>
#include <webkit/webkit.h>
#include <optional>
#include <string>

namespace nilwebview {

class IsolatedPreview {
public:
    explicit IsolatedPreview(GtkOverlay *overlay);
    ~IsolatedPreview();
    IsolatedPreview(const IsolatedPreview &) = delete;
    IsolatedPreview &operator=(const IsolatedPreview &) = delete;

    bool open(const std::string &address, const char *owner, std::string &failure);
    bool layout(const std::string &rectangle);
    void close() noexcept;
    void back() noexcept;
    void forward() noexcept;
    void reload() noexcept;
    std::string state() const;

private:
    bool create_view(int port);
    bool reserve_blocked_proxy();
    void place() noexcept;
    bool position(GtkWidget *child, GdkRectangle *allocation) const noexcept;

    GtkOverlay *overlay_;
    gulong layout_handler_{};
    WebKitWebView *view_ = nullptr;
    GSocket *blocked_proxy_ = nullptr;
    int blocked_port_ = 0;
    int port_ = 0;
    std::optional<GdkRectangle> bounds_;
    const char *error_ = nullptr;
};
} // namespace nilwebview
