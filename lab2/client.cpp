#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

bool send_all(int fd, const void* data, size_t len) {
    const char* p = static_cast<const char*>(data);
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        len -= n;
    }
    return true;
}

int connect_to(const char* host, const char* port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* list = nullptr;
    if (getaddrinfo(host, port, &hints, &list) != 0) return -1;

    int sock = -1;
    for (addrinfo* a = list; a != nullptr; a = a->ai_next) {
        sock = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (sock < 0) continue;
        if (connect(sock, a->ai_addr, a->ai_addrlen) == 0) break;
        close(sock);
        sock = -1;
    }
    freeaddrinfo(list);
    return sock;
}

int main(int argc, char* argv[]) {
    if (argc != 4) {
        fprintf(stderr, "usage: %s <file> <host> <port>\n", argv[0]);
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);

    std::string path = argv[1];
    int file = open(path.c_str(), O_RDONLY);
    if (file < 0) {
        perror("open");
        return 1;
    }

    struct stat st;
    if (fstat(file, &st) < 0 || !S_ISREG(st.st_mode)) {
        printf("Failure: not a regular file\n");
        close(file);
        return 1;
    }
    uint64_t size = st.st_size;
    std::string name = path.substr(path.find_last_of('/') + 1);

    if (name.empty() || name.size() > 4096 || size > (1ULL << 40)) {
        printf("Failure: bad file name or file too large\n");
        close(file);
        return 1;
    }

    int sock = connect_to(argv[2], argv[3]);
    if (sock < 0) {
        printf("Failure: cannot connect to server\n");
        close(file);
        return 1;
    }

    unsigned char header[2 + 4096 + 8];
    size_t pos = 0;
    header[pos++] = (name.size() >> 8) & 0xFF;
    header[pos++] = name.size() & 0xFF;
    memcpy(header + pos, name.data(), name.size());
    pos += name.size();
    for (int i = 7; i >= 0; i--) header[pos++] = (size >> (i * 8)) & 0xFF;

    bool ok = send_all(sock, header, pos);

    char buf[64 * 1024];
    uint64_t sent = 0;
    while (ok && sent < size) {
        ssize_t n = read(file, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        ok = send_all(sock, buf, n);
        sent += n;
        usleep(1000);
    }
    close(file);
    shutdown(sock, SHUT_WR);

    unsigned char status = 1;
    ssize_t n = recv(sock, &status, 1, 0);
    close(sock);

    if (n == 1 && status == 0) {
        printf("Success: file sent (%llu bytes)\n", (unsigned long long)sent);
        return 0;
    }
    printf("Failure: server did not confirm the transfer\n");
    return 1;
}
