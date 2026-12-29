#pragma once
// jaal::platform — the pseudo-terminal capability.
//
// A pty is a child process whose standard streams are a TERMINAL the host
// emulates: a shell in a multiplexer, an editor in a terminal widget. It is
// the process capability (process.hpp) with the stdio swapped for a terminal
// and two things added -- writing keys to it, and telling it its size.
//
//   POSIX     forkpty(3): the child leads a new session on the slave side;
//             the host keeps the master, non-blocking and close-on-exec.
//   Windows   ConPTY: CreatePseudoConsole over two pipes, the child created
//             with PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE in a kill-on-close job.
//
// THE RULES A HOST CAN RELY ON, on every backend
//
//   * output() is watched for READ. Readable means read_some() has bytes;
//     hangup means the terminal is gone. The END OF A PTY IS THE END OF ITS
//     OUTPUT, never the child's exit: the last bytes a program printed are
//     read before the end is seen, and a background job still holding the
//     terminal keeps it open, as it would in any terminal.
//     (Windows before 11 24H2 kept the pseudoconsole alive after its last
//     client left; the backend closes it when the child exits, so the rule
//     holds there too.)
//   * input() is watched for WRITE while a write came back would-block.
//     write_some() never blocks: a full input queue is would_block.
//   * read_some() never blocks: nothing there is would_block, the end is 0.
//   * resize() is cheap and may be called at any time, before the first
//     output included.
//   * hangup() is the terminal going away (SIGHUP to the session /
//     ClosePseudoConsole): programs are told, as they would be by closing a
//     terminal window. The destructor hangs up and does not wait.
//   * the child is not this process's to reap, unless asked (keeps_exit).
//     POSIX starts it detached (a double fork: init adopts it), Windows holds
//     only its handle. So no SIGCHLD, no zombie, and no exit status: a
//     terminal has none either -- what it has is an end, and the end is the
//     output's.
//
// WHAT IS DELIBERATELY NOT HERE
//
// No terminal emulation (that's a host's: toe, maya), no TERM policy (the
// caller's env), no output buffering, no "which program is in front" beyond
// an id and best-effort name/cwd lookups: a multiplexer's title is policy.

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../core/error.hpp"
#include "handle.hpp"

namespace jaal::platform {

struct pty_spec {
    /// argv[0] is the program. Empty: the user's shell (default_shell()),
    /// started as a login shell where that means something (POSIX: argv[0]
    /// with a leading '-').
    std::vector<std::string> argv;
    /// Layered over the parent's environment (KEY, VALUE) -- or, with
    /// `env_is_complete`, all of it: a server's shells belong to the terminal
    /// that asked for them, not to whatever started the server (its display,
    /// its ssh session). Where a process can't start without a variable
    /// (Windows: SystemRoot), complete still means layered.
    std::vector<std::pair<std::string, std::string>> env;
    bool env_is_complete = false;
    /// Names the child does not get though the parent has them (COLUMNS and
    /// LINES: the size of some other terminal). `env` wins over it. POSIX.
    std::vector<std::string> env_without;
    /// What the program finds as its argv[0]; empty: argv[0] itself. POSIX.
    std::string arg0;
    /// The child stays this process's own, for a host that shows how a program
    /// ended: reap_child(id()) says it, and the host must ask, or a zombie
    /// stays. It is still a child after an exec. POSIX.
    bool keeps_exit = false;
    /// Empty inherits the parent's; a directory that doesn't exist falls back
    /// to the home directory rather than failing the spawn.
    std::string cwd;
    int cols = 80, rows = 24;
};

/// The program a pty runs when the spec names none: $SHELL or the passwd
/// entry on POSIX; pwsh, then Windows PowerShell, then %COMSPEC% on Windows.
[[nodiscard]] std::string default_shell();

/// The executable name of a process ("vim", "cargo": no directory, no
/// ".exe"), or "" when it can't be asked (gone, another user's).
[[nodiscard]] std::string process_name(std::uint64_t id);

/// A process's working directory, or "" when it can't be asked. Best effort
/// by nature: a program may change it at any moment.
[[nodiscard]] std::string process_cwd(std::uint64_t id);

// The concept every pty backend satisfies (posix_pty, windows_pty).
template <class P>
concept Pty =
    std::movable<P> && !std::copyable<P>
    && requires(P& p, const P& cp, char* buf, const char* cbuf, std::size_t n, int c, int r) {
        { P::spawn(std::declval<const pty_spec&>()) } -> std::same_as<result<P>>;
        { cp.output() } noexcept -> std::same_as<borrowed_handle>;
        { cp.input() } noexcept -> std::same_as<borrowed_handle>;
        { p.read_some(buf, n) } -> std::same_as<result<std::size_t>>;
        { p.write_some(cbuf, n) } -> std::same_as<result<std::size_t>>;
        { p.resize(c, r) } -> std::same_as<result<void>>;
        { p.hangup() } noexcept;
        { cp.id() } noexcept -> std::same_as<std::uint64_t>;
        // The process in front: the terminal's foreground process group on
        // POSIX, the newest process under the shell on Windows (ConPTY has
        // no job control). 0 when there is none to name.
        { cp.foreground() } -> std::same_as<std::uint64_t>;
    };

}  // namespace jaal::platform
