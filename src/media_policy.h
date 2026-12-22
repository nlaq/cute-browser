#pragma once
// Per-window media mode: WebRTC / camera / mic / WebGL are only live in a
// "media window", and a media window only ever shows allowlisted sites.
//
// Why a whole window (= OS process, see main.cpp) and not a per-page
// toggle: WKPreferences, the sandbox allowlist, the injected privacy
// script and the WebKit processes are all fixed when the window's
// WKContext is built. Switching them live is unreliable, and a shared
// process would let a strict tab and a call tab share GPU/camera access.
// So the rule is simply:
//
//   strict window : WebRTC off, getUserMedia off, WebGL off (default).
//   media window  : those on, but top-level navigation is restricted to
//                   the allowlist (default list + user-added domains).
//
// Navigation crossing the boundary is not blocked, it is re-routed to a
// window of the right kind (see BrowserWindow::navDecideAction): a strict
// window that navigates to an allowlisted site opens a media window for
// it, and a media window that leaves the allowlist opens a strict window.

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

#include "webkit_util.h"

namespace media_policy {

// Defaults are deliberately few and well-known call services. Users add
// their own (self-hosted Jitsi, BigBlueButton, ...) in Settings.
// Matching is by domain suffix, so "zoom.us" covers "us02web.zoom.us".
inline std::vector<std::string> defaultMediaDomains()
{
    return {
        "meet.jit.si", "8x8.vc",              // Jitsi
        "zoom.us", "zoom.com",                // Zoom web client
        "meet.google.com",                    // Google Meet
        "teams.microsoft.com", "teams.live.com",
        "whereby.com",
        "webex.com",
        // Sign-in hosts of the services above. Windows don't share cookies
        // (one process each), so a login that bounced out to a strict window
        // could never hand its session back to the call. Being on this list
        // only keeps the login INSIDE the media window; camera/mic still
        // need the live prompt, as everywhere.
        "accounts.google.com", "login.microsoftonline.com", "login.live.com",
    };
}

inline std::string lowerAsciiCopy(std::string s)
{
    for (char& c : s)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Lowercased host of an http(s) URL, or "" for anything else. Userinfo
// ("https://evil.com@good.com/") is stripped so the *real* host decides.
// Only https is accepted, plus http for localhost (self-hosted testing).
inline std::string hostOfUrl(const std::string& url)
{
    size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos)
        return {};
    std::string scheme = lowerAsciiCopy(url.substr(0, schemeEnd));
    size_t start = schemeEnd + 3;
    size_t end = url.find_first_of("/?#", start);
    std::string authority = url.substr(start, end == std::string::npos ? std::string::npos : end - start);
    size_t at = authority.rfind('@');
    if (at != std::string::npos)
        authority = authority.substr(at + 1);
    if (!authority.empty() && authority.front() == '[') // IPv6 literal: never allowlisted
        return {};
    size_t colon = authority.find(':');
    if (colon != std::string::npos)
        authority = authority.substr(0, colon);
    std::string host = lowerAsciiCopy(authority);
    if (!host.empty() && host.back() == '.')
        host.pop_back();
    if (host.empty())
        return {};
    if (scheme == "https")
        return host;
    if (scheme == "http" && (host == "localhost" || host == "127.0.0.1"))
        return host;
    return {};
}

inline bool hostMatchesDomain(const std::string& host, const std::string& domain)
{
    if (host.empty() || domain.empty())
        return false;
    if (host == domain)
        return true;
    return host.size() > domain.size() + 1 &&
           host.compare(host.size() - domain.size(), domain.size(), domain) == 0 &&
           host[host.size() - domain.size() - 1] == '.';
}

// Turn user input ("https://Meet.Example.org/room", "*.example.org") into a
// bare domain, or "" if it is not a plausible hostname.
inline std::string normalizeDomainEntry(const std::string& raw)
{
    std::string s = raw;
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos)
        return {};
    size_t b = s.find_last_not_of(" \t\r\n");
    s = lowerAsciiCopy(s.substr(a, b - a + 1));
    size_t scheme = s.find("://");
    if (scheme != std::string::npos)
        s = s.substr(scheme + 3);
    size_t cut = s.find_first_of("/?#:");
    if (cut != std::string::npos)
        s = s.substr(0, cut);
    if (s.rfind("*.", 0) == 0)
        s = s.substr(2);
    if (s.empty() || s.size() > 253 || s.front() == '.' || s.back() == '.')
        return {};
    bool dot = false;
    for (char c : s) {
        if (c == '.') dot = true;
        else if (!(std::islower(static_cast<unsigned char>(c)) ||
                   std::isdigit(static_cast<unsigned char>(c)) || c == '-'))
            return {};
    }
    // A single label ("com") would allowlist a whole TLD; allow "localhost" only.
    if (!dot && s != "localhost")
        return {};
    return s;
}

// "a.example.org; https://b.example.org/x" -> {"a.example.org","b.example.org"}
// (separators: ';' or newline; invalid entries and duplicates are dropped).
inline std::vector<std::string> parseDomainList(const std::string& text)
{
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&] {
        std::string d = normalizeDomainEntry(cur);
        cur.clear();
        if (!d.empty() && std::find(out.begin(), out.end(), d) == out.end())
            out.push_back(d);
    };
    for (char c : text) {
        if (c == ';' || c == '\n') flush();
        else cur += c;
    }
    flush();
    return out;
}

inline std::string joinDomainList(const std::vector<std::string>& list)
{
    std::string out;
    for (const auto& d : list) {
        if (!out.empty()) out += "; ";
        out += d;
    }
    return out;
}

inline bool isMediaHost(const std::string& host, const BrowserSettings& settings)
{
    if (host.empty())
        return false;
    if (settings.mediaDefaultDomains)
        for (const auto& d : defaultMediaDomains())
            if (hostMatchesDomain(host, d))
                return true;
    for (const auto& d : settings.mediaDomains)
        if (hostMatchesDomain(host, d))
            return true;
    return false;
}

inline bool isMediaUrl(const std::string& url, const BrowserSettings& settings)
{
    return isMediaHost(hostOfUrl(url), settings);
}

} // namespace media_policy
