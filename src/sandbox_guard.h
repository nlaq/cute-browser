#pragma once
// Bubblewrap enforcement for Cutefish Browser.
//
// Why this exists (read from cutefish-webkit, ProcessLauncherGLib.cpp /
// BubblewrapLauncher.cpp / Sandbox.cpp):
//  * WKContextSetSandboxEnabled(true) only REQUESTS the sandbox. The launcher
//    silently spawns the web process WITHOUT it when shouldUseBubblewrap() is
//    false: inside Flatpak or Snap, inside a container where `bwrap` does not
//    work (it only logs "sandboxing will be disabled"), or when the fork was
//    built without ENABLE_BUBBLEWRAP_SANDBOX.
//  * When bwrap IS selected but is missing or cannot create its namespaces,
//    the launcher calls g_error(), which aborts the whole UI process in the
//    middle of a page load with no message.
//  * WEBKIT_ENABLE_DEBUG_PERMISSIONS_IN_SANDBOX=1 drops --unshare-pid and
//    binds /bin and /usr/bin into the sandbox.
// So the browser must (1) test bubblewrap itself before creating any WebKit
// object and show a real error, (2) not trust the request, and instead check
// from /proc that the web process really is inside the sandbox before any
// page content loads, and (3) keep checking.
//
// What "sandboxed" means here: the web process (comm "CutefishWebProc",
// the CutefishWebProcess executable) has a seccomp filter (Seccomp: 2, loaded
// by bwrap --seccomp) and lives in a nested PID namespace (NSpid lists more
// than one pid, from bwrap --unshare-pid). The network process is not
// sandboxed by design and is not checked.

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

// Absolute run-time paths. They must match what cutefish-webkit was built
// with (its BWRAP_EXECUTABLE / DBUS_PROXY_EXECUTABLE, found by find_program
// at its configure time); the CMake fragment in packaging/ bakes the same
// values into the browser.
#ifndef CUTEFISH_BWRAP_PATH
#define CUTEFISH_BWRAP_PATH "/usr/bin/bwrap"
#endif
#ifndef CUTEFISH_DBUS_PROXY_PATH
#define CUTEFISH_DBUS_PROXY_PATH "/usr/bin/xdg-dbus-proxy"
#endif
// The kernel truncates comm to 15 characters: "CutefishWebProcess" -> this.
#ifndef CUTEFISH_WEBPROCESS_COMM
#define CUTEFISH_WEBPROCESS_COMM "CutefishWebProc"
#endif

extern char** environ;

namespace sandbox_guard {

struct Result {
    bool ok = true;
    std::string message; // user-facing, multi-line, when !ok
};

// Environment that would weaken the sandbox. Both are read once, on the
// first process launch, so this must run before any WebKit object exists.
inline void scrubEnvironment()
{
    ::unsetenv("WEBKIT_ENABLE_DEBUG_PERMISSIONS_IN_SANDBOX");
}

namespace detail {

inline bool isExecutableFile(const char* path)
{
    struct stat st {};
    return ::stat(path, &st) == 0 && S_ISREG(st.st_mode) && ::access(path, X_OK) == 0;
}

inline std::string firstLine(const std::string& s)
{
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    size_t b = s.find_first_of("\r\n", a);
    return s.substr(a, b == std::string::npos ? std::string::npos : b - a);
}

// Run `bwrap` with the same arguments the fork uses to test containers.
// posix_spawn (not fork) because this runs in a threaded process. 5 s limit.
inline bool probeBwrap(std::string& detail)
{
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        detail = std::string("pipe: ") + std::strerror(errno);
        return false;
    }
    posix_spawn_file_actions_t actions;
    ::posix_spawn_file_actions_init(&actions);
    ::posix_spawn_file_actions_adddup2(&actions, fds[1], 2);
    ::posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
    const char* argv[] = {
        CUTEFISH_BWRAP_PATH, "--die-with-parent", "--unshare-all",
        "--ro-bind", "/", "/", "--proc", "/proc", "--dev", "/dev", "true", nullptr
    };
    pid_t pid = 0;
    int rc = ::posix_spawn(&pid, CUTEFISH_BWRAP_PATH, &actions, nullptr,
                           const_cast<char* const*>(argv), environ);
    ::posix_spawn_file_actions_destroy(&actions);
    ::close(fds[1]);
    if (rc != 0) {
        ::close(fds[0]);
        detail = std::string("cannot run ") + CUTEFISH_BWRAP_PATH + ": " + std::strerror(rc);
        return false;
    }

    std::string output;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool timedOut = false;
    for (;;) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) { timedOut = true; break; }
        pollfd p{fds[0], POLLIN, 0};
        int n = ::poll(&p, 1, int(left));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { timedOut = (n == 0); break; }
        char buf[512];
        ssize_t r = ::read(fds[0], buf, sizeof(buf));
        if (r > 0) { if (output.size() < 2048) output.append(buf, size_t(r)); continue; }
        if (r < 0 && errno == EINTR) continue;
        break; // EOF
    }
    ::close(fds[0]);
    if (timedOut)
        ::kill(pid, SIGKILL);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (timedOut) {
        detail = "bwrap did not finish within 5 seconds";
        return false;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return true;
    detail = firstLine(output);
    if (detail.empty())
        detail = WIFEXITED(status) ? "bwrap exited with status " + std::to_string(WEXITSTATUS(status))
                                   : "bwrap was killed by a signal";
    return false;
}

} // namespace detail

// Run BEFORE any WebKit object is created (and after PR_SET_NO_NEW_PRIVS,
// so the probe sees the same privileges the web process launch will).
inline Result preflight()
{
    Result r;
    auto fail = [&](std::string msg) {
        r.ok = false;
        r.message = std::move(msg);
        return r;
    };
    const std::string install =
        "\n\nInstall the missing packages (Fedora: sudo dnf install bubblewrap xdg-dbus-proxy) "
        "and start the browser again.";

    if (::access("/.flatpak-info", F_OK) == 0)
        return fail("Cutefish Browser is running inside Flatpak. Its web content sandbox is bubblewrap, "
                    "which is not used inside Flatpak, so the browser will not start here.");
    if (std::getenv("SNAP") && std::getenv("SNAP_NAME") && std::getenv("SNAP_REVISION"))
        return fail("Cutefish Browser is running inside Snap. Its web content sandbox is bubblewrap, "
                    "which is not used inside Snap, so the browser will not start here.");
    if (!detail::isExecutableFile(CUTEFISH_BWRAP_PATH))
        return fail(std::string("Bubblewrap is not installed: ") + CUTEFISH_BWRAP_PATH +
                    " was not found. Web pages are only allowed to run inside the bubblewrap sandbox." + install);
    if (!detail::isExecutableFile(CUTEFISH_DBUS_PROXY_PATH))
        return fail(std::string("xdg-dbus-proxy is not installed: ") + CUTEFISH_DBUS_PROXY_PATH +
                    " was not found. The sandbox needs it to filter the session bus." + install);

    std::string why;
    if (!detail::probeBwrap(why))
        return fail("Bubblewrap is installed but cannot create a sandbox on this system:\n" + why +
                    "\n\nUnprivileged user namespaces may be disabled or restricted: check "
                    "sysctl user.max_user_namespaces, kernel.unprivileged_userns_clone and "
                    "kernel.apparmor_restrict_unprivileged_userns, and that the browser is not running "
                    "in a container that blocks nested sandboxes. Web pages will not be loaded without the sandbox.");
    return r;
}

// ---------------------------------------------------------------------
// Run-time verification from /proc
// ---------------------------------------------------------------------
struct ProcInfo {
    pid_t pid = 0;
    pid_t ppid = 0;
    std::string name;     // comm
    int seccomp = -1;     // 0 none, 1 strict, 2 filter, -1 unknown
    int pidNamespaces = 0; // number of entries in NSpid
};

inline bool readProc(pid_t pid, ProcInfo& out)
{
    std::ifstream f("/proc/" + std::to_string(pid) + "/status");
    if (!f) return false;
    out = ProcInfo{};
    out.pid = pid;
    std::string line;
    while (std::getline(f, line)) {
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string key = line.substr(0, colon);
        std::string val = line.substr(colon + 1);
        size_t a = val.find_first_not_of(" \t");
        val = a == std::string::npos ? std::string() : val.substr(a);
        if (key == "Name") out.name = val;
        else if (key == "PPid") out.ppid = pid_t(std::atoi(val.c_str()));
        else if (key == "Seccomp") out.seccomp = std::atoi(val.c_str());
        else if (key == "NSpid") {
            std::istringstream ss(val);
            std::string tok;
            while (ss >> tok) ++out.pidNamespaces;
        }
    }
    return !out.name.empty();
}

inline std::vector<ProcInfo> allProcesses()
{
    std::vector<ProcInfo> procs;
    DIR* d = ::opendir("/proc");
    if (!d) return procs;
    while (dirent* e = ::readdir(d)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char* end = nullptr;
        long v = std::strtol(e->d_name, &end, 10);
        if (!end || *end || v <= 0) continue;
        ProcInfo p;
        if (readProc(pid_t(v), p)) procs.push_back(std::move(p));
    }
    ::closedir(d);
    return procs;
}

// Every descendant of `root` (children, grandchildren, ...), root excluded.
inline std::vector<ProcInfo> descendantsOf(pid_t root, const std::vector<ProcInfo>& all)
{
    std::unordered_map<pid_t, std::vector<size_t>> byParent;
    for (size_t i = 0; i < all.size(); ++i)
        byParent[all[i].ppid].push_back(i);
    std::vector<ProcInfo> out;
    std::vector<pid_t> queue{root};
    for (size_t q = 0; q < queue.size(); ++q) {
        auto it = byParent.find(queue[q]);
        if (it == byParent.end()) continue;
        for (size_t idx : it->second) {
            out.push_back(all[idx]);
            queue.push_back(all[idx].pid);
        }
    }
    return out;
}

struct ScanResult {
    int webProcesses = 0;           // web processes found under this process
    int sandboxed = 0;              // ... of which verified inside the sandbox
    std::vector<pid_t> unsandboxed; // the rest
};

inline bool isSandboxedWebProcess(const ProcInfo& p)
{
    return p.seccomp == 2 && p.pidNamespaces >= 2;
}

inline ScanResult scanWebProcesses()
{
    ScanResult r;
    const auto all = allProcesses();
    for (const auto& p : descendantsOf(::getpid(), all)) {
        if (p.name.rfind(CUTEFISH_WEBPROCESS_COMM, 0) != 0)
            continue;
        ++r.webProcesses;
        if (isSandboxedWebProcess(p)) ++r.sandboxed;
        else r.unsandboxed.push_back(p.pid);
    }
    return r;
}

} // namespace sandbox_guard
