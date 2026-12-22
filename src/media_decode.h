#pragma once
// Hardware video decode setup for the (sandboxed) web process.
//
// What the sandbox already gives us: cutefish-webkit's BubblewrapLauncher
// (bindV4l / bindOpenGL / the /sys/dev, /sys/devices, /sys/class read-only
// binds) mounts /dev/video*, /dev/media*, /dev/v4l-subdev*, /dev/dri and the
// sysfs char-device map into EVERY web process. No bwrap wrapper script is
// needed, and none should be used: the fork bakes BWRAP_EXECUTABLE at
// configure time (no WEBKIT_BWRAP_PATH override), WebKit passes its options
// through an --args fd rather than argv, and replacing bwrap would put an
// unverified program on the sandbox boundary that sandbox_guard.h checks.
//
// What is left for the browser: make the GStreamer/VA-API stack pick the
// right driver inside that sandbox, and say clearly (stderr) when no decoder
// device is visible so a silent software fallback is diagnosable.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace media_decode {

inline void reportCodecs();

struct V4l2Node {
    std::string devnode; // /dev/videoN
    std::string name;    // driver-provided name from sysfs (no device is opened)
};

// Reads /sys/class/video4linux only; never opens a device node, so it cannot
// disturb a camera.
inline std::vector<V4l2Node> listVideoNodes()
{
    namespace fs = std::filesystem;
    std::vector<V4l2Node> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/sys/class/video4linux", ec)) {
        std::ifstream f(e.path() / "name");
        std::string name;
        std::getline(f, name);
        out.push_back({"/dev/" + e.path().filename().string(), name});
    }
    return out;
}

// libva loads "<name>_drv_video.so" for LIBVA_DRIVER_NAME=<name>. Returns the
// <name> of the first installed driver whose file name contains one of
// `wanted` (in order of preference), searching the usual driver directories
// (or LIBVA_DRIVERS_PATH). Empty when none is installed.
inline std::string findInstalledDriver(const std::vector<std::string>& wanted)
{
    namespace fs = std::filesystem;
    std::vector<std::string> dirs;
    if (const char* p = std::getenv("LIBVA_DRIVERS_PATH"); p && *p) {
        std::string all = p;
        size_t b = 0;
        while (b <= all.size()) {
            size_t e = all.find(':', b);
            if (e == std::string::npos) e = all.size();
            if (e > b) dirs.push_back(all.substr(b, e - b));
            b = e + 1;
        }
    } else {
        dirs = {"/usr/lib64/dri", "/usr/lib/dri", "/usr/lib/aarch64-linux-gnu/dri",
                "/usr/lib/x86_64-linux-gnu/dri"};
    }
    static const std::string suffix = "_drv_video.so";
    for (const auto& w : wanted) {
        for (const auto& d : dirs) {
            std::error_code ec;
            for (const auto& e : fs::directory_iterator(d, ec)) {
                const std::string f = e.path().filename().string();
                if (f.size() > suffix.size() && f.compare(f.size() - suffix.size(), suffix.size(), suffix) == 0 &&
                    f.find(w) != std::string::npos)
                    return f.substr(0, f.size() - suffix.size());
            }
        }
    }
    return {};
}

// Call once, BEFORE the WebKit context starts its first process (children
// inherit the environment; the sandbox does not clear it).
// Driver selection, in order (a LIBVA_DRIVER_NAME you already set always wins):
//  1. CUTEFISH_VAAPI_DRIVER=<name>
//  2. -DCUTEFISH_VAAPI_DRIVER_NAME at build time
//  3. auto-detect, only when V4L2 nodes exist: an installed "*asahi*" driver
//     first, then "*v4l2_request*" (libva-v4l2-request, whose documented
//     name is LIBVA_DRIVER_NAME=v4l2_request).
inline void configure()
{
    const auto nodes = listVideoNodes();
    if (!std::getenv("LIBVA_DRIVER_NAME")) {
        std::string chosen;
        if (const char* drv = std::getenv("CUTEFISH_VAAPI_DRIVER"); drv && *drv)
            chosen = drv;
#ifdef CUTEFISH_VAAPI_DRIVER_NAME
        else
            chosen = CUTEFISH_VAAPI_DRIVER_NAME;
#else
        else if (!nodes.empty())
            chosen = findInstalledDriver({"asahi", "v4l2_request"});
#endif
        if (!chosen.empty()) {
            ::setenv("LIBVA_DRIVER_NAME", chosen.c_str(), 0);
            std::fprintf(stderr, "[cutefish-browser] VA-API driver: %s\n", chosen.c_str());
        } else if (!nodes.empty()) {
            std::fprintf(stderr, "[cutefish-browser] no asahi/v4l2_request VA-API driver found; "
                                 "libva will use its default (set CUTEFISH_VAAPI_DRIVER to override).\n");
        }
    }
    if (const char* p = std::getenv("LIBVA_DRIVERS_PATH"); p && *p &&
        std::string(p).rfind("/usr/", 0) != 0)
        std::fprintf(stderr, "[cutefish-browser] LIBVA_DRIVERS_PATH=%s is outside /usr and "
                             "will not be visible inside the web-process sandbox.\n", p);

    reportCodecs();
    if (nodes.empty()) {
        std::fprintf(stderr, "[cutefish-browser] no /dev/video* nodes: video decode will be software.\n");
        return;
    }
    std::fprintf(stderr, "[cutefish-browser] V4L2 nodes present (the engine mounts only memory-to-memory decoder nodes into the web sandbox, unless CUTEFISH_V4L2_BIND_ALL is set):");
    for (const auto& n : nodes)
        std::fprintf(stderr, " %s(%s)", n.devnode.c_str(), n.name.c_str());
    std::fprintf(stderr, "\n");
}

// Opt-in (CUTEFISH_CODEC_REPORT=1): which video/audio decoders GStreamer has.
// Fedora ships no H.264 / AAC decoders (patents), so <video> with an .mp4
// fails while WebM/VP9 plays; this says so instead of leaving a blank player.
inline void reportCodecs()
{
    const char* on = std::getenv("CUTEFISH_CODEC_REPORT");
    if (!on || std::string(on) != "1")
        return;
    std::string all;
    if (FILE* p = ::popen("gst-inspect-1.0 2>/dev/null", "r")) {
        char buf[4096];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, p)) > 0)
            all.append(buf, n);
        ::pclose(p);
    }
    if (all.empty()) {
        std::fprintf(stderr, "[cutefish-browser] gst-inspect-1.0 not available: cannot report codecs.\n");
        return;
    }
    struct Codec { const char* label; std::vector<std::string> elements; const char* hint; };
    const std::vector<Codec> codecs = {
        {"H.264", {"avdec_h264", "vah264dec", "openh264dec"}, "install gstreamer1-plugin-libav and gstreamer1-plugins-bad-freeworld (RPM Fusion)"},
        {"AAC", {"avdec_aac", "faad", "fdkaacdec"}, "install gstreamer1-plugin-libav (RPM Fusion)"},
        {"VP9", {"vavp9dec", "vp9dec", "avdec_vp9"}, "install gstreamer1-plugins-good / gstreamer1-plugin-libav"},
        {"AV1", {"vaav1dec", "dav1ddec", "av1dec", "avdec_libdav1d"}, "install gstreamer1-plugins-bad-free (dav1d)"},
        {"Opus", {"opusdec"}, "install gstreamer1-plugins-base"},
    };
    for (const auto& c : codecs) {
        std::string found;
        for (const auto& e : c.elements)
            if (all.find(": " + e + ":") != std::string::npos || all.find(" " + e + ":") != std::string::npos) {
                found = e;
                break;
            }
        if (found.empty())
            std::fprintf(stderr, "[cutefish-browser] no %s decoder: %s.\n", c.label, c.hint);
        else
            std::fprintf(stderr, "[cutefish-browser] %s decoder: %s\n", c.label, found.c_str());
    }
}

} // namespace media_decode
