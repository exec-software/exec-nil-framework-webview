// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#pragma once

#include <gio/gio.h>
#include <atomic>
#include <string>

namespace nilwebview {

// A SOCKS5 endpoint for an ephemeral WebView session. Only public web
// destinations are reachable, and the resolved address is used for connect.
class PreviewNetwork {
public:
    PreviewNetwork() = default;
    ~PreviewNetwork();
    PreviewNetwork(const PreviewNetwork &) = delete;
    PreviewNetwork &operator=(const PreviewNetwork &) = delete;

    std::string start(unsigned selected_port);
    void stop() noexcept;

private:
    static gboolean accept(GSocketService *, GSocketConnection *, GObject *, gpointer);
    static void serve(gpointer, gpointer);

    GSocketService *listener_ = nullptr;
    GThreadPool *workers_ = nullptr;
    GCancellable *cancel_ = nullptr;
    std::atomic<unsigned> pending_{0};
    unsigned selected_port_ = 0;
};

} // namespace nilwebview
