// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#include "preview_network_linux.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <ifaddrs.h>
#include <memory>
#include <netinet/in.h>
#include <poll.h>

namespace nilwebview {
namespace {
template<class T> using Object = std::unique_ptr<T, decltype(&g_object_unref)>;

constexpr int handshake_timeout = 4;
constexpr int idle_timeout = 45000;
constexpr unsigned max_pending = 64;

bool public_preview_address(GInetAddress *address) noexcept {
    const auto *ip = g_inet_address_to_bytes(address);
    if (g_inet_address_get_family(address) == G_SOCKET_FAMILY_IPV4) {
        // IANA special-use ranges, directed broadcast, and multicast are unavailable.
        return ip[0] != 0 && ip[0] != 10 && ip[0] != 127 && ip[0] < 224 &&
            !(ip[0] == 100 && ip[1] >= 64 && ip[1] <= 127) && !(ip[0] == 169 && ip[1] == 254) &&
            !(ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) &&
            !(ip[0] == 192 && ((ip[1] == 0 && (ip[2] == 0 || ip[2] == 2)) ||
                              (ip[1] == 88 && ip[2] == 99) || ip[1] == 168)) &&
            !(ip[0] == 198 && (ip[1] == 18 || ip[1] == 19 || (ip[1] == 51 && ip[2] == 100))) &&
            !(ip[0] == 203 && ip[1] == 0 && ip[2] == 113);
    }
    // Restrict IPv6 to global unicast, excluding transition and documentation ranges.
    return (ip[0] & 0xe0) == 0x20 && !(ip[0] == 0x20 && (ip[1] == 0x02 ||
        (ip[1] == 0x01 && (ip[2] < 0x02 || (ip[2] == 0x0d && ip[3] == 0xb8))))) &&
        !(ip[0] == 0x3f && ip[1] == 0xff && (ip[2] & 0xf0) == 0);
}

bool assigned_to_host(GInetAddress *address) noexcept {
    ifaddrs *interfaces = nullptr;
    if (getifaddrs(&interfaces) != 0) return true;
    const std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> owner(interfaces, freeifaddrs);
    for (const auto *entry = interfaces; entry; entry = entry->ifa_next) {
        if (!entry->ifa_addr) continue;
        const auto *bytes = g_inet_address_to_bytes(address);
        if (entry->ifa_addr->sa_family == AF_INET && g_inet_address_get_family(address) == G_SOCKET_FAMILY_IPV4) {
            const auto &local = reinterpret_cast<const sockaddr_in *>(entry->ifa_addr)->sin_addr;
            if (!std::memcmp(bytes, &local, sizeof local)) return true;
        } else if (entry->ifa_addr->sa_family == AF_INET6 && g_inet_address_get_family(address) == G_SOCKET_FAMILY_IPV6) {
            const auto &local = reinterpret_cast<const sockaddr_in6 *>(entry->ifa_addr)->sin6_addr;
            if (!std::memcmp(bytes, &local, sizeof local)) return true;
        }
    }
    return false;
}

class Handshake {
public:
    Handshake(GSocketConnection *socket, GCancellable *cancel)
        : input_(g_io_stream_get_input_stream(G_IO_STREAM(socket))),
          output_(g_io_stream_get_output_stream(G_IO_STREAM(socket))), cancel_(cancel) {}

    bool read(void *bytes, std::size_t size) {
        gsize actual = 0;
        return g_input_stream_read_all(input_, bytes, size, &actual, cancel_, nullptr) && actual == size;
    }

    template<std::size_t Size> bool send(const std::array<unsigned char, Size> &bytes) {
        return g_output_stream_write_all(output_, bytes.data(), bytes.size(), nullptr, cancel_, nullptr);
    }

    void reply(unsigned char status) {
        send(std::array<unsigned char, 10>{5, status, 0, 1});
    }

private:
    GInputStream *input_;
    GOutputStream *output_;
    GCancellable *cancel_;
};

std::string request_host(Handshake &peer, unsigned char type) {
    if (type == 3) {
        unsigned char size = 0;
        if (!peer.read(&size, 1) || !size || size > 253) return {};
        std::string name(size, '\0');
        if (!peer.read(name.data(), size)) return {};
        for (const auto octet : name) {
            if (!g_ascii_isalnum(octet) && octet != '-' && octet != '.') return {};
        }
        return name;
    }
    if (type != 1 && type != 4) return {};
    std::array<unsigned char, 16> address{};
    if (!peer.read(address.data(), type == 1 ? 4 : 16)) return {};
    const Object<GInetAddress> literal(g_inet_address_new_from_bytes(address.data(),
        type == 1 ? G_SOCKET_FAMILY_IPV4 : G_SOCKET_FAMILY_IPV6), g_object_unref);
    const std::unique_ptr<char, decltype(&g_free)> host(g_inet_address_to_string(literal.get()), g_free);
    return host.get();
}

GSocketConnection *connect_public(const std::string &host, unsigned port, GCancellable *cancel) {
    const Object<GResolver> resolver(g_resolver_get_default(), g_object_unref);
    const std::unique_ptr<GList, decltype(&g_resolver_free_addresses)> addresses(
        g_resolver_lookup_by_name(resolver.get(), host.c_str(), cancel, nullptr), g_resolver_free_addresses);
    const Object<GSocketClient> client(g_socket_client_new(), g_object_unref);
    g_socket_client_set_timeout(client.get(), handshake_timeout);
    g_socket_client_set_enable_proxy(client.get(), FALSE);
    unsigned tried = 0;
    for (auto *entry = addresses.get(); entry && tried < 4 && !g_cancellable_is_cancelled(cancel); entry = entry->next) {
        auto *address = G_INET_ADDRESS(entry->data);
        if (!public_preview_address(address) || assigned_to_host(address)) continue;
        ++tried;
        const Object<GSocketAddress> exact(g_inet_socket_address_new(address, port), g_object_unref);
        if (auto *connection = g_socket_client_connect(client.get(), G_SOCKET_CONNECTABLE(exact.get()), cancel, nullptr))
            return connection;
    }
    return nullptr;
}

struct Direction {
    std::array<char, 32768> data{};
    std::size_t start = 0;
    std::size_t end = 0;
    bool eof = false;

    bool ready_to_read() const { return !eof && start == end; }
    bool ready_to_write() const { return start < end; }

    bool receive(GSocket *source, GSocket *target, GCancellable *cancel) {
        GError *failure = nullptr;
        const auto count = g_socket_receive(source, data.data(), data.size(), cancel, &failure);
        const bool retry = g_error_matches(failure, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK);
        g_clear_error(&failure);
        if (count < 0) return retry;
        if (count == 0) {
            eof = true;
            g_socket_shutdown(target, FALSE, TRUE, nullptr);
        }
        start = 0;
        end = count;
        return true;
    }

    bool send(GSocket *target, GCancellable *cancel) {
        GError *failure = nullptr;
        const auto count = g_socket_send(target, data.data() + start, end - start, cancel, &failure);
        const bool retry = g_error_matches(failure, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK);
        g_clear_error(&failure);
        if (count <= 0) return retry;
        start += count;
        return true;
    }
};

void relay(GSocket *client, GSocket *upstream, GCancellable *cancel) {
    g_socket_set_blocking(client, FALSE);
    g_socket_set_blocking(upstream, FALSE);
    GPollFD interrupted{};
    if (!g_cancellable_make_pollfd(cancel, &interrupted)) return;
    std::array<pollfd, 3> channels{{{g_socket_get_fd(client), 0, 0},
        {g_socket_get_fd(upstream), 0, 0}, {interrupted.fd, POLLIN, 0}}};
    Direction outgoing;
    Direction incoming;
    while (!g_cancellable_is_cancelled(cancel) && (!outgoing.eof || !incoming.eof)) {
        channels[0].events = (outgoing.ready_to_read() ? POLLIN : 0) | (incoming.ready_to_write() ? POLLOUT : 0);
        channels[1].events = (incoming.ready_to_read() ? POLLIN : 0) | (outgoing.ready_to_write() ? POLLOUT : 0);
        channels[0].fd = channels[0].events ? g_socket_get_fd(client) : -1;
        channels[1].fd = channels[1].events ? g_socket_get_fd(upstream) : -1;
        const auto ready = poll(channels.data(), channels.size(), idle_timeout);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0 || channels[2].revents) break;
        const auto first = channels[0].revents;
        const auto second = channels[1].revents;
        if ((first | second) & (POLLERR | POLLNVAL)) break;
        if (incoming.ready_to_write() && (first & (POLLOUT | POLLHUP)) && !incoming.send(client, cancel)) break;
        if (outgoing.ready_to_write() && (second & (POLLOUT | POLLHUP)) && !outgoing.send(upstream, cancel)) break;
        if (outgoing.ready_to_read() && (first & (POLLIN | POLLHUP)) && !outgoing.receive(client, upstream, cancel)) break;
        if (incoming.ready_to_read() && (second & (POLLIN | POLLHUP)) && !incoming.receive(upstream, client, cancel)) break;
    }
    g_cancellable_release_fd(cancel);
}
} // namespace

PreviewNetwork::~PreviewNetwork() { stop(); }

std::string PreviewNetwork::start(unsigned selected_port) {
    stop();
    selected_port_ = selected_port;
    listener_ = g_socket_service_new();
    cancel_ = g_cancellable_new();
    workers_ = g_thread_pool_new(serve, this, 32, FALSE, nullptr);
    const Object<GInetAddress> loopback(g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4), g_object_unref);
    const Object<GSocketAddress> requested(g_inet_socket_address_new(loopback.get(), 0), g_object_unref);
    GSocketAddress *bound = nullptr;
    if (!workers_ || !g_socket_listener_add_address(G_SOCKET_LISTENER(listener_), requested.get(),
            G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, nullptr, &bound, nullptr)) {
        stop();
        return {};
    }
    const Object<GSocketAddress> actual(bound, g_object_unref);
    g_signal_connect(listener_, "incoming", G_CALLBACK(accept), this);
    return "socks5://127.0.0.1:" + std::to_string(g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(actual.get())));
}

void PreviewNetwork::stop() noexcept {
    if (!listener_) return;
    g_socket_service_stop(listener_);
    g_socket_listener_close(G_SOCKET_LISTENER(listener_));
    g_cancellable_cancel(cancel_);
    if (workers_) g_thread_pool_free(workers_, FALSE, TRUE);
    workers_ = nullptr;
    g_clear_object(&listener_);
    g_clear_object(&cancel_);
}

gboolean PreviewNetwork::accept(GSocketService *, GSocketConnection *client, GObject *, gpointer data) {
    auto &proxy = *static_cast<PreviewNetwork *>(data);
    if (proxy.pending_ >= max_pending) return TRUE;
    ++proxy.pending_;
    g_object_ref(client);
    // GLib queues the connection even if it cannot immediately create a worker.
    g_thread_pool_push(proxy.workers_, client, nullptr);
    return TRUE;
}

void PreviewNetwork::serve(gpointer request, gpointer data) {
    auto &proxy = *static_cast<PreviewNetwork *>(data);
    const auto done = [&proxy](GSocketConnection *socket) { g_object_unref(socket); --proxy.pending_; };
    const std::unique_ptr<GSocketConnection, decltype(done)> client(G_SOCKET_CONNECTION(request), done);
    if (g_cancellable_is_cancelled(proxy.cancel_)) return;
    auto *socket = g_socket_connection_get_socket(client.get());
    g_socket_set_timeout(socket, handshake_timeout);
    Handshake peer(client.get(), proxy.cancel_);
    std::array<unsigned char, 2> greeting{};
    if (!peer.read(greeting.data(), greeting.size()) || greeting[0] != 5 || greeting[1] == 0) return;
    std::array<unsigned char, 255> methods{};
    if (!peer.read(methods.data(), greeting[1])) return;
    const bool accepted = std::memchr(methods.data(), 0, greeting[1]);
    if (!peer.send(std::array<unsigned char, 2>{5, static_cast<unsigned char>(accepted ? 0 : 255)}) || !accepted) return;

    std::array<unsigned char, 4> header{};
    if (!peer.read(header.data(), header.size()) || header[0] != 5 || header[2] != 0) return;
    if (header[1] != 1) { peer.reply(7); return; }
    const auto host = request_host(peer, header[3]);
    std::array<unsigned char, 2> service{};
    if (host.empty() || !peer.read(service.data(), service.size())) return;
    const unsigned port = service[0] * 256u + service[1];
    if (!port || (port != 80 && port != 443 && port != proxy.selected_port_)) { peer.reply(2); return; }
    const Object<GSocketConnection> upstream(connect_public(host, port, proxy.cancel_), g_object_unref);
    if (!upstream) { peer.reply(4); return; }
    if (!peer.send(std::array<unsigned char, 10>{5, 0, 0, 1})) return;
    relay(socket, g_socket_connection_get_socket(upstream.get()), proxy.cancel_);
}

} // namespace nilwebview
