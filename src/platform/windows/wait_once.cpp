// src/platform/windows/wait_once.cpp — the reactor, for one wait: it knows how
// each kind of handle (a pipe, a socket, an event) is waited on.

#include <jaal/platform/wait_once.hpp>
#include <jaal/platform/windows/wait_reactor.hpp>

#include <chrono>
#include <iterator>
#include <utility>
#include <vector>

namespace jaal::platform {

result<std::size_t> wait_once(std::span<wait_item> items, wait_timeout timeout) {
    auto r = wait_reactor::create();
    if (!r) return std::unexpected(r.error());
    // The reactor takes a handle once: the same one asked for twice is one
    // watch for both.
    struct watched { native_handle h; interest what; };
    std::vector<watched>     set;
    std::vector<std::size_t> of(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        items[i].ready = false;
        if (!is_valid(items[i].h)) continue;
        std::size_t k = 0;
        while (k < set.size() && set[k].h != items[i].h) ++k;
        if (k == set.size()) set.push_back({items[i].h, items[i].what});
        else if (set[k].what != items[i].what) set[k].what = interest::read_write;
        of[i] = k;
    }
    std::vector<wait_reactor::registration> regs;
    regs.reserve(set.size());
    for (std::size_t k = 0; k < set.size(); ++k) {
        auto g = r->watch(set[k].h, set[k].what, k);
        if (!g) return std::unexpected(g.error());
        regs.push_back(std::move(*g));
    }
    // One answer holds a bounded number: the rest are asked for without waiting.
    std::size_t n = 0;
    for (std::size_t asked = 0; asked <= set.size(); asked += std::size(wait_result{}.ready)) {
        const auto w = r->wait(asked == 0 ? timeout : wait_timeout{std::chrono::nanoseconds{0}});
        if (!w) return std::unexpected(w.error());
        for (std::size_t j = 0; j < w->count; ++j) {
            const readiness& rd = w->ready[j];
            for (std::size_t i = 0; i < items.size(); ++i) {
                if (!is_valid(items[i].h) || of[i] != rd.token || items[i].ready) continue;
                if (rd.hangup || rd.error || (rd.readable && wants_read(items[i].what)) || (rd.writable && wants_write(items[i].what))) {
                    items[i].ready = true;
                    ++n;
                }
            }
        }
        if (w->count < std::size(w->ready)) break;
    }
    return n;
}

}  // namespace jaal::platform
