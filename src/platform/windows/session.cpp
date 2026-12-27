// session — the Windows half of jaal/platform/session.hpp.

#include <jaal/platform/session.hpp>
#include <jaal/platform/windows/process.hpp>   // join_command_line

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>  // CommandLineToArgvW
#include <shlobj.h>   // SHGetKnownFolderPath
#include <wbemidl.h>  // WMI: Win32_Process.Create, to leave a job that won't let go
#include <oleauto.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <map>
#include <string>
#include <vector>

namespace jaal::platform {

namespace {

std::wstring widen(std::string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string narrow(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string known(const KNOWNFOLDERID& id) {
    PWSTR p = nullptr;
    std::string out;
    if (SUCCEEDED(::SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p)) && p) out = narrow(p);
    if (p) ::CoTaskMemFree(p);
    return out;
}

std::string env(const wchar_t* k) {
    wchar_t buf[32768];
    const DWORD n = ::GetEnvironmentVariableW(k, buf, static_cast<DWORD>(std::size(buf)));
    return n > 0 && n < std::size(buf) ? narrow({buf, n}) : std::string{};
}

error win_error(const char* what, DWORD e = ::GetLastError()) {
    return error{std::errc::io_error, static_cast<std::int32_t>(e), what};
}

HANDLE std_handle(int which) noexcept {
    return ::GetStdHandle(which == 0 ? STD_INPUT_HANDLE : which == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
}

struct ci_less {
    bool operator()(const std::wstring& a, const std::wstring& b) const noexcept {
        return ::_wcsicmp(a.c_str(), b.c_str()) < 0;
    }
};

}  // namespace

std::string home_dir() {
    if (auto h = env(L"USERPROFILE"); !h.empty()) return h;
    return known(FOLDERID_Profile);
}

std::string state_dir() {
    if (auto x = env(L"LOCALAPPDATA"); !x.empty()) return x;
    return known(FOLDERID_LocalAppData);
}

std::string config_dir() {
    if (auto x = env(L"APPDATA"); !x.empty()) return x;
    return known(FOLDERID_RoamingAppData);
}

std::string runtime_dir(const std::string& app) {
    // Under the profile (private to its owner by its ACL), short enough for
    // AF_UNIX's 108-byte paths.
    return join_path(join_path(state_dir(), "Temp"), app);
}

void make_parent_dirs(const std::string& path) noexcept {
    const std::wstring w = widen(path);
    for (std::size_t i = 3; i < w.size(); ++i)   // past "C:\"
        if (w[i] == L'\\' || w[i] == L'/') ::CreateDirectoryW(w.substr(0, i).c_str(), nullptr);
}

result<void> ensure_private_dir(const std::string& dir) {
    make_parent_dirs(dir);
    const std::wstring w = widen(dir);
    if (!::CreateDirectoryW(w.c_str(), nullptr) && ::GetLastError() != ERROR_ALREADY_EXISTS)
        return std::unexpected(win_error("CreateDirectory"));
    const DWORD a = ::GetFileAttributesW(w.c_str());
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY))
        return std::unexpected(error::make(std::errc::not_a_directory, "not a directory"));
    return {};
}

result<void> write_file_atomic(const std::string& path, const std::string& bytes) {
    make_parent_dirs(path);
    const std::wstring w = widen(path), tmp = w + L"." + std::to_wstring(::GetCurrentProcessId()) + L".tmp";  // (two can save at once)
    const HANDLE f = ::CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return std::unexpected(win_error("CreateFile"));
    std::size_t off = 0;
    while (off < bytes.size()) {
        DWORD put = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - off, 1u << 30));
        if (!::WriteFile(f, bytes.data() + off, want, &put, nullptr) || put == 0) {
            const DWORD e = ::GetLastError();
            ::CloseHandle(f);
            ::DeleteFileW(tmp.c_str());
            return std::unexpected(win_error("WriteFile", e));
        }
        off += put;
    }
    // On disk before it takes the name: a rename the disk has, of bytes it
    // hasn't, is an empty file after a power cut.
    const bool synced = ::FlushFileBuffers(f) != 0;
    const DWORD flush_error = ::GetLastError();
    ::CloseHandle(f);
    if (!synced) {
        ::DeleteFileW(tmp.c_str());
        return std::unexpected(win_error("FlushFileBuffers", flush_error));
    }
    if (!::MoveFileExW(tmp.c_str(), w.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD e = ::GetLastError();
        ::DeleteFileW(tmp.c_str());
        return std::unexpected(win_error("MoveFileEx", e));
    }
    return {};
}

std::string current_exe() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) return narrow({buf.data(), n});
        buf.resize(buf.size() * 2);
    }
}

std::uint64_t current_pid() noexcept { return ::GetCurrentProcessId(); }

std::string current_dir() {
    wchar_t buf[32768];
    const DWORD n = ::GetCurrentDirectoryW(static_cast<DWORD>(std::size(buf)), buf);
    return n > 0 && n < std::size(buf) ? narrow({buf, n}) : std::string{};
}

namespace {

/// CreateProcess half of spawn_detached. `breakaway`: leave our job.
result<std::uint64_t> spawn_detached_direct(const std::vector<std::string>& argv, const std::string& log,
                                            const std::vector<std::pair<std::string, std::string>>& extra,
                                            bool breakaway, DWORD& err) {
    SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    const HANDLE nul = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
    HANDLE out = INVALID_HANDLE_VALUE;
    if (!log.empty()) {
        make_parent_dirs(log);
        out = ::CreateFileW(widen(log).c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            &inherit, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (out == INVALID_HANDLE_VALUE)
        out = ::CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);

    // The environment: ours, with `extra` layered on.
    std::vector<wchar_t> block;
    if (!extra.empty()) {
        std::map<std::wstring, std::wstring, ci_less> vars;
        std::vector<std::wstring> drives;
        if (wchar_t* base = ::GetEnvironmentStringsW()) {
            for (const wchar_t* p = base; *p; p += std::wcslen(p) + 1) {
                const std::wstring_view kv{p};
                if (kv.starts_with(L'=')) { drives.emplace_back(kv); continue; }
                const auto eq = kv.find(L'=');
                if (eq != std::wstring_view::npos) vars[std::wstring(kv.substr(0, eq))] = std::wstring(kv.substr(eq + 1));
            }
            ::FreeEnvironmentStringsW(base);
        }
        for (const auto& [k, v] : extra) vars[widen(k)] = widen(v);
        for (const auto& d : drives) { block.insert(block.end(), d.begin(), d.end()); block.push_back(0); }
        for (const auto& [k, v] : vars) {
            block.insert(block.end(), k.begin(), k.end());
            block.push_back(L'=');
            block.insert(block.end(), v.begin(), v.end());
            block.push_back(0);
        }
        block.push_back(0);
    }

    // Exactly these three handles are inherited, nothing else of ours.
    HANDLE inherited[2] = {nul, out};
    SIZE_T attr_size = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<char> attrs(attr_size);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = out;
    si.StartupInfo.hStdError = out;
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
    const bool list = ::InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr_size)
                   && ::UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                                  out == nul ? sizeof(HANDLE) : sizeof inherited, nullptr, nullptr);

    std::wstring line = widen(join_command_line(argv));
    line.push_back(L'\0');
    const std::wstring exe = widen(argv[0]);
    // No console (DETACHED_PROCESS), our Ctrl+C never reaches it (a group of
    // its own), and out of whatever job we're in (a terminal's job object
    // would otherwise kill it with the window) -- falling back when that job
    // forbids breaking away.
    DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT
                | (list ? EXTENDED_STARTUPINFO_PRESENT : 0);
    PROCESS_INFORMATION pi{};
    const BOOL ok = ::CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, TRUE,
                                     flags | (breakaway ? CREATE_BREAKAWAY_FROM_JOB : 0),
                                     block.empty() ? nullptr : block.data(), nullptr, &si.StartupInfo, &pi);
    err = ok ? 0 : ::GetLastError();
    if (list) ::DeleteProcThreadAttributeList(si.lpAttributeList);
    ::CloseHandle(nul);
    if (out != nul) ::CloseHandle(out);
    if (!ok) return std::unexpected(win_error("CreateProcessW", err));
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return static_cast<std::uint64_t>(pi.dwProcessId);
}

/// Are we in a job (so a child of ours may die with it)?
bool in_job() noexcept {
    BOOL in = FALSE;
    return ::IsProcessInJob(::GetCurrentProcess(), nullptr, &in) && in;
}

/// cmd.exe's quoting for a `set "K=V"` and an argument (a quote can't be
/// escaped in cmd; values with one are rare and dropped).
std::string cmd_quote(const std::string& s) {
    std::string out = "\"";
    for (char c : s)
        if (c != '"') out += c;
    return out + "\"";
}

/// Start a command line through WMI (Win32_Process.Create): the WMI
/// service's child, so outside every job of ours. Returns the pid.
result<std::uint64_t> wmi_create(const std::wstring& command_line) {
    const HRESULT init = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninit = SUCCEEDED(init);
    struct done { bool u; ~done() { if (u) ::CoUninitialize(); } } guard{uninit};
    (void)::CoInitializeSecurity(nullptr, -1, nullptr, nullptr, RPC_C_AUTHN_LEVEL_DEFAULT,
                                 RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE, nullptr);
    IWbemLocator* loc = nullptr;
    if (FAILED(::CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator,
                                  reinterpret_cast<void**>(&loc))))
        return std::unexpected(error::make(std::errc::not_supported, "WMI: no locator"));
    IWbemServices* svc = nullptr;
    BSTR ns = ::SysAllocString(L"ROOT\\CIMV2");
    HRESULT hr = loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc);
    ::SysFreeString(ns);
    loc->Release();
    if (FAILED(hr)) return std::unexpected(error{std::errc::not_supported, static_cast<std::int32_t>(hr), "WMI: connect"});
    ::CoSetProxyBlanket(svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL,
                        RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    BSTR cls = ::SysAllocString(L"Win32_Process"), method = ::SysAllocString(L"Create");
    IWbemClassObject *klass = nullptr, *in_def = nullptr, *in = nullptr, *outp = nullptr;
    std::uint64_t pid = 0;
    hr = svc->GetObject(cls, 0, nullptr, &klass, nullptr);
    if (SUCCEEDED(hr)) hr = klass->GetMethod(method, 0, &in_def, nullptr);
    if (SUCCEEDED(hr)) hr = in_def->SpawnInstance(0, &in);
    if (SUCCEEDED(hr)) {
        VARIANT v;
        ::VariantInit(&v);
        v.vt = VT_BSTR;
        v.bstrVal = ::SysAllocString(command_line.c_str());
        hr = in->Put(L"CommandLine", 0, &v, 0);
        ::VariantClear(&v);
    }
    if (SUCCEEDED(hr)) hr = svc->ExecMethod(cls, method, 0, nullptr, in, &outp, nullptr);
    if (SUCCEEDED(hr) && outp) {
        VARIANT rv, pv;
        ::VariantInit(&rv);
        ::VariantInit(&pv);
        if (SUCCEEDED(outp->Get(L"ReturnValue", 0, &rv, nullptr, nullptr)) && rv.vt == VT_I4 && rv.lVal != 0)
            hr = E_FAIL;
        if (SUCCEEDED(outp->Get(L"ProcessId", 0, &pv, nullptr, nullptr)) && pv.vt == VT_I4) pid = static_cast<std::uint64_t>(pv.lVal);
        ::VariantClear(&rv);
        ::VariantClear(&pv);
    }
    for (IUnknown* u : {static_cast<IUnknown*>(outp), static_cast<IUnknown*>(in), static_cast<IUnknown*>(in_def),
                        static_cast<IUnknown*>(klass), static_cast<IUnknown*>(svc)})
        if (u) u->Release();
    ::SysFreeString(cls);
    ::SysFreeString(method);
    if (FAILED(hr) || pid == 0) return std::unexpected(error{std::errc::io_error, static_cast<std::int32_t>(hr), "WMI: Win32_Process.Create"});
    return pid;
}

}  // namespace

result<std::uint64_t> spawn_detached(const std::vector<std::string>& argv, const std::string& log,
                                     const std::vector<std::pair<std::string, std::string>>& extra) {
    if (argv.empty()) return std::unexpected(error::make(std::errc::invalid_argument, "spawn_detached: no argv"));
    DWORD err = 0;
    auto r = spawn_detached_direct(argv, log, extra, true, err);
    if (r || err != ERROR_ACCESS_DENIED || !in_job()) return r;
    // We're in a job that forbids breaking away (VS Code's terminal, a CI
    // runner, a terminal that closes its tabs' jobs hard): a child of ours
    // would die with it -- a daemon that ends with the window it was started
    // from isn't one. WMI starts it instead (its service is the parent, outside
    // our jobs), through cmd for the log and the variables WMI doesn't pass.
    std::string inner;
    for (const auto& [k, v] : extra) inner += "set " + cmd_quote(k + "=" + v) + "&& ";
    // the variables that tell a daemon where it is (WMI starts the child with
    // the user's stored environment, not ours)
    for (const wchar_t* k : {L"ZERO_SOCKET", L"ZERO_STATE", L"SHELL", L"PATH", L"LOCALAPPDATA", L"APPDATA", L"USERPROFILE"})
        if (const std::string v = env(k); !v.empty()) inner += "set " + cmd_quote(narrow(k) + "=" + v) + "&& ";
    inner += join_command_line(argv);
    if (!log.empty()) {
        make_parent_dirs(log);
        inner += " >>" + cmd_quote(log) + " 2>&1 <NUL";
    }
    const std::string line = "cmd.exe /d /s /c \"" + inner + "\"";
    auto wmi = wmi_create(widen(line));
    if (wmi) return wmi;
    // No WMI: start it in our job after all. It lives as long as the job.
    return spawn_detached_direct(argv, log, extra, false, err);
}

bool std_is_terminal(int which) noexcept {
    const HANDLE h = std_handle(which);
    if (!h || h == INVALID_HANDLE_VALUE) return false;
    DWORD mode = 0;
    if (::GetConsoleMode(h, &mode)) return true;
    // mintty / MSYS2: a named pipe called \msys-*-pty*-to-master / -from-master
    if (::GetFileType(h) != FILE_TYPE_PIPE) return false;
    struct { DWORD len; wchar_t name[MAX_PATH]; } info{};
    if (!::GetFileInformationByHandleEx(h, FileNameInfo, &info, sizeof info)) return false;
    const std::wstring_view name{info.name, info.len / sizeof(wchar_t)};
    return (name.find(L"msys-") != std::wstring_view::npos || name.find(L"cygwin-") != std::wstring_view::npos)
        && name.find(L"-pty") != std::wstring_view::npos;
}

cells std_terminal_size(int which) noexcept {
    CONSOLE_SCREEN_BUFFER_INFO info{};
    HANDLE h = std_handle(which == 0 ? 1 : which);
    if (!::GetConsoleScreenBufferInfo(h, &info)) {
        // stdin may be the console while stdout isn't (or the reverse): ask
        // the console itself.
        const HANDLE con = ::CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         nullptr, OPEN_EXISTING, 0, nullptr);
        if (con == INVALID_HANDLE_VALUE) return {};
        const BOOL ok = ::GetConsoleScreenBufferInfo(con, &info);
        ::CloseHandle(con);
        if (!ok) return {};
    }
    return {info.srWindow.Right - info.srWindow.Left + 1, info.srWindow.Bottom - info.srWindow.Top + 1};
}

void std_write(int which, std::string_view bytes) noexcept {
    const HANDLE h = std_handle(which);
    std::size_t off = 0;
    while (off < bytes.size()) {
        DWORD put = 0;
        if (!::WriteFile(h, bytes.data() + off, static_cast<DWORD>(std::min<std::size_t>(bytes.size() - off, 1u << 20)),
                         &put, nullptr) || put == 0)
            return;
        off += put;
    }
}

result<owned_handle> anonymous_file(std::string_view) {
    return std::unexpected(error::make(std::errc::not_supported, "anonymous_file: no exec on Windows"));
}

result<std::string> read_all(owned_handle h) {
    std::string out;
    char buf[65536];
    for (;;) {
        DWORD got = 0;
        if (!::ReadFile(static_cast<HANDLE>(h.get()), buf, sizeof buf, &got, nullptr)) {
            const DWORD e = ::GetLastError();
            if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) return out;
            return std::unexpected(win_error("ReadFile", e));
        }
        if (got == 0) return out;
        out.append(buf, got);
    }
}

result<void> exec_keeping(const std::vector<std::string>&, const std::vector<native_handle>&) {
    return std::unexpected(error::make(std::errc::not_supported, "exec: not on Windows"));
}

void set_close_on_exec(native_handle h) noexcept {
    if (is_valid(h)) ::SetHandleInformation(static_cast<HANDLE>(h), HANDLE_FLAG_INHERIT, 0);
}

namespace {
const char* g_who = "process";
LPTOP_LEVEL_EXCEPTION_FILTER g_prev_filter = nullptr;

LONG WINAPI crashed(EXCEPTION_POINTERS* ep) {
    char msg[256];
    const auto* r = ep ? ep->ExceptionRecord : nullptr;
    const int n = std::snprintf(msg, sizeof msg, "%s: crashed (exception 0x%08lx at %p)\n", g_who,
                                r ? static_cast<unsigned long>(r->ExceptionCode) : 0ul,
                                r ? r->ExceptionAddress : nullptr);
    DWORD w = 0;
    if (n > 0) ::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), msg, static_cast<DWORD>(n), &w, nullptr);
    return g_prev_filter ? g_prev_filter(ep) : EXCEPTION_CONTINUE_SEARCH;
}
}  // namespace

void log_crashes(const char* who) noexcept {
    g_who = who ? who : "process";
    // No Windows Error Reporting dialog for a daemon nobody is looking at.
    ::SetErrorMode(::GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    g_prev_filter = ::SetUnhandledExceptionFilter(crashed);
}

result<std::size_t> write_some_to(borrowed_handle h, const char* buf, std::size_t len) {
    const HANDLE hh = static_cast<HANDLE>(h.get());
    std::size_t cap = std::min<std::size_t>(len, 1u << 20);
    if (::GetFileType(hh) == FILE_TYPE_PIPE) {
        // An anonymous pipe has no non-blocking write: a chunk well under
        // its buffer, so a full pipe stalls us one chunk at most (as
        // windows_process's write_some).
        cap = std::min<std::size_t>(cap, 4096);
    }
    DWORD put = 0;
    if (!::WriteFile(hh, buf, static_cast<DWORD>(cap), &put, nullptr)) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_BROKEN_PIPE || e == ERROR_NO_DATA)
            return std::unexpected(error{std::errc::broken_pipe, static_cast<std::int32_t>(e), "write"});
        return std::unexpected(win_error("WriteFile", e));
    }
    if (put == 0) return std::unexpected(error::make(std::errc::operation_would_block, "write"));
    return static_cast<std::size_t>(put);
}

result<std::size_t> read_some_from(borrowed_handle h, char* buf, std::size_t cap) {
    const HANDLE hh = static_cast<HANDLE>(h.get());
    DWORD avail = 0;
    if (::GetFileType(hh) == FILE_TYPE_PIPE) {
        if (!::PeekNamedPipe(hh, nullptr, 0, nullptr, &avail, nullptr)) {
            const DWORD e = ::GetLastError();
            if (e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED) return std::size_t{0};
            return std::unexpected(win_error("PeekNamedPipe", e));
        }
        if (avail == 0) return std::unexpected(error::make(std::errc::operation_would_block, "read"));
        cap = std::min<std::size_t>(cap, avail);
    }
    DWORD got = 0;
    if (!::ReadFile(hh, buf, static_cast<DWORD>(std::min<std::size_t>(cap, 1u << 20)), &got, nullptr)) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) return std::size_t{0};
        return std::unexpected(win_error("ReadFile", e));
    }
    return static_cast<std::size_t>(got);
}

bool path_exists(const std::string& path) noexcept {
    return ::GetFileAttributesW(widen(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::vector<std::string> opener_argv(const std::string& what) {
    // The shell's own handler for a URL or a file: no console window, and
    // nothing of cmd's parsing between us and the URL (& and ^ survive).
    return {"rundll32.exe", "url.dll,FileProtocolHandler", what};
}

std::string find_program(const std::string& name) {
    if (name.empty()) return {};
    const std::wstring w = widen(name);
    wchar_t out[MAX_PATH * 2];
    const DWORD cap = static_cast<DWORD>(std::size(out));
    DWORD n = ::SearchPathW(nullptr, w.c_str(), L".exe", cap, out, nullptr);
    if (n == 0 || n >= cap) {
        for (const wchar_t* ext : {L".cmd", L".bat", L".com"}) {
            n = ::SearchPathW(nullptr, w.c_str(), ext, cap, out, nullptr);
            if (n > 0 && n < cap) break;
        }
    }
    return n > 0 && n < cap ? narrow({out, n}) : std::string{};
}

void set_env(const std::string& name, const std::string& value) noexcept {
    // Both layers: the C runtime's copy (getenv) and the process's (what
    // CreateProcess hands a child).
    ::_putenv_s(name.c_str(), value.c_str());
    ::SetEnvironmentVariableW(widen(name).c_str(), value.empty() ? nullptr : widen(value).c_str());
}

std::vector<std::string> editor_argv(const std::string& file) {
    for (const wchar_t* k : {L"VISUAL", L"EDITOR"})
        if (std::string e = env(k); !e.empty())
            return {"cmd.exe", "/d", "/c", e + " " + quote_arg(file)};   // (cmd splits "code --wait")
    // A console editor if there is one (it runs in the tab), else Notepad.
    for (const char* ed : {"nvim.exe", "vim.exe", "hx.exe", "micro.exe", "edit.exe"})
        if (std::string p = find_program(ed); !p.empty()) return {p, file};
    return {"notepad.exe", file};
}

std::vector<std::string> utf8_args(int argc, char** argv) {
    int n = 0;
    LPWSTR* w = ::CommandLineToArgvW(::GetCommandLineW(), &n);
    std::vector<std::string> out;
    if (w && n == argc) {
        for (int i = 0; i < n; ++i) out.push_back(narrow(w[i]));
    } else {
        for (int i = 0; i < argc; ++i) out.emplace_back(argv[i] ? argv[i] : "");
    }
    if (w) ::LocalFree(w);
    return out;
}

namespace {
UINT g_out_cp = 0;  // the console's code page before utf8_console(): put back at exit
}

void utf8_console() noexcept {
    if (g_out_cp != 0) return;
    const UINT cp = ::GetConsoleOutputCP();
    if (cp == 0 || cp == CP_UTF8) return;  // (no console, or UTF-8 already)
    if (!::SetConsoleOutputCP(CP_UTF8)) return;
    g_out_cp = cp;
    std::atexit([] {
        if (g_out_cp != 0) ::SetConsoleOutputCP(g_out_cp);
    });
}

result<void> exec_replace(const std::vector<std::string>& argv) {
    // No exec on Windows: the child gets our console and standard handles
    // (so it IS this terminal's program), we wait, and leave with its code.
    if (argv.empty()) return std::unexpected(error::make(std::errc::invalid_argument, "exec: no argv"));
    const std::string exe = find_program(argv[0]);
    if (exe.empty()) return std::unexpected(error::make(std::errc::no_such_file_or_directory, "exec: not found"));
    std::wstring line = widen(join_command_line(argv));
    line.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(widen(exe).c_str(), line.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi))
        return std::unexpected(win_error("CreateProcessW"));
    ::CloseHandle(pi.hThread);
    // Ctrl+C is the child's now: ours must not end us under it.
    ::SetConsoleCtrlHandler(nullptr, TRUE);
    ::WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    ::GetExitCodeProcess(pi.hProcess, &code);
    ::CloseHandle(pi.hProcess);
    std::fflush(nullptr);
    ::ExitProcess(code);
}

}  // namespace jaal::platform
