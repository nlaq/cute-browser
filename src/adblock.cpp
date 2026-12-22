#include "adblock.h"

#include <algorithm>
#include <cstdlib>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <curl/curl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <unistd.h>
#include <utility>

#include <WebKit/WKString.h>
#include <WebKit/WKUserContentControllerRef.h>
#include <WebKit/WKUserContentExtensionStoreRef.h>

#include "base/json.h"
#include "base/paths.h"
#include "base/process.h"
#include "base/thread_pool.h"
#include "webkit_util.h"

// WebKit content-rule-list format notes (why the rules below look the way
// they do -- the first version of this file produced lists WebKit rejects):
//  * "url-filter" is a restricted regex with NO alternation: '|' is not
//    allowed, so ONE host (or one pattern) per rule, never "a|b|c".
//  * Host rules use the standard Safari form
//        ^[^:]+:(//)?([^/]+\.)?HOST[/:]
//    which matches HOST and any subdomain, and nothing that merely
//    contains the text (so "t.co" no longer matches "microsoft.com").
//  * Valid "resource-type" names: document, image, style-sheet, script,
//    font, raw, svg-document, media, popup (newer: ping, fetch). XHR/fetch
//    are "raw"; "xmlhttprequest" is NOT a valid type. Only long-standing
//    names are used here so one unknown name cannot invalidate the list.
//  * WebKit compiles the whole list or nothing, so a list is only cached
//    after a window has compiled it successfully (see updateAdBlockLists).
// The cap is WebKit's 150000 rules per list.

namespace {

using webkit_util::release;
using webkit_util::wkString;

constexpr size_t kMaxConvertedRules = 100000;
constexpr size_t kMaxCosmeticSelectors = 3000;
constexpr size_t kMaxCollapseHosts = 5000;
constexpr size_t kMaxDomainCosmeticSelectors = 8000; // all sites together
constexpr size_t kMaxDomainCosmeticDomains = 3000;
constexpr size_t kMaxSelectorsPerDomain = 80;
const char* kDefaultTypes = "[\"image\",\"style-sheet\",\"script\",\"font\",\"raw\",\"media\"]";

std::string trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

bool looksLikeHost(const std::string& s)
{
    if (s.empty() || s.size() > 253) return false;
    if (s.front() == '.' || s.back() == '.') return false;
    bool dot = false;
    for (char c : s) {
        if (c == '.') dot = true;
        else if (!(std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) || c == '-'))
            return false; // lowercase expected; callers lowercase first
    }
    return dot;
}

std::string lowerAscii(std::string s)
{
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string jsonEscape(const std::string& s)
{
    std::string out;
    for (char c : s) {
        if (c == '\\' || c == '"') out += '\\';
        out += c;
    }
    return out;
}

// One block rule for HOST (and its subdomains). `typesJson` is a JSON array.
std::string hostRule(const std::string& host, const std::string& typesJson, bool thirdPartyOnly)
{
    std::string re = "^[^:]+:(//)?([^/]+\\.)?";
    for (char c : host) {
        if (c == '.') re += "\\.";
        else re += c;
    }
    re += "[/:]";
    std::string r = "{\"trigger\":{\"url-filter\":\"" + jsonEscape(re) +
                    "\",\"resource-type\":" + typesJson;
    if (thirdPartyOnly) r += ",\"load-type\":[\"third-party\"]";
    r += "},\"action\":{\"type\":\"block\"}}";
    return r;
}

// One block rule for a plain (single, alternation-free) URL pattern.
std::string patternRule(const std::string& regex, const std::string& typesJson)
{
    return "{\"trigger\":{\"url-filter\":\"" + jsonEscape(regex) +
           "\",\"resource-type\":" + typesJson + "},\"action\":{\"type\":\"block\"}}";
}

// Blocking a request leaves its element behind (an <iframe>, <img> or an ad
// container) as blank space. These rules hide such elements: one rule per
// batch of hosts, matching elements whose source points at a blocked host,
// and one per batch of plain cosmetic selectors.
std::string displayNoneRule(const std::string& selector)
{
    return "{\"trigger\":{\"url-filter\":\".*\"},\"action\":{\"type\":\"css-display-none\","
           "\"selector\":\"" + jsonEscape(selector) + "\"}}";
}

// CUTEFISH_NO_COSMETIC=1 leaves the element-hiding rules out (diagnosis).
bool cosmeticDisabled()
{
    static const bool off = std::getenv("CUTEFISH_NO_COSMETIC") != nullptr;
    return off;
}

void appendCollapseRules(const std::vector<std::string>& hosts, std::vector<std::string>& out)
{
    if (cosmeticDisabled())
        return;
    constexpr size_t kBatch = 20;
    for (size_t i = 0; i < hosts.size(); i += kBatch) {
        std::string selector;
        for (size_t j = i; j < hosts.size() && j < i + kBatch; ++j) {
            const std::string& h = hosts[j]; // looksLikeHost(): letters, digits, '.', '-' only
            if (!selector.empty()) selector += ',';
            selector += "iframe[src*='" + h + "'],img[src*='" + h + "'],embed[src*='" + h +
                        "'],object[data*='" + h + "']";
        }
        out.push_back(displayNoneRule(selector));
    }
}

// A cosmetic selector from a filter list that is safe to hand to WebKit as
// is: tags, #ids, .classes, [attr] / [attr=v] / [attr^=v] / [attr*=v] /
// [attr$=v], and the descendant, child and comma combinators. Anything with a
// pseudo-class (":has-text", ":-abp-", ...) is refused: one invalid selector
// would make WebKit reject the whole rule list.
bool plainCosmeticSelector(const std::string& sel)
{
    if (sel.empty() || sel.size() > 200)
        return false;
    int bracket = 0;
    char quote = 0;
    for (char c : sel) {
        if (quote) {
            if (c == quote) quote = 0;
            else if (c == '\\' || c == '{' || c == '}' || c == '\n') return false;
            continue;
        }
        if (c == '"' || c == '\'') { if (!bracket) return false; quote = c; continue; }
        if (c == '[') { ++bracket; continue; }
        if (c == ']') { if (--bracket < 0) return false; continue; }
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == '#' ||
                        c == '*' || c == '^' || c == '$' || c == '=' || c == '|' || c == '~' || c == '>' ||
                        c == ' ' || c == ',' || c == '+';
        if (!ok) return false; // ':' and everything else
    }
    return !quote && bracket == 0;
}

void appendCosmeticRules(const std::vector<std::string>& selectors, std::vector<std::string>& out)
{
    if (cosmeticDisabled())
        return;
    constexpr size_t kBatch = 40;
    for (size_t i = 0; i < selectors.size(); i += kBatch) {
        std::string joined;
        for (size_t j = i; j < selectors.size() && j < i + kBatch; ++j) {
            if (!joined.empty()) joined += ',';
            joined += selectors[j];
        }
        out.push_back(displayNoneRule(joined));
    }
}

// Site-specific element hiding ("verge.com##.ad-slot"): one rule per batch of
// a site's selectors, limited to that site (and its subdomains) with
// if-domain so the selectors never cost anything on other pages.
void appendDomainCosmeticRules(const std::map<std::string, std::vector<std::string>>& bySite, std::vector<std::string>& out)
{
    if (cosmeticDisabled())
        return;
    constexpr size_t kBatch = 40;
    for (const auto& [site, selectors] : bySite) {
        for (size_t i = 0; i < selectors.size(); i += kBatch) {
            std::string joined;
            for (size_t j = i; j < selectors.size() && j < i + kBatch; ++j) {
                if (!joined.empty()) joined += ',';
                joined += selectors[j];
            }
            out.push_back("{\"trigger\":{\"url-filter\":\".*\",\"if-domain\":[\"*" + jsonEscape(site) +
                          "\"]},\"action\":{\"type\":\"css-display-none\",\"selector\":\"" + jsonEscape(joined) + "\"}}");
        }
    }
}

// "a.com,b.org##selector": the plain site names before "##", or false when
// the rule has exclusions (~), wildcards or entities (google.*), or is not
// a cosmetic rule at all.
bool parseDomainCosmetic(const std::string& line, std::vector<std::string>& sites, std::string& selector)
{
    const size_t pos = line.find("##");
    if (pos == std::string::npos || pos == 0)
        return false;
    const std::string head = line.substr(0, pos);
    if (head.find_first_of("~*/|$@ ") != std::string::npos)
        return false;
    selector = trim(line.substr(pos + 2));
    if (!plainCosmeticSelector(selector))
        return false;
    std::istringstream ss(head);
    std::string d;
    sites.clear();
    while (std::getline(ss, d, ',')) {
        d = lowerAscii(trim(d));
        if (!looksLikeHost(d))
            return false;
        sites.push_back(d);
    }
    return !sites.empty();
}

// The bundled offline fallback, built once from the domain lists below.
const std::string& bundled()
{
    static const std::string rules = [] {
        const char* adTypes = "[\"script\",\"image\",\"raw\"]";
        const char* trackerTypes = "[\"script\",\"image\"]";
        const std::vector<std::string> ads = {
            "doubleclick.net", "googlesyndication.com", "googleadservices.com",
            "amazon-adsystem.com", "adnxs.com", "taboola.com", "outbrain.com", "criteo.com",
            "pubmatic.com", "rubiconproject.com", "smartadserver.com", "adsymptotic.com",
            "adservice.google.com", "scorecardresearch.com", "quantserve.com", "quantcount.com",
            "omtrdc.net", "2mdn.net", "adnow.com", "propellerads.com", "popads.net",
            "buysellads.com", "adsafeprotected.com", "moatads.com", "adsrvr.org",
            "tracking.exelator.com", "bluekai.com", "krxd.net", "demdex.net", "everesttech.net",
            "dpm.doleoha.com",
        };
        const std::vector<std::string> trackers = {
            "google-analytics.com", "googletagmanager.com", "analytics.twitter.com",
            "connect.facebook.net", "static.ads-twitter.com", "bat.bing.com", "clarity.ms",
            "hotjar.com", "fullstory.com", "mixpanel.com", "segment.com", "segment.io",
            "amplitude.com", "mouseflow.com", "smartlook.com",
        };
        std::string out = "[";
        bool first = true;
        auto add = [&](const std::string& rule) {
            if (!first) out += ',';
            out += rule;
            first = false;
        };
        for (const auto& h : ads) add(hostRule(h, adTypes, false));
        for (const auto& h : trackers) add(hostRule(h, trackerTypes, false));
        // Path/substring patterns: one rule each (no alternation), scripts only.
        add(patternRule("\\.ads\\.", "[\"script\"]"));
        add(patternRule("/ads/", "[\"script\"]"));
        add(patternRule("ad-banner", "[\"script\"]"));
        add(patternRule("banner.*300x250", "[\"script\"]"));
        add(patternRule("banner.*728x90", "[\"script\"]"));
        // Cosmetic: hide what the blocked requests leave behind.
        std::vector<std::string> collapse;
        appendCollapseRules(ads, collapse);
        appendCollapseRules(trackers, collapse);
        appendCosmeticRules({".adsbygoogle", "ins.adsbygoogle", ".ad-placeholder", "[id^='google_ads_iframe']",
                             "[id^='div-gpt-ad']", "[data-ad-slot]", "[data-google-query-id]"}, collapse);
        for (const auto& r : collapse) add(r);
        out += ']';
        return out;
    }();
    return rules;
}

std::string ruleListId(const std::string& rules)
{
    // Content hash, not size: equal-size lists with different content must
    // not collide with a stale compiled store entry.
    return "cutefish-browser-blocker-v2-" + std::to_string(std::hash<std::string>{}(rules));
}

std::string readFile(const std::string& path)
{
    std::ifstream in(path);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool writeFileAtomic(const std::string& path, const std::string& data)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p(path);
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    // pid in the temp name: every window is its own process and they must
    // not race on one shared "<cache>.tmp".
    std::string tmp = path + "." + std::to_string(::getpid()) + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return false;
        out << data;
        out.flush();
        if (!out) return false;
    }
    fs::rename(tmp, path, ec);
    if (ec) { fs::remove(tmp, ec); return false; }
    return true;
}

// --- live controller registry (hot-swap targets) ---------------------
struct Registry {
    std::mutex mutex;
    // controller -> its extension-store dir (needed to recompile).
    std::map<WKUserContentControllerRef, std::string> controllers;
    std::atomic<bool> updating{false};
};
Registry& registry()
{
    static Registry r;
    return r;
}

struct CompileContext {
    WKUserContentControllerRef controller; // NOT retained: validated against the registry
    std::function<void(bool ok)> onResult; // runs on the loop thread; for a dead window only if notifyIfDead
    bool notifyIfDead = false;
};

void onCompiled(WKUserContentFilterRef filter, WKUserContentExtensionStoreResult result, void* context)
{
    std::unique_ptr<CompileContext> ctx(static_cast<CompileContext*>(context));
    if (!ctx || !ctx->controller) return;
    bool alive;
    {
        // The window may have died while WebKit compiled. Unregistration
        // happens in ~BrowserWindow on this same (UI) thread before the
        // controller is released, so a registry hit means it is still alive.
        std::lock_guard<std::mutex> lock(registry().mutex);
        alive = registry().controllers.count(ctx->controller) != 0;
    }
    if (!alive) {
        // Callers that wait on the outcome (the Settings "Updating..." state)
        // opt in to hearing about a dead window so they are never left hanging;
        // others (startup compile) must not act on a dead controller.
        if (ctx->notifyIfDead && ctx->onResult) ctx->onResult(false);
        return;
    }
    const bool ok = filter && result == kWKUserContentExtensionStoreSuccess;
    if (ok) {
        // Replace any previous filter wholesale: remove all, add ours.
        // (This window only ever has the one blocker filter.)
        WKUserContentControllerRemoveAllUserContentFilters(ctx->controller);
        WKUserContentControllerAddUserContentFilter(ctx->controller, filter);
    } else {
        std::fprintf(stderr, "[cutefish-browser] adblock: WebKit rejected the rule list (result=%d)\n",
                     int(result));
    }
    // No release of `filter`: AddUserContentFilter retains it, and the
    // compiler's reference is tiny/rare -- leak deliberately rather
    // than risk a double-release against WebKit internals.
    if (ctx->onResult) ctx->onResult(ok);
}

void compileRulesInto(WKUserContentControllerRef controller, const std::string& storePath,
                      const std::string& rulesJson, const std::string& identifier,
                      std::function<void(bool)> onResult = nullptr, bool notifyIfDead = false)
{
    WKStringRef path = wkString(storePath);
    WKUserContentExtensionStoreRef store = WKUserContentExtensionStoreCreate(path);
    release(path);
    if (!store) { if (onResult) onResult(false); return; }
    WKStringRef id = wkString(identifier);
    WKStringRef json = wkString(rulesJson);
    auto* ctx = new CompileContext{ controller, std::move(onResult), notifyIfDead };
    WKUserContentExtensionStoreCompile(store, id, json, ctx, onCompiled);
    release(id);
    release(json);
    release(store);
}

// --- libcurl fetch (runs on a pool thread) ---------------------------
size_t curlWrite(void* contents, size_t size, size_t nmemb, void* userp)
{
    auto* out = static_cast<std::string*>(userp);
    size_t total = size * nmemb;
    if (out->size() + total > (size_t(64) << 20)) return 0; // 64 MiB cap: abort
    out->append(static_cast<const char*>(contents), total);
    return total;
}

bool fetchUrl(const std::string& url, std::string& out)
{
    static std::once_flag curlInit;
    std::call_once(curlInit, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
    CURL* c = curl_easy_init();
    if (!c) return false;
    out.clear();
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curlWrite);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L); // pool thread: no SIGALRM-based timeouts
    curl_easy_setopt(c, CURLOPT_USERAGENT, "CutefishBrowser-AdBlock/1");
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(c);
    return rc == CURLE_OK && code >= 200 && code < 300 && !out.empty();
}

} // namespace

// --- public API -------------------------------------------------------

std::string bundledRulesJson() { return bundled(); }

bool validRulesJson(const std::string& json)
{
    auto parsed = cutefish::base::json::Value::parse(json);
    if (!parsed || !parsed->isArray() || parsed->size() == 0) return false;
    for (const auto& rule : parsed->toArray()) {
        if (!rule.isObject()) return false;
        if (!rule["trigger"].isObject() || !rule["action"].isObject()) return false;
    }
    return true;
}

std::string adBlockCachePath()
{
    return cutefish::base::paths::cacheHome() + "/cutefish-browser/adblock-rules.json";
}

std::vector<std::string> defaultAdBlockSources()
{
    return {
        "https://easylist.to/easylist/easylist.txt",
        "https://easylist.to/easylist/easyprivacy.txt",
    };
}

std::string effectiveRulesJson()
{
    std::string cached = readFile(adBlockCachePath());
    if (!cached.empty() && validRulesJson(cached)) return cached;
    return bundled();
}

void installAdBlocker(WKUserContentControllerRef controller, const std::string& storePath)
{
    if (!controller || storePath.empty()) return;
    {
        std::lock_guard<std::mutex> lock(registry().mutex);
        registry().controllers[controller] = storePath;
    }
    std::string cached = readFile(adBlockCachePath());
    const bool usingCache = !cached.empty() && validRulesJson(cached);
    const std::string rules = usingCache ? cached : bundled();
    std::function<void(bool)> onResult;
    if (usingCache) {
        // Structurally valid JSON is not enough: if WebKit refuses the cached
        // list, discard it so it is not preferred on every launch, and fall
        // back to the bundled rules for this window.
        const std::string compiled = cached;
        onResult = [controller, storePath, compiled](bool ok) {
            if (ok) return;
            // A manual update may have written a fresh cache while this slow
            // startup compile ran: only discard the file if it is still the
            // exact list that WebKit rejected.
            if (readFile(adBlockCachePath()) == compiled) {
                std::error_code ec;
                std::filesystem::remove(adBlockCachePath(), ec);
            }
            compileRulesInto(controller, storePath, bundled(), ruleListId(bundled()));
        };
    }
    compileRulesInto(controller, storePath, rules, ruleListId(rules), std::move(onResult));
}

void unregisterAdBlocker(WKUserContentControllerRef controller)
{
    std::lock_guard<std::mutex> lock(registry().mutex);
    registry().controllers.erase(controller);
}

namespace adblock_detail {

bool validListUrl(const std::string& url)
{
    // https only: a plain-http list could be spoofed on-path and
    // silently unblock (or block) anything.
    return url.rfind("https://", 0) == 0 && url.size() > 12 &&
           url.find(' ') == std::string::npos;
}

// Supported EasyList options -> WebKit resource types. Anything else
// (domain=, ~negations, popup, subdocument, ...) returns false and the
// whole rule is SKIPPED: dropping an option would widen the rule and block
// things the list never intended to.
static bool parseOptions(const std::string& opts, std::set<std::string>& types, bool& thirdParty)
{
    std::istringstream ss(opts);
    std::string o;
    while (std::getline(ss, o, ',')) {
        o = lowerAscii(trim(o));
        if (o.empty() || o == "important") continue;
        if (o == "third-party" || o == "3p") thirdParty = true;
        else if (o == "script") types.insert("script");
        else if (o == "image") types.insert("image");
        else if (o == "stylesheet" || o == "css") types.insert("style-sheet");
        else if (o == "font") types.insert("font");
        else if (o == "media") types.insert("media");
        else if (o == "xmlhttprequest" || o == "xhr") types.insert("raw");
        else return false;
    }
    return true;
}

// "0.0.0.0 host", "127.0.0.1<TAB>host", ":: host", "::1 host  # comment".
// Exactly one host name is accepted; lines naming several hosts are skipped.
bool isHostsEntry(const std::string& line, std::string& host)
{
    std::string text = line;
    const size_t comment = text.find('#');
    if (comment != std::string::npos) text = text.substr(0, comment);
    std::vector<std::string> tok;
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r')) ++i;
        size_t j = i;
        while (j < text.size() && text[j] != ' ' && text[j] != '\t' && text[j] != '\r') ++j;
        if (j > i) tok.push_back(text.substr(i, j - i));
        i = j;
    }
    if (tok.size() != 2) return false;
    if (tok[0] != "0.0.0.0" && tok[0] != "127.0.0.1" && tok[0] != "::" && tok[0] != "::1")
        return false;
    host = lowerAscii(tok[1]);
    return true;
}

bool appendConvertedRules(const std::string& fetched, std::vector<std::string>& ruleJsonOut, std::string& error)
{
    if (fetched.empty()) { error = "empty list"; return false; }
    // Already a WebKit content-rule array? Keep as-is (still validated).
    std::string stripped = trim(fetched);
    if (!stripped.empty() && stripped.front() == '[') {
        if (validRulesJson(stripped)) { ruleJsonOut.push_back(stripped); return true; }
        // Fall through: maybe a hosts/EasyList body starting with '['
        // (e.g. an "[Adblock Plus 2.0]" header); treat as text below.
    }
    // EasyList / hosts text -> one WebKit rule per host. Only pure domain
    // rules are converted:
    //   ||host^            block host + subdomains
    //   ||host^$third-party, $script, $image, ... (supported options only)
    //   0.0.0.0 host       hosts-file entry
    // Skipped on purpose (not approximated): path rules (||host/path would
    // otherwise become a block of the whole host), regex /.../, @@
    // exceptions, cosmetic ## rules, and any unsupported option.
    std::set<std::string> rules; // dedupes identical rules, keeps output stable
    std::set<std::string> collapseHosts;    // hosts blocked outright: their elements are hidden too
    std::set<std::string> cosmeticSelectors; // generic "##selector" rules without a domain
    std::map<std::string, std::vector<std::string>> domainCosmetic; // site -> selectors
    size_t domainCosmeticCount = 0;
    std::istringstream lines(fetched);
    std::string line;
    while (std::getline(lines, line) && rules.size() < kMaxConvertedRules) {
        line = trim(line);
        if (line.empty() || line.front() == '!' || line.front() == '[' ||
            (line.front() == '#' && line.rfind("##", 0) != 0)) continue; // comments; "##sel" is cosmetic
        if (line.rfind("@@", 0) == 0) continue;
        if (line.rfind("##", 0) == 0) {
            // Generic element hiding (no domain): kept when it is a plain selector.
            const std::string selector = trim(line.substr(2));
            if (plainCosmeticSelector(selector) && cosmeticSelectors.size() < kMaxCosmeticSelectors)
                cosmeticSelectors.insert(selector);
            continue;
        }
        {
            std::vector<std::string> sites;
            std::string selector;
            if (line.find("#@#") == std::string::npos && parseDomainCosmetic(line, sites, selector)) {
                for (const auto& site : sites) {
                    auto it = domainCosmetic.find(site);
                    if (it == domainCosmetic.end()) {
                        if (domainCosmetic.size() >= kMaxDomainCosmeticDomains) continue;
                        it = domainCosmetic.emplace(site, std::vector<std::string>{}).first;
                    }
                    if (domainCosmeticCount < kMaxDomainCosmeticSelectors && it->second.size() < kMaxSelectorsPerDomain) {
                        it->second.push_back(selector);
                        ++domainCosmeticCount;
                    }
                }
                continue;
            }
        }
        if (line.find("##") != std::string::npos || line.find("#@#") != std::string::npos ||
            line.find("#?#") != std::string::npos || line.find("#$#") != std::string::npos ||
            line.find("#%#") != std::string::npos)
            continue; // domain-specific cosmetic / exception / scriptlet
        std::string body = line;
        std::string opts;
        const size_t dollar = body.find('$');
        if (dollar != std::string::npos && body.front() != '/') {
            opts = body.substr(dollar + 1);
            body = trim(body.substr(0, dollar));
        }
        std::string host;
        if (body.rfind("||", 0) == 0) {
            const std::string rest = body.substr(2);
            const size_t end = rest.find_first_of("^/*|?:");
            const std::string tail = end == std::string::npos ? std::string() : rest.substr(end);
            if (!(tail.empty() || tail == "^")) continue; // path/wildcard/port: not a pure domain rule
            host = lowerAscii(rest.substr(0, end));
        } else if (isHostsEntry(body, host)) {
            // hosts-file line (space/tab separated; 0.0.0.0, 127.0.0.1, ::, ::1)
        } else {
            continue;
        }
        if (!looksLikeHost(host) || host == "localhost.localdomain") continue;
        std::set<std::string> types;
        bool thirdParty = false;
        if (!parseOptions(opts, types, thirdParty)) continue;
        std::string typesJson;
        if (types.empty()) {
            typesJson = kDefaultTypes;
        } else {
            typesJson = "[";
            for (const auto& t : types) {
                if (typesJson.size() > 1) typesJson += ',';
                typesJson += "\"" + t + "\"";
            }
            typesJson += "]";
        }
        rules.insert(hostRule(host, typesJson, thirdParty));
        if (!thirdParty && collapseHosts.size() < kMaxCollapseHosts)
            collapseHosts.insert(host);
    }
    if (rules.empty() && cosmeticSelectors.empty() && domainCosmetic.empty()) { error = "no usable domain rules"; return false; }
    for (const auto& r : rules) ruleJsonOut.push_back(r);
    appendCollapseRules(std::vector<std::string>(collapseHosts.begin(), collapseHosts.end()), ruleJsonOut);
    appendCosmeticRules(std::vector<std::string>(cosmeticSelectors.begin(), cosmeticSelectors.end()), ruleJsonOut);
    appendDomainCosmeticRules(domainCosmetic, ruleJsonOut);
    return true;
}

} // namespace adblock_detail

void updateAdBlockLists(const std::vector<std::string>& sources,
                        std::function<void(bool ok, const std::string& message)> done)
{
    auto finish = [done](bool ok, const std::string& msg) {
        if (done) done(ok, msg);
    };
    if (sources.empty()) { finish(false, "No list sources configured."); return; }
    for (const auto& s : sources) {
        if (!adblock_detail::validListUrl(s)) {
            finish(false, "List URL must use https: " + s);
            return;
        }
    }
    if (registry().updating.exchange(true)) {
        finish(false, "An update is already running.");
        return;
    }
    // Work off the UI thread; done() is delivered back on this loop.
    // The Job cancels delivery of the result when destroyed, so keep it alive
    // long enough to detach: the update must finish even though nothing owns it.
    auto job = cutefish::base::runInThread(
        [sources]() -> std::string {
            bool any = false;
            std::vector<std::string> bodies;
            for (const auto& url : sources) {
                std::string body;
                if (fetchUrl(url, body)) { bodies.push_back(std::move(body)); any = true; }
            }
            if (!any) return {};
            // Merge: bundled base rules + converted updates. A part is either
            // a JSON array (bundled / WebKit-format list: brackets stripped)
            // or a single rule object (converter output: used as-is). The
            // first version only accepted arrays here, so converted rules
            // were silently dropped and updates never added anything.
            std::string merged = "[";
            bool first = true;
            auto addPart = [&](const std::string& part) {
                std::string t = trim(part);
                if (t.empty()) return;
                std::string piece;
                if (t.front() == '[' && t.back() == ']') piece = trim(t.substr(1, t.size() - 2));
                else if (t.front() == '{') piece = t;
                if (piece.empty()) return;
                if (!first) merged += ',';
                merged += piece;
                first = false;
            };
            addPart(bundled());
            size_t converted = 0;
            std::string err;
            for (const auto& b : bodies) {
                std::vector<std::string> rules;
                if (adblock_detail::appendConvertedRules(b, rules, err))
                    for (const auto& r : rules) { addPart(r); ++converted; }
            }
            merged += ']';
            if (converted == 0 || !validRulesJson(merged)) return {};
            return merged;
        },
        [finish](std::string merged) {
            registry().updating.store(false);
            if (merged.empty()) {
                finish(false, "Update failed: no list could be fetched or converted. Keeping the current list.");
                return;
            }
            std::vector<std::pair<WKUserContentControllerRef, std::string>> targets;
            {
                std::lock_guard<std::mutex> lock(registry().mutex);
                targets.assign(registry().controllers.begin(), registry().controllers.end());
            }
            if (targets.empty()) {
                finish(false, "Update failed: no window available to validate the rules.");
                return;
            }
            // Compile in ONE window first and only cache the list if WebKit
            // accepts it (it compiles the whole list or nothing); then swap
            // it into the remaining windows of this process.
            auto rules = std::make_shared<std::string>(std::move(merged));
            const std::string id = ruleListId(*rules);
            auto firstTarget = targets.front();
            compileRulesInto(firstTarget.first, firstTarget.second, *rules, id,
                [finish, rules, id, targets](bool ok) {
                    if (!ok) {
                        finish(false, "Update failed: the rules could not be validated (rejected by WebKit, or the window closed). Keeping the current list.");
                        return;
                    }
                    if (!writeFileAtomic(adBlockCachePath(), *rules)) {
                        finish(false, "Update failed: could not save the new list.");
                        return;
                    }
                    for (size_t i = 1; i < targets.size(); ++i)
                        compileRulesInto(targets[i].first, targets[i].second, *rules, id);
                    finish(true, "Ad-blocking lists updated (" +
                                 std::to_string(rules->size() / 1024) + " KiB of rules).");
                }, /*notifyIfDead=*/true);
        });
    job.detach();
}

bool maybeAutoUpdateAdBlockLists(bool enabled, const std::vector<std::string>& sources, int64_t lastUpdateEpoch)
{
    if (!enabled || sources.empty()) return false;
    namespace fs = std::filesystem;
    std::error_code ec;
    auto mod = fs::last_write_time(adBlockCachePath(), ec);
    int64_t cacheEpoch = 0;
    if (!ec) cacheEpoch = std::chrono::duration_cast<std::chrono::seconds>(
                              mod.time_since_epoch()).count();
    // Weekly cadence; also refresh when the cache is missing/invalid.
    constexpr int64_t kWeek = 7 * 24 * 3600;
    auto now = std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::system_clock::now().time_since_epoch()).count();
    bool stale = cacheEpoch == 0 || lastUpdateEpoch == 0 ||
                 (now - std::max(cacheEpoch, lastUpdateEpoch)) > kWeek;
    if (!stale) return false;
    updateAdBlockLists(sources, [](bool, const std::string&) {});
    return true;
}
