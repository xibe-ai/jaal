#pragma once
#include <jaal/meta/target.hpp>
#include <jaal/platform/backend.hpp>
// jaal::platform::native_reactor / native_signals / native_file_lock — the
// backends for the OS this is being compiled for.
//
// The types for the backend platform/backend.hpp chose -- the ONE mapping
// from OS to backend in jaal (docs/design.md §7), which the build's source
// list reads too. Everything above this names native_reactor and
// native_signals; nothing above it names an OS.
//
//   Linux           epoll_reactor   + posix_signals   + posix_file_lock   + posix_process
//   macOS, BSDs     kqueue_reactor  + posix_signals   + posix_file_lock   + posix_process
//   other POSIX     poll_reactor    + posix_signals   + posix_file_lock   + posix_process
//   Windows         wait_reactor    + console_signals + windows_file_lock + windows_process

#include "concepts.hpp"
#include "file_lock.hpp"
#include "process.hpp"
#include "local_socket.hpp"
#include "pty.hpp"
#include "session.hpp"
#include "signal.hpp"
#include "wait_once.hpp"

#if JAAL_PLATFORM_WINDOWS
#  include "windows/console_signals.hpp"
#  include "windows/file_lock.hpp"
#  include "windows/process.hpp"
#  include "windows/pty.hpp"
#  include "windows/wait_reactor.hpp"
namespace jaal::platform {
using native_reactor   = wait_reactor;
using native_signals   = console_signals;
using native_file_lock = windows_file_lock;
using native_process   = windows_process;
using native_pty       = windows_pty;
}  // namespace jaal::platform
#elif JAAL_PLATFORM_EPOLL
#  include "linux/epoll_reactor.hpp"
#  include "posix/file_lock.hpp"
#  include "posix/process.hpp"
#  include "posix/pty.hpp"
#  include "posix/signals.hpp"
namespace jaal::platform {
using native_reactor   = epoll_reactor;
using native_signals   = posix_signals;
using native_file_lock = posix_file_lock;
using native_process   = posix_process;
using native_pty       = posix_pty;
}  // namespace jaal::platform
#elif JAAL_PLATFORM_KQUEUE
#  include "darwin/kqueue_reactor.hpp"
#  include "posix/file_lock.hpp"
#  include "posix/process.hpp"
#  include "posix/pty.hpp"
#  include "posix/signals.hpp"
namespace jaal::platform {
using native_reactor   = kqueue_reactor;
using native_signals   = posix_signals;
using native_file_lock = posix_file_lock;
using native_process   = posix_process;
using native_pty       = posix_pty;
}  // namespace jaal::platform
#elif JAAL_PLATFORM_POLL
#  include "posix/file_lock.hpp"
#  include "posix/poll_reactor.hpp"
#  include "posix/process.hpp"
#  include "posix/pty.hpp"
#  include "posix/signals.hpp"
namespace jaal::platform {
using native_reactor   = poll_reactor;
using native_signals   = posix_signals;
using native_file_lock = posix_file_lock;
using native_process   = posix_process;
using native_pty       = posix_pty;
}  // namespace jaal::platform
#else
#  error "jaal: no platform backend for this OS"
#endif

namespace jaal::platform {
static_assert(Reactor<native_reactor>);
static_assert(SignalSource<native_signals>);
static_assert(FileLock<native_file_lock>);
static_assert(Process<native_process>);
static_assert(Pty<native_pty>);
}  // namespace jaal::platform
