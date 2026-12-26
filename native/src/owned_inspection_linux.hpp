// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#pragma once

#include "owned_snapshot_linux.hpp"
#include <webkit/webkit.h>

namespace nilwebview {

// The extension is confined to the owned Preview's separate WebKit context.
bool configure_preview_inspection(WebKitWebContext *);

class OwnedInspection {
public:
    OwnedInspection() = default;
    ~OwnedInspection();
    OwnedInspection(const OwnedInspection &) = delete;
    OwnedInspection &operator=(const OwnedInspection &) = delete;

    SnapshotReply begin(WebKitWebView *);
    SnapshotReply command(WebKitWebView *, std::int64_t, std::string_view);
    void check(WebKitWebView *) noexcept;
    void invalidate() noexcept;

private:
    struct Request;
    static void completed(GObject *, GAsyncResult *, gpointer) noexcept;
    std::shared_ptr<Request> request_;
};
}
