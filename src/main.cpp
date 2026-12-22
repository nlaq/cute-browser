// Cutefish Browser entry point.
//
// Lightweight multiprocess architecture: ONE BrowserWindow per OS
// process. The first process launched is the supervisor: it forks --
// then execv()s a fresh copy of this same executable for every window
// ("New Window" included), and reaps children as they exit. Each child
// owns exactly one BrowserWindow: its own WKContext + non-persistent
// WKWebsiteDataStore, shared only by that window's tabs, so nothing --
// cookies, storage, cache, history, passwords, form data -- is shared
// between windows or survives closing one, and a crashed/hung window
// process cannot take the others down with it. Downloads go straight
// to the downloads folder and are never recorded.
//
// Resource/privilege hardening (two levels, applied in the window
// child by hardenWindowProcess() / tryEnterCgroupV2()):
//  Nivel 2 (process): PR_SET_NO_NEW_PRIVS, RLIMIT_NOFILE (fd ceiling).
//    Deliberately NO RLIMIT_AS/RLIMIT_DATA: AS counts virtual-address
//    reservations (JSC guard pages, thread stacks, library mappings),
//    so heavy-but-legit pages fail with stray ENOMEM; DATA has the
//    same JSC-mmap risk and RLIMIT_RSS is a no-op on modern Linux.
//    Memory is bounded by real data only, via the cgroup below; if
//    no delegated cgroup is available the system OOM killer is the
//    backstop (it picks the largest RSS process, normally the leak).
//    Limits are deliberately
//    generous -- they stop runaway growth, they do not try to be a
//    precise per-tab quota (that needs a per-tab phantom process).
//  Nivel 1 (window): children try to move themselves into a delegated
//    cgroup v2 leaf cutefish-browser/win-<pid> inside the process's
//    current cgroup (per /proc/self/cgroup; requires a writable
//    delegated subtree, e.g. systemd Delegate=yes;
//    memory.max/memory.swap.max/memory.high set only when writable,
//    oom.group left default so the OOM killer can pick the offending
//    WebKit process and per-tab crash recovery handles it).
//    Permissions are NEVER escalated: if the
//    directory is not writable the child simply stays where it is.
//    The leaf is removed on exit. The supervisor also keeps a working
//    set (RSS) sampled from /proc for each registered child and logs
//    via stderr only (no UI, no IPC): consumption supervision.
//  WebKit-process recovery (respawn of dead WKWebProcesses, crash
//    counter per tab) already lives in BrowserWindow; Level 1 adds
//    nothing there.
//
// cutefish-webkit exposes WKMainRunLoop for embedders running their own
// loop: WKMainRunLoopGetDescriptor() becomes readable when WebKit (the
// default GMainContext) has work for the main thread, then
// WKMainRunLoopIterate() runs due work and returns seconds until it must
// run again (negative = wait on the descriptor). We watch that descriptor
// in the toolkit epoll loop and re-arm a one-shot timer from the return
// value, instead of polling GLib every 8 ms.
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <WebKit/WKMainRunLoop.h>
#include <WebKit/WKString.h>

#include "base/event_loop.h"
#include "base/paths.h"
#include "base/settings.h"
#include "ui/application.h"
#include "ui/theme.h"

#include "adblock.h"
#include "browser_window.h"
#include "sandbox_guard.h"

using namespace cutefish::ui;

namespace {

// Marker that turns a re-exec'd child into a single-window instance
// (and stops it from forking again or running the weekly ad-block
// update). Kept in argv so it survives execv() without new env vars.
const char* kChildFlag = "--cutefish-window-child";
const char* kInitialUrlFlag = "--initial-url";
// Window kind (see media_policy.h): absent = strict window (no WebRTC /
// camera / mic / WebGL), present = media window. Fixed for the life of
// the process, because preferences, sandbox paths and the injected
// script are all decided when the window's WKContext is built.
const char* kMediaFlag = "--cutefish-media-window";

// Self-executable path for execv(): /proc/self/exe when available
// (Linux/Wayland target), argv[0] as fallback.
std::string selfExecutable(const char* argv0)
{
    char buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        return buf;
    }
    return argv0 ? argv0 : "";
}


// ---------------------------------------------------------------------
// Nivel 2: hardening del proceso hijo (se aplica DESPUES del execv,
// en el propio hijo, antes de Application/WebKit). Todo es best-effort:
// si el kernel niega un límite, el proceso sigue sin él (nunca
// exit() por un límite opcional).
// ---------------------------------------------------------------------
void hardenWindowProcess()
{
    // PR_SET_NO_NEW_PRIVS: bloquea setuid/gain-privs futuros. No impide
    // los user-namespaces (el sandbox bubblewrap de WebKit los usa y
    // sigue funcionando; validar en la máquina Linux objetivo).
    ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);

    // RLIMIT_NOFILE: techo de descriptores. 4096 deja margen a varias
    // pestañas con swapchains DMA-BUF + fences + sockets IPC de WebKit
    // (1024 daría EMFILE) y aún corta fugas. Solo se baja, nunca se sube.
    {
        rlimit lim{};
        if (::getrlimit(RLIMIT_NOFILE, &lim) == 0 && lim.rlim_cur > 4096) {
            lim.rlim_cur = 4096;
            if (lim.rlim_max != RLIM_INFINITY && lim.rlim_max < lim.rlim_cur)
                lim.rlim_cur = lim.rlim_max;
            ::setrlimit(RLIMIT_NOFILE, &lim);
        }
    }
}

// ---------------------------------------------------------------------
// Nivel 1: cgroup v2 delegado (opcional, sin privilegios).
// Intenta crear y poblar cutefish-browser/win-<pid> dentro del
// cgroup actual (/proc/self/cgroup) y mover
// al proceso actual (cgroup.procs). Solo escribe lo que el kernel
// permite: sin Delegate=yes (systemd) casi todo fallará y el proceso
// se queda en su cgroup normal -- comportamiento correcto, sin pedir
// root ni sudo. Devuelve la ruta de la hoja si se logró entrar;
// "" si no. El llamador la borra al salir (atexit) con rmdir.
// ---------------------------------------------------------------------
std::string tryEnterCgroupV2()
{
    // Solo cgroups v2 unificados.
    struct stat st {};
    if (::stat("/sys/fs/cgroup/cgroup.controllers", &st) != 0)
        return {};

    // Cgroup actual (jerarquía unificada): último campo de la línea
    // "0::/user.slice/.../session-2.scope". La hoja se crea DENTRO de
    // él -- fuera de cgroupfs (p. ej. $XDG_RUNTIME_DIR) el kernel no
    // vería ningún cgroup. Sin delegación, mkdir/cgroup.procs fallan
    // y el proceso se queda en su cgroup normal (correcto).
    std::string current;
    {
        std::ifstream f("/proc/self/cgroup");
        std::string line;
        while (std::getline(f, line)) {
            if (line.rfind("0::", 0) == 0)
                current = line.substr(3);
        }
    }
    if (current.empty())
        current = "/";

    std::string base = "/sys/fs/cgroup" + current + "/cutefish-browser";
    if (current == "/")
        base = "/sys/fs/cgroup/cutefish-browser";
    std::string leaf = base + "/win-" + std::to_string(::getpid());
    ::mkdir(base.c_str(), 0755); // best-effort (puede existir)
    if (::mkdir(leaf.c_str(), 0755) != 0)
        return {};

    auto writeIfWritable = [](const std::string& path, const std::string& value) {
        std::ofstream f(path, std::ios::out | std::ios::trunc);
        if (f) f << value;
    };
    // memory.swap.max SIEMPRE antes que memory.max alto: cgroup v2
    // rechaza memory.max < memory.swap.max ya aplicado. Valores
    // (octetos): máx RAM 4 GiB (incluye web-processes del árbol),
    // swap 1 GiB, high (presión suave/reclaim) 3 GiB, Solo si son escribibles.
    writeIfWritable(leaf + "/memory.swap.max", "1073741824");   // 1 GiB
    writeIfWritable(leaf + "/memory.max", "4294967296");        // 4 GiB
    writeIfWritable(leaf + "/memory.high", "3221225472");       // 3 GiB
    // memory.oom.group se deja por defecto (0): si hay OOM, el
    // killer elige el web-process culpable y la recuperacion por
    // pestana (panel de crash) actua, en vez de perder la ventana entera.

    // Entrar en la hoja: escribir nuestro pid en cgroup.procs.
    {
        std::ofstream f(leaf + "/cgroup.procs", std::ios::out | std::ios::trunc);
        if (!f) {
            ::rmdir(leaf.c_str()); // no delegado: quedarse fuera, sin dejar hoja vacía
            return {};
        }
        f << ::getpid();
        if (!f) {
            ::rmdir(leaf.c_str());
            return {};
        }
    }
    return leaf;
}

void leaveCgroupV2(const std::string& leaf)
{
    if (leaf.empty())
        return;
    // Quitar límites/restricciones best-effort antes de rmdir, para
    // que la hoja vacía se pueda borrar (el kernel exige hoja vacía).
    auto writeIfWritable = [](const std::string& path, const std::string& value) {
        std::ofstream f(path, std::ios::out | std::ios::trunc);
        if (f) f << value;
    };
    writeIfWritable(leaf + "/memory.max", "max");
    writeIfWritable(leaf + "/memory.swap.max", "max");
    writeIfWritable(leaf + "/memory.high", "max");
    ::rmdir(leaf.c_str());
    // Intentar borrar el padre cutefish-browser si quedo vacio.
    std::string::size_type slash = leaf.rfind('/');
    if (slash != std::string::npos)
        ::rmdir(leaf.substr(0, slash).c_str());
}

// RSS residente (kB) desde /proc/<pid>/status VmRSS; -1 si no se puede.
long procRssKb(pid_t pid)
{
    std::ifstream f("/proc/" + std::to_string(pid) + "/status");
    if (!f) return -1;
    std::string line;
    while (std::getline(f, line))
        if (line.rfind("VmRSS:", 0) == 0) {
            long kb = -1;
            std::sscanf(line.c_str(), "VmRSS: %ld", &kb);
            return kb;
        }
    return -1;
}

// fork() + execv() a new browser-window process. Returns the child pid
// in the parent, or -1 on failure. The child replaces its inherited
// memory image with a fresh instance (fresh everything: no shared
// WKContext, ad-block registry, or downloaded-list state) that creates
// exactly one window for `url` (or the configured homepage when empty).
// `detached`: double-fork. The intermediate child exits at once (and is
// waited for here), so the window process is re-parented to the nearest
// subreaper -- the supervisor -- and nobody in the spawning window process
// has to reap it. (This replaces SIGCHLD=SIG_IGN, an IGNORED disposition
// that survives execve and would be inherited by WebKit's helpers, bwrap
// included, breaking their waitpid().)
pid_t spawnWindowProcess(const std::string& exe, const std::string& url, bool media = false,
                         bool detached = false)
{
    if (exe.empty())
        return -1;
    pid_t pid = ::fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        if (detached) {
            pid_t inner = ::fork();
            if (inner != 0)
                _exit(inner < 0 ? 127 : 0);
        }
        // Child: become the new window process. execv never returns on
        // success; on failure exit quietly (127) -- the parent reaps us.
        std::string target = url;
        std::vector<const char*> argv;
        argv.push_back(exe.c_str());
        argv.push_back(kChildFlag);
        if (media)
            argv.push_back(kMediaFlag);
        if (!target.empty()) {
            argv.push_back(kInitialUrlFlag);
            argv.push_back(target.c_str());
        }
        argv.push_back(nullptr);
        ::execv(exe.c_str(), const_cast<char* const*>(argv.data()));
        _exit(127);
    }
    if (detached) {
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? pid : -1;
    }
    return pid; // parent: supervisor tracks & reaps this pid
}

// Set by the supervisor's signal handler, acted on in its reap loop (a
// handler may not walk /proc or allocate).
volatile sig_atomic_t gTermSignal = 0;

// Send `sig` to every descendant of this process (windows spawned by
// windows, their bwrap and WebKit helpers): they are re-parented to the
// supervisor, which is a subreaper, but are no longer in its `children`.
void signalDescendants(int sig)
{
    const auto all = sandbox_guard::allProcesses();
    for (const auto& p : sandbox_guard::descendantsOf(::getpid(), all))
        ::kill(p.pid, sig);
}

BrowserSettings loadSettings()
{
    BrowserSettings settings;
    cutefish::base::Settings stored(cutefish::base::paths::cutefishConfig("cutefish-browser"));
    settings.homepage = stored.stringValue("homepage");
    settings.searchEngine = int(stored.intValue("searchEngine", 0));
    settings.javaScriptEnabled = stored.boolValue("javaScriptEnabled", true);
    settings.adBlockSources = stored.stringListValue("adBlockSources");
    settings.adBlockAutoUpdate = stored.boolValue("adBlockAutoUpdate", true);
    settings.adBlockLastUpdate = stored.intValue("adBlockLastUpdate", 0);
    settings.mediaDomains = stored.stringListValue("mediaDomains");
    settings.mediaDefaultDomains = stored.boolValue("mediaDefaultDomains", true);
    settings.webrtcIpPolicy = int(stored.intValue("webrtcIpPolicy", 0));
    return settings;
}

} // namespace

int main(int argc, char** argv)
{
    // --- Parse our own flags (before Application swallows argv) ------
    bool isWindowChild = false;
    bool isMediaWindow = false;
    std::string initialUrl;
    bool wantInitialUrl = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i] ? argv[i] : "";
        if (arg == kChildFlag) {
            isWindowChild = true;
        } else if (arg == kMediaFlag) {
            isMediaWindow = true;
        } else if (arg == kInitialUrlFlag) {
            wantInitialUrl = true;
        } else if (wantInitialUrl) {
            initialUrl = arg;
            wantInitialUrl = false;
        } else if (!arg.empty() && arg[0] != '-' && initialUrl.empty()) {
            initialUrl = arg; // first positional = initial URL (old CLI)
        }
    }
    const std::string exe = selfExecutable(argc > 0 ? argv[0] : nullptr);

    // --- Supervisor: own no window; fork/exec + reap children --------
    // A window child whose window closes simply exits; a crashed one
    // exits too. The supervisor never touches WebKit, so one window's
    // crash cannot wedge the others, and closing one window never
    // closes another. We quit when the last child is reaped (or was
    // never spawned). SIGINT/SIGTERM are forwarded to the group of
    // children so Ctrl+C in a terminal still shuts everything down.
    if (!isWindowChild) {
        // Adopt orphaned grandchildren (windows opened from windows use a
        // double fork): without this they would go to init and the
        // supervisor would exit while their windows are still open.
        ::prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0);
        static std::vector<pid_t> children;
        // Block in waitpid(-1) (no toolkit windows here to service).
        // "New Window" requests are produced inside a window child,
        // which forks its OWN child process for the new window; when
        // that window's parent exits, the grandchild is re-parented
        // to this supervisor and waitpid(-1) collects it too. The
        // loop therefore runs until waitpid fails with ECHILD (no
        // remaining descendants) -- NOT merely until the first child
        // exits, or closing the first window would strand/orphan a
        // still-open second window.
        auto sampleRss = [&] {
            for (pid_t pid : children) {
                long kb = procRssKb(pid);
                if (kb >= 0)
                    std::fprintf(stderr, "[cutefish-browser] win pid=%d rss=%ld KiB\n",
                                 int(pid), kb);
            }
            std::fflush(stderr);
        };
        int reapTicks = 0;
        bool forwarded = false;
        std::chrono::steady_clock::time_point forwardedAt;
        auto reapOne = [&]() -> bool {
            int status = 0;
            pid_t pid;
            // WNOHANG + poll cada ~2 s para intercalar la muestra de
            // RSS sin perder el reap (en vez de waitpid bloqueante).
            // Sigue hasta ECHILD: los nietos re-parentados cuentan.
            for (;;) {
                pid = ::waitpid(-1, &status, WNOHANG);
                if (pid > 0) {
                    for (auto it = children.begin(); it != children.end(); ++it)
                        if (*it == pid) { children.erase(it); break; }
                    return true;
                }
                if (pid < 0 && errno == EINTR)
                    continue;
                if (pid < 0 && errno == ECHILD)
                    return false; // no descendants left
                // pid==0: nadie salió aún; dormir y muestrear.
                if (gTermSignal && !forwarded) {
                    forwarded = true;
                    forwardedAt = std::chrono::steady_clock::now();
                    signalDescendants(gTermSignal);
                }
                if (forwarded && std::chrono::steady_clock::now() - forwardedAt > std::chrono::seconds(5))
                    signalDescendants(SIGKILL); // a window that ignores SIGTERM must not hang shutdown
                ::usleep(200000); // 200 ms
                if (++reapTicks >= 10) { // ~2 s
                    reapTicks = 0;
                    sampleRss();
                }
            }
        };

        // Spawn the first window, then supervise until all are gone.
        // If this process was launched to show a window, spawn exactly
        // one child and wait for it (and any siblings it spawns are
        // ITS children, re-parented here when it exits -- waitpid(-1)
        // still collects them).
        pid_t first = spawnWindowProcess(exe, initialUrl, isMediaWindow);
        if (first < 0)
            return 1;
        children.push_back(first);
        // Nivel 1 (supervision): muestra de RSS por hijo desde /proc,
        // solo log por stderr (sin UI ni IPC). No mata a nadie: un
        // consumo alto es frecuentemente legítimo (vídeo, WebGL futuro).
        // El cgroup (memory.max) es el mecanismo que realmente limita.
        sampleRss();
        // Forward termination to children so terminal Ctrl+C works
        // even though we're blocked in waitpid.
        struct sigaction sa {};
        sa.sa_handler = [](int sig) { gTermSignal = sig; };
        ::sigaction(SIGINT, &sa, nullptr);
        ::sigaction(SIGTERM, &sa, nullptr);
        while (reapOne()) {
        }
        return 0;
    }

    // --- Window child: exactly one window, in its own process -------
    // Sibling windows are spawned with a double fork (spawnWindowProcess,
    // detached = true) and adopted by the supervisor, so SIGCHLD keeps its
    // default disposition here: an ignored one would be inherited across
    // execve by bwrap and WebKit's helpers.
    // Bubblewrap enforcement: drop environment that weakens the sandbox
    // BEFORE WebKit reads it (see sandbox_guard.h).
    sandbox_guard::scrubEnvironment();
    // Nivel 2 + Nivel 1: endurecer ANTES de Application/WebKit.
    // Ambos best-effort; nunca abortan el arranque.
    hardenWindowProcess();
    std::string cgroupLeaf = tryEnterCgroupV2();
    static std::string sCgroupLeaf; // atexit() takes a plain function pointer
    sCgroupLeaf = cgroupLeaf;
    if (!sCgroupLeaf.empty())
        std::atexit([] { leaveCgroupV2(sCgroupLeaf); });
    Application application(argc, argv, Application::Platform::Wayland);
    application.setApplicationId("cutefish-browser");

    // WKMainRunLoopGetDescriptor() asserts that the WTF main RunLoop exists, and
    // that is only created by the first WebKit API object (API::Object ->
    // InitializeWebKit2). Nothing has been created yet at this point, so make
    // one now; calling the function first aborts with SIGABRT.
    WKRelease(WKStringCreateWithUTF8CString(""));

    // WKMainRunLoop <-> toolkit loop bridge (see header comment).
    auto* loop = &application.loop();
    int descriptor = WKMainRunLoopGetDescriptor();
    int timerId = 0;
    // stopTimer() inside the timer's own callback is a no-op in the
    // toolkit loop (the entry is already gone), so clearing `timerId`
    // in the callback before re-entering iterate() is safe either way.
    std::function<void()> iterate = [&] {
        if (timerId) {
            int stale = timerId;
            timerId = 0;
            loop->stopTimer(stale);
        }
        double delay = WKMainRunLoopIterate();
        if (delay >= 0) {
            auto ms = std::chrono::milliseconds(
                static_cast<long long>(std::max(1.0, std::min(delay * 1000.0, 1000.0))));
            timerId = loop->startTimer(ms, false, [&] {
                timerId = 0;
                iterate();
            });
        }
    };
    if (descriptor >= 0) {
        loop->watch(descriptor, EPOLLIN, [&iterate](uint32_t) { iterate(); });
        loop->post([&iterate] { iterate(); }); // pending before first wakeup
    }

    BrowserSettings settings = loadSettings();
    if (settings.adBlockSources.empty())
        settings.adBlockSources = defaultAdBlockSources();
    // NOTE: no weekly ad-block auto-update here. In the multiprocess
    // design every window is its own process; if each ran the updater
    // we'd get N concurrent curl fetches racing the same cache file.
    // The supervisor process also spawns no toolkit loop for it, so the
    // update runs only from Settings -> "Update now" inside a window,
    // which hot-swaps that window's controller (registry is per
    // process). Trade-off accepted for true per-window isolation.

    // This process owns exactly ONE window.
    std::unique_ptr<BrowserWindow> window =
        std::unique_ptr<BrowserWindow>(BrowserWindow::createWindow(settings, initialUrl, isMediaWindow));
    // createWindow() delegates to newWindowHandler when set -- it is
    // NOT set yet in a fresh child process, so this is a plain
    // `new BrowserWindow`, owned solely by `window` above.
    if (!window)
        return 0;

    window->onWindowClosed = [&application](BrowserWindow*) {
        // Our only window closed: destroy it (destructor wipes this
        // instance's ephemeral data) and exit; the supervisor reaps us.
        application.quit();
    };

    // "New Window" (menu, Ctrl+N-style paths, window.open targets that
    // ask for a window): fork()+execv() a SIBLING process, never a
    // second BrowserWindow in this process. This child's own window
    // keeps running untouched; the new window gets a fresh process --
    // fresh settings load included.
    BrowserWindow::newWindowHandler =
        [&exe](const BrowserSettings&, const std::string& url) -> BrowserWindow* {
        spawnWindowProcess(exe, url, false, true); // "New Window" is always a strict window
        return nullptr; // new window lives in its own process, not here
    };
    // Cross-mode navigation (strict window -> allowlisted site, or media
    // window -> anything else) is re-routed to a window of the right kind.
    BrowserWindow::routeToWindowHandler =
        [&exe](const std::string& url, bool media) { spawnWindowProcess(exe, url, media, true); };

    window->show();
    int rc = application.run();
    // Exit status 3 = the bubblewrap sandbox could not be confirmed.
    const bool sandboxFailed = !window->sandboxError().empty();
    // Explicit teardown before exit so the ephemeral wipe runs here,
    // in this process, while its WebKit loop is still alive.
    window.reset();
    return sandboxFailed ? 3 : rc;
}
