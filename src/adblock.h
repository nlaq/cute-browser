#pragma once
#include <WebKit/WKUserContentControllerRef.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Built-in ad/tracker blocking, with updatable lists.
//
// The bundled WebKit content-rule-list JSON (kRulesJson in adblock.cpp)
// is the fallback and works with no network. On top of it the user can
// maintain a set of list URLs (Settings -> Ad blocking); fetching and
// converting them produces a merged WebKit rule list cached at
// cacheHome()/cutefish-browser/adblock-rules.json. That cache is the
// ONLY update artifact: compiled filters still live in the window's
// runtime (tmpfs) store and are deleted on close, and no browsing data
// is ever recorded -- the list URLs and last-update time live in the
// normal settings file alongside homepage/search/JavaScript.

// The bundled rules (always valid, the offline fallback).
std::string bundledRulesJson();
// True when `json` parses as a non-trivial WebKit content-rule array
// (every element an object with object "trigger" and "action").
bool validRulesJson(const std::string& json);
// Effective rules for a new window: cached update when present+valid,
// else the bundled list.
std::string effectiveRulesJson();
// Where the merged update is cached (~/.cache/cutefish-browser/...).
std::string adBlockCachePath();
// Default source lists (EasyList + EasyPrivacy) when the user has none.
std::vector<std::string> defaultAdBlockSources();

// Compile `rulesJson` into the store at `storePath` and add it to
// `controller`. Fire-and-forget async (see .cpp). The controller is
// registered (retained) so a later list update can hot-swap its
// filter -- call unregisterAdBlocker() when its window dies.
void installAdBlocker(WKUserContentControllerRef controller, const std::string& storePath);
void unregisterAdBlocker(WKUserContentControllerRef controller);

// Fetch every source (https only, via curl), convert/merge them into
// one WebKit rule list, cache it, and hot-swap the filter in every
// registered window. `done(ok, message)` runs on the loop thread.
// At most one update runs at a time; overlapping calls fail fast.
void updateAdBlockLists(const std::vector<std::string>& sources,
                        std::function<void(bool ok, const std::string& message)> done);

// Auto-update policy (once per process): if enabled and the cache is
// older than a week (or missing), start updateAdBlockLists() in the
// background. Returns true when an update was started.
bool maybeAutoUpdateAdBlockLists(bool enabled, const std::vector<std::string>& sources,
                                 int64_t lastUpdateEpoch);

namespace adblock_detail {
// Visible for tests / callers: convert one fetched list (WebKit JSON
// array, or EasyList/hosts text) into rule objects appended to `out`.
bool appendConvertedRules(const std::string& fetched, std::vector<std::string>& ruleJsonOut, std::string& error);
bool validListUrl(const std::string& url);
} // namespace adblock_detail
