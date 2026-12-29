#pragma once
// jaal::platform::wait_once — one wait, on a set said anew each time.
//
// A Reactor is for a set that lasts: a handle is watched once and waited on
// many times. This is for the caller whose set is made fresh for every wait
// (a multiplexer that listens only to whom it has room for), or who waits
// once: no registration to keep, nothing left behind.
//
// Two things differ from Reactor::wait:
//
//   * A SIGNAL ENDS IT, with nothing ready. The caller's loop looks at the
//     flag its handler set; with a reactor it would be woken by the waker.
//   * One handle may be in the set twice (its reading and its writing).
//
// Readiness is level-triggered, and a hangup or an error counts as ready: the
// read or write that follows says which.

#include <cstddef>
#include <span>

#include "../core/error.hpp"
#include "concepts.hpp"
#include "handle.hpp"

namespace jaal::platform {

struct wait_item {
    native_handle h     = invalid_handle;   ///< invalid: skipped
    interest      what  = interest::read;
    bool          ready = false;            ///< the answer
};

/// Wait until one of `items` is ready, `timeout` passes or a signal comes.
/// How many are ready (0 for the last two); each item says whether it is.
[[nodiscard]] result<std::size_t> wait_once(std::span<wait_item> items, wait_timeout timeout);

}  // namespace jaal::platform
