// windows_process — the Windows half of jaal/platform/process.hpp.
// The only file that sees <windows.h> for this backend.

#include <jaal/platform/windows/process.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cwchar>
#include <map>
#include <string_view>
#include <utility>
#include <vector>

namespace jaal::platform {

namespace {

error win_error(const char* what) {
    return error{std::errc::io_error, static_cast<std::int32_t>(::GetLastError()), what};
}

std::wstring widen(std::string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                        nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

char lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (lower(a[i]) != lower(b[i])) return false;
    return true;
}

// Windows sorts environment names case-insensitively; so does the block.
struct ci_less {
    bool operator()(const std::wstring& a, const std::wstring& b) const noexcept {
        return ::_wcsicmp(a.c_str(), b.c_str()) < 0;
    }
};

// The environment block for CreateProcessW, or empty to inherit unchanged.
std::vector<wchar_t> env_block(const process_spec& spec) {
    if (spec.env.empty() && !spec.env_is_complete) return {};
    std::map<std::wstring, std::wstring, ci_less> vars;
    if (!spec.env_is_complete) {
        if (wchar_t* base = ::GetEnvironmentStringsW()) {
            for (const wchar_t* p = base; *p; p += std::wcslen(p) + 1) {
                std::wstring_view kv{p};
                // Entries like "=C:=C:\" (per-drive cwd) start with '='.
                const auto eq = kv.find(L'=', 1);
                if (eq == std::wstring_view::npos) continue;
                vars[std::wstring{kv.substr(0, eq)}] = std::wstring{kv.substr(eq + 1)};
            }
            ::FreeEnvironmentStringsW(base);
        }
    }
    for (const auto& [k, v] : spec.env) vars[widen(k)] = widen(v);
    std::vector<wchar_t> out;
    for (const auto& [k, v] : vars) {
        out.insert(out.end(), k.begin(), k.end());
        out.push_back(L'=');
        out.insert(out.end(), v.begin(), v.end());
        out.push_back(L'\0');
    }
    out.push_back(L'\0');
    if (out.size() == 1) out.push_back(L'\0');   // an empty block is two NULs
    return out;
}

struct pipe_pair {
    owned_handle r, w;
};

// Neither end is inheritable. A handle is only ever made inheritable for the
// one CreateProcess that hands it over (see child_handles), so a spawn on
// another thread can't pick up this child's pipe and hold it open.
result<pipe_pair> make_pipe() {
    HANDLE r = nullptr, w = nullptr;
    // 64 KiB: a chatty child fills the 4 KiB default in one printf and then
    // stalls on our drain.
    if (!::CreatePipe(&r, &w, nullptr, 64 * 1024)) return std::unexpected(win_error("CreatePipe"));
    return pipe_pair{owned_handle{r}, owned_handle{w}};
}

result<owned_handle> open_nul(bool write) {
    HANDLE h = ::CreateFileW(L"NUL", write ? GENERIC_WRITE : GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::unexpected(win_error("CreateFile(NUL)"));
    return owned_handle{h};
}

// The child's three std handles as inheritable duplicates, and the attribute
// list that limits inheritance to exactly those. Without the list,
// CreateProcess(bInheritHandles=TRUE) hands the child EVERY inheritable
// handle in the process, including another spawn's pipe ends, and that
// child then holds the other one's pipe open: its reader sees no EOF until
// both are gone. Duplicating keeps our own handles (and the parent's std
// handles) non-inheritable the whole time.
class child_handles {
public:
    // A handle the child should get. `ours` is one this spawn made (a pipe
    // end, NUL): failing to pass it is an error. Otherwise it is this
    // process's own std handle, which may be missing (a GUI parent) or not
    // duplicable; then the child just gets none, as it would have before.
    struct source { HANDLE h; bool ours; };

    result<void> init(source in, source out, source err) {
        const source want[3] = {in, out, err};
        for (int i = 0; i < 3; ++i) {
            const HANDLE h = want[i].h;
            if (!h || h == INVALID_HANDLE_VALUE) continue;
            // stderr merged into stdout is one handle: share the duplicate.
            for (int j = 0; j < i; ++j)
                if (want[j].h == h) { std_[i] = std_[j]; break; }
            if (std_[i]) continue;
            HANDLE dup = nullptr;
            if (!::DuplicateHandle(::GetCurrentProcess(), h, ::GetCurrentProcess(), &dup,
                                   0, TRUE, DUPLICATE_SAME_ACCESS)) {
                if (want[i].ours) return std::unexpected(win_error("DuplicateHandle"));
                continue;
            }
            owned_[count_++] = owned_handle{dup};
            std_[i] = dup;
        }
        SIZE_T size = 0;
        ::InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        buf_.resize(size);
        list_ = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buf_.data());
        if (!::InitializeProcThreadAttributeList(list_, 1, 0, &size)) {
            list_ = nullptr;
            return std::unexpected(win_error("InitializeProcThreadAttributeList"));
        }
        // An empty HANDLE_LIST is invalid, so with no std handles to pass
        // there is no list and bInheritHandles is FALSE (inherit()).
        if (count_ != 0) {
            for (std::size_t i = 0; i < count_; ++i) inherit_[i] = static_cast<HANDLE>(owned_[i].get());
            if (!::UpdateProcThreadAttribute(list_, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                             inherit_, count_ * sizeof(HANDLE), nullptr, nullptr))
                return std::unexpected(win_error("UpdateProcThreadAttribute(HANDLE_LIST)"));
        }
        return {};
    }

    child_handles() = default;
    child_handles(const child_handles&) = delete;
    child_handles& operator=(const child_handles&) = delete;
    ~child_handles() { if (list_) ::DeleteProcThreadAttributeList(list_); }

    [[nodiscard]] HANDLE in()  const noexcept { return std_[0]; }
    [[nodiscard]] HANDLE out() const noexcept { return std_[1]; }
    [[nodiscard]] HANDLE err() const noexcept { return std_[2]; }
    [[nodiscard]] bool inherit() const noexcept { return count_ != 0; }
    [[nodiscard]] LPPROC_THREAD_ATTRIBUTE_LIST list() const noexcept { return count_ ? list_ : nullptr; }

    // The child has its copies once CreateProcess returns. Ours go now, so
    // our reader sees EOF when the child ends.
    void release() noexcept {
        for (auto& h : owned_) h.reset();
        count_ = 0;
    }

private:
    owned_handle                 owned_[3];
    HANDLE                       inherit_[3] = {};
    HANDLE                       std_[3]     = {};
    std::size_t                  count_      = 0;
    std::vector<BYTE>            buf_;
    LPPROC_THREAD_ATTRIBUTE_LIST list_ = nullptr;
};

}  // namespace

struct windows_process::impl {
    owned_handle  process;
    owned_handle  job;
    owned_handle  out_r, err_r, in_w;
    DWORD         pid    = 0;
    bool          reaped = false;
    bool          outlives = false;   // dropped, it goes on (process_spec::outlives)
};

windows_process::windows_process() : p_(std::make_unique<impl>()) {}
windows_process::windows_process(windows_process&&) noexcept            = default;
windows_process& windows_process::operator=(windows_process&&) noexcept = default;

windows_process::~windows_process() {
    if (!p_ || p_->reaped || !p_->process || p_->outlives) return;
    // Still running and nobody reaped it: take the tree down rather than
    // leak it. KILL_ON_JOB_CLOSE would do it when the job handle closes;
    // terminating first makes it happen before we return.
    if (p_->job) ::TerminateJobObject(static_cast<HANDLE>(p_->job.get()), 1);
}

result<windows_process> windows_process::adopt(adopted_child a) {
    if (!a.process || a.pid <= 0)
        return std::unexpected(error::make(std::errc::invalid_argument,
                                           "windows_process: adopt without process handle"));
    windows_process self;
    auto& s = *self.p_;
    // TAKEN, not duplicated: the spawner created these handles for us and
    // holds no copies (claybin's spawn returns ownership; the caller handed
    // the pipe's read end over after closing its own write end). Closing them
    // here on failure would double-close, so the move happens unconditionally
    // and errors are reported before the move.
    s.process = owned_handle{static_cast<HANDLE>(a.process)};
    s.pid     = static_cast<DWORD>(a.pid);
    if (a.stdout_pipe)
        s.out_r = owned_handle{static_cast<HANDLE>(a.stdout_pipe)};
    if (a.stderr_pipe)
        s.err_r = owned_handle{static_cast<HANDLE>(a.stderr_pipe)};
    if (a.stdin_pipe)
        s.in_w = owned_handle{static_cast<HANDLE>(a.stdin_pipe)};
    return self;
}

result<std::uint64_t> start_detached(const process_spec& spec) {
    if (spec.argv.empty() || spec.argv[0].empty())
        return std::unexpected(error::make(std::errc::invalid_argument, "start_detached: no program"));
    auto nul_in  = open_nul(false);
    auto nul_out = open_nul(true);
    if (!nul_in) return std::unexpected(nul_in.error());
    if (!nul_out) return std::unexpected(nul_out.error());
    using src = child_handles::source;
    const auto pick = [](stream_to to, const owned_handle& nul, DWORD ours) {
        return to == stream_to::inherit ? src{::GetStdHandle(ours), false}
                                        : src{static_cast<HANDLE>(nul.get()), true};
    };
    child_handles std_h;
    if (auto r = std_h.init(pick(spec.stdin_from, *nul_in, STD_INPUT_HANDLE),
                            pick(spec.stdout_to, *nul_out, STD_OUTPUT_HANDLE),
                            pick(spec.stderr_to, *nul_out, STD_ERROR_HANDLE)); !r)
        return std::unexpected(r.error());

    STARTUPINFOEXW si{};
    si.StartupInfo.cb         = sizeof(si);
    si.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput  = std_h.in();
    si.StartupInfo.hStdOutput = std_h.out();
    si.StartupInfo.hStdError  = std_h.err();
    si.lpAttributeList        = std_h.list();

    std::string line = spec.windows_command_line;
    if (line.empty()) line = cmd_form_command_line(spec.argv);
    if (line.empty()) line = join_command_line(spec.argv);
    const std::wstring   cmd = widen(line);
    std::vector<wchar_t> env = env_block(spec);
    const std::wstring   cwd = widen(spec.cwd);
    const DWORD flags = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT
                      | DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    PROCESS_INFORMATION pi{};
    const auto create = [&](DWORD more) {
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());   // CreateProcessW writes into it
        buf.push_back(L'\0');
        return ::CreateProcessW(nullptr, buf.data(), nullptr, nullptr, std_h.inherit() ? TRUE : FALSE,
                                flags | more, env.empty() ? nullptr : env.data(),
                                cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi) != FALSE;
    };
    // Out of our job, so it does not end with it; a job that forbids leaving
    // refuses the whole call, and then it starts inside.
    if (!create(CREATE_BREAKAWAY_FROM_JOB)
        && (::GetLastError() != ERROR_ACCESS_DENIED || !create(0)))
        return std::unexpected(win_error("CreateProcessW"));
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return static_cast<std::uint64_t>(pi.dwProcessId);
}

namespace {
std::unexpected<error> no_children() {
    return std::unexpected(error::make(std::errc::not_supported, "Windows has no child known by its id"));
}
}  // namespace
result<std::uint64_t> start_child(const process_spec&, const given_streams&) { return no_children(); }
result<std::uint64_t> start_copy(const std::function<int()>&) { return no_children(); }
result<exit_status>   reap_child(std::uint64_t) { return no_children(); }
result<exit_status>   wait_child(std::uint64_t) { return no_children(); }
result<exit_status>   end_child(std::uint64_t) { return no_children(); }
void                  signal_child(std::uint64_t, child_signal, stop_scope) noexcept {}

result<windows_process> windows_process::spawn(const process_spec& spec) {
    if (spec.argv.empty())
        return std::unexpected(error::make(std::errc::invalid_argument,
                                           "windows_process: empty argv"));
    windows_process self;
    auto& s = *self.p_;

    // ── standard streams ──────────────────────────────────────────────
    owned_handle child_in, child_out, child_err;

    switch (spec.stdin_from) {
        case stream_to::pipe: {
            auto p = make_pipe();
            if (!p) return std::unexpected(p.error());
            child_in = std::move(p->r);
            s.in_w   = std::move(p->w);
            break;
        }
        case stream_to::null: {
            auto n = open_nul(false);
            if (!n) return std::unexpected(n.error());
            child_in = std::move(*n);
            break;
        }
        case stream_to::inherit: break;
    }

    const bool merge = spec.merge_stderr && spec.stdout_to == stream_to::pipe
                    && spec.stderr_to == stream_to::pipe;

    auto setup_out = [&](stream_to to, owned_handle& child, owned_handle& parent)
        -> result<void> {
        switch (to) {
            case stream_to::pipe: {
                auto p = make_pipe();
                if (!p) return std::unexpected(p.error());
                child  = std::move(p->w);
                parent = std::move(p->r);
                return {};
            }
            case stream_to::null: {
                auto n = open_nul(true);
                if (!n) return std::unexpected(n.error());
                child = std::move(*n);
                return {};
            }
            case stream_to::inherit: return {};
        }
        return {};
    };
    if (auto r = setup_out(spec.stdout_to, child_out, s.out_r); !r)
        return std::unexpected(r.error());
    if (!merge) {
        if (auto r = setup_out(spec.stderr_to, child_err, s.err_r); !r)
            return std::unexpected(r.error());
    }

    child_handles std_h;
    {
        using src = child_handles::source;
        const src in  = child_in  ? src{static_cast<HANDLE>(child_in.get()), true}
                                  : src{::GetStdHandle(STD_INPUT_HANDLE), false};
        const src out = child_out ? src{static_cast<HANDLE>(child_out.get()), true}
                                  : src{::GetStdHandle(STD_OUTPUT_HANDLE), false};
        const src err = merge     ? out
                      : child_err ? src{static_cast<HANDLE>(child_err.get()), true}
                                  : src{::GetStdHandle(STD_ERROR_HANDLE), false};
        if (auto r = std_h.init(in, out, err); !r) return std::unexpected(r.error());
    }
    // The duplicates are what the child gets; the originals can go now.
    child_in.reset();
    child_out.reset();
    child_err.reset();

    STARTUPINFOEXW si{};
    si.StartupInfo.cb         = sizeof(si);
    si.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput  = std_h.in();
    si.StartupInfo.hStdOutput = std_h.out();
    si.StartupInfo.hStdError  = std_h.err();
    si.lpAttributeList        = std_h.list();

    // ── the tree: a job that dies with its last handle ────────────────
    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (!job) return std::unexpected(win_error("CreateJobObject"));
    s.job = owned_handle{job};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};
    s.outlives = spec.outlives;
    lim.BasicLimitInformation.LimitFlags = spec.outlives ? 0 : JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    ::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof(lim));

    // ── command line, environment, directory ──────────────────────────
    std::wstring cmd;
    if (!spec.windows_command_line.empty()) {
        cmd = widen(spec.windows_command_line);
    } else if (auto c = cmd_form_command_line(spec.argv); !c.empty()) {
        cmd = widen(c);
    } else {
        cmd = widen(join_command_line(spec.argv));
    }
    std::vector<wchar_t> cmdline(cmd.begin(), cmd.end());
    cmdline.push_back(L'\0');
    std::vector<wchar_t> env = env_block(spec);
    const std::wstring cwd = widen(spec.cwd);

    DWORD flags = CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT;
    // new_session: no console of ours to read or to receive our Ctrl-C.
    if (spec.new_session) flags |= CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP;

    PROCESS_INFORMATION pi{};
    const BOOL ok = ::CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr,
                                     std_h.inherit() ? TRUE : FALSE, flags,
                                     env.empty() ? nullptr : env.data(),
                                     cwd.empty() ? nullptr : cwd.c_str(),
                                     &si.StartupInfo, &pi);
    // The child holds its own copies now. Closing ours is what lets the
    // parent see EOF when the child ends.
    std_h.release();
    if (!ok) return std::unexpected(win_error("CreateProcessW"));

    s.process = owned_handle{pi.hProcess};
    s.pid     = pi.dwProcessId;
    // Into the job BEFORE it runs, so nothing it starts can be outside.
    if (!::AssignProcessToJobObject(job, pi.hProcess)) {
        const auto e = win_error("AssignProcessToJobObject");
        ::TerminateProcess(pi.hProcess, 1);
        ::CloseHandle(pi.hThread);
        s.reaped = true;
        return std::unexpected(e);
    }
    ::ResumeThread(pi.hThread);
    ::CloseHandle(pi.hThread);
    return self;
}

borrowed_handle windows_process::exit_handle() const noexcept {
    return borrowed_handle{p_->process.get()};
}

std::optional<borrowed_handle> windows_process::stdout_handle() const {
    if (!p_->out_r) return std::nullopt;
    return borrowed_handle{p_->out_r.get()};
}

std::optional<borrowed_handle> windows_process::stderr_handle() const {
    if (!p_->err_r) return std::nullopt;
    return borrowed_handle{p_->err_r.get()};
}

std::optional<borrowed_handle> windows_process::stdin_handle() const {
    if (!p_->in_w) return std::nullopt;
    return borrowed_handle{p_->in_w.get()};
}

void windows_process::close_stdin() noexcept { p_->in_w.reset(); }

result<void> windows_process::stop(stop_mode, stop_scope scope) {
    if (!p_->process || p_->reaped) return {};
    const HANDLE proc = static_cast<HANDLE>(p_->process.get());
    if (::WaitForSingleObject(proc, 0) == WAIT_OBJECT_0 && scope == stop_scope::leader)
        return {};   // already ended
    // Exit code 1 for a killed child; reap() reports it as signalled.
    constexpr UINT kKilled = 0x4B494C4C;   // "KILL"
    if (scope == stop_scope::tree && p_->job) {
        if (!::TerminateJobObject(static_cast<HANDLE>(p_->job.get()), kKilled))
            return std::unexpected(win_error("TerminateJobObject"));
        return {};
    }
    if (!::TerminateProcess(proc, kKilled)) {
        // Lost the race with the exit: not an error.
        if (::WaitForSingleObject(proc, 0) == WAIT_OBJECT_0) return {};
        return std::unexpected(win_error("TerminateProcess"));
    }
    return {};
}

result<exit_status> windows_process::reap() {
    if (p_->reaped)
        return std::unexpected(error::make(std::errc::no_child_process,
                                           "windows_process: already reaped"));
    const HANDLE proc = static_cast<HANDLE>(p_->process.get());
    if (::WaitForSingleObject(proc, 0) != WAIT_OBJECT_0)
        return std::unexpected(error::make(std::errc::operation_would_block,
                                           "windows_process: still running"));
    DWORD code = 0;
    if (!::GetExitCodeProcess(proc, &code)) return std::unexpected(win_error("GetExitCodeProcess"));
    p_->reaped = true;
    exit_status st;
    if (code == 0x4B494C4C) {
        st.how  = exit_status::kind::signalled;
        st.code = 9;   // what a POSIX caller would see for SIGKILL
    } else {
        st.how  = exit_status::kind::exited;
        st.code = static_cast<std::int32_t>(code);
    }
    return st;
}

std::uint64_t windows_process::id() const noexcept { return p_->pid; }

std::size_t read_some(borrowed_handle h, char* buf, std::size_t cap, bool& eof) noexcept {
    eof = false;
    if (!h || cap == 0) return 0;
    const HANDLE ph = static_cast<HANDLE>(h.get());
    DWORD avail = 0;
    if (!::PeekNamedPipe(ph, nullptr, 0, nullptr, &avail, nullptr)) {
        eof = true;   // the writer closed: EOF
        return 0;
    }
    if (avail == 0) return 0;
    DWORD got = 0;
    const DWORD want = static_cast<DWORD>(std::min<std::size_t>(cap, avail));
    if (!::ReadFile(ph, buf, want, &got, nullptr)) {
        eof = true;
        return 0;
    }
    return got;
}

std::size_t write_some(borrowed_handle h, const char* buf, std::size_t len,
                       bool& closed) noexcept {
    closed = false;
    if (!h || len == 0) return 0;
    // Anonymous pipes have no non-blocking write; cap a write to what the
    // 64 KiB buffer takes so a full pipe stalls us one chunk at most.
    DWORD put = 0;
    const DWORD want = static_cast<DWORD>(std::min<std::size_t>(len, 4096));
    if (!::WriteFile(static_cast<HANDLE>(h.get()), buf, want, &put, nullptr)) {
        closed = true;
        return 0;
    }
    return put;
}

std::string quote_arg(std::string_view arg) {
    // A run of backslashes doubles before a quote, a quote is escaped, and
    // the argument is wrapped only when it needs it.
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string_view::npos)
        return std::string{arg};
    std::string out = "\"";
    std::size_t backslashes = 0;
    for (char c : arg) {
        if (c == '\\') { ++backslashes; continue; }
        if (c == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
        } else {
            out.append(backslashes, '\\');
            out.push_back(c);
        }
        backslashes = 0;
    }
    out.append(backslashes * 2, '\\');
    out.push_back('"');
    return out;
}

std::string join_command_line(const std::vector<std::string>& argv) {
    std::string out;
    for (std::size_t i = 0; i < argv.size(); ++i) {
        if (i) out.push_back(' ');
        out += quote_arg(argv[i]);
    }
    return out;
}

std::string cmd_command_line(std::string_view payload) {
    std::string out = "cmd.exe /S /C \"";
    out += payload;
    out.push_back('"');
    return out;
}

std::string cmd_form_command_line(const std::vector<std::string>& argv) {
    if (argv.size() < 3) return {};
    std::string_view exe = argv[0];
    if (const auto slash = exe.find_last_of("\\/"); slash != std::string_view::npos)
        exe.remove_prefix(slash + 1);
    if (!iequals(exe, "cmd") && !iequals(exe, "cmd.exe")) return {};
    const std::string& sw = argv[argv.size() - 2];
    if (sw.size() != 2 || (sw[0] != '/' && sw[0] != '-')
        || (lower(sw[1]) != 'c' && lower(sw[1]) != 'k'))
        return {};
    std::string out = quote_arg(argv[0]);
    for (std::size_t i = 1; i + 1 < argv.size(); ++i) {
        out.push_back(' ');
        out += quote_arg(argv[i]);
    }
    out += " \"" + argv.back() + "\"";
    return out;
}

bool resolves_to_batch(std::string_view exe) {
    const std::wstring we = widen(exe);
    wchar_t out[MAX_PATH * 2]{};
    constexpr DWORD cap = static_cast<DWORD>(sizeof(out) / sizeof(out[0]));
    // .exe first, then the PATHEXT order, where batch files come later.
    DWORD n = ::SearchPathW(nullptr, we.c_str(), L".exe", cap, out, nullptr);
    if (n == 0 || n >= cap) {
        n = ::SearchPathW(nullptr, we.c_str(), nullptr, cap, out, nullptr);
        if (n == 0 || n >= cap) return false;
    }
    const std::wstring_view resolved{out, n};
    const auto dot = resolved.find_last_of(L'.');
    if (dot == std::wstring_view::npos) return false;
    std::string ext;
    for (wchar_t c : resolved.substr(dot)) ext.push_back(c < 128 ? static_cast<char>(c) : '?');
    return iequals(ext, ".cmd") || iequals(ext, ".bat");
}

}  // namespace jaal::platform
