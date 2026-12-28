#ifndef PS3_VSH_NET_H
#define PS3_VSH_NET_H

#include "guest_image.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

/* The PS3's network, LV2 calls 700 to 726, on a network of its own. VSH's network controller, DHCP client and
 * resolver run as they are. On the other end of the cable is a router with a DHCP and a DNS server, and one more
 * machine: the project's own PlayStation Network service (services/psn). PlayStation names resolve to it, and nothing
 * else can be reached. So no packet from VSH ever gets to a real server. */
class VshNet {
public:
    static constexpr uint32_t router = 0x0a250001;  /* 10.37.0.1 */
    static constexpr uint32_t service = 0x0a250002;
    static constexpr uint32_t console = 0x0a250064;
    static constexpr uint32_t netmask = 0xffffff00;

    struct Event {
        uint64_t source, data1, data2, data3;
    };
    struct Result {
        int64_t value;
        bool blocked;     /* call again when something happens, or after the timeout with expired set */
        uint64_t timeout; /* microseconds, 0 for none */
    };

    /* deliver() sends an event to a guest queue, with the execution lock held. activity() is called from the network's
     * own thread, without any lock, when a blocked call may go on. */
    VshNet(guest_image *memory, std::function<void(uint32_t queue, const Event &event)> deliver, std::function<void()> activity);
    ~VshNet();
    VshNet(const VshNet &) = delete;
    VshNet &operator=(const VshNet &) = delete;

    /* Call these with the execution lock held. */
    Result call(uint64_t number, const uint64_t *args, uint32_t thread, bool expired);
    /* Whether the last call may let others go on. */
    bool changed() { return std::exchange(changed_, false); }

private:
    struct Packet {
        uint32_t address;
        uint16_t port;
        std::vector<uint8_t> data;
    };
    struct Socket {
        int32_t family{}, type{}, protocol{};
        uint32_t local{}, remote{};
        uint16_t local_port{}, remote_port{};
        bool nonblocking{}, listening{};
        uint64_t receive_timeout{}, send_timeout{};
        std::map<uint64_t, std::vector<uint8_t>> options;
        std::deque<Packet> packets; /* received datagrams */
        /* A TCP connection to the service, or the host socket for its UDP traffic. */
        intptr_t host = -1;
        bool connecting{}, connected{}, received_end{}, sent_end{};
        int32_t error{}; /* the guest's error number */
        std::vector<uint8_t> input, output;
    };
    /* What the kernel keeps for each thread that uses the network (0x11a330). An event ends the wait the thread is in, or
     * the next one it starts. */
    struct Context {
        static constexpr uint32_t socket_aborted = 4, thread_aborted = 8;
        uint32_t events{};
        bool waiting{};
        uint32_t socket{}; /* the last one its call looked up */
    };
    struct Interface {
        uint32_t address{}, mask{}, broadcast{};
        uint16_t flags{};
        uint32_t mtu = 1500;
        uint32_t queue{}; /* for link events */
        uint64_t port{};
        bool started{};
    };

    static int64_t fail(int32_t error) { return -static_cast<int64_t>(error); }
    Socket *find(uint64_t id);
    int64_t abort(uint32_t type, uint64_t object, uint32_t flags);
    int64_t open_socket(int32_t family, int32_t type, int32_t protocol);
    Result receive(Socket &socket, uint64_t buffer, uint32_t size, uint32_t flags, uint64_t from, uint64_t from_size, bool expired);
    Result send(Socket &socket, const std::vector<uint8_t> &data, uint32_t flags, uint32_t address, uint16_t port, bool expired);
    Result poll(uint64_t list, int32_t count, int32_t milliseconds, bool expired);
    Result select(const uint64_t *args, bool expired);
    int64_t connect(Socket &socket, uint32_t address, uint16_t port);
    int64_t option(uint64_t number, Socket &socket, const uint64_t *args);
    int64_t ioctl(Socket &socket, uint32_t request, uint64_t argument);
    int64_t infoctl(int32_t command, uint64_t argument);
    int64_t control(uint64_t name, uint32_t code, uint64_t data, int32_t size);
    int64_t sysctl(const uint64_t *args);
    int64_t route(const std::vector<uint8_t> &message);
    uint32_t ready(const Socket &socket) const;
    void close(Socket &socket);
    void datagram(Socket &socket, uint32_t address, uint16_t port, const std::vector<uint8_t> &data);
    void dhcp(const std::vector<uint8_t> &data);
    void dns(Socket &socket, const std::vector<uint8_t> &data);
    void receive_from(uint32_t address, uint16_t port, uint16_t to, std::vector<uint8_t> data);

    std::vector<uint8_t> copy_in(uint64_t address, size_t size) const;
    bool copy_out(uint64_t address, const void *data, size_t size);
    std::string string(uint64_t address, size_t limit) const;
    bool put_address(uint64_t to, uint64_t size_at, uint32_t address, uint16_t port);

    void run();
    void run_dns();
    void wake();

    struct DnsQuery {
        std::string name;
        uint16_t local_port;
        std::vector<uint8_t> query_prefix;
        uint8_t rd_flag;
    };

    guest_image *memory_;
    std::function<void(uint32_t, const Event &)> deliver_;
    std::function<void()> activity_;
    std::map<uint32_t, std::shared_ptr<Socket>> sockets_;
    std::map<std::string, Interface> interfaces_;
    std::map<uint32_t, std::vector<uint8_t>> routes_; /* by destination, as sysctl gives them */
    std::map<int32_t, std::string> strings_; /* resolv.conf and the DHCP names, by infoctl command */
    std::map<uint32_t, Context> contexts_;   /* by thread */
    uint16_t next_port_ = 49152;
    uint32_t next_id_ = 1;
    bool log_{}, changed_{}, internet_{};

    std::string service_host_ = "127.0.0.1";
    uint16_t service_offset_ = 20000;
    std::mutex mutex_; /* for the sockets' host side */
    std::thread thread_;
    std::mutex dns_mutex_;
    std::condition_variable dns_cv_;
    std::deque<DnsQuery> dns_queue_;
    std::thread dns_thread_;
    std::atomic<bool> quit_{};
    intptr_t wake_receive_ = -1, wake_send_ = -1;
};

#endif
