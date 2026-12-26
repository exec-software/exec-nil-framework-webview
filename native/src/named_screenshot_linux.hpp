// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#pragma once

#include <gtk/gtk.h>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace nilwebview {

struct NamedScreenshotReply {
    std::int32_t code;
    std::string text;
};

class NamedScreenshot {
public:
    NamedScreenshot();
    ~NamedScreenshot();
    NamedScreenshot(const NamedScreenshot &) = delete;
    NamedScreenshot &operator=(const NamedScreenshot &) = delete;

    NamedScreenshotReply command(GtkWindow *owner, std::int64_t operation, std::string_view argument,
                                 const std::vector<GdkSurface *> &owned);
    void check(GtkWindow *owner) noexcept;
    void invalidate() noexcept;

private:
    struct Selection;
    GdkSurface *surface_ = nullptr;
    std::unique_ptr<Selection> selected_;
};

} // namespace nilwebview
