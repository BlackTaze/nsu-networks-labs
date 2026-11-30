#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <map>
#include <random>
#include <sstream>
#include <string>

using Clock = std::chrono::steady_clock;

constexpr char kMagic[] = "COPYv1";
constexpr auto kHeartbeat = std::chrono::seconds(1);
constexpr auto kTimeout = std::chrono::seconds(3);

volatile std::sig_atomic_t running = 1;

void onSignal(int) {
    running = 0;
}

struct Peer {
    std::string ip;
    Clock::time_point lastSeen;
};

std::string ipOf(const sockaddr_storage& addr, socklen_t len) {
    char buf[NI_MAXHOST] = {};
    getnameinfo(reinterpret_cast<const sockaddr*>(&addr), len, buf, sizeof buf, nullptr, 0, NI_NUMERICHOST);
    return buf;
}

void printPeers(const std::map<std::string, Peer>& peers) {
    std::cout << "alive copies: " << peers.size() << '\n';
    for (const auto& [id, peer] : peers) {
        std::cout << "  " << peer.ip << "  (" << id << ")\n";
    }
    std::cout << std::flush;
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cerr << "usage: " << argv[0] << " <group> [port]\n";
        return 1;
    }
    const char* port = argc > 2 ? argv[2] : "50000";

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;

    addrinfo* group = nullptr;
    if (int rc = getaddrinfo(argv[1], port, &hints, &group); rc != 0) {
        std::cerr << "bad address: " << gai_strerror(rc) << '\n';
        return 1;
    }

    bool isMulticast = false;
    if (group->ai_family == AF_INET) {
        auto* a = reinterpret_cast<sockaddr_in*>(group->ai_addr);
        isMulticast = IN_MULTICAST(ntohl(a->sin_addr.s_addr));
    } else if (group->ai_family == AF_INET6) {
        auto* a = reinterpret_cast<sockaddr_in6*>(group->ai_addr);
        isMulticast = IN6_IS_ADDR_MULTICAST(&a->sin6_addr);
    }

    if (!isMulticast) {
        std::cerr << argv[1] << " is not a multicast address\n";
        freeaddrinfo(group);
        return 1;
    }

    int fd = socket(group->ai_family, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("socket");
        return 1;
    }

    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on);
#endif

    sockaddr_storage local{};
    std::memcpy(&local, group->ai_addr, group->ai_addrlen);
    if (group->ai_family == AF_INET) {
        reinterpret_cast<sockaddr_in*>(&local)->sin_addr.s_addr = htonl(INADDR_ANY);
    } else {
        auto* a = reinterpret_cast<sockaddr_in6*>(&local);
        a->sin6_addr = in6addr_any;
        a->sin6_scope_id = 0;
    }

    if (bind(fd, reinterpret_cast<sockaddr*>(&local), group->ai_addrlen) < 0) {
        perror("bind");
        return 1;
    }

    if (group->ai_family == AF_INET) {
        ip_mreq req{};
        req.imr_multiaddr = reinterpret_cast<sockaddr_in*>(group->ai_addr)->sin_addr;
        req.imr_interface.s_addr = htonl(INADDR_ANY);
        if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &req, sizeof req) < 0) {
            perror("IP_ADD_MEMBERSHIP");
            return 1;
        }
    } else {
        auto* g = reinterpret_cast<sockaddr_in6*>(group->ai_addr);
        ipv6_mreq req{};
        req.ipv6mr_multiaddr = g->sin6_addr;
        req.ipv6mr_interface = g->sin6_scope_id;
        if (setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &req, sizeof req) < 0) {
            perror("IPV6_JOIN_GROUP");
            return 1;
        }
    }

    if (group->ai_family == AF_INET6) {
        unsigned ifindex = reinterpret_cast<sockaddr_in6*>(group->ai_addr)->sin6_scope_id;
        if (ifindex != 0) {
            setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &ifindex, sizeof ifindex);
        }
    }

    std::mt19937_64 rng(std::random_device{}());
    const std::string selfId = std::to_string(rng());
    const std::string hello = std::string(kMagic) + " HELLO " + selfId;
    const std::string bye = std::string(kMagic) + " BYE " + selfId;

    struct sigaction sa{};
    sa.sa_handler = onSignal;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    std::cout << (group->ai_family == AF_INET ? "IPv4" : "IPv6")
              << ": joined " << argv[1] << " on port " << port
              << ", my id " << selfId << '\n';

    std::map<std::string, Peer> peers;
    auto nextSend = Clock::now();

    while (running) {
        auto now = Clock::now();
        if (now >= nextSend) {
            if (sendto(fd, hello.data(), hello.size(), 0, group->ai_addr, group->ai_addrlen) < 0) {
                perror("sendto");
            }
            nextSend = now + kHeartbeat;
        }

        bool removed = false;
        for (auto it = peers.begin(); it != peers.end();) {
            if (now - it->second.lastSeen > kTimeout) {
                it = peers.erase(it);
                removed = true;
            } else {
                ++it;
            }
        }
        if (removed) {
            printPeers(peers);
        }

        auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(nextSend - now);
        pollfd pfd{fd, POLLIN, 0};
        if (poll(&pfd, 1, static_cast<int>(wait.count())) <= 0) {
            continue;
        }

        char buf[256];
        sockaddr_storage from{};
        socklen_t fromLen = sizeof from;
        ssize_t n = recvfrom(fd, buf, sizeof buf - 1, 0, reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n <= 0) {
            continue;
        }
        buf[n] = '\0';

        std::istringstream in(buf);
        std::string magic, type, id;
        in >> magic >> type >> id;
        if (magic != kMagic || id.empty() || id == selfId) {
            continue;
        }

        if (type == "HELLO") {
            bool isNew = peers.count(id) == 0;
            peers[id] = {ipOf(from, fromLen), Clock::now()};
            if (isNew) {
                printPeers(peers);
            }
        } else if (type == "BYE") {
            if (peers.erase(id) > 0) {
                printPeers(peers);
            }
        }
    }

    sendto(fd, bye.data(), bye.size(), 0, group->ai_addr, group->ai_addrlen);
    std::cout << "bye\n";

    close(fd);
    freeaddrinfo(group);
}
