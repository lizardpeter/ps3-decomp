#include "vsh_net.h"
#include "processor_use.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

/* Error numbers of the guest's BSD network stack. */
enum {
    error_no_entry = 2, error_interrupted = 4, error_bad_file = 9, error_fault = 14, error_invalid = 22, error_pipe = 32,
    error_again = 35, error_in_progress = 36, error_already = 37, error_no_option = 42, error_unsupported = 45, error_family = 47, error_unavailable = 49,
    error_unreachable = 51, error_aborted = 53, error_reset = 54, error_connected = 56, error_not_connected = 57,
    error_timed_out = 60, error_refused = 61,
};
enum { family_inet = 2, family_route = 17, family_link = 18 };
enum { type_stream = 1, type_datagram = 2, type_datagram_p2p = 6, type_arp = 7 };
enum { message_peek = 2, message_wait_all = 0x40, message_dont_wait = 0x80 };
enum { poll_in = 1, poll_out = 4, poll_error = 8, poll_hang_up = 0x10, poll_invalid = 0x20, poll_read_normal = 0x40 };
enum { interface_up = 1, interface_broadcast = 2, interface_loopback = 8, interface_running = 0x40, interface_multicast = 0x8000 };

/* Of a socket's host side. */
constexpr size_t buffer_limit = 256 * 1024;

#ifdef _WIN32
using HostSocket = SOCKET;
int host_error() { return WSAGetLastError(); }
bool host_would_block(int error) { return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS; }
void host_close(intptr_t socket) { closesocket(static_cast<SOCKET>(socket)); }
void host_nonblocking(intptr_t socket)
{
    u_long on = 1;
    ioctlsocket(static_cast<SOCKET>(socket), FIONBIO, &on);
}
int host_poll(pollfd *list, size_t count, int milliseconds) { return WSAPoll(list, static_cast<ULONG>(count), milliseconds); }
constexpr int send_flags = 0;
#else
using HostSocket = int;
int host_error() { return errno; }
bool host_would_block(int error) { return error == EAGAIN || error == EWOULDBLOCK || error == EINPROGRESS; }
void host_close(intptr_t socket) { ::close(static_cast<int>(socket)); }
void host_nonblocking(intptr_t socket)
{
    fcntl(static_cast<int>(socket), F_SETFL, fcntl(static_cast<int>(socket), F_GETFL) | O_NONBLOCK);
    fcntl(static_cast<int>(socket), F_SETFD, FD_CLOEXEC);
}
int host_poll(pollfd *list, size_t count, int milliseconds) { return ::poll(list, count, milliseconds); }
constexpr int send_flags = MSG_NOSIGNAL;
#endif

sockaddr_in host_address(const std::string &host, uint32_t port)
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, host.c_str(), &address.sin_addr);
    return address;
}

uint32_t get32(const uint8_t *data)
{
    return static_cast<uint32_t>(data[0]) << 24 | static_cast<uint32_t>(data[1]) << 16 | static_cast<uint32_t>(data[2]) << 8 | data[3];
}
uint16_t get16(const uint8_t *data) { return static_cast<uint16_t>(data[0] << 8 | data[1]); }
void put32(std::vector<uint8_t> &out, uint32_t value)
{
    for (int shift = 24; shift >= 0; shift -= 8)
        out.push_back(static_cast<uint8_t>(value >> shift));
}
void put16(std::vector<uint8_t> &out, uint32_t value)
{
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value));
}

std::string dotted(uint32_t address)
{
    char text[20];
    std::snprintf(text, sizeof text, "%u.%u.%u.%u", address >> 24, address >> 16 & 255, address >> 8 & 255, address & 255);
    return text;
}

/* The names that belong to the PlayStation Network. */
bool service_name(std::string name)
{
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const std::string domain : {"playstation.net", "playstation.org", "playstation.com", "ndmdhs.com", "scea.com", "sonyentertainmentnetwork.com"})
        if (name == domain || (name.size() > domain.size() && name.ends_with("." + domain)))
            return true;
    return false;
}

constexpr uint8_t hardware_address[6] = {0x02, 0x50, 0x53, 0x33, 0x00, 0x01}; /* locally administered */

}

VshNet::VshNet(guest_image *memory, std::function<void(uint32_t, const Event &)> deliver, std::function<void()> activity)
    : memory_(memory), deliver_(std::move(deliver)), activity_(std::move(activity)), log_(std::getenv("PS3_VSH_NET_LOG") != nullptr)
{
    if (const char *inet = std::getenv("PS3_VSH_INTERNET"); inet && inet[0] && inet[0] != '0')
        internet_ = true;
#ifdef _WIN32
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
#endif
    /* PS3_VSH_PSN=ADDRESS[:OFFSET], where the service listens on each port plus the offset. */
    if (const char *text = std::getenv("PS3_VSH_PSN"); text && *text) {
        service_host_ = text;
        if (const size_t colon = service_host_.find(':'); colon != std::string::npos) {
            service_offset_ = static_cast<uint16_t>(std::strtoul(service_host_.c_str() + colon + 1, nullptr, 10));
            service_host_.resize(colon);
        }
    }
    if (internet_)
        std::puts("[NET] Direct host internet access enabled (PlayStation domains still route to local PSN service)");
    interfaces_["eth0"].flags = interface_broadcast | interface_multicast;
    interfaces_["lo0"].flags = interface_loopback;
    interfaces_["lo0"].mtu = 16384;

    /* A datagram to itself ends the thread's wait. */
    const auto receive = ::socket(AF_INET, SOCK_DGRAM, 0), send = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in address = host_address("127.0.0.1", 0);
    socklen_t size = sizeof address;
    ::bind(receive, reinterpret_cast<sockaddr *>(&address), sizeof address);
    ::getsockname(receive, reinterpret_cast<sockaddr *>(&address), &size);
    ::connect(send, reinterpret_cast<sockaddr *>(&address), sizeof address);
    wake_receive_ = static_cast<intptr_t>(receive);
    wake_send_ = static_cast<intptr_t>(send);
    host_nonblocking(wake_receive_);
    host_nonblocking(wake_send_);
    thread_ = std::thread([this] { run(); });
    if (internet_)
        dns_thread_ = std::thread([this] { run_dns(); });
}

VshNet::~VshNet()
{
    quit_ = true;
    wake();
    {
        const std::lock_guard lock(dns_mutex_);
    }
    dns_cv_.notify_all();
    if (dns_thread_.joinable())
        dns_thread_.join();
    thread_.join();
    for (auto &[id, socket] : sockets_)
        close(*socket);
    host_close(wake_receive_);
    host_close(wake_send_);
}

void VshNet::wake() { ::send(static_cast<HostSocket>(wake_send_), "", 1, send_flags); }

std::vector<uint8_t> VshNet::copy_in(uint64_t address, size_t size) const
{
    std::vector<uint8_t> data(size);
    for (size_t done = 0; done < size;) {
        const size_t part = std::min<size_t>(size - done, 0x1000 - ((address + done) & 0xfff));
        const uint8_t *from = guest_span(memory_, address + done, part, false);
        if (!from)
            return {};
        std::memcpy(&data[done], from, part);
        done += part;
    }
    return data;
}

bool VshNet::copy_out(uint64_t address, const void *data, size_t size)
{
    for (size_t done = 0; done < size;) {
        const size_t part = std::min<size_t>(size - done, 0x1000 - ((address + done) & 0xfff));
        uint8_t *to = guest_span(memory_, address + done, part, true);
        if (!to)
            return false;
        std::memcpy(to, static_cast<const uint8_t *>(data) + done, part);
        done += part;
    }
    return true;
}

std::string VshNet::string(uint64_t address, size_t limit) const
{
    std::string text;
    while (address && text.size() < limit) {
        const uint8_t *c = guest_span(memory_, address + text.size(), 1, false);
        if (!c || !*c)
            break;
        text += static_cast<char>(*c);
    }
    return text;
}

/* A sockaddr_in and its size. */
bool VshNet::put_address(uint64_t to, uint64_t size_at, uint32_t address, uint16_t port)
{
    if (!to)
        return true;
    std::vector<uint8_t> data{16, family_inet};
    put16(data, port);
    put32(data, address);
    data.resize(16);
    size_t size = 16;
    if (size_at) {
        if (!guest_span(memory_, size_at, 4, true))
            return false;
        size = std::min<size_t>(size, guest_read(memory_, size_at, 4));
        guest_write(memory_, size_at, 4, 16);
    }
    return copy_out(to, data.data(), size);
}

VshNet::Socket *VshNet::find(uint64_t id)
{
    const auto at = sockets_.find(static_cast<uint32_t>(id));
    return at == sockets_.end() ? nullptr : at->second.get();
}

int64_t VshNet::open_socket(int32_t family, int32_t type, int32_t protocol)
{
    if (family != family_inet && family != family_route && family != 1)
        return fail(error_family);
    /* select() has room for 1024. */
    for (uint32_t tries = 0; sockets_.count(next_id_) && tries < 1023; ++tries)
        next_id_ = next_id_ % 1023 + 1;
    const uint32_t id = next_id_;
    next_id_ = next_id_ % 1023 + 1;
    auto socket = std::make_shared<Socket>();
    socket->family = family;
    socket->type = type;
    socket->protocol = protocol;
    sockets_[id] = std::move(socket);
    return id;
}

void VshNet::close(Socket &socket)
{
    if (socket.host != -1)
        host_close(socket.host);
    socket.host = -1;
}

uint32_t VshNet::ready(const Socket &socket) const
{
    uint32_t events = 0;
    if (socket.error)
        return poll_in | poll_out | poll_error | poll_read_normal;
    if (socket.type == type_stream) {
        if (!socket.input.empty() || socket.received_end)
            events |= poll_in | poll_read_normal;
        if (socket.received_end && socket.sent_end)
            events |= poll_hang_up;
        if (socket.connected && !socket.sent_end && socket.output.size() < buffer_limit)
            events |= poll_out;
        return events;
    }
    return (socket.packets.empty() ? 0u : poll_in | poll_read_normal) | poll_out;
}

/* sys_net_abort (0x121d60). VSH ends its network threads with it. */
int64_t VshNet::abort(uint32_t type, uint64_t object, uint32_t flags)
{
    const uint32_t id = static_cast<uint32_t>(object);
    const auto context = contexts_.find(id);
    if (log_)
        std::fprintf(stderr, "[NET] abort type %u of 0x%x, flags %u\n", type, id, flags);
    switch (type) {
    case 0: { /* a socket: whoever waits for it now, and its next reader or writer (0x126348) */
        Socket *const socket = find(id);
        if (!socket)
            return fail(error_bad_file);
        bool waits = false;
        for (auto &[thread, other] : contexts_)
            if (other.waiting && other.socket == id) {
                other.events |= Context::socket_aborted;
                waits = true;
            }
        if (flags & 1 && !waits)
            return fail(error_no_entry);
        socket->error = error_interrupted;
        changed_ = true;
        return 0;
    }
    case 1: { /* a thread: its wait, or else the next one (0x11a8f4) */
        if (context == contexts_.end())
            return fail(error_fault);
        const Socket *const socket = context->second.waiting ? find(context->second.socket) : nullptr;
        if (flags & 1 && !(socket && socket->remote_port == 53)) /* only a name lookup */
            return fail(error_no_entry);
        context->second.events |= Context::thread_aborted;
        changed_ = true;
        return 0;
    }
    case 2: /* take that back (0x11a7f4) */
        if (context == contexts_.end())
            return 0;
        return std::exchange(context->second.events, context->second.events & ~Context::thread_aborted) & Context::thread_aborted;
    case 3: /* the thread is done with the network (0x11adf8) */
        if (context == contexts_.end())
            return 0;
        if (context->second.waiting) {
            context->second.events |= Context::thread_aborted;
            changed_ = true;
        } else
            contexts_.erase(context);
        return 1;
    case 4: { /* close every socket (0x123c94) */
        const int64_t count = static_cast<int64_t>(sockets_.size());
        for (auto &[number, socket] : sockets_)
            close(*socket);
        sockets_.clear();
        changed_ = true;
        wake();
        return count;
    }
    default: return fail(error_invalid);
    }
}

VshNet::Result VshNet::call(uint64_t number, const uint64_t *args, uint32_t thread, bool expired)
{
    const std::lock_guard lock(mutex_);
    Context &context = contexts_[thread];
    if (std::exchange(context.waiting, false) && std::exchange(context.events, 0))
        return {fail(error_interrupted), false, 0};
    const auto blocking = [&](Result result) {
        if (!result.blocked)
            return result;
        if (std::exchange(context.events, 0))
            return Result{fail(error_interrupted), false, 0};
        context.waiting = true;
        return result;
    };
    const auto done = [](int64_t value) { return Result{value, false, 0}; };
    if (number >= 717 && number <= 720)
        return done(0);
    switch (number) {
    case 713: return done(open_socket(static_cast<int32_t>(args[0]), static_cast<int32_t>(args[1]), static_cast<int32_t>(args[2])));
    case 715: return blocking(poll(args[0], static_cast<int32_t>(args[1]), static_cast<int32_t>(args[2]), expired));
    case 716: return blocking(select(args, expired));
    case 721: return done(abort(static_cast<uint32_t>(args[0]), args[1], static_cast<uint32_t>(args[2])));
    case 722: return done(infoctl(static_cast<int32_t>(args[0]), args[1]));
    case 723: return done(control(args[0], static_cast<uint32_t>(args[1]), args[2], static_cast<int32_t>(args[3])));
    case 725: return done(sysctl(args));
    case 726: return done(0);
    default: break;
    }

    Socket *const socket = find(args[0]);
    if (!socket)
        return done(fail(error_bad_file));
    context.socket = static_cast<uint32_t>(args[0]);
    const auto address = [&](uint64_t at, uint32_t &ip, uint16_t &port) {
        const std::vector<uint8_t> data = copy_in(at, 16);
        if (data.empty())
            return false;
        port = get16(&data[2]);
        ip = get32(&data[4]);
        return true;
    };
    uint32_t ip = 0;
    uint16_t port = 0;
    switch (number) {
    case 700: /* accept: nobody calls the console */
        if (!socket->listening)
            return done(fail(error_invalid));
        if (socket->error)
            return done(fail(std::exchange(socket->error, 0)));
        return socket->nonblocking ? done(fail(error_again)) : blocking({0, true, 0});
    case 701: { /* bind */
        if (!address(args[1], ip, port))
            return done(fail(error_fault));
        socket->local = ip;
        socket->local_port = port ? port : next_port_++;
        return done(0);
    }
    case 702: { /* connect */
        if (expired || socket->error)
            return done(fail(expired ? static_cast<int>(error_timed_out) : std::exchange(socket->error, 0)));
        if (socket->connecting)
            return socket->nonblocking ? done(fail(error_already)) : blocking({0, true, 0});
        if (!address(args[1], ip, port))
            return done(fail(error_fault));
        if (socket->type == type_stream && socket->connected)
            return done(socket->remote == ip && socket->remote_port == port && !socket->nonblocking ? 0 : fail(error_connected));
        const int64_t result = connect(*socket, ip, port);
        if (result == fail(error_in_progress) && !socket->nonblocking)
            return blocking({0, true, 0});
        return done(result);
    }
    case 703: /* getpeername */
        if (!socket->remote)
            return done(fail(error_not_connected));
        return done(put_address(args[1], args[2], socket->remote, socket->remote_port) ? 0 : fail(error_fault));
    case 704: /* getsockname */
        return done(put_address(args[1], args[2], socket->local, socket->local_port) ? 0 : fail(error_fault));
    case 705:
    case 711: return done(option(number, *socket, args));
    case 706: /* listen */
        socket->listening = true;
        return done(0);
    case 707: return blocking(receive(*socket, args[1], static_cast<uint32_t>(args[2]), static_cast<uint32_t>(args[3]), args[4], args[5], expired));
    case 708: { /* recvmsg, into the first part */
        const std::vector<uint8_t> header = copy_in(args[1], 48);
        if (header.empty())
            return done(fail(error_fault));
        const std::vector<uint8_t> part = copy_in(get32(&header[20]), 16);
        if (part.empty())
            return done(fail(error_fault));
        return blocking(receive(*socket, get32(&part[4]), get32(&part[12]), static_cast<uint32_t>(args[2]), get32(&header[4]),
                                get32(&header[4]) ? args[1] + 8 : 0, expired));
    }
    case 709: { /* sendmsg */
        const std::vector<uint8_t> header = copy_in(args[1], 48);
        if (header.empty())
            return done(fail(error_fault));
        std::vector<uint8_t> data;
        for (uint32_t i = 0; i < std::min<uint32_t>(get32(&header[24]), 64); ++i) {
            const std::vector<uint8_t> part = copy_in(get32(&header[20]) + i * 16, 16);
            if (part.empty())
                return done(fail(error_fault));
            const std::vector<uint8_t> piece = copy_in(get32(&part[4]), std::min<uint32_t>(get32(&part[12]), buffer_limit));
            data.insert(data.end(), piece.begin(), piece.end());
        }
        if (get32(&header[4]) && !address(get32(&header[4]), ip, port))
            return done(fail(error_fault));
        return blocking(send(*socket, data, static_cast<uint32_t>(args[2]), ip, port, expired));
    }
    case 710: { /* sendto */
        const uint32_t size = std::min<uint32_t>(static_cast<uint32_t>(args[2]), buffer_limit);
        const std::vector<uint8_t> data = copy_in(args[1], size);
        if ((size && data.empty()) || (args[4] && !address(args[4], ip, port)))
            return done(fail(error_fault));
        if (socket->family == family_route)
            return done(route(data));
        return blocking(send(*socket, data, static_cast<uint32_t>(args[3]), ip, port, expired));
    }
    case 712: /* shutdown */
        if (args[1] != 1)
            socket->received_end = true;
        if (args[1] != 0)
            socket->sent_end = true;
        wake();
        return done(0);
    case 714: /* close */
        close(*socket);
        sockets_.erase(static_cast<uint32_t>(args[0]));
        wake();
        return done(0);
    case 724: return done(ioctl(*socket, static_cast<uint32_t>(args[1]), args[2]));
    default: return done(fail(error_invalid));
    }
}

int64_t VshNet::connect(Socket &socket, uint32_t address, uint16_t port)
{
    socket.remote = address;
    socket.remote_port = port;
    if (!socket.local_port)
        socket.local_port = next_port_++;
    if (!socket.local)
        socket.local = interfaces_["eth0"].address;
    if (socket.type != type_stream)
        return 0;
    if (log_)
        std::printf("[NET] connect to %s:%u\n", dotted(address).c_str(), port);
    const bool to_service = (address == service);
    const bool to_internet = internet_ && !to_service && address != router && address != console && address != 0;
    if (!interfaces_["eth0"].address || (!to_service && !to_internet))
        return fail(address == router ? error_refused : error_unreachable);
    const auto host = ::socket(AF_INET, SOCK_STREAM, 0);
    socket.host = static_cast<intptr_t>(host);
    host_nonblocking(socket.host);
    const int on = 1;
    ::setsockopt(host, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&on), sizeof on);
    const sockaddr_in to = to_service ? host_address(service_host_, port + service_offset_)
                                      : host_address(dotted(address), port);
    if (::connect(host, reinterpret_cast<const sockaddr *>(&to), sizeof to) && !host_would_block(host_error())) {
        close(socket);
        return fail(error_refused);
    }
    socket.connecting = true;
    wake();
    return fail(error_in_progress);
}

VshNet::Result VshNet::receive(Socket &socket, uint64_t buffer, uint32_t size, uint32_t flags, uint64_t from, uint64_t from_size,
                               bool expired)
{
    const auto done = [](int64_t value) { return Result{value, false, 0}; };
    if (socket.type == type_stream) {
        if (!socket.input.empty() && (!(flags & message_wait_all) || socket.input.size() >= size || socket.received_end || expired)) {
            const size_t count = std::min<size_t>(size, socket.input.size());
            if (!copy_out(buffer, socket.input.data(), count))
                return done(fail(error_fault));
            if (!(flags & message_peek)) {
                socket.input.erase(socket.input.begin(), socket.input.begin() + static_cast<std::ptrdiff_t>(count));
                wake();
            }
            if (from)
                put_address(from, from_size, socket.remote, socket.remote_port);
            return done(static_cast<int64_t>(count));
        }
        if (socket.error)
            return done(fail(std::exchange(socket.error, 0)));
        if (socket.received_end)
            return done(0);
        if (!socket.connected && !socket.connecting)
            return done(fail(error_not_connected));
    } else {
        if (!socket.packets.empty()) {
            const Packet &packet = socket.packets.front();
            const size_t count = std::min<size_t>(size, packet.data.size());
            if (!copy_out(buffer, packet.data.data(), count) || !put_address(from, from_size, packet.address, packet.port))
                return done(fail(error_fault));
            if (!(flags & message_peek))
                socket.packets.pop_front();
            return done(static_cast<int64_t>(count));
        }
        if (socket.error)
            return done(fail(std::exchange(socket.error, 0)));
    }
    if (expired || socket.nonblocking || flags & message_dont_wait)
        return done(fail(error_again));
    return {0, true, socket.receive_timeout};
}

VshNet::Result VshNet::send(Socket &socket, const std::vector<uint8_t> &data, uint32_t flags, uint32_t address, uint16_t port, bool expired)
{
    const auto done = [](int64_t value) { return Result{value, false, 0}; };
    if (socket.error)
        return done(fail(std::exchange(socket.error, 0)));
    if (socket.type == type_stream) {
        if (socket.sent_end)
            return done(fail(error_pipe));
        if (!socket.connected && !socket.connecting)
            return done(fail(error_not_connected));
        if (!socket.connected || socket.output.size() >= buffer_limit) {
            if (expired || socket.nonblocking || flags & message_dont_wait)
                return done(fail(error_again));
            return {0, true, socket.send_timeout};
        }
        socket.output.insert(socket.output.end(), data.begin(), data.end());
        wake();
        return done(static_cast<int64_t>(data.size()));
    }
    if (socket.type == type_arp)
        return done(static_cast<int64_t>(data.size())); /* nobody else is there to answer */
    if (!address) {
        address = socket.remote;
        port = socket.remote_port;
    }
    if (!address)
        return done(fail(error_not_connected));
    if (!socket.local_port)
        socket.local_port = next_port_++;
    datagram(socket, address, port, data);
    return done(static_cast<int64_t>(data.size()));
}

/* A UDP datagram from the console. */
void VshNet::datagram(Socket &socket, uint32_t address, uint16_t port, const std::vector<uint8_t> &data)
{
    if (log_)
        std::printf("[NET] UDP %u -> %s:%u, %zu bytes\n", socket.local_port, dotted(address).c_str(), port, data.size());
    if (address >> 24 == 127) {
        receive_from(address, socket.local_port, port, data);
    } else if (port == 67 && (address == 0xffffffff || address == router)) {
        dhcp(data);
    } else if (port == 53 && address == router) {
        dns(socket, data);
    } else if (address == service || (internet_ && address != router && address != console && address != 0xffffffff && address != 0 && (address & 0xf0000000u) != 0xe0000000u)) {
        if (socket.host == -1) {
            socket.host = static_cast<intptr_t>(::socket(AF_INET, SOCK_DGRAM, 0));
            host_nonblocking(socket.host);
            const sockaddr_in any = host_address("0.0.0.0", 0);
            ::bind(static_cast<HostSocket>(socket.host), reinterpret_cast<const sockaddr *>(&any), sizeof any);
        }
        const sockaddr_in to = (address == service) ? host_address(service_host_, port + service_offset_)
                                                    : host_address(dotted(address), port);
        ::sendto(static_cast<HostSocket>(socket.host), reinterpret_cast<const char *>(data.data()), static_cast<int>(data.size()), send_flags,
                 reinterpret_cast<const sockaddr *>(&to), sizeof to);
        wake();
    }
}

/* Hands a datagram to the sockets that are bound to the port. */
void VshNet::receive_from(uint32_t address, uint16_t port, uint16_t to, std::vector<uint8_t> data)
{
    for (auto &[id, socket] : sockets_)
        if (socket->family == family_inet && (socket->type == type_datagram || socket->type == type_datagram_p2p) && socket->local_port == to
            && (!socket->remote || (socket->remote == address && socket->remote_port == port)))
            socket->packets.push_back({address, port, data});
    changed_ = true;
}

void VshNet::dhcp(const std::vector<uint8_t> &data)
{
    if (data.size() < 241 || data[0] != 1 || get32(&data[236]) != 0x63825363)
        return;
    uint8_t type = 0;
    for (size_t at = 240; at + 1 < data.size() && data[at] != 255; at += data[at] ? 2u + data[at + 1] : 1u)
        if (data[at] == 53 && at + 2 < data.size())
            type = data[at + 2];
    const uint8_t answer = type == 1 ? 2 : type == 3 || type == 8 ? 5 : 0; /* offer, or acknowledge */
    std::printf("[NET] DHCP message %u, answer %u: %s\n", type, answer, dotted(console).c_str());
    if (!answer)
        return;
    std::vector<uint8_t> reply(data.begin(), data.begin() + 240);
    reply[0] = 2;
    const auto set = [&](size_t at, uint32_t value) {
        for (int i = 0; i < 4; ++i)
            reply[at + static_cast<size_t>(i)] = static_cast<uint8_t>(value >> (24 - i * 8));
    };
    set(16, console);
    set(20, router);
    std::fill(reply.begin() + 44, reply.begin() + 236, uint8_t{0});
    const auto add = [&](uint8_t code, uint32_t value) {
        reply.push_back(code);
        reply.push_back(4);
        put32(reply, value);
    };
    reply.insert(reply.end(), {53, 1, answer});
    add(54, router);
    add(51, 86400); /* lease, renewal and rebinding times */
    add(58, 43200);
    add(59, 75600);
    add(1, netmask);
    add(3, router);
    add(6, router);
    add(28, console | ~netmask);
    reply.push_back(255);
    reply.resize(std::max<size_t>(reply.size(), 300));
    receive_from(router, 67, 68, std::move(reply));
}

void VshNet::dns(Socket &socket, const std::vector<uint8_t> &data)
{
    if (data.size() < 17 || get16(&data[4]) != 1)
        return;
    std::string name;
    size_t at = 12;
    while (at < data.size() && data[at]) {
        const size_t size = data[at++];
        if (size > 63 || at + size >= data.size())
            return;
        name += (name.empty() ? "" : ".") + std::string(data.begin() + static_cast<std::ptrdiff_t>(at), data.begin() + static_cast<std::ptrdiff_t>(at + size));
        at += size;
    }
    if (at + 5 > data.size())
        return;
    const uint16_t type = get16(&data[at + 1]);
    const bool known = service_name(name);
    if (!known && internet_ && type == 1) {
        if (log_)
            std::printf("[NET] DNS %s (type %u): resolving via host\n", name.c_str(), type);
        DnsQuery q;
        q.name = std::move(name);
        q.local_port = socket.local_port;
        q.query_prefix.assign(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(at + 5));
        q.rd_flag = static_cast<uint8_t>(data[2] & 1);
        {
            const std::lock_guard lock(dns_mutex_);
            dns_queue_.push_back(std::move(q));
        }
        dns_cv_.notify_one();
        return;
    }
    if (log_)
        std::printf("[NET] DNS %s (type %u): %s\n", name.c_str(), type, known ? "the service" : "no such name");
    std::vector<uint8_t> reply(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(at + 5));
    reply[2] = static_cast<uint8_t>(0x84 | (data[2] & 1));
    reply[3] = static_cast<uint8_t>(0x80 | (known ? 0 : 3));
    std::fill(reply.begin() + 6, reply.begin() + 12, uint8_t{0});
    if (known && type == 1) {
        reply[7] = 1;
        put16(reply, 0xc00c);
        put16(reply, 1);
        put16(reply, 1);
        put32(reply, 300);
        put16(reply, 4);
        put32(reply, service);
    }
    receive_from(router, 53, socket.local_port, std::move(reply));
}

VshNet::Result VshNet::poll(uint64_t list, int32_t count, int32_t milliseconds, bool expired)
{
    if (count < 0 || count > 1024)
        return {fail(error_invalid), false, 0};
    int64_t found = 0;
    for (int32_t i = 0; i < count; ++i) {
        const uint64_t at = list + static_cast<uint64_t>(i) * 8;
        if (!guest_span(memory_, at, 8, true))
            return {fail(error_fault), false, 0};
        const int32_t id = static_cast<int32_t>(guest_read(memory_, at, 4));
        uint32_t events = 0;
        if (id >= 0) {
            const Socket *socket = find(static_cast<uint32_t>(id));
            events = socket ? ready(*socket) & (static_cast<uint32_t>(guest_read(memory_, at + 4, 2)) | poll_error | poll_hang_up) : uint32_t{poll_invalid};
        }
        guest_write(memory_, at + 6, 2, events);
        found += events != 0;
    }
    if (found || expired || !milliseconds)
        return {found, false, 0};
    return {0, true, milliseconds < 0 ? 0 : static_cast<uint64_t>(milliseconds) * 1000};
}

VshNet::Result VshNet::select(const uint64_t *args, bool expired)
{
    const uint32_t count = static_cast<uint32_t>(args[0]), words = (count + 31) / 32;
    if (count - 1 >= 1024) /* also none (0x12364c): VSH asks about socket -1 while it has no connection */
        return {fail(error_invalid), false, 0};
    std::array<std::array<uint32_t, 32>, 3> wanted{}, result{};
    for (size_t set = 0; set < 3; ++set)
        for (uint32_t word = 0; args[1 + set] && word < words; ++word) {
            if (!guest_span(memory_, args[1 + set] + word * 4, 4, true))
                return {fail(error_fault), false, 0};
            wanted[set][word] = static_cast<uint32_t>(guest_read(memory_, args[1 + set] + word * 4, 4));
        }
    int64_t found = 0;
    for (uint32_t id = 0; id < count; ++id) {
        const uint32_t bit = 1u << (id & 31);
        const bool read = wanted[0][id / 32] & bit, write = wanted[1][id / 32] & bit;
        if (!read && !write && !(wanted[2][id / 32] & bit))
            continue;
        const Socket *socket = find(id);
        if (!socket)
            return {fail(error_bad_file), false, 0};
        const uint32_t events = ready(*socket);
        if (read && events & (poll_in | poll_hang_up)) {
            result[0][id / 32] |= bit;
            ++found;
        }
        if (write && events & poll_out) {
            result[1][id / 32] |= bit;
            ++found;
        }
    }
    uint64_t timeout = 0;
    if (args[4]) {
        if (!guest_span(memory_, args[4], 16, false))
            return {fail(error_fault), false, 0};
        timeout = guest_read(memory_, args[4], 8) * 1000000 + guest_read(memory_, args[4] + 8, 8);
    }
    if (!found && !expired && (!args[4] || timeout))
        return {0, true, timeout};
    for (size_t set = 0; set < 3; ++set)
        for (uint32_t word = 0; args[1 + set] && word < words; ++word)
            guest_write(memory_, args[1 + set] + word * 4, 4, result[set][word]);
    return {found, false, 0};
}

int64_t VshNet::option(uint64_t number, Socket &socket, const uint64_t *args)
{
    const uint32_t level = static_cast<uint32_t>(args[1]), name = static_cast<uint32_t>(args[2]);
    const uint64_t key = static_cast<uint64_t>(level) << 32 | name;
    if (number == 711) { /* setsockopt */
        const std::vector<uint8_t> value = copy_in(args[3], std::min<uint32_t>(static_cast<uint32_t>(args[4]), 256));
        if (value.empty())
            return fail(error_fault);
        if (level == 0xffff && name == 0x1100 && value.size() >= 4)
            socket.nonblocking = get32(value.data()) != 0;
        if (level == 0xffff && (name == 0x1005 || name == 0x1006) && value.size() >= 16)
            (name == 0x1005 ? socket.send_timeout : socket.receive_timeout) = (static_cast<uint64_t>(get32(&value[4])) * 1000000)
                + get32(&value[12]);
        socket.options[key] = value;
        return 0;
    }
    if (!guest_span(memory_, args[4], 4, true))
        return fail(error_fault);
    std::vector<uint8_t> value;
    if (level == 0xffff && name == 0x1007)
        put32(value, static_cast<uint32_t>(std::exchange(socket.error, 0)));
    else if (level == 0xffff && name == 0x1008)
        put32(value, static_cast<uint32_t>(socket.type));
    else if (const auto at = socket.options.find(key); at != socket.options.end())
        value = at->second;
    else
        put32(value, level == 0xffff && (name == 0x1001 || name == 0x1002) ? 65536 : level == 6 && name == 2 ? 1460 : 0);
    const size_t size = std::min<size_t>(value.size(), guest_read(memory_, args[4], 4));
    guest_write(memory_, args[4], 4, size);
    return copy_out(args[3], value.data(), size) ? 0 : fail(error_fault);
}

int64_t VshNet::ioctl(Socket &socket, uint32_t request, uint64_t argument)
{
    const uint32_t size = request >> 16 & 0x1fff;
    std::vector<uint8_t> data = size ? copy_in(argument, size) : std::vector<uint8_t>{};
    if (size && data.empty())
        return fail(error_fault);
    if ((request & 0xffff) == 0x667e) { /* FIONBIO */
        socket.nonblocking = get32(data.data()) != 0;
        return 0;
    }
    if ((request & 0xffff) == 0x667f) { /* FIONREAD */
        guest_write(memory_, argument, 4, socket.type == type_stream ? socket.input.size() : socket.packets.empty() ? 0 : socket.packets.front().data.size());
        return 0;
    }
    if (size < 16)
        return 0;
    const std::string name(reinterpret_cast<const char *>(data.data()), strnlen(reinterpret_cast<const char *>(data.data()), 16));
    const auto at = interfaces_.find(name);
    if (at == interfaces_.end())
        return fail(6); /* no such device */
    Interface &interface = at->second;
    const auto put = [&](size_t offset, uint32_t value, size_t bytes) {
        for (size_t i = 0; i < bytes; ++i)
            data[offset + i] = static_cast<uint8_t>(value >> (8 * (bytes - 1 - i)));
    };
    const auto put_ip = [&](uint32_t value) {
        std::fill(data.begin() + 16, data.end(), uint8_t{0});
        data[16] = 16;
        data[17] = family_inet;
        put(20, value, 4);
    };
    switch (request & 0xff) {
    case 0x10: { /* set the flags; loopback and the like stay */
        constexpr uint16_t fixed = interface_broadcast | interface_loopback | interface_running | interface_multicast;
        interface.flags = static_cast<uint16_t>((interface.flags & fixed) | (get16(&data[16]) & ~fixed));
        if (interface.flags & interface_up)
            interface.flags |= interface_running;
        return 0;
    }
    case 0x11: put(16, interface.flags, 2); break;
    case 0x0c: /* set the address, the broadcast address, the mask */
        interface.address = get32(&data[20]);
        if (interface.address)
            std::printf("[NET] %s has the address %s\n", name.c_str(), dotted(interface.address).c_str());
        return 0;
    case 0x13:
        interface.broadcast = get32(&data[20]);
        return 0;
    case 0x16:
        interface.mask = get32(&data[20]);
        return 0;
    case 0x19: /* remove an address */
        interface.address = interface.mask = interface.broadcast = 0;
        return 0;
    case 0x1a: /* add an address: address, broadcast, mask */
        interface.address = get32(&data[20]);
        interface.broadcast = get32(&data[36]);
        interface.mask = get32(&data[52]);
        if (interface.address)
            std::printf("[NET] %s has the address %s\n", name.c_str(), dotted(interface.address).c_str());
        return 0;
    case 0x21: /* the addresses */
    case 0x23:
    case 0x25:
        if (!interface.address)
            return fail(error_unavailable);
        put_ip((request & 0xff) == 0x21 ? interface.address : (request & 0xff) == 0x23 ? interface.broadcast : interface.mask);
        break;
    case 0x7e: put(16, interface.mtu, 4); break;
    case 0x7f:
        interface.mtu = get32(&data[16]);
        return 0;
    case 0x8c: /* the hardware address */
        std::fill(data.begin() + 16, data.end(), uint8_t{0});
        data[16] = 6;
        data[17] = family_link;
        std::copy(std::begin(hardware_address), std::end(hardware_address), data.begin() + 18);
        break;
    case 0x8f: return 0; /* the parts of the driver's firmware */
    default:
        std::printf("[NET] ioctl 0x%08x on %s is not known\n", request, name.c_str());
        return 0;
    }
    return copy_out(argument, data.data(), data.size()) ? 0 : fail(error_fault);
}

/* sys_net_infoctl takes a structure of up to 32 bytes. */
int64_t VshNet::infoctl(int32_t command, uint64_t argument)
{
    if (command == 100)
        return 0;
    if (!guest_span(memory_, argument, 32, true))
        return fail(error_fault);
    const uint64_t words[4] = {guest_read(memory_, argument, 8), guest_read(memory_, argument + 8, 8), guest_read(memory_, argument + 16, 8),
                               guest_read(memory_, argument + 24, 8)};
    switch (command) {
    case 53: return 0; /* a mutex and a condition for the thread's own use */
    case 52: /* set resolv.conf and the two DHCP names; 9, 59 and 60 read them */
    case 57:
    case 58:
        strings_[command] = string(words[0], 255);
        if (log_)
            std::printf("[NET] infoctl %d: \"%s\"\n", command, strings_[command].c_str());
        return 0;
    case 9:
    case 59:
    case 60: {
        const std::string &text = strings_[command == 9 ? 52 : command - 2];
        const uint32_t room = static_cast<uint32_t>(words[1] >> 32);
        if (text.empty() || (command == 9 && room < text.size() + 1))
            return fail(error_invalid);
        return copy_out(words[0], text.c_str(), std::min<size_t>(room, text.size() + 1)) ? 0 : fail(error_fault);
    }
    case 55: { /* send the interface's events to a queue */
        Interface &interface = interfaces_[string(words[2], 16)];
        interface.queue = static_cast<uint32_t>(words[0]);
        interface.port = words[1];
        return 0;
    }
    case 56: { /* stop */
        Interface &interface = interfaces_[string(words[2], 16)];
        interface.queue = 0;
        interface.started = false;
        return 0;
    }
    case 4: /* the time in microseconds, and the time base */
    case 5: {
        const uint64_t time = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        if (!guest_span(memory_, words[0], 8, true))
            return fail(error_fault);
        guest_write(memory_, words[0], 8, command == 4 ? time / 1000 : time / 1000 * 399 / 5); /* 79.8 MHz */
        return 0;
    }
    default:
        if (log_)
            std::printf("[NET] infoctl %d is not known\n", command);
        return 0;
    }
}

/* sys_net_control: commands for the Ethernet driver. */
int64_t VshNet::control(uint64_t name_at, uint32_t code, uint64_t data, int32_t size)
{
    const std::string name = string(name_at, 16);
    const uint32_t value = data && size >= 4 && guest_span(memory_, data, 4, true) ? static_cast<uint32_t>(guest_read(memory_, data, 4)) : 0;
    if (log_)
        std::printf("[NET] control 0x%08x on \"%s\", value 0x%x\n", code, name.c_str(), value);
    constexpr uint64_t gigabit = 0x20;
    if (code == 0x81020000 && name == "eth0") { /* the Ethernet mode, which also restarts the link */
        Interface &interface = interfaces_[name];
        interface.started = true;
        if (interface.queue) {
            constexpr uint64_t link_up = 4;
            std::printf("[NET] the cable is connected\n");
            deliver_(interface.queue, {0, interface.port, link_up, gigabit});
        }
        return 0;
    }
    if (code == 0x80020001 && value == 0 && size >= 4) { /* the speed of the link */
        guest_write(memory_, data, 4, gigabit);
        return 0;
    }
    if (code == 0x80010000 || code == 0x80000000) {
        if (size >= 6)
            copy_out(data, hardware_address, sizeof hardware_address);
    }
    return 0;
}

int64_t VshNet::sysctl(const uint64_t *args)
{
    if (log_) {
        std::printf("[NET] sysctl");
        for (uint64_t i = 0; i < std::min<uint64_t>(args[1], 8); ++i)
            std::printf(" %d", static_cast<int32_t>(guest_span(memory_, args[0] + i * 4, 4, false) ? guest_read(memory_, args[0] + i * 4, 4) : 0));
        std::printf("\n");
    }
    if (!args[3] || !guest_span(memory_, args[3], 8, true))
        return args[3] ? fail(error_fault) : 0;
    /* { CTL_NET, PF_ROUTE, 0, 0, NET_RT_OIFLIST, 0 }: a message for each interface, and one for its address.
     * { CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_DUMP, 0 }: the routes that VSH added. */
    std::vector<uint8_t> list;
    const std::vector<uint8_t> name = copy_in(args[0], args[1] == 6 ? 24 : 0);
    if (name.size() == 24 && get32(&name[0]) == 4 && get32(&name[4]) == family_route && get32(&name[16]) == 4) {
        uint16_t index = 0;
        for (const auto &[label, interface] : interfaces_) {
            const bool ethernet = !(interface.flags & interface_loopback);
            ++index;
            std::vector<uint8_t> message;
            put16(message, 0); /* the size, below */
            message.insert(message.end(), {3, 15});
            put32(message, 0x10); /* a link address follows */
            put32(message, interface.flags);
            put16(message, index);
            put16(message, 0);
            message.insert(message.end(), {static_cast<uint8_t>(ethernet ? 6 : 24), static_cast<uint8_t>(ethernet ? 6 : 0),
                                           static_cast<uint8_t>(ethernet ? 14 : 0), 0});
            put32(message, interface.mtu);
            message.resize(0x98);
            message.insert(message.end(), {20, family_link});
            put16(message, index);
            message.insert(message.end(), {static_cast<uint8_t>(ethernet ? 6 : 24), static_cast<uint8_t>(label.size()),
                                           static_cast<uint8_t>(ethernet ? 6 : 0), 0});
            message.insert(message.end(), label.begin(), label.end());
            if (ethernet)
                message.insert(message.end(), std::begin(hardware_address), std::end(hardware_address));
            message.resize(0x98 + 20);
            message[1] = static_cast<uint8_t>(message.size());
            list.insert(list.end(), message.begin(), message.end());
            if (!interface.address)
                continue;
            message.clear();
            put16(message, 20 + 3 * 16);
            message.insert(message.end(), {3, 12});
            put32(message, 0xa4); /* mask, address, broadcast address */
            put32(message, 0);
            put16(message, index);
            message.resize(20);
            for (const uint32_t address : {interface.mask, interface.address, interface.broadcast}) {
                message.insert(message.end(), {16, family_inet, 0, 0});
                put32(message, address);
                message.resize(message.size() + 8);
            }
            list.insert(list.end(), message.begin(), message.end());
        }
    }
    if (name.size() == 24 && get32(&name[0]) == 4 && get32(&name[4]) == family_route && get32(&name[16]) == 1)
        for (const auto &[destination, message] : routes_)
            list.insert(list.end(), message.begin(), message.end());
    const uint64_t room = guest_read(memory_, args[3], 8);
    guest_write(memory_, args[3], 8, list.size());
    if (!args[2])
        return 0;
    if (room < list.size())
        return fail(12); /* no memory */
    return copy_out(args[2], list.data(), list.size()) ? 0 : fail(error_fault);
}

/* A message to the routing table. There is only one way out, so only what VSH shows depends on it. A message has 120
 * bytes about the route, and then addresses of 16 bytes: the destination, the gateway, the mask. */
int64_t VshNet::route(const std::vector<uint8_t> &message)
{
    if (log_ && message.size() > 16)
        std::printf("[NET] route message %u, %zu bytes\n", message[3], message.size());
    enum { add = 1, remove = 2, get = 4, up = 1 };
    if (message.size() >= 120 + 16 && message[15] & 1 && message[120 + 1] == family_inet) {
        const uint32_t destination = get32(&message[120 + 4]);
        if (message[3] == add) {
            auto &kept = routes_[destination] = message;
            kept[0] = static_cast<uint8_t>(message.size() >> 8);
            kept[1] = static_cast<uint8_t>(message.size());
            kept[3] = get;
            kept[11] |= up;
        } else if (message[3] == remove) {
            routes_.erase(destination);
        }
    }
    return static_cast<int64_t>(message.size());
}

/* Moves data between the sockets and the host. */
void VshNet::run()
{
    processor_use::name("network");
    std::vector<pollfd> list;
    std::vector<std::shared_ptr<Socket>> watched;
    std::vector<uint8_t> buffer(65536);
    while (!quit_) {
        list.assign(1, {});
        list[0].fd = static_cast<HostSocket>(wake_receive_);
        list[0].events = POLLIN;
        watched.assign(1, nullptr);
        {
            const std::lock_guard lock(mutex_);
            for (auto &[id, socket] : sockets_) {
                if (socket->host == -1)
                    continue;
                pollfd entry{};
                entry.fd = static_cast<HostSocket>(socket->host);
                if (socket->connecting || !socket->output.empty())
                    entry.events |= POLLOUT;
                if (!socket->connecting && !socket->received_end && socket->input.size() < buffer_limit)
                    entry.events |= POLLIN;
                if (socket->type == type_stream && socket->connected && socket->sent_end && socket->output.empty())
                    ::shutdown(entry.fd, 1);
                if (!entry.events)
                    continue;
                list.push_back(entry);
                watched.push_back(socket);
            }
        }
        if (host_poll(list.data(), list.size(), 1000) <= 0)
            continue;
        while (::recv(static_cast<HostSocket>(wake_receive_), reinterpret_cast<char *>(buffer.data()), 64, 0) > 0) {}
        bool changed = false;
        {
            const std::lock_guard lock(mutex_);
            for (size_t i = 1; i < list.size(); ++i) {
                Socket &socket = *watched[i];
                if (!list[i].revents || socket.host == -1)
                    continue;
                const auto host = static_cast<HostSocket>(socket.host);
                changed = true;
                if (socket.type != type_stream) {
                    sockaddr_in from{};
                    socklen_t size = sizeof from;
                    const auto count = ::recvfrom(host, reinterpret_cast<char *>(buffer.data()), static_cast<int>(buffer.size()), 0,
                                                  reinterpret_cast<sockaddr *>(&from), &size);
                    if (count > 0) {
                        const bool from_service = (!internet_ || socket.remote == service);
                        const uint32_t src_addr = from_service ? service : ntohl(from.sin_addr.s_addr);
                        const uint16_t src_port = from_service
                            ? static_cast<uint16_t>(ntohs(from.sin_port) - service_offset_)
                            : ntohs(from.sin_port);
                        socket.packets.push_back({src_addr, src_port, {buffer.begin(), buffer.begin() + count}});
                    }
                    continue;
                }
                if (socket.connecting) {
                    int error = 0;
                    socklen_t size = sizeof error;
                    ::getsockopt(host, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &size);
                    socket.connecting = false;
                    socket.connected = !error;
                    if (error) {
                        socket.error = error_refused;
                        if (socket.remote == service) {
                            std::printf("[NET] no service at %s:%u for port %u\n", service_host_.c_str(),
                                        service_offset_ + socket.remote_port, socket.remote_port);
                        } else if (log_) {
                            std::printf("[NET] connect failed to %s:%u (errno %d)\n",
                                        dotted(socket.remote).c_str(), socket.remote_port, error);
                        }
                        close(socket);
                        continue;
                    }
                }
                if (!socket.output.empty()) {
                    const auto count = ::send(host, reinterpret_cast<const char *>(socket.output.data()), static_cast<int>(socket.output.size()), send_flags);
                    if (count > 0)
                        socket.output.erase(socket.output.begin(), socket.output.begin() + count);
                }
                if (list[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                    const auto count = ::recv(host, reinterpret_cast<char *>(buffer.data()), static_cast<int>(buffer.size()), 0);
                    if (count > 0) {
                        socket.input.insert(socket.input.end(), buffer.begin(), buffer.begin() + count);
                    } else if (!count) {
                        socket.received_end = true;
                    } else if (!host_would_block(host_error())) {
                        socket.error = error_reset;
                        close(socket);
                    }
                }
            }
        }
        if (changed)
            activity_();
    }
}

void VshNet::run_dns()
{
    processor_use::name("network_dns");
    while (!quit_) {
        DnsQuery query;
        {
            std::unique_lock lock(dns_mutex_);
            dns_cv_.wait(lock, [this] { return quit_ || !dns_queue_.empty(); });
            if (quit_)
                break;
            query = std::move(dns_queue_.front());
            dns_queue_.pop_front();
        }
        std::vector<uint32_t> addrs;
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo *res = nullptr;
        if (::getaddrinfo(query.name.c_str(), nullptr, &hints, &res) == 0 && res) {
            for (addrinfo *p = res; p && addrs.size() < 4; p = p->ai_next) {
                if (p->ai_family == AF_INET && p->ai_addr) {
                    const auto *sin = reinterpret_cast<const sockaddr_in *>(p->ai_addr);
                    const uint32_t ip = ntohl(sin->sin_addr.s_addr);
                    if (ip && std::find(addrs.begin(), addrs.end(), ip) == addrs.end())
                        addrs.push_back(ip);
                }
            }
            ::freeaddrinfo(res);
        }
        if (log_) {
            if (!addrs.empty())
                std::printf("[NET] DNS %s -> %s (%zu A record%s)\n", query.name.c_str(),
                            dotted(addrs[0]).c_str(), addrs.size(), addrs.size() == 1 ? "" : "s");
            else
                std::printf("[NET] DNS %s -> NXDOMAIN\n", query.name.c_str());
        }
        std::vector<uint8_t> reply = std::move(query.query_prefix);
        reply[2] = static_cast<uint8_t>(0x84 | query.rd_flag);
        reply[3] = static_cast<uint8_t>(0x80 | (addrs.empty() ? 3 : 0));
        std::fill(reply.begin() + 6, reply.begin() + 12, uint8_t{0});
        reply[7] = static_cast<uint8_t>(addrs.size());
        for (uint32_t ip : addrs) {
            put16(reply, 0xc00c);
            put16(reply, 1);
            put16(reply, 1);
            put32(reply, 300);
            put16(reply, 4);
            put32(reply, ip);
        }
        {
            const std::lock_guard lock(mutex_);
            if (quit_)
                break;
            receive_from(router, 53, query.local_port, std::move(reply));
        }
        activity_();
    }
}
