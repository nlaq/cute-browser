#pragma once

// Small helpers for the WebKit C API plus the few persisted settings.
// Nothing here stores browsing data: no history, cookies, storage, form
// data, passwords or download records are ever written by this browser.

#include <cstdint>
#include <string>
#include <vector>

#include <WebKit/WKBase.h>
#include <WebKit/WKString.h>
#include <WebKit/WKType.h> // WKRetain/WKRelease
#include <WebKit/WKURL.h>

namespace webkit_util {

// Release a +1 reference (e.g. from WKStringCreateWithUTF8CString).
template<typename T>
inline void release(T ref)
{
    if (ref)
        WKRelease(ref);
}

inline std::string toStdString(WKStringRef ref)
{
    if (!ref)
        return {};
    const size_t size = WKStringGetMaximumUTF8CStringSize(ref);
    if (!size)
        return {};
    std::string out(size, '\0');
    const size_t written = WKStringGetUTF8CString(ref, out.data(), size);
    if (written)
        out.resize(written - 1); // trailing NUL
    return out;
}

inline std::string toStdString(WKURLRef ref)
{
    if (!ref)
        return {};
    WKStringRef copy = WKURLCopyString(ref); // +1, released below
    std::string out = toStdString(copy);
    release(copy);
    return out;
}

inline WKStringRef wkString(const std::string& value)
{
    return WKStringCreateWithUTF8CString(value.c_str());
}

inline WKURLRef wkUrl(const std::string& value)
{
    return WKURLCreateWithUTF8CString(value.c_str());
}

} // namespace webkit_util

// The only settings that are persisted (cutefishConfig("cutefish-browser")):
// homepage, search engine and whether JavaScript runs. Deliberately no
// history, cookies, passwords, form data or download list.
struct BrowserSettings {
    std::string homepage;              // empty = blank new tab
    int searchEngine = 0;              // index into searchEngineTemplate()
    bool javaScriptEnabled = true;
    // Ad-blocking lists: https source URLs + auto-update toggle +
    // last successful update (epoch seconds). The fetched rules are
    // cached separately (adblock.cpp); never any browsing data.
    std::vector<std::string> adBlockSources;
    bool adBlockAutoUpdate = true;
    int64_t adBlockLastUpdate = 0;
    // Media windows (WebRTC/camera/mic/WebGL; see media_policy.h): only
    // the allowlist is stored -- user-added domains plus whether the
    // built-in default list applies -- and the WebRTC ICE policy
    // (0 = default, host candidates mDNS-obfuscated; 1 = relay only,
    // hides your IP from peers but needs a TURN server to connect).
    // Still no browsing data.
    std::vector<std::string> mediaDomains;
    bool mediaDefaultDomains = true;
    int webrtcIpPolicy = 0;

    static const char* searchEngineTemplate(int index)
    {
        static const char* templates[] = {
            "https://duckduckgo.com/?q=%s",
            "https://www.google.com/search?q=%s",
            "https://www.bing.com/search?q=%s",
        };
        if (index < 0 || index >= 3)
            index = 0;
        return templates[index];
    }
};

inline std::string urlEncodeComponent(const std::string& value)
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : value) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~')
            out += char(c);
        else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0xF];
        }
    }
    return out;
}

// Turn address-bar text into a URL: explicit schemes pass through, a
// host-like string gets https://, anything else is a search.
inline std::string normalizeAddress(const std::string& raw, const BrowserSettings& settings)
{
    std::string text = raw;
    const size_t b = text.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return "about:blank";
    const size_t e = text.find_last_not_of(" \t\r\n");
    text = text.substr(b, e - b + 1);

    const size_t schemeEnd = text.find("://");
    if (schemeEnd != std::string::npos && schemeEnd > 0) {
        std::string scheme = text.substr(0, schemeEnd);
        for (char& c : scheme)
            c = char(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        if (scheme == "http" || scheme == "https" || scheme == "file" || scheme == "ftp")
            return text;
    }
    if (text.rfind("about:", 0) == 0 || text.rfind("data:", 0) == 0 ||
        text.rfind("blob:", 0) == 0)
        return text;
    // javascript: is never run from the address bar (classic self-XSS paste
    // trick). It falls through and becomes an ordinary search query below.

    const bool hasSpace = text.find_first_of(" \t") != std::string::npos;
    // Look only at the authority part (before any path/query/fragment). A
    // colon makes it host-like only as host:port ("localhost:3000",
    // "example.com:8080/x", "[::1]:80"); "site:example.com" is a search.
    const std::string authority = text.substr(0, text.find_first_of("/?#"));
    bool hostLike = false;
    if (!hasSpace) {
        const size_t colon = authority.rfind(':');
        const bool bracketed = !authority.empty() && authority.front() == '[';
        if (bracketed) {
            hostLike = authority.find(']') != std::string::npos;
        } else if (colon == std::string::npos) {
            hostLike = authority.find('.') != std::string::npos || authority == "localhost";
        } else {
            const std::string port = authority.substr(colon + 1);
            const std::string host = authority.substr(0, colon);
            hostLike = !host.empty() && !port.empty() &&
                       port.find_first_not_of("0123456789") == std::string::npos &&
                       (host.find('.') != std::string::npos || host == "localhost");
        }
    }
    if (hostLike)
        return "https://" + text;

    std::string tpl = BrowserSettings::searchEngineTemplate(settings.searchEngine);
    const std::string needle = "%s";
    const size_t pos = tpl.find(needle);
    if (pos != std::string::npos)
        tpl.replace(pos, needle.size(), urlEncodeComponent(text));
    return tpl;
}
