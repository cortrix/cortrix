// Regression tests: the HTTP server must serve requests when socket
// descriptors are numbered FD_SETSIZE (1024) or higher.
//
// cpp-httplib waits on sockets with select() unless CPPHTTPLIB_USE_POLL is
// defined, and select() cannot handle such descriptors. Without poll() the
// library closes a connection accepted on such a descriptor without a
// response.

#if !defined(_WIN32)

#include <gtest/gtest.h>
#include <httplib.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kFdSetSize = 1024;
constexpr rlim_t kWantedSoftLimit = 4096;
constexpr int kExtraDescriptors = 40;
// Soft limit needed: the hog, plus sockets, plus what the process already holds.
constexpr rlim_t kNeededSoftLimit = static_cast<rlim_t>(kFdSetSize + kExtraDescriptors + 64);

// Raises the soft RLIMIT_NOFILE and restores the original value on exit.
class NofileLimitGuard {
public:
    NofileLimitGuard() {
        if (getrlimit(RLIMIT_NOFILE, &original_) != 0) {
            reason_ = std::string("getrlimit failed: ") + std::strerror(errno);
            return;
        }
        rlim_t target = kWantedSoftLimit;
        if (original_.rlim_max != RLIM_INFINITY && original_.rlim_max < target) {
            target = original_.rlim_max;
        }
        if (original_.rlim_cur != RLIM_INFINITY && original_.rlim_cur >= target) {
            target = original_.rlim_cur;
        }
        if (original_.rlim_cur != target) {
            rlimit raised = original_;
            raised.rlim_cur = target;
            if (setrlimit(RLIMIT_NOFILE, &raised) != 0) {
                reason_ = std::string("setrlimit failed: ") + std::strerror(errno);
                return;
            }
            changed_ = true;
        }
        rlimit now{};
        if (getrlimit(RLIMIT_NOFILE, &now) != 0) {
            reason_ = std::string("getrlimit failed: ") + std::strerror(errno);
            return;
        }
        if (now.rlim_cur != RLIM_INFINITY && now.rlim_cur <= kNeededSoftLimit) {
            reason_ = "RLIMIT_NOFILE soft limit is " + std::to_string(now.rlim_cur) +
                      ", too low to reach descriptor " + std::to_string(kFdSetSize);
            return;
        }
        ok_ = true;
    }
    ~NofileLimitGuard() {
        if (changed_) {
            setrlimit(RLIMIT_NOFILE, &original_);
        }
    }
    NofileLimitGuard(const NofileLimitGuard&) = delete;
    NofileLimitGuard& operator=(const NofileLimitGuard&) = delete;

    bool ok() const { return ok_; }
    const std::string& reason() const { return reason_; }

private:
    rlimit original_{};
    bool changed_ = false;
    bool ok_ = false;
    std::string reason_;
};

// Holds descriptors open until destroyed, including on failure paths.
class DescriptorHog {
public:
    DescriptorHog() = default;
    ~DescriptorHog() {
        for (int fd : fds_) {
            close(fd);
        }
    }
    DescriptorHog(const DescriptorHog&) = delete;
    DescriptorHog& operator=(const DescriptorHog&) = delete;

    // Opens descriptors until one numbered >= kFdSetSize has been obtained,
    // then opens kExtraDescriptors more. Returns false on failure.
    bool fill() {
        bool past_limit = false;
        int extra = 0;
        while (!past_limit || extra < kExtraDescriptors) {
            int fd = open("/dev/null", O_RDONLY);
            if (fd < 0) {
                error_ = std::string("open failed: ") + std::strerror(errno);
                return false;
            }
            fds_.push_back(fd);
            if (past_limit) {
                ++extra;
            } else if (fd >= kFdSetSize) {
                past_limit = true;
            }
        }
        return true;
    }
    const std::string& error() const { return error_; }

private:
    std::vector<int> fds_;
    std::string error_;
};

// Returns the lowest free descriptor number, or -1 on failure.
int lowest_free_descriptor() {
    int fd = dup(STDIN_FILENO);
    if (fd >= 0) {
        close(fd);
    }
    return fd;
}

// Runs an httplib::Server on a background thread and stops it on destruction.
class ServerRunner {
public:
    ServerRunner() {
        server_.Get("/ping", [](const httplib::Request&, httplib::Response& res) {
            res.set_content("pong", "text/plain");
        });
    }
    ~ServerRunner() { stop(); }

    // Binds to an ephemeral loopback port; returns the port or -1.
    int bind() {
        port_ = server_.bind_to_any_port("127.0.0.1");
        return port_;
    }

    bool start() {
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!server_.is_running()) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }

    void stop() {
        server_.stop();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    int port() const { return port_; }

private:
    httplib::Server server_;
    std::thread thread_;
    int port_ = -1;
};

struct RawResult {
    bool connected = false;
    bool timed_out = false;
    std::string data;
    std::string error;
};

// Minimal HTTP client on a raw socket, so that a failure can only come from
// the server side and never from the client library's own descriptor handling.
RawResult raw_get_ping(int port, int timeout_ms) {
    RawResult out;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        out.error = std::string("socket failed: ") + std::strerror(errno);
        return out;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        out.error = std::string("connect failed: ") + std::strerror(errno);
        close(fd);
        return out;
    }
    out.connected = true;

    const std::string request =
        "GET /ping HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    size_t sent = 0;
    while (sent < request.size()) {
        ssize_t n = send(fd, request.data() + sent, request.size() - sent, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            out.error = std::string("send failed: ") + std::strerror(errno);
            close(fd);
            return out;
        }
        sent += static_cast<size_t>(n);
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                             deadline - std::chrono::steady_clock::now())
                             .count();
        if (remaining <= 0) {
            out.timed_out = true;
            break;
        }
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int rc = poll(&pfd, 1, static_cast<int>(remaining));
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            out.error = std::string("poll failed: ") + std::strerror(errno);
            break;
        }
        if (rc == 0) {
            out.timed_out = true;
            break;
        }
        char buf[4096];
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            out.error = std::string("recv failed: ") + std::strerror(errno);
            break;
        }
        if (n == 0) {
            break;  // Peer closed the connection.
        }
        out.data.append(buf, static_cast<size_t>(n));
    }
    close(fd);
    return out;
}

// A client connection that sends nothing and stays open until destroyed.
class IdleConnection {
public:
    explicit IdleConnection(int port) {
        fd_ = socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) {
            error_ = std::string("socket failed: ") + std::strerror(errno);
            return;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port));
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            error_ = std::string("connect failed: ") + std::strerror(errno);
            close(fd_);
            fd_ = -1;
        }
    }
    ~IdleConnection() {
        if (fd_ >= 0) {
            close(fd_);
        }
    }
    IdleConnection(const IdleConnection&) = delete;
    IdleConnection& operator=(const IdleConnection&) = delete;

    bool ok() const { return fd_ >= 0; }
    const std::string& error() const { return error_; }

private:
    int fd_ = -1;
    std::string error_;
};

void expect_ok_response(const RawResult& r) {
    ASSERT_TRUE(r.connected) << r.error;
    ASSERT_FALSE(r.timed_out) << "timed out waiting for the server to respond";
    ASSERT_TRUE(r.error.empty()) << r.error;
    ASSERT_FALSE(r.data.empty()) << "server closed the connection without a response";
    EXPECT_EQ(r.data.rfind("HTTP/1.1 200", 0), 0u) << "unexpected response: " << r.data;
    EXPECT_NE(r.data.find("pong"), std::string::npos) << "unexpected response: " << r.data;
}

}  // namespace

// The server starts first, so the listening socket has a low number, but the
// accepted connection does not.
TEST(HttpHighFdTest, ServesConnectionAcceptedAboveFdSetSize) {
    NofileLimitGuard limit;
    if (!limit.ok()) {
        GTEST_SKIP() << limit.reason();
    }

    ServerRunner server;
    ASSERT_GT(server.bind(), 0) << "bind_to_any_port failed";
    ASSERT_TRUE(server.start()) << "server did not start";

    DescriptorHog hog;
    ASSERT_TRUE(hog.fill()) << hog.error();
    ASSERT_GE(lowest_free_descriptor(), kFdSetSize)
        << "precondition failed: new descriptors would still be below FD_SETSIZE";

    // On Linux a thread already blocked in accept() reserved the descriptor
    // number for its next connection when it entered the call, which was
    // before the descriptors above were taken. This idle connection uses that
    // number up and holds it, so the request below is accepted on a
    // descriptor allocated afterwards.
    IdleConnection idle(server.port());
    ASSERT_TRUE(idle.ok()) << idle.error();

    expect_ok_response(raw_get_ping(server.port(), 5000));
}

// The server starts after the low descriptors are taken, so the listening
// socket is numbered FD_SETSIZE or higher as well.
TEST(HttpHighFdTest, ServesWhenListenSocketIsAboveFdSetSize) {
    NofileLimitGuard limit;
    if (!limit.ok()) {
        GTEST_SKIP() << limit.reason();
    }

    DescriptorHog hog;
    ASSERT_TRUE(hog.fill()) << hog.error();
    ASSERT_GE(lowest_free_descriptor(), kFdSetSize)
        << "precondition failed: new descriptors would still be below FD_SETSIZE";

    ServerRunner server;
    ASSERT_GT(server.bind(), 0) << "bind_to_any_port failed";
    ASSERT_TRUE(server.start()) << "server did not start";

    expect_ok_response(raw_get_ping(server.port(), 5000));
}

#endif  // !defined(_WIN32)
