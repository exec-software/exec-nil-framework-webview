// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#pragma once

#include <gtk/gtk.h>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace nilwebview {

struct PortalScreenshotReply {
    std::int32_t code;
    std::string text;
};

class PortalScreenshot {
public:
    PortalScreenshot() = default;
    ~PortalScreenshot();
    PortalScreenshot(const PortalScreenshot &) = delete;
    PortalScreenshot &operator=(const PortalScreenshot &) = delete;

    PortalScreenshotReply command(GtkWindow *owner, std::int64_t command, std::string_view argument);
    void check(GtkWindow *owner) noexcept;
    void invalidate() noexcept;

private:
    struct Request;
    struct WaylandParent;
    void release_unused_wayland_parent() noexcept;
    GdkSurface *surface_ = nullptr;
    std::shared_ptr<WaylandParent> wayland_parent_;
    std::shared_ptr<Request> capture_;
    std::shared_ptr<Request> window_probe_;
    std::shared_ptr<Request> screen_probe_;
};

} // namespace nilwebview
