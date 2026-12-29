#pragma once
// jaal::platform — the facts about the user's session every daemon-and-
// client program asks the OS: where per-user files go, which binary this is,
// how to start a copy of it that outlives the terminal it came from, and
// whether stdin/stdout are a terminal and how big it is.
//
// None of it is policy. The directories are the OS's own conventions:
//
//                  POSIX                                    Windows
//   runtime_dir    $XDG_RUNTIME_DIR, else /tmp/<app>-<uid>  %LOCALAPPDATA%\Temp\<app>
//   state_dir      $XDG_STATE_HOME, else ~/.local/state     %LOCALAPPDATA%
//   config_dir     $XDG_CONFIG_HOME, else ~/.config         %APPDATA%
//   home_dir       $HOME                                    %USERPROFILE%
//
// runtime_dir is for sockets: ensure_private_dir() makes it and refuses one
// someone else can enter (0700 owned by us; on Windows the user profile is
// already private to its owner).

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <jaal/meta/target.hpp>
#include "../core/error.hpp"
#include "handle.hpp"

namespace jaal::platform {

[[nodiscard]] std::string home_dir();
[[nodiscard]] std::string state_dir();
[[nodiscard]] std::string config_dir();
/// Where `app`'s sockets go (not created; see ensure_private_dir).
[[nodiscard]] std::string runtime_dir(const std::string& app);

/// Make `dir` (and its parents) if missing; refuse one that is not private
/// to the current user.
[[nodiscard]] result<void> ensure_private_dir(const std::string& dir);
/// Make every directory above `path` (permission 0700 where that exists).
void make_parent_dirs(const std::string& path) noexcept;
/// Replace `path` with `bytes` atomically (a temp file, renamed over it),
/// readable by the owner alone.
[[nodiscard]] result<void> write_file_atomic(const std::string& path, const std::string& bytes);

/// The path separator ('/' or '\\'), and the path joined.
inline constexpr char path_sep =
#if JAAL_OS_WINDOWS
    '\\';
#else
    '/';
#endif
[[nodiscard]] inline std::string join_path(std::string a, const std::string& b) {
    if (!a.empty() && a.back() != '/' && a.back() != '\\') a.push_back(path_sep);
    return a + b;
}

/// The running binary's full path ("" when the OS won't say).
[[nodiscard]] std::string current_exe();
[[nodiscard]] std::uint64_t current_pid() noexcept;
/// The current directory ("" when it's gone).
[[nodiscard]] std::string current_dir();

/// Start `argv` detached from this terminal and this process: its own
/// session (POSIX: setsid after a double fork, so init reaps it; Windows: no
/// console, not in our job, a process group of its own), stdin from the null
/// device, stdout and stderr appended to `log` (or the null device when
/// empty). `env` is layered over ours. Returns once it has started; its pid.
[[nodiscard]] result<std::uint64_t> spawn_detached(const std::vector<std::string>& argv, const std::string& log,
                                                   const std::vector<std::pair<std::string, std::string>>& env = {});

/// Is this standard stream (0, 1, 2) a terminal?
[[nodiscard]] bool std_is_terminal(int which) noexcept;
/// The terminal's size on this standard stream, or {0, 0}.
struct cells { int cols = 0, rows = 0; };
[[nodiscard]] cells std_terminal_size(int which) noexcept;
/// Write all of `bytes` to a standard stream (1 or 2), unbuffered.
void std_write(int which, std::string_view bytes) noexcept;

// ── a daemon replacing itself (an upgrade that keeps its children) ─────
//
// POSIX only: exec() keeps the process -- its children stay its children,
// and every descriptor not close-on-exec stays open. Windows has no exec;
// these say not_supported there, and a daemon brings its state back from a
// file instead.

/// A file with `bytes` in it and no name (memfd, or a temp file removed at
/// once), positioned at its start and NOT close-on-exec: for the program
/// this one is about to become.
[[nodiscard]] result<owned_handle> anonymous_file(std::string_view bytes);
/// Everything left in `h` (a file or pipe), and close it.
[[nodiscard]] result<std::string> read_all(owned_handle h);
/// Become `argv` (argv[0] a path), keeping `keep` open across the exec.
/// Returns only when the exec failed (with everything as it was).
[[nodiscard]] result<void> exec_keeping(const std::vector<std::string>& argv,
                                        const std::vector<native_handle>& keep);
/// Make a handle close-on-exec (one taken over across an exec).
void set_close_on_exec(native_handle h) noexcept;

/// A daemon's stderr is its log, and nobody watches it die: a fatal fault
/// leaves a line there (and a backtrace where the OS can give one), then
/// the process ends as it would have. Also: a write to a closed pipe is an
/// error, never a signal that kills the process.
void log_crashes(const char* who) noexcept;

// ── plain I/O on a handle the reactor watches ───────────────────────────────

/// Write what fits without waiting (a pipe, a tty, a pty's input). Bytes
/// written; would_block when full; broken_pipe when the reader is gone
/// (never a SIGPIPE, whatever the program does with that signal).
/// (Puts the handle in non-blocking mode on POSIX.)
[[nodiscard]] result<std::size_t> write_some_to(borrowed_handle h, const char* buf, std::size_t len);
/// Read what's there without waiting: would_block when nothing is, 0 at EOF.
[[nodiscard]] result<std::size_t> read_some_from(borrowed_handle h, char* buf, std::size_t cap);

/// Does `path` exist (a file or a directory)?
[[nodiscard]] bool path_exists(const std::string& path) noexcept;

/// What opens a URL or a file with the desktop's choice: xdg-open, open,
/// or the shell's (Windows: rundll32 url.dll,FileProtocolHandler).
[[nodiscard]] std::vector<std::string> opener_argv(const std::string& what);

/// Run `argv` in THIS terminal and become it: exec on POSIX (never returns
/// on success); on Windows, start it with our console and standard
/// handles, wait, and exit with its code. Returns only on failure.
[[nodiscard]] result<void> exec_replace(const std::vector<std::string>& argv);
/// Resolve a program name on PATH ("" when not found). An absolute or
/// relative path is returned as it is when it exists.
[[nodiscard]] std::string find_program(const std::string& name);

/// Set (or, with an empty value, remove) a variable in this process's
/// environment, for what it starts next.
void set_env(const std::string& name, const std::string& value) noexcept;

/// The user's editor on `file`, as a command: $VISUAL, $EDITOR, else vi on
/// POSIX and notepad on Windows. ($VISUAL may carry arguments: a shell
/// splits it on POSIX, cmd on Windows.)
[[nodiscard]] std::vector<std::string> editor_argv(const std::string& file);

/// The program's arguments in UTF-8: as given on POSIX; on Windows from
/// the wide command line (argv is in the ANSI code page there, which can't
/// hold most names).
[[nodiscard]] std::vector<std::string> utf8_args(int argc, char** argv);

/// What this program prints to its console is UTF-8 (a no-op on POSIX). On
/// Windows the console's output code page is set to UTF-8 for as long as the
/// process lives and put back as it was at exit, so a message printed after
/// a full-screen session ("·", "⌃B") never reaches the shell as mojibake --
/// and the shell after it keeps the code page it had.
void utf8_console() noexcept;

}  // namespace jaal::platform
