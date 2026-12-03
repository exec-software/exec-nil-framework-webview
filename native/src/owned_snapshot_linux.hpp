// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#pragma once

#include <webkit/webkit.h>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace nilwebview {

struct SnapshotReply {
    std::int32_t code;
    std::string text;
};

// The caller supplies the exact GTK-owned view, and invalidates the ticket
// when its document or embedding changes. Neither async callback retains it.
class OwnedSnapshot {
public:
    OwnedSnapshot() = default;
    ~OwnedSnapshot();
    OwnedSnapshot(const OwnedSnapshot &) = delete;
    OwnedSnapshot &operator=(const OwnedSnapshot &) = delete;

    SnapshotReply begin(WebKitWebView *view);
    SnapshotReply command(WebKitWebView *view, std::int64_t command, std::string_view argument);
    void check(WebKitWebView *view) noexcept;
    void invalidate() noexcept;

private:
    struct Request;
    static void captured(GObject *, GAsyncResult *, gpointer) noexcept;
    static void encoded(GObject *, GAsyncResult *, gpointer) noexcept;

    std::shared_ptr<Request> request_;
};
} // namespace nilwebview
