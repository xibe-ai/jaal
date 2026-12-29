// src/platform/posix/wait_once.cpp — poll(2), once.

#include "jaal/platform/wait_once.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <vector>

#include <poll.h>

namespace jaal::platform {

result<std::size_t> wait_once(std::span<wait_item> items, wait_timeout timeout) {
    // A few handles, the usual case, take no allocation: this is on the path
    // of every keystroke a terminal echoes.
    std::array<pollfd, 16> few;
    std::vector<pollfd>    many;
    pollfd*                p = few.data();
    if (items.size() > few.size()) {
        many.resize(items.size());
        p = many.data();
    }
    for (std::size_t i = 0; i < items.size(); ++i) {
        items[i].ready = false;
        const auto ev = (wants_read(items[i].what) ? POLLIN : 0) | (wants_write(items[i].what) ? POLLOUT : 0);
        p[i] = pollfd{items[i].h, static_cast<short>(ev), 0};   // (poll skips a negative fd)
    }
    int ms = -1;
    if (const auto t = timeout.get()) {   // rounded UP (D16), clamped before it is narrowed
        const auto c = std::chrono::ceil<std::chrono::milliseconds>(*t).count();
        ms = c >= INT_MAX ? INT_MAX : static_cast<int>(c);
    }
    if (::poll(p, static_cast<nfds_t>(items.size()), ms) < 0) {
        if (errno == EINTR) return std::size_t{0};
        return std::unexpected(error::from_errno(errno, "wait_once: poll"));
    }
    std::size_t n = 0;
    for (std::size_t i = 0; i < items.size(); ++i)
        if (p[i].revents != 0) {
            items[i].ready = true;
            ++n;
        }
    return n;
}

}  // namespace jaal::platform
