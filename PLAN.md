# Cutefish Browser: media windows, hardening, ad-block fixes

Status: written and unit-checked in isolation, **not compiled against cutefish-webkit / cutefish-toolkit**.
First thing to do on the real tree is build it and fix whatever the compiler finds.

## What changed

| File | Change |
|---|---|
| `media_policy.h` (new) | Allowlist: default call-service domains + user domains; strict URL host parsing (userinfo stripped, https only, http only for localhost, no IPv6 literals); domain-suffix matching on a dot boundary; settings-field parser. |
| `main.cpp` | `--cutefish-media-window` flag; `spawnWindowProcess(.., media)`; `routeToWindowHandler`; loads the 3 new settings; fixed `std::chrono::milliseconds(double)` compile error. |
| `webkit_util.h` | `BrowserSettings`: `mediaDomains`, `mediaDefaultDomains`, `webrtcIpPolicy`. |
| `browser_window.h/.cpp` | `mediaMode` per window; mode-dependent preferences, sandbox paths and privacy script; cross-mode navigation re-routing; capture gate (top-level **and** requesting origin must be allowlisted, still prompts every time, nothing persisted); Settings section "Calls and WebGL"; per-pid blocker store dir; ad-block label fix. |
| `privacy_script.h` | Rewritten as `buildPrivacyScript(media, seed, relayOnly)` (details below). |
| `adblock.cpp` | Rewritten converter and cache handling (details below). |
| `sandbox_guard.h` (new) | Bubblewrap enforcement: preflight, `/proc` verification of web processes, environment scrub (next section). |
| `packaging/` (new) | `CutefishSandbox.cmake` (configure-time hard requirement + baked paths) and `spec-fragments.txt` (`Requires: bubblewrap xdg-dbus-proxy`, for the browser and for cutefish-webkit). |

## How the two window kinds behave

| | strict window (default) | media window |
|---|---|---|
| WebRTC / mediaDevices | removed (prefs off + JS removal) | on |
| getUserMedia / screen share | always denied | prompt each time, only if top-level and requesting origin are allowlisted |
| WebGL | removed in JS; engine pref once the fork exposes it | on, GPU strings masked, seeded readback noise |
| Sandbox | minimal | + `/dev/dri`, PipeWire socket, session bus, GStreamer cache |
| Navigation | an allowlisted site opens a media window | a non-allowlisted site opens a strict window |
| `navigator.*` spoofing | coarse values | **none** (call sites sniff it) |

Login hosts of Google and Microsoft are in the default list so sign-in stays inside the media window; windows share no cookies, so a login bounced to a strict window could never return to the call.

## Bubblewrap enforcement

Read from cutefish-webkit (`ProcessLauncherGLib.cpp`, `BubblewrapLauncher.cpp`, `WTF/glib/Sandbox.cpp`):

- `WKContextSetSandboxEnabled(true)` only *requests* the sandbox. The launcher silently starts the web process **unsandboxed** when `shouldUseBubblewrap()` is false: inside Flatpak or Snap, inside a container where `bwrap` does not work (only a log line), or if the fork was built without `ENABLE_BUBBLEWRAP_SANDBOX`.
- If bwrap is selected but missing or unable to create namespaces, the launcher calls `g_error()`: the whole UI process aborts mid-load with no message.
- `WEBKIT_ENABLE_DEBUG_PERMISSIONS_IN_SANDBOX=1` removes `--unshare-pid` and binds `/bin` and `/usr/bin` into the sandbox. The network process is unsandboxed by design.

What the browser now does:

1. **Preflight, before any WebKit object exists** (`sandbox_guard::preflight()`, after `PR_SET_NO_NEW_PRIVS`): refuses Flatpak/Snap, requires `bwrap` and `xdg-dbus-proxy` at their absolute paths, then runs the same `bwrap --unshare-all ... true` probe the fork uses (posix_spawn, 5 s limit, stderr captured). On failure the window shows an error panel (with the bwrap message and the sysctl hints), loads **no** page, creates no WebKit context, prints the reason on stderr and exits with status 3.
2. **Environment scrub**: `WEBKIT_ENABLE_DEBUG_PERMISSIONS_IN_SANDBOX` is unset at startup.
3. **Request confirmed**: `WKContextGetSandboxEnabled()` is checked after setting it.
4. **Fail-closed gate**: every tab loads only `about:blank` until a web process (`CutefishWebProcess`) under this process is seen with `Seccomp: 2` and a nested PID namespace (`NSpid` has 2+ entries), read from `/proc`. Real URLs wait in a pending list and load only after that. An unsandboxed web process, or none verified within 20 s, locks the window down.
5. **Watch**: the same `/proc` check every 3 s; an unsandboxed web process closes all pages and shows the error.

Honest limits: the check cannot stop a process that is already running unsandboxed from running (it is a gate before content loads plus a watch), a cross-site navigation that spawns a *new* web process is only verified by the next watch tick, and the expected process name (`CutefishWebProc`, i.e. `CutefishWebProcess` truncated by the kernel) is hard-coded: if the executable is renamed the gate fails closed with a message naming it (`-DCUTEFISH_WEBPROCESS_COMM=...` overrides).

Manual tests on the real build:
`sudo sysctl user.max_user_namespaces=0` (or `kernel.apparmor_restrict_unprivileged_userns=1`) then start: error panel, exit status 3. Temporarily rename `/usr/bin/bwrap`: error panel. `WEBKIT_ENABLE_DEBUG_PERMISSIONS_IN_SANDBOX=1 cutefish-browser`: still sandboxed (`grep -E 'Seccomp|NSpid' /proc/<web pid>/status`). Build the fork with `-DENABLE_BUBBLEWRAP_SANDBOX=OFF`: the gate must lock the window down.

## Privacy decisions made (item 4 of the earlier review)

1. **WebRTC IP exposure**: setting "Default" (host candidates are mDNS-obfuscated by WebKit) or "Relay only" (forces `iceTransportPolicy: 'relay'`; hides your IP from peers but needs the service to offer TURN). Default is *Default*; `media-test.html` shows what a peer would see.
2. **Fingerprint noise**: deterministic, seeded per window process, never persisted. Same read returns the same bytes (double-read checks find nothing); two windows differ (unlinkable). No zeroed pixels. Whole-frame reads in media windows are left exact so video effects and QR scanners work.
3. **No fake GPU**: generic `WebKit` / `WebKit WebGL` strings, limits left real.
4. **UA consistency**: media windows do not spoof `hardwareConcurrency`, `platform` etc. Strict windows only touch `hardwareConcurrency` (4), battery, connection, gamepads, voices, text metrics. No invented properties (`deviceMemory`, `vendor=''` were removed).
5. **Native-looking overrides**: wrappers report `[native code]` from `toString()`.
6. **Permission model**: capture is never remembered; the allowlist only decides *whether a prompt can appear*.

## Ad-block fixes (adblock.cpp)

- No `|` in `url-filter` (WebKit rejects alternation): one rule per host, standard `^[^:]+:(//)?([^/]+\.)?HOST[/:]` form: matches subdomains, no longer matches `t.co` inside `microsoft.com`.
- Removed invalid resource type `xmlhttprequest` (XHR/fetch are `raw`).
- Converter **skips** rules it cannot represent (path rules, `$domain=`, `@@`, cosmetic, unknown options) instead of widening them into whole-domain blocks. Supports `$third-party`, `$script`, `$image`, `$stylesheet`, `$font`, `$media`, `$xmlhttprequest`.
- Merge bug fixed: converted rules (single objects) were silently dropped by the old array-only splice.
- A list is cached **only after a window compiled it successfully**; a cached list WebKit rejects is deleted and the bundled list used.
- Compile callback no longer touches a window that died meanwhile; rule-list id is a content hash, not a size; `curl_global_init` once + `CURLOPT_NOSIGNAL`; temp file name includes the pid; blocker store dir includes the pid (closing one window used to delete the others' store).
- Bundled list rewritten without alternation (52 rules).

Checked offline: bundled and converted output parse as JSON, contain no `|`, only valid resource types, and the host regex behaves as intended (`t.co` yes, `microsoft.com` no).

## Things to verify on the real build (I could not)

1. **Script world: confirmed bug, fixed.** In cutefish-webkit `WKContentWorld.h`, `""` is the *default client world* (an isolated world) and `nullptr` is the page's own world. The original code injected with `""`, so the privacy script never affected page scripts. It now passes `nullptr`. Still run `media-test.html` ("Overrides look native" must say yes).
2. **WebKit regex subset.** `^[^:]+:(//)?([^/]+\.)?host[/:]` should be accepted; if the compiler rejects it, switch to the common Safari form `^[^:]+://+([^:/]+\.)?host[:/]`. Log shows "WebKit rejected the rule list" on failure.
3. **Sandbox paths** in `buildWebKitContext`: the fork may already open them; the PipeWire socket name can differ; portals need the session bus.
4. **Preference setters** `WKPreferencesSetPeerConnectionEnabled` / `MediaDevicesEnabled` exist in the fork's C API; add `-DCUTEFISH_WEBKIT_HAS_WEBGL_PREF` once `WKPreferencesSetWebGLEnabled` exists.
5. **Hardware decode**: run a media window with `GST_DEBUG=va*:4,GST_PLUGIN_FEATURE_RANK=vah264dec:512,vah265dec:512,vavp9dec:512,vaav1dec:512` and confirm the `va*dec` elements are chosen; check frames stay DMA-BUF in `WebView::bufferCreated` (log the buffer type).

## Fork build flags (to add later, as planned)

Starting points to check against your WebKit version (names change between releases):
`ENABLE_WEBGL`, `USE_OPENGL_OR_ES`, probably `USE_ANGLE_WEBGL` and `USE_GBM`/`USE_LIBDRM`;
`ENABLE_WEB_RTC` + `ENABLE_MEDIA_STREAM` with a backend (libwebrtc or GStreamer WebRTC + libnice);
`ENABLE_VIDEO`, `USE_GSTREAMER`, `ENABLE_WEB_AUDIO`, `ENABLE_MEDIA_SOURCE`; portal/PipeWire capture options.
Runtime packages: `gstreamer1-plugins-bad` (`va`, `webrtc`), `libnice-gstreamer1`, `pipewire`, `xdg-desktop-portal`, Mesa VA drivers; H.264/HEVC come from RPM Fusion on Fedora.

## Review bugs fixed in this round

- **JS dialogs**: the listener is now always answered (no window, no message, dialog already open, window closing, window destroyed), so a page's JS can no longer block forever. `showJsPrompt`'s OK lambda captured nothing for `field` (compile error): fixed.
- **Dangling pointers**: ad-block "Update now" completion uses alive tokens for the window and the Settings dialog and no longer re-reads the (possibly destroyed) field; the wipe callback and its removal step retain the data store; per-page client structs are invalidated when a tab closes; `WebView` popup-menu tasks hold an alive token and the menu is detached in `~WebView`.
- **`showViewMenu`** is now a private static member of `WebView` (it touched private members from a free function).
- **Supervisor/reaping**: supervisor is a child subreaper; windows opened from windows use a double fork so the supervisor adopts and reaps them (the old comment claimed this but it went to init); SIGINT/SIGTERM are forwarded to every descendant (SIGKILL after 5 s); the window process no longer sets `SIGCHLD` to `SIG_IGN`/`SA_NOCLDWAIT` (an ignored disposition survives `execve` into bwrap and WebKit's helpers). Checked with a harness built from the real functions: the second window kept the supervisor alive and SIGTERM cleaned up everything.

## Not done

- **adblock-rust request hook**: needs a per-subresource request callback added to the fork (the fork's C API has none); the converter above is the stopgap.
- Still open from the first review: DMA-BUF buffer released before the GPU reads it (`WebView::frame`), `maybeAutoUpdateAdBlockLists` never called, address-bar handling of `localhost:3000`/`file.txt`, `javascript:` handling, error pages / certificate errors / HTTP auth, downloads reporting "done" for failures, keyboard shortcuts swallowed while a page field has focus.

## Second review pass (20 reported items)
Fixed: PageClients freed (page clients reset, struct deleted next loop turn); status label kept last in the column;
downloads bar hidden when no row is rendered; WebView::pointerEnter respects visibility; dead members removed;
adblock: CompileContext::store removed, startup cache removal only if file unchanged, update waiters notified when the
window died, hosts parser accepts tab/`::`/`::1`; privacy script: canvas size guard in media windows, relay-only also
enforced in setConfiguration(); web process no longer gets the raw D-Bus session bus; RLIMIT_NOFILE 1024 -> 4096;
address bar: `site:x` is a search, `javascript:` never executed.
Already fixed before: JS listeners in ~BrowserWindow, showViewMenu use-after-free, signal handler (only sets a flag).
Not changed: selectTab/applySize ordering (WebView::layout() re-applies size; needs a real build to confirm),
SSO providers beyond Google/Microsoft (add Okta/GitHub/Apple/SAML hosts in Settings > Calls; adding them by default
widens the WebGL/WebRTC surface).

## Hardware video decode and the sandbox (checked against the fork)
- cutefish-webkit's BubblewrapLauncher already mounts /dev/video*, /dev/media*, /dev/v4l-subdev*, /dev/v4l, /dev/dri,
  /dev/udmabuf and ro /sys/{dev,devices,class,bus,block} into EVERY web process (bindV4l, bindOpenGL, sandbox args).
  A bwrap wrapper to add them is unnecessary. It would also not work as pasted (WebKit passes options via --args fd, so
  "/dev" never appears in argv, and binds placed before --dev /dev are hidden by it), the fork has no WEBKIT_BWRAP_PATH
  override (path baked at configure time), and a wrapper on the sandbox boundary defeats sandbox_guard.h's checks.
- Browser side: media_decode.h picks LIBVA_DRIVER_NAME (existing value > CUTEFISH_VAAPI_DRIVER > -DCUTEFISH_VAAPI_DRIVER_NAME >
  auto-detect of an installed *asahi* then *v4l2_request* driver when V4L2 nodes exist), before the first web process starts, and logs the V4L2 nodes (read from sysfs, no device is opened).
- Privacy fix (engine patch 0007): bindV4l now binds only memory-to-memory V4L2 nodes (decoders, found by VIDIOC_QUERYCAP
  capability, not by name) plus the /dev/media* node of the same driver+bus_info. Camera capture nodes (apple-isp),
  /dev/v4l-subdev* and /dev/v4l are no longer mounted. Escape hatch: CUTEFISH_V4L2_BIND_ALL=1 restores the old behaviour.
  Untested on hardware; verify decode still works (vainfo, media-test.html). Note M2M also covers encoders/scalers.
- Not fixable here: decode falling back to gst-libav when a driver cannot negotiate formats, and seek stutter from
  GStreamer flushing on rapid currentTime changes. Verify with media-test.html's decode check plus GST_DEBUG=2 and
  `GST_DEBUG=GST_ELEMENT_FACTORY:4` on a real device; send me the log if it falls back.

### VA-API drivers for Apple Silicon (verified from their READMEs)
- AsahiLinux/asahi-va-driver: `LIBVA_DRIVER_NAME=asahi`; VA-API backend over V4L2 stateless decoders; `meson install`
  puts it in libva's driver dir. Its README says libva may not select it on its own, which is why media_decode.h sets it.
  Its Firefox note (disable the RDD sandbox for device access) does NOT apply here: the fork already mounts the nodes.
- aurora-silicon/libva-v4l2_request: file `v4l2_request_drv_video.so`, `LIBVA_DRIVER_NAME=v4l2_request`. Needs the matching
  kernel AVD patches (omarchy-m1-video). Only M1 (T8103) is tested; H.264 CB/Main/High, HEVC, VP9 4:2:0 8/10-bit; interlaced
  H.264 and 4:2:2 fall back to software; AV1/VP8/MPEG-2 untested. Env passed through to the web process unchanged:
  LIBVA_V4L2_H264_HIGH10 (native|ffmpeg|off), LIBVA_V4L2_DIAG=json (per-line JSON diagnostics: useful to see why it falls back).
- Both are picked by media_decode.h (asahi first, then v4l2_request). If both are installed and the wrong one wins, set
  CUTEFISH_VAAPI_DRIVER. Check with `vainfo --display drm` (vendor string names the driver) outside the browser first.

## Frame pacing and buffer lifetime (web_view.cpp)
- Fixed: frame() used to call WKViewFrameDisplayed + WKViewReleaseBuffer right after requestPaint(), i.e. before the
  frame was drawn. The engine could then overwrite a buffer still to be read (ghosts) and rendered ahead of the window's
  frames (repeats/jitter). Now a frame is taken in paint(); the previous buffer is released and "displayed" is signalled
  there, once per drawn frame.
- Fixed: the browser never installed a WKDisplaySync client, so pages ran on a free 60 Hz timer. A DisplaySyncDriver
  (toolkit FrameClient) now ticks while any page needs refresh callbacks and calls WKDisplaySyncFired() per window frame.
  The refresh rate is re-announced once the window has measured it (affects monitors created afterwards).
- Fixed: resize flashed/stretched. The shown picture is a copy (m_displayed) that survives bufferDestroyed, and is drawn
  at its own size from the top left instead of being stretched to the new view size.
- Untested on hardware. Software video decode (no VA-API driver yet) can still drop frames on its own.

## Engine patch 0008: sandbox narrowing (web process)
- /dev/snd not mounted (raw ALSA allowed recording without a prompt); playback uses the Pulse/PipeWire socket.
- /dev/dri: only renderD* nodes (card nodes only if the machine has no render node). /dev/fb0, /dev/fb1 not mounted.
- /sys/block not mounted. /sys/bus, class, dev, devices stay (Mesa/libdrm need them).
- WEBKIT_ENABLE_DEBUG_PERMISSIONS_IN_SANDBOX is ignored by the engine (enableDebugPermissions() is always false).
- CUTEFISH_SANDBOX_COMPAT=1 restores the stock /dev/snd, /dev/dri and /sys/block mounts (diagnosis only).
- Still open: the Pulse socket itself allows recording without a prompt (needs PipeWire with per-app permissions);
  /etc is bound whole. Untested: not compiled or run.

## UI round (browser code)
- Window controls: the toolkit's own WindowHeader (close/minimize/maximize at the start, native 22 px size, centred); the
  navigation buttons and address bar are its content. Hamburger button removed; a global menu (File/Edit/View/History plus
  an Application submenu with Settings and Quit) is handed to the menu bar with Window::setMainMenu.
- Tabs: the same WindowTabBar as the text editor, now arranged like it (track as wide as its tabs, "+" right after it,
  lone tab not draggable). Exact insets of the editor's own code were not available; compare side by side.
- Address bar: ~4 px shorter, 65% of the free width (centred), thicker focus ring, lead-gray text (lighter on dark themes).
  Unfocused: bold domain only (credentials, port and "www." dropped); focused: full address, regular weight.
- Progress: a 2 px line inside the bottom edge of the address bar, drawn over it (no height change), gone when loading ends.
- Status bar removed; the hovered link shows as the page's tooltip and gives the hand cursor when the page set none.
- Ads: blocked iframes/images are now also hidden (css-display-none rules from each blocked host, plus plain generic ## rules from lists).
- Video: muted autoplay allowed (was fully denied), MediaCapabilities left on. CUTEFISH_CODEC_REPORT=1 prints which codecs
  GStreamer has (Fedora has no H.264/AAC: <video> with .mp4 fails, WebM/VP9 plays).
- Launcher icon: cutefish-browser.svg installed in hicolor, Icon=cutefish-browser, application id now cutefish-browser to match the desktop file.

## Input, clipboard and scrolling round (web_view.cpp)
- Clipboard: the engine keeps pages' clipboard inside the process unless given a WKPasteboard client. A ClipboardBridge now
  forwards writes to the session clipboard (toolkit Clipboard) and answers reads from a copy fetched ahead whenever another
  application changes the clipboard (the toolkit reads asynchronously, the engine's callbacks are synchronous).
- Command key (Super) + a letter/Insert is sent to pages as Control + the key (WebKit's editing table is bound to Control);
  Super variants of Ctrl+T/W/L/Q/F added to the window.
- Mouse drags now carry the held button on move events (text selection by dragging).
- Input-method composition is cancelled when the input method sends neither preedit nor commit (a stuck composition makes
  chat boxes ignore Enter). CUTEFISH_KEY_DEBUG=1 prints every key event sent to the page.
- Scroll deltas are rounded to whole device pixels with the remainder carried over (fractional offsets blur tiles and make
  fixed elements flicker by a pixel).
- Not fixed: Dailymotion needs H.264 + AAC (hls.js over MSE); Fedora ships neither. Install RPM Fusion's
  gstreamer1-plugin-libav and gstreamer1-plugins-bad-freeworld, check with CUTEFISH_CODEC_REPORT=1.
