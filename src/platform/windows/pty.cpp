// windows_pty — the Windows half of jaal/platform/pty.hpp: ConPTY.
// The only file that sees <windows.h> for this capability.

#include <jaal/platform/windows/pty.hpp>
#include <jaal/platform/windows/process.hpp>   // join_command_line, resolves_to_batch

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>
#include <winternl.h>   // NtOpenFile's types: ConDrv, for our own pseudoconsole host
#include <tlhelp32.h>   // the process tree: who is in front

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jaal::platform {

namespace {

error win_error(const char* what, DWORD e = ::GetLastError()) {
    return error{std::errc::io_error, static_cast<std::int32_t>(e), what};
}

std::wstring widen(std::string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string narrow(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string env_var(const wchar_t* name) {
    wchar_t buf[32768];
    const DWORD n = ::GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    return n > 0 && n < std::size(buf) ? narrow({buf, n}) : std::string{};
}

bool is_dir(const std::wstring& p) {
    const DWORD a = ::GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// Windows sorts environment names case-insensitively; so does the block.
struct ci_less {
    bool operator()(const std::wstring& a, const std::wstring& b) const noexcept {
        return ::_wcsicmp(a.c_str(), b.c_str()) < 0;
    }
};

/// The parent's environment with `extra` layered on, as a CreateProcessW
/// block: NUL-separated, double-NUL-ended. (Built entry by entry: the block
/// as one string would stop at the first NUL in any conversion.)
std::vector<wchar_t> env_block(const std::vector<std::pair<std::string, std::string>>& extra) {
    std::map<std::wstring, std::wstring, ci_less> vars;
    std::vector<std::wstring> drive_cwds;   // "=C:=C:\..." entries, kept first and as they are
    if (wchar_t* base = ::GetEnvironmentStringsW()) {
        for (const wchar_t* p = base; *p; p += std::wcslen(p) + 1) {
            const std::wstring_view kv{p};
            if (kv.starts_with(L'=')) { drive_cwds.emplace_back(kv); continue; }
            const auto eq = kv.find(L'=');
            if (eq == std::wstring_view::npos) continue;
            vars[std::wstring(kv.substr(0, eq))] = std::wstring(kv.substr(eq + 1));
        }
        ::FreeEnvironmentStringsW(base);
    }
    for (const auto& [k, v] : extra) vars[widen(k)] = widen(v);
    std::vector<wchar_t> block;
    for (const auto& d : drive_cwds) {
        block.insert(block.end(), d.begin(), d.end());
        block.push_back(L'\0');
    }
    for (const auto& [k, v] : vars) {
        block.insert(block.end(), k.begin(), k.end());
        block.push_back(L'=');
        block.insert(block.end(), v.begin(), v.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

// ReleasePseudoConsole (Windows 11 24H2+): the pseudoconsole exits by itself
// once its last client has gone. Looked up, not linked: older kernel32s lack it.
using release_fn = HRESULT(WINAPI*)(HPCON);
release_fn release_pseudoconsole() noexcept {
    static const release_fn fn = [] {
        const HMODULE k = ::GetModuleHandleW(L"kernel32.dll");
        return k ? reinterpret_cast<release_fn>(reinterpret_cast<void (*)()>(::GetProcAddress(k, "ReleasePseudoConsole")))
                 : nullptr;
    }();
    return fn;
}

/// Close a pseudoconsole. Before 24H2 ClosePseudoConsole waits until the
/// output has been drained -- by the loop that is calling us -- so there it
/// runs on the thread pool, never on the caller's thread.
void close_pc(HPCON pc) noexcept {
    if (!pc) return;
    if (release_pseudoconsole()) {
        ::ClosePseudoConsole(pc);   // returns at once on these versions
        return;
    }
    if (!::QueueUserWorkItem([](void* p) -> DWORD {
            ::ClosePseudoConsole(static_cast<HPCON>(p));
            return 0;
        }, pc, WT_EXECUTEDEFAULT))
        ::ClosePseudoConsole(pc);
}

std::uint64_t created_at(DWORD pid) {
    const HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return 0;
    FILETIME c{}, x{}, k{}, u{};
    std::uint64_t t = 0;
    if (::GetProcessTimes(h, &c, &x, &k, &u)) t = (static_cast<std::uint64_t>(c.dwHighDateTime) << 32) | c.dwLowDateTime;
    ::CloseHandle(h);
    return t;
}

// ── our own pseudoconsole host (winconpty, upstream src/winconpty) ──────────
// kernel32's CreatePseudoConsole always starts the inbox conhost. To use a
// newer OpenConsole.exe we do what conpty.dll does: open a ConDrv server, a
// \Reference on it, a signal pipe, and start the host headless on them. The
// HPCON is this struct; kernelbase reads it when a child is attached with
// PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, so its layout is fixed.
struct own_pc {
    HANDLE signal;      // our end of the signal pipe (resize packets; closing it ends the host)
    HANDLE reference;   // \Reference on the ConDrv server: keeps the host alive
    HANDLE host;        // the host process
};

#ifndef OBJ_INHERIT
#  define OBJ_INHERIT 0x00000002L
#endif
#ifndef OBJ_CASE_INSENSITIVE
#  define OBJ_CASE_INSENSITIVE 0x00000040L
#endif
constexpr ULONG kSyncIoNonAlert = 0x00000020;   // FILE_SYNCHRONOUS_IO_NONALERT

FARPROC ntdll(const char* fn) { return ::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), fn); }

/// NtOpenFile on a ConDrv object (server/DeviceHandle.cpp upstream).
HANDLE condrv(const wchar_t* name, ACCESS_MASK access, HANDLE parent, bool inherit, ULONG options) {
    using open_fn = LONG(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, ULONG, ULONG);
    static const auto open = reinterpret_cast<open_fn>(reinterpret_cast<void (*)()>(ntdll("NtOpenFile")));
    if (!open) return nullptr;
    std::wstring buf{name};   // UNICODE_STRING wants a mutable buffer
    UNICODE_STRING n{};
    n.Buffer = buf.data();
    n.Length = static_cast<USHORT>(buf.size() * sizeof(wchar_t));
    n.MaximumLength = static_cast<USHORT>(n.Length + sizeof(wchar_t));
    OBJECT_ATTRIBUTES oa{};
    oa.Length = sizeof oa;
    oa.RootDirectory = parent;
    oa.ObjectName = &n;
    oa.Attributes = OBJ_CASE_INSENSITIVE | (inherit ? OBJ_INHERIT : 0);
    IO_STATUS_BLOCK io{};
    HANDLE h = nullptr;
    const LONG st = open(&h, access, &oa, &io, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, options);
    return st >= 0 ? h : nullptr;
}

/// ConDrv may not be loaded yet on a machine that never opened a console.
void load_condrv() {
    using set_fn = LONG(NTAPI*)(ULONG, PVOID, ULONG);
    if (const auto set = reinterpret_cast<set_fn>(reinterpret_cast<void (*)()>(ntdll("NtSetSystemInformation")))) {
        ULONG loaded = 1;   // SYSTEM_CONSOLE_INFORMATION{ .DriverLoaded = 1 }
        (void)set(132 /* SystemConsoleInformation */, &loaded, sizeof loaded);
    }
}

std::mutex g_host_mu;
std::wstring g_host;   // OpenConsole.exe; empty: the inbox host

/// The host for the next spawn: OpenConsole's path, or empty for the inbox.
std::wstring chosen_host() {
    if (env_var(L"JAAL_CONPTY") == "inbox") return {};
    std::lock_guard lk{g_host_mu};
    if (g_host.empty() || ::GetFileAttributesW(g_host.c_str()) == INVALID_FILE_ATTRIBUTES) return {};
    return g_host;
}

HRESULT own_create(const std::wstring& exe, COORD size, HANDLE in, HANDLE out, HPCON* pc) {
    *pc = nullptr;
    if (size.X <= 0 || size.Y <= 0) return E_INVALIDARG;
    HANDLE server = condrv(L"\\Device\\ConDrv\\Server", GENERIC_ALL, nullptr, true, 0);
    if (!server) {
        load_condrv();
        server = condrv(L"\\Device\\ConDrv\\Server", GENERIC_ALL, nullptr, true, 0);
    }
    if (!server) return E_FAIL;
    HANDLE ref = condrv(L"\\Reference", GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, server, false, kSyncIoNonAlert);
    HANDLE sig_host = nullptr, sig_ours = nullptr, hin = nullptr, hout = nullptr;
    const HANDLE self = ::GetCurrentProcess();
    PROCESS_INFORMATION pi{};
    bool ok = ref && ::CreatePipe(&sig_host, &sig_ours, nullptr, 0)
              && ::SetHandleInformation(sig_host, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)
              && ::DuplicateHandle(self, in, self, &hin, 0, TRUE, DUPLICATE_SAME_ACCESS)
              && ::DuplicateHandle(self, out, self, &hout, 0, TRUE, DUPLICATE_SAME_ACCESS);
    DWORD err = ok ? 0 : ::GetLastError();
    if (ok) {
        // Widths measured per codepoint (wcswidth), as terminal emulators
        // do, so both sides wrap a line at the same column.
        std::wstring cmd(exe.size() + 200, L'\0');
        const int n = std::swprintf(cmd.data(), cmd.size(),
                                    L"\"%ls\" --headless --textMeasurement wcswidth --width %d --height %d --signal 0x%llx --server 0x%llx",
                                    exe.c_str(), size.X, size.Y,
                                    static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(sig_host)),
                                    static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(server)));
        cmd.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
        cmd.push_back(L'\0');
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof si;
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = hin;
        si.StartupInfo.hStdOutput = hout;
        si.StartupInfo.hStdError = hout;
        // Only these four reach the host -- not whatever another spawn has
        // made inheritable at this very moment.
        HANDLE inherit[4] = {server, hin, hout, sig_host};
        SIZE_T attr_size = 0;
        ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
        std::vector<char> attrs(attr_size);
        si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
        ok = ::InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr_size) != FALSE;
        if (ok) {
            ok = ::UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                             sizeof inherit, nullptr, nullptr)
                 && ::CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT,
                                     nullptr, nullptr, &si.StartupInfo, &pi);
            if (!ok) err = ::GetLastError();
            ::DeleteProcThreadAttributeList(si.lpAttributeList);
        } else {
            err = ::GetLastError();
        }
    }
    for (HANDLE h : {server, sig_host, hin, hout, pi.hThread})
        if (h) ::CloseHandle(h);
    if (!ok) {
        for (HANDLE h : {ref, sig_ours})
            if (h) ::CloseHandle(h);
        return HRESULT_FROM_WIN32(err ? err : ERROR_GEN_FAILURE);
    }
    *pc = reinterpret_cast<HPCON>(new own_pc{sig_ours, ref, pi.hProcess});
    return S_OK;
}

/// ConptyReleasePseudoConsole: drop the reference, so the host exits by
/// itself once its last client has gone (and the output pipe breaks).
void own_release(HPCON pc) noexcept {
    auto* p = reinterpret_cast<own_pc*>(pc);
    if (p && p->reference) {
        ::CloseHandle(p->reference);
        p->reference = nullptr;
    }
}

/// Closing the signal pipe and the reference is the host's cue to exit
/// (its clients get CTRL_CLOSE_EVENT). Never blocks.
void own_close(HPCON pc) noexcept {
    auto* p = reinterpret_cast<own_pc*>(pc);
    if (!p) return;
    for (HANDLE h : {p->signal, p->reference, p->host})
        if (h && h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
    delete p;
}

}  // namespace

void set_pseudoconsole_host(std::string open_console_exe) {
    std::lock_guard lk{g_host_mu};
    g_host = widen(open_console_exe);
}

const char* pseudoconsole_host_kind() noexcept {
    try {
        return chosen_host().empty() ? "inbox" : "bundled";
    } catch (...) {
        return "inbox";
    }
}

// ── the shell, and what a process is called ─────────────────────────────

std::string default_shell() {
    if (std::string s = env_var(L"SHELL"); !s.empty() && ::GetFileAttributesW(widen(s).c_str()) != INVALID_FILE_ATTRIBUTES)
        return s;   // a Windows path someone set on purpose (not MSYS's /usr/bin/bash)
    for (const wchar_t* cand : {L"pwsh.exe", L"powershell.exe"}) {
        wchar_t found[MAX_PATH];
        const DWORD n = ::SearchPathW(nullptr, cand, nullptr, MAX_PATH, found, nullptr);
        if (n > 0 && n < MAX_PATH) return narrow({found, n});
    }
    if (std::string c = env_var(L"COMSPEC"); !c.empty()) return c;
    wchar_t sys[MAX_PATH];
    const UINT n = ::GetSystemDirectoryW(sys, MAX_PATH);
    return n > 0 && n < MAX_PATH ? narrow({sys, n}) + "\\cmd.exe" : std::string("cmd.exe");
}

std::string process_name(std::uint64_t id) {
    if (id == 0) return {};
    const HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(id));
    if (!h) return {};
    wchar_t buf[MAX_PATH * 2];
    DWORD n = static_cast<DWORD>(std::size(buf));
    std::string out;
    if (::QueryFullProcessImageNameW(h, 0, buf, &n)) {
        std::wstring_view p{buf, n};
        if (const auto slash = p.find_last_of(L"\\/"); slash != std::wstring_view::npos) p.remove_prefix(slash + 1);
        if (p.size() > 4 && ::_wcsicmp(std::wstring(p.substr(p.size() - 4)).c_str(), L".exe") == 0) p.remove_suffix(4);
        out = narrow(p);
    }
    ::CloseHandle(h);
    return out;
}

std::string process_cwd(std::uint64_t id) {
    // Windows keeps a process's directory in its PEB
    // (ProcessParameters->CurrentDirectory.DosPath), readable by its owner.
    // The layout is the 64-bit one; a 32-bit process under WOW64 is "".
    if (id == 0) return {};
    const HANDLE h = ::OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, static_cast<DWORD>(id));
    if (!h) return {};
    std::string out;
    BOOL wow = FALSE;
    using query_fn = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
    static const query_fn query = [] {
        const HMODULE nt = ::GetModuleHandleW(L"ntdll.dll");
        return nt ? reinterpret_cast<query_fn>(reinterpret_cast<void (*)()>(::GetProcAddress(nt, "NtQueryInformationProcess")))
                  : nullptr;
    }();
    struct basic_info { void* exit_status; void* peb; ULONG_PTR affinity, priority, pid, parent; } bi{};
    if (sizeof(void*) == 8 && query && ::IsWow64Process(h, &wow) && !wow
        && query(h, 0 /* ProcessBasicInformation */, &bi, sizeof bi, nullptr) >= 0 && bi.peb) {
        void* params = nullptr;
        SIZE_T got = 0;
        struct { USHORT len, max; wchar_t* buf; } dos{};
        if (::ReadProcessMemory(h, static_cast<char*>(bi.peb) + 0x20, &params, sizeof params, &got) && params
            && ::ReadProcessMemory(h, static_cast<char*>(params) + 0x38, &dos, sizeof dos, &got) && dos.buf
            && dos.len > 0 && dos.len < 32768) {
            std::wstring path(dos.len / sizeof(wchar_t), L'\0');
            if (::ReadProcessMemory(h, dos.buf, path.data(), dos.len, &got)) {
                if (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
                out = narrow(path);
            }
        }
    }
    ::CloseHandle(h);
    return out;
}

// ── the pty ─────────────────────────────────────────────────────────────

struct windows_pty::impl {
    HPCON  pc      = nullptr;   // taken (InterlockedExchangePointer) by whoever closes it
    bool   own     = false;     // pc is our own host's (own_pc), not kernel32's
    HANDLE in_w    = nullptr;   // we write: the child's keys
    HANDLE out_r   = nullptr;   // we read: what it printed
    HANDLE process = nullptr;
    DWORD  pid     = 0;
    HANDLE exit_wait = nullptr; // pre-24H2: closes the pseudoconsole when the shell ends

    HPCON take_pc() noexcept {
        return static_cast<HPCON>(::InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(&pc), nullptr));
    }

    static void CALLBACK shell_ended(void* self, BOOLEAN) {
        static_cast<impl*>(self)->close();
    }

    void close() noexcept {
        const HPCON p = take_pc();
        if (own) own_close(p);
        else close_pc(p);
    }

    ~impl() {
        // Without our read end a pre-24H2 close can't block on undrained
        // output; then the exit watcher is waited out, so its callback never
        // touches a freed impl.
        if (out_r) ::CloseHandle(out_r);
        out_r = nullptr;
        if (exit_wait) ::UnregisterWaitEx(exit_wait, INVALID_HANDLE_VALUE);
        close();
        if (in_w) ::CloseHandle(in_w);
        if (process) ::CloseHandle(process);
    }
};

windows_pty::windows_pty() : p_(std::make_unique<impl>()) {}
windows_pty::windows_pty(windows_pty&&) noexcept            = default;
windows_pty& windows_pty::operator=(windows_pty&&) noexcept = default;
windows_pty::~windows_pty()                                 = default;

result<windows_pty> windows_pty::spawn(const pty_spec& spec) {
    windows_pty self;
    auto& s = *self.p_;

    // ── two pipes, crossed ───────────────────────────────────────────────
    // Output: 128 KiB, so a burst doesn't stall the program on our drain.
    HANDLE in_r = nullptr, out_w = nullptr;
    if (!::CreatePipe(&in_r, &s.in_w, nullptr, 64 * 1024)) return std::unexpected(win_error("CreatePipe(in)"));
    if (!::CreatePipe(&s.out_r, &out_w, nullptr, 128 * 1024)) {
        ::CloseHandle(in_r);
        return std::unexpected(win_error("CreatePipe(out)"));
    }
    // Our end of the input never blocks: WriteFile takes what fits.
    DWORD nowait = PIPE_NOWAIT;
    ::SetNamedPipeHandleState(s.in_w, &nowait, nullptr, nullptr);

    const COORD size{static_cast<SHORT>(spec.cols > 0 ? spec.cols : 80), static_cast<SHORT>(spec.rows > 0 ? spec.rows : 24)};
    // Our own host when the app named one; if it won't start, the inbox.
    HRESULT hr = E_FAIL;
    if (const std::wstring host = chosen_host(); !host.empty()) {
        hr = own_create(host, size, in_r, out_w, &s.pc);
        s.own = SUCCEEDED(hr);
    }
    if (!s.own) hr = ::CreatePseudoConsole(size, in_r, out_w, 0, &s.pc);
    // The pseudoconsole duplicated both ends; ours must go, or its exit
    // would never break the output pipe.
    ::CloseHandle(in_r);
    ::CloseHandle(out_w);
    if (FAILED(hr)) {
        s.pc = nullptr;
        return std::unexpected(win_error("CreatePseudoConsole", static_cast<DWORD>(hr)));
    }

    // ── the command line ─────────────────────────────────────────────────
    std::vector<std::string> argv = spec.argv;
    if (argv.empty()) argv.push_back(default_shell());
    std::string line = resolves_to_batch(argv[0]) ? cmd_command_line(join_command_line(argv)) : join_command_line(argv);
    std::wstring wline = widen(line);
    wline.push_back(L'\0');   // CreateProcessW writes into its command line

    std::wstring wcwd = widen(spec.cwd);
    if (!wcwd.empty() && !is_dir(wcwd)) wcwd = widen(env_var(L"USERPROFILE"));
    if (!wcwd.empty() && !is_dir(wcwd)) wcwd.clear();

    std::vector<wchar_t> env = env_block(spec.env);

    // ── the child, attached to the pseudoconsole ─────────────────────────
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    // Explicit null std handles: otherwise a child of a process that HAS a
    // console (a server started from one) gets ours, prints there, and the
    // pty stays silent while every call says it worked.
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    SIZE_T attr_size = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<char> attrs(attr_size);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
    if (!::InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr_size))
        return std::unexpected(win_error("InitializeProcThreadAttributeList"));
    if (!::UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, s.pc, sizeof s.pc,
                                     nullptr, nullptr)) {
        const DWORD e = ::GetLastError();
        ::DeleteProcThreadAttributeList(si.lpAttributeList);
        return std::unexpected(win_error("UpdateProcThreadAttribute", e));
    }
    PROCESS_INFORMATION pi{};
    const BOOL ok = ::CreateProcessW(nullptr, wline.data(), nullptr, nullptr, FALSE,
                                     EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT, env.data(),
                                     wcwd.empty() ? nullptr : wcwd.c_str(), &si.StartupInfo, &pi);
    const DWORD e = ::GetLastError();
    ::DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!ok) return std::unexpected(win_error("CreateProcessW", e));
    ::CloseHandle(pi.hThread);
    s.process = pi.hProcess;
    s.pid = pi.dwProcessId;

    // ── the end of the pty is the end of its output ──────────────────────
    if (s.own) {
        own_release(s.pc);   // our host exits on its own once its last client goes
    } else if (const auto rel = release_pseudoconsole()) {
        (void)rel(s.pc);   // it exits on its own once its last client goes
    } else if (!::RegisterWaitForSingleObject(&s.exit_wait, s.process, &impl::shell_ended, &s, INFINITE,
                                              WT_EXECUTEONLYONCE)) {
        s.exit_wait = nullptr;   // (then the end comes at hangup())
    }
    return self;
}

borrowed_handle windows_pty::output() const noexcept { return borrowed_handle{p_ ? p_->out_r : nullptr}; }
borrowed_handle windows_pty::input() const noexcept { return borrowed_handle{p_ ? p_->in_w : nullptr}; }

result<std::size_t> windows_pty::read_some(char* buf, std::size_t cap) {
    DWORD avail = 0;
    if (!::PeekNamedPipe(p_->out_r, nullptr, 0, nullptr, &avail, nullptr)) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED || e == ERROR_HANDLE_EOF) return std::size_t{0};
        return std::unexpected(win_error("PeekNamedPipe", e));
    }
    if (avail == 0) return std::unexpected(error::make(std::errc::operation_would_block, "windows_pty: read"));
    DWORD got = 0;
    if (!::ReadFile(p_->out_r, buf, static_cast<DWORD>(std::min<std::size_t>(cap, avail)), &got, nullptr)) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_BROKEN_PIPE) return std::size_t{0};
        return std::unexpected(win_error("ReadFile", e));
    }
    return static_cast<std::size_t>(got);
}

result<std::size_t> windows_pty::write_some(const char* buf, std::size_t len) {
    if (len == 0) return std::size_t{0};
    DWORD put = 0;
    const DWORD want = static_cast<DWORD>(std::min<std::size_t>(len, 1u << 20));
    if (!::WriteFile(p_->in_w, buf, want, &put, nullptr)) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_NO_DATA || e == ERROR_BROKEN_PIPE)   // (NO_DATA: the pipe is closing)
            return std::unexpected(error{std::errc::broken_pipe, static_cast<std::int32_t>(e), "windows_pty: write"});
        return std::unexpected(win_error("WriteFile", e));
    }
    if (put == 0) return std::unexpected(error::make(std::errc::operation_would_block, "windows_pty: write"));
    return static_cast<std::size_t>(put);
}

result<void> windows_pty::resize(int cols, int rows) {
    const HPCON pc = p_ ? p_->pc : nullptr;
    if (!pc) return {};   // hung up: nobody to tell
    const COORD c{static_cast<SHORT>(std::clamp(cols, 1, 32767)), static_cast<SHORT>(std::clamp(rows, 1, 32767))};
    if (p_->own) {
        const unsigned short packet[3] = {8 /* PTY_SIGNAL_RESIZE_WINDOW */, static_cast<unsigned short>(c.X),
                                          static_cast<unsigned short>(c.Y)};
        DWORD wrote = 0;
        if (!::WriteFile(reinterpret_cast<own_pc*>(pc)->signal, packet, sizeof packet, &wrote, nullptr))
            return std::unexpected(win_error("WriteFile(pseudoconsole signal)"));
        return {};
    }
    const HRESULT hr = ::ResizePseudoConsole(pc, c);
    if (FAILED(hr)) return std::unexpected(win_error("ResizePseudoConsole", static_cast<DWORD>(hr)));
    return {};
}

void windows_pty::hangup() noexcept {
    if (p_) p_->close();
}

std::uint64_t windows_pty::id() const noexcept { return p_ ? p_->pid : 0; }

std::uint64_t windows_pty::foreground() const {
    // ConPTY has no foreground process group. What a title wants -- what is
    // running in this terminal now -- is the newest process started under
    // the shell (or the shell itself), followed down while it starts more
    // (cargo -> rustc is "cargo": one level, as a job's leader would be).
    if (!p_ || p_->pid == 0) return 0;
    const DWORD shell = p_->pid;
    const std::uint64_t born = created_at(shell);
    const HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return shell;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof e;
    DWORD best = 0;
    std::uint64_t newest = 0;
    if (::Process32FirstW(snap, &e)) {
        do {
            if (e.th32ParentProcessID != shell || e.th32ProcessID == shell) continue;
            // A parent id can outlive its process and be reused: a child
            // older than the shell isn't the shell's.
            const std::uint64_t t = created_at(e.th32ProcessID);
            if (t == 0 || t < born) continue;
            if (::_wcsicmp(e.szExeFile, L"conhost.exe") == 0 || ::_wcsicmp(e.szExeFile, L"OpenConsole.exe") == 0) continue;
            if (t >= newest) {
                newest = t;
                best = e.th32ProcessID;
            }
        } while (::Process32NextW(snap, &e));
    }
    ::CloseHandle(snap);
    return best ? best : shell;
}

}  // namespace jaal::platform
