#pragma once
// jaal::platform::windows_pty — ConPTY, with the output pipe on the reactor.
//
// Two named pipes, crossed: the pseudoconsole reads `input` and writes
// `output`; the host keeps the far ends.
//
//   output   a synchronous byte pipe. wait_reactor::watch() sees a pipe and
//            parks a reader thread in a zero-byte ReadFile on it, so output
//            wakes the loop the moment conhost writes -- no polling, no
//            overlapped reads to babysit. read_some() reads what
//            PeekNamedPipe says is there and never blocks.
//   input    PIPE_NOWAIT on our end: WriteFile takes what fits and returns,
//            so write_some() never blocks either. A full queue is
//            would_block; watch input() for write until it drains.
//
// The end of a pty is the end of its output (pty.hpp). Windows 11 24H2 and
// later have ReleasePseudoConsole: the pseudoconsole then exits by itself
// once its last client has gone, and the output pipe breaks -- exactly a
// POSIX master's EOF, background jobs included. Before 24H2 the
// pseudoconsole outlives its clients, so the shell's exit is watched (a
// thread-pool wait on the process handle) and closes it; on those versions
// ClosePseudoConsole also waits for its output to be read, so it is never
// called on the loop's thread.
//
// hangup() is ClosePseudoConsole: every console client gets CTRL_CLOSE_EVENT,
// as when a terminal window closes. GUI programs started from the shell are
// not console clients and keep running -- no job object, on purpose: closing
// a tab must not kill the editor you opened from it.
//
// A host drops its registrations on output()/input() BEFORE the pty: the
// reactor's reader thread is parked in a read on the output pipe.
//
// The pseudoconsole host. By default kernel32's (CreatePseudoConsole: the
// inbox conhost). That host keeps much of what a program says to its
// terminal for itself: colour queries (OSC 10/11/4) are swallowed, DA1 is
// answered by conhost, and a resize repaints the viewport reflowed by its
// own rules. Windows Terminal and WezTerm ship Microsoft's current host
// instead (OpenConsole.exe from Microsoft.Windows.Console.ConPTY, MIT),
// which passes them through. An app that carries one names it here, once,
// before its first spawn; jaal then launches it itself (winconpty's ABI:
// the HPCON is {signal, reference, process}), so no conpty.dll is needed.
// Empty, missing, or JAAL_CONPTY=inbox in the environment: the inbox host.

#include <cstdint>
#include <memory>
#include <string>

#include "../../core/error.hpp"
#include "../../core/sendable.hpp"
#include "../handle.hpp"
#include "../pty.hpp"

namespace jaal::platform {

/// OpenConsole.exe to host every pseudoconsole spawned after this (UTF-8
/// path; empty: the inbox host). Call before the first spawn.
void set_pseudoconsole_host(std::string open_console_exe);
/// Which host the next spawn uses: "bundled" (the one named above) or "inbox".
[[nodiscard]] const char* pseudoconsole_host_kind() noexcept;

class windows_pty {
  public:
    windows_pty(windows_pty&&) noexcept;
    windows_pty& operator=(windows_pty&&) noexcept;
    windows_pty(const windows_pty&)            = delete;
    windows_pty& operator=(const windows_pty&) = delete;
    ~windows_pty();

    [[nodiscard]] static result<windows_pty> spawn(const pty_spec& spec);

    [[nodiscard]] borrowed_handle output() const noexcept;
    [[nodiscard]] borrowed_handle input() const noexcept;
    [[nodiscard]] result<std::size_t> read_some(char* buf, std::size_t cap);
    [[nodiscard]] result<std::size_t> write_some(const char* buf, std::size_t len);
    [[nodiscard]] result<void> resize(int cols, int rows);
    void hangup() noexcept;
    [[nodiscard]] std::uint64_t id() const noexcept;
    [[nodiscard]] std::uint64_t foreground() const;

  private:
    windows_pty();
    struct impl;
    std::unique_ptr<impl> p_;
};

static_assert(Pty<windows_pty>);

}  // namespace jaal::platform

template <> inline constexpr bool jaal::sendable_opt_in<jaal::platform::windows_pty> = true;
