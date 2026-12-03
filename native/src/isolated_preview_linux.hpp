// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#pragma once

#include "owned_inspection_linux.hpp"
#include "preview_network_linux.hpp"
#include <gtk/gtk.h>
#include <webkit/webkit.h>
#include <optional>
#include <string>

namespace nilwebview {

class IsolatedPreview {
public:
    IsolatedPreview(GtkOverlay *overlay, bool disable_acceleration);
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
    SnapshotReply snapshot(std::int64_t command, const std::string &argument);
    SnapshotReply inspect(std::int64_t command, const std::string &argument);
    void check_observations() noexcept;
    void cancel_observations() noexcept;

private:
    bool create_view(int port, bool public_page);
    bool reserve_blocked_proxy();
    bool permits(const char *address) const;
    void place() noexcept;
    bool position(GtkWidget *child, GdkRectangle *allocation) const noexcept;

    GtkOverlay *overlay_;
    const bool disable_acceleration_;
    gulong layout_handler_{};
    WebKitWebView *view_ = nullptr;
    PreviewNetwork network_;
    GSocket *blocked_proxy_ = nullptr;
    int blocked_port_ = 0;
    int port_ = 0;
    bool public_page_ = false;
    bool snapshot_document_ = false;
    bool inspection_available_ = false;
    std::string committed_address_;
    std::optional<GdkRectangle> bounds_;
    const char *error_ = nullptr;
    OwnedSnapshot snapshot_;
    OwnedInspection inspection_;
};
} // namespace nilwebview
