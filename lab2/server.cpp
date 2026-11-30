#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

using Clock = std::chrono::steady_clock;

const uint64_t MAX_NAME_LEN = 4096;
const uint64_t MAX_FILE_SIZE = 1ULL << 40;

std::mutex print_mutex;

void log_msg(const std::string& who, const std::string& msg) {
    std::lock_guard<std::mutex> lock(print_mutex);
    printf("[%s] %s\n", who.c_str(), msg.c_str());
    fflush(stdout);
}

void print_speed(const std::string& who, double instant, double average) {
    std::lock_guard<std::mutex> lock(print_mutex);
    printf("[%s] instant: %.2f MB/s, average: %.2f MB/s\n", who.c_str(), instant / 1e6, average / 1e6);
    fflush(stdout);
}

double seconds_since(Clock::time_point t) {
    double s = std::chrono::duration<double>(Clock::now() - t).count();
    return std::max(s, 1e-6);
}

void set_timeout(int fd, int seconds) {
    timeval tv{};
    tv.tv_sec = seconds;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
}

bool recv_all(int fd, void* data, size_t len) {
    char* p = static_cast<char*>(data);
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        len -= n;
    }
    return true;
}

bool write_all(int fd, const char* data, size_t len) {
    while (len > 0) {
        ssize_t n = write(fd, data, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        len -= n;
    }
    return true;
}

std::string make_safe_name(const std::string& raw) {
    std::string name = raw.substr(raw.find_last_of('/') + 1);
    if (name.empty() || name == "." || name == ".." || name.find('\0') != std::string::npos)
        return "file";
    if (name.size() > 200)
        return "file";
    return name;
}

int create_file(std::string& name) {
    for (int i = 0; i < 1000; i++) {
        std::string candidate = (i == 0) ? name : name + "_" + std::to_string(i);
        int fd = open(("uploads/" + candidate).c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd >= 0) {
            name = candidate;
            return fd;
        }
        if (errno != EEXIST) return -1;
    }
    return -1;
}

uint64_t receive_data(int client, int file, uint64_t size, const std::string& who) {
    char buf[64 * 1024];
    uint64_t received = 0;
    uint64_t last_received = 0;
    auto start = Clock::now();
    auto last_report = start;
    bool printed = false;
    int idle_seconds = 0;

    set_timeout(client, 1);

    while (received < size) {
        size_t want = std::min<uint64_t>(sizeof buf, size - received);
        ssize_t n = recv(client, buf, want, 0);

        if (n > 0) {
            if (!write_all(file, buf, n)) break;
            received += n;
            idle_seconds = 0;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (++idle_seconds >= 30) break;
        } else if (!(n < 0 && errno == EINTR)) {
            break;
        }

        if (seconds_since(last_report) >= 3) {
            print_speed(who, (received - last_received) / seconds_since(last_report),
                        received / seconds_since(start));
            last_report = Clock::now();
            last_received = received;
            printed = true;
        }
    }

    if (!printed) {
        print_speed(who, (received - last_received) / seconds_since(last_report),
                    received / seconds_since(start));
    }
    return received;
}

void serve_client(int client, const std::string& who) {
    set_timeout(client, 30);

    unsigned char len_buf[2];
    if (!recv_all(client, len_buf, 2)) {
        log_msg(who, "error: cannot read name length");
        return;
    }
    uint64_t name_len = (len_buf[0] << 8) | len_buf[1];
    if (name_len == 0 || name_len > MAX_NAME_LEN) {
        log_msg(who, "error: bad name length");
        return;
    }

    std::string raw_name(name_len, '\0');
    if (!recv_all(client, &raw_name[0], name_len)) {
        log_msg(who, "error: cannot read name");
        return;
    }

    unsigned char size_buf[8];
    if (!recv_all(client, size_buf, 8)) {
        log_msg(who, "error: cannot read size");
        return;
    }
    uint64_t size = 0;
    for (int i = 0; i < 8; i++) size = (size << 8) | size_buf[i];
    if (size > MAX_FILE_SIZE) {
        log_msg(who, "error: file too large");
        return;
    }

    std::string name = make_safe_name(raw_name);
    int file = create_file(name);
    if (file < 0) {
        log_msg(who, "error: cannot create file");
        return;
    }
    log_msg(who, "receiving " + name + " (" + std::to_string(size) + " bytes)");

    uint64_t received = receive_data(client, file, size, who);
    close(file);

    bool ok = (received == size);
    if (!ok) unlink(("uploads/" + name).c_str());

    unsigned char status = ok ? 0 : 1;
    send(client, &status, 1, 0);

    log_msg(who, (ok ? "done: " : "failed: ") + std::to_string(received) + " of " +
                     std::to_string(size) + " bytes");
}

void handle_client(int client, std::string who) {
    serve_client(client, who);
    close(client);
}

int main(int argc, char* argv[]) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <port>\n", argv[0]);
        return 1;
    }
    int port = atoi(argv[1]);
    if (port <= 0 || port > 65535) {
        fprintf(stderr, "invalid port\n");
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);

    if (mkdir("uploads", 0755) < 0 && errno != EEXIST) {
        perror("mkdir uploads");
        return 1;
    }

    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) {
        perror("socket");
        return 1;
    }

    int on = 1;
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (bind(server, (sockaddr*)&addr, sizeof addr) < 0 || listen(server, SOMAXCONN) < 0) {
        perror("bind/listen");
        close(server);
        return 1;
    }
    printf("listening on port %d\n", port);
    fflush(stdout);

    while (true) {
        sockaddr_in client_addr{};
        socklen_t len = sizeof client_addr;
        int client = accept(server, (sockaddr*)&client_addr, &len);
        if (client < 0) continue;

        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &client_addr.sin_addr, ip, sizeof ip);
        std::string who = std::string(ip) + ":" + std::to_string(ntohs(client_addr.sin_port));

        try {
            std::thread(handle_client, client, who).detach();
        } catch (...) {
            close(client);
        }
    }
}
