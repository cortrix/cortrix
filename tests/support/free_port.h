#pragma once

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <string>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace cortrix::test {

/// Returns a TCP port on 127.0.0.1 that the OS reports as free, for a test
/// server to listen on. Ports handed out recently by this process are not
/// returned again.
///
/// The probe socket is closed before returning, so a small window remains in
/// which another process can take the port before the caller listens on it.
inline int PickFreePort() {
    static std::mutex mutex;
    static std::deque<int> recent;
    constexpr std::size_t kRemembered = 512;

    std::lock_guard<std::mutex> lock(mutex);
    for (int attempt = 0; attempt < 100; ++attempt) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            throw std::runtime_error(std::string("PickFreePort: socket: ") + std::strerror(errno));
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;  // the OS assigns one
        socklen_t len = sizeof(addr);
        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            const int error = errno;
            ::close(fd);
            throw std::runtime_error(std::string("PickFreePort: bind: ") + std::strerror(error));
        }
        ::close(fd);

        const int port = ntohs(addr.sin_port);
        if (std::find(recent.begin(), recent.end(), port) == recent.end()) {
            recent.push_back(port);
            if (recent.size() > kRemembered) recent.pop_front();
            return port;
        }
    }
    throw std::runtime_error("PickFreePort: no unused port after 100 attempts");
}

}  // namespace cortrix::test
