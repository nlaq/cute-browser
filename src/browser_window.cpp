#include "browser_window.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <sstream>
#include <memory>
#include <unordered_map>

#include <WebKit/WKContext.h>
#include <WebKit/WKURLRequest.h>
#include <WebKit/WKUserMediaPermissionRequest.h>
#include <WebKit/WKFrameInfoRef.h>
#include <WebKit/WKContextConfigurationRef.h>
#include <WebKit/WKFramePolicyListener.h>
#include <WebKit/WKGeolocationPermissionRequest.h>
#include <WebKit/WKHitTestResult.h>
#include <WebKit/WKHTTPCookieStoreRef.h>
#include <WebKit/WKNavigationActionRef.h>
#include <WebKit/WKNotificationPermissionRequest.h>
#include <WebKit/WKSecurityOriginRef.h>
#include <WebKit/WKArray.h>
#include <WebKit/WKPage.h>
#include <WebKit/WKPageConfigurationRef.h>
#include <WebKit/WKPageNavigationClient.h>
#include <WebKit/WKPageUIClient.h>
#include <WebKit/WKPageFindClient.h>
#include <WebKit/WKPageStateClient.h>
#include <WebKit/WKDownloadClient.h>
#include <WebKit/WKFindOptions.h>
#include <WebKit/WKPreferencesRef.h>
#include <WebKit/WKString.h>
#include <WebKit/WKURL.h>
#include <WebKit/WKUserContentControllerRef.h>
#include <WebKit/WKWebsiteDataStoreRef.h>
#include <WebKit/WKWebsitePolicies.h>
#include <WebKit/WKBackForwardListRef.h>
#include <WebKit/WKContentWorld.h>
#include <WebKit/WKNavigationResponseRef.h>
#include <WebKit/WKContextSandbox.h>
#include <WebKit/WKWebsiteDataRecords.h>

#include <cstdlib>
#include <random>
#include <unistd.h>

#include "adblock.h"
#include "media_policy.h"
#include "privacy_script.h"
#include "media_decode.h"
#include "sandbox_guard.h"
#include "web_view.h"

#include "base/event_loop.h"
#include "base/paths.h"
#include "base/settings.h"
#include "ui/button.h"
#include "ui/check_box.h"
#include "ui/combo_box.h"
#include "ui/dialog_window.h"
#include "ui/header_button.h"
#include "ui/keys.h"
#include "ui/label.h"
#include "ui/layout.h"
#include "ui/menu.h"
#include "ui/navigation_buttons.h"
#include "ui/progress_bar.h"
#include "ui/color_id.h"
#include "ui/color_provider.h"
#include "ui/painter.h"
#include "ui/window_header.h"
#include "ui/scroll_view.h"
#include "ui/switch.h"
#include "ui/text_field.h"
#include "ui/theme.h"
#include "ui/event.h"
#include "ui/window_tab_bar.h"
#include "ui/application.h"

using namespace cutefish::ui;
using webkit_util::release;
using webkit_util::toStdString;
using webkit_util::wkString;
using webkit_util::wkUrl;

namespace {

std::string sanitizeFilename(const std::string& name)
{
    std::string out;
    for (char c : name) {
        if (c == '/' || c == '\\' || c == '\0')
            out += '_';
        else
            out += c;
    }
    if (out.empty() || out == "." || out == "..")
        out = "download";
    if (out.size() > 200)
        out.resize(200);
    return out;
}

std::string downloadsDir()
{
    std::string dir = cutefish::base::paths::userDirectory(cutefish::base::paths::UserDirectory::Downloads);
    if (dir.empty())
        dir = cutefish::base::paths::home() + "/Downloads";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::string runtimeBlockerDir()
{
    // Content-blocker compiled rules live only in the runtime dir
    // (/run/user/<uid>, tmpfs) and are deleted again on window close,
    // so no compiled storage survives the window/process (was:
    // ~/.cache/.../ContentBlocker, which persisted across sessions).
    std::string base = cutefish::base::paths::runtimeDirectory();
    if (base.empty())
        base = cutefish::base::paths::cacheHome();
    // pid in the name: every window is its own process and wipeEphemeralData()
    // remove_all()s this directory, so a shared path would let one closing
    // window delete the compiled store other windows are still using.
    std::string dir = base + "/cutefish-browser/content-blocker-" + std::to_string(::getpid());
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

} // namespace

// --- Draggable chrome row (demo TitleBar pattern) ---
DraggableRow::DraggableRow() = default;

void DraggableRow::pointerPress(const cutefish::ui::PointerEvent& event)
{
    cutefish::ui::Window* w = window();
    if (!w || event.button != cutefish::ui::MouseButton::Left || w->states().fullScreen)
        return;
    if (event.clickCount == 2) {
        w->setMaximized(!w->states().maximized);
        return;
    }
    w->startMove();
}

// The address bar: a TextField with a thicker focus ring and the page's load
// progress drawn as a thin line along its bottom edge, inside its rounded
// shape, so loading never changes its height.
class AddressField : public cutefish::ui::TextField {
public:
    std::function<void(bool)> onFocusChanged;
    void setProgress(double progress)
    {
        if (progress == m_progress)
            return;
        m_progress = progress;
        requestPaint();
    }
    cutefish::ui::RectF visualRect() const override
    {
        return localRect().adjusted(-4, -4, 4, 4);
    }
protected:
    void paint(cutefish::ui::Painter& painter) override
    {
        const cutefish::ui::Theme& theme = cutefish::ui::Theme::current();
        const cutefish::ui::RectF bounds = localRect();
        // Dark gray at half opacity, whatever the theme; the stock frame is off.
        painter.drawRoundedRect(bounds, {theme.smallRadius, 0, cutefish::ui::Corners::Circular},
                                cutefish::ui::Color{0x30, 0x30, 0x34, 0x80}, 0, cutefish::ui::Color{0, 0, 0, 0});
        TextField::paint(painter);
        if (hasFocus()) {
            painter.drawRoundedRect(bounds.adjusted(-3, -3, 3, 3),
                                    {theme.smallRadius, -3, cutefish::ui::Corners::Circular},
                                    cutefish::ui::Color{0, 0, 0, 0}, 4,
                                    cutefish::ui::color(cutefish::ui::ColorId::TextFieldFocusRing));
        }
        if (m_progress > 0) {
            painter.save();
            painter.clipRoundedRect(bounds, theme.smallRadius);
            painter.fillRect({bounds.x, bounds.bottom() - 2, bounds.width * std::min(1.0, m_progress), 2}, theme.highlight);
            painter.restore();
        }
    }
    void focusIn(cutefish::ui::FocusReason reason) override
    {
        TextField::focusIn(reason);
        if (onFocusChanged) onFocusChanged(true);
    }
    void focusOut() override
    {
        TextField::focusOut();
        if (onFocusChanged) onFocusChanged(false);
    }
private:
    double m_progress = 0;
};

namespace {

// The domain of an address, for the unfocused address bar. Credentials and
// the port are left out (so "https://paypal.com@evil.example/" shows the real
// host); anything that is not http(s) is shown whole.
std::string displayDomain(const std::string& url)
{
    const size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos)
        return url;
    const std::string scheme = url.substr(0, schemeEnd);
    if (scheme != "http" && scheme != "https")
        return url;
    const size_t start = schemeEnd + 3;
    const size_t end = url.find_first_of("/?#", start);
    std::string host = url.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (size_t at = host.rfind('@'); at != std::string::npos)
        host = host.substr(at + 1);
    if (!host.empty() && host[0] == '[') {
        if (size_t close = host.find(']'); close != std::string::npos)
            host = host.substr(0, close + 1);
    } else if (size_t colon = host.find(':'); colon != std::string::npos)
        host = host.substr(0, colon);
    if (host.rfind("www.", 0) == 0)
        host = host.substr(4);
    return host;
}

// The window's content column. The window itself is translucent; this keeps
// the compositor's blur behind the whole body (as the toolkit's dialogs do).
class BlurColumn : public cutefish::ui::Column {
public:
    // A child laid over the page instead of in the column: a quarter to a
    // half of the window wide, at the right, just under `below`.
    void setFloating(cutefish::ui::View* floating, cutefish::ui::View* below)
    {
        m_floating = floating;
        m_below = below;
    }
protected:
    void layout() override
    {
        cutefish::ui::Column::layout();
        if (window() && window()->backgroundGlassAvailable())
            window()->setBackgroundBlur(localRect(), cutefish::ui::Theme::current().windowRadius);
        if (m_floating && m_floating->isVisible()) {
            const double total = geometry().width;
            const double width = std::clamp(total * 0.36, total * 0.25, total * 0.5);
            const double height = m_floating->sizeHint().height;
            const double top = m_below ? m_below->geometry().y + m_below->geometry().height + 8 : 48;
            m_floating->setGeometry({total - width - 16, top, width, height});
        }
    }
private:
    cutefish::ui::View* m_floating = nullptr;
    cutefish::ui::View* m_below = nullptr;
};

// The find-in-page bubble.
class FindBubble : public cutefish::ui::Row {
protected:
    void paint(cutefish::ui::Painter& painter) override
    {
        painter.drawRoundedRect(localRect(), {14, 0, cutefish::ui::Corners::Circular},
                                cutefish::ui::Color{220, 220, 220, 230}, 1,
                                cutefish::ui::Color{255, 255, 255, 0x30});
    }
};

// The text editor's arrangement: the tab bar's pill track as wide as its
// tabs, with the "+" right after it.
class TabsRow : public cutefish::ui::View {
public:
    TabsRow()
    {
        m_bar = addChild<cutefish::ui::WindowTabBar>();
        m_add = addChild<cutefish::ui::HeaderButton>();
    }
    cutefish::ui::WindowTabBar* bar() const { return m_bar; }
    cutefish::ui::HeaderButton* addButton() const { return m_add; }
    cutefish::ui::SizeF sizeHint() const override { return {0, 34}; }
protected:
    void layout() override
    {
        constexpr double kSide = 6, kBottom = 4;
        const double width = std::max(0.0, geometry().width - 2 * kSide);
        const double height = std::max(0.0, geometry().height - kBottom);
        m_bar->setGeometry({kSide, 0, width, height});
        const cutefish::ui::SizeF add = m_add->sizeHint();
        double x = kSide + m_bar->trackWidth() + 4;
        x = std::min(x, kSide + width - add.width);
        m_add->setGeometry({x, std::floor((height - add.height) / 2), add.width, add.height});
    }
private:
    cutefish::ui::WindowTabBar* m_bar = nullptr;
    cutefish::ui::HeaderButton* m_add = nullptr;
};

} // namespace

namespace {

// --- WKDownloadClient ---
struct DownloadContext {
    BrowserWindow* window = nullptr;
    WKDownloadRef download = nullptr; // retained; released on finish/fail
    const void* client = nullptr; // WKDownloadClientV0, freed on finish/fail
    std::string suggestedName;
    std::string destination;
};

WKStringRef decideDestination(WKDownloadRef, WKURLResponseRef, WKStringRef suggested, const void* clientInfo)
{
    auto* ctx = static_cast<DownloadContext*>(const_cast<void*>(clientInfo));
    std::string name = toStdString(suggested);
    if (name.empty())
        name = "download";
    std::string path = downloadsDir() + "/" + sanitizeFilename(name);
    // De-duplicate: name (2).ext style, never overwrite silently.
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        auto stem = std::filesystem::path(path).stem().string();
        auto ext = std::filesystem::path(path).extension().string();
        auto parent = std::filesystem::path(path).parent_path().string();
        for (int i = 1; i < 1000; ++i) {
            std::string candidate = parent + "/" + stem + " (" + std::to_string(i) + ")" + ext;
            if (!std::filesystem::exists(candidate, ec)) { path = candidate; break; }
        }
    }
    if (ctx) ctx->destination = path;
    return wkString(path);
}

bool willRedirect(WKDownloadRef, WKURLResponseRef, WKURLRequestRef, const void*)
{
    return true; // follow redirects for downloads
}

void downloadWroteData(WKDownloadRef download, long long written, long long totalWritten, long long expected, const void* info)
{
    auto* ctx = static_cast<const DownloadContext*>(info);
    (void)written;
    if (ctx && ctx->window)
        ctx->window->onDownloadProgress(download, totalWritten, expected);
}

void finishDownload(WKDownloadRef download, bool success, const void* info)
{
    auto* ctx = static_cast<DownloadContext*>(const_cast<void*>(info));
    if (!ctx)
        return;
    // Notify the window panel FIRST (it may cancel/release the entry),
    // while ctx->download is still retained by us.
    if (ctx->window)
        ctx->window->onDownloadFinished(download, success);
    // The panel entry retained its own reference; drop ours.
    if (ctx->download)
        WKRelease(ctx->download);
    delete reinterpret_cast<const WKDownloadClientV0*>(ctx->client);
    delete ctx;
}
void downloadFinished(WKDownloadRef d, const void* info) { finishDownload(d, true, info); }
void downloadFailed(WKDownloadRef d, WKErrorRef, WKDataRef, const void* info) { finishDownload(d, false, info); }

void setupDownload(WKDownloadRef download, BrowserWindow* window)
{
    if (!download)
        return;
    // Client+ctx must outlive the download; freed by finishDownload
    // on didFinish/didFail (WebKit guarantees one of them).
    auto* ctx = new DownloadContext{};
    ctx->window = window;
    ctx->download = static_cast<WKDownloadRef>(WKRetain(download));
    if (WKURLRequestRef req = WKDownloadCopyRequest(download)) {
        if (WKURLRef u = WKURLRequestCopyURL(req)) {
            std::string url = toStdString(u);
            release(u);
            size_t slash = url.find_last_of('/');
            ctx->suggestedName = slash == std::string::npos ? url : url.substr(slash + 1);
        }
        release(req);
    }
    auto* client = new WKDownloadClientV0{};
    ctx->client = client;
    client->base.version = 0;
    client->base.clientInfo = ctx;
    client->willPerformHTTPRedirection = willRedirect;
    client->decideDestinationWithResponse = decideDestination;
    client->didWriteData = downloadWroteData;
    client->didFinish = downloadFinished;
    client->didFailWithError = downloadFailed;
    WKDownloadSetClient(download, &client->base);
    if (window)
        window->onDownloadStarted(download, ctx->suggestedName);
}

} // namespace

// --- Page UI client (V19, the latest in cutefish-webkit's WKPageUIClient.h) ---
// clientInfo is the WebView*; the owning BrowserWindow is found via the
// WebView's registered callbacks, so -- to keep lookup O(1) and simple --
// BrowserWindow installs its own trampolines via clientInfo = BrowserWindow*
// combined with a page->tab map. Simpler and safe: WebView stores a
// `BrowserWindow* owner` set at creation; UI client clientInfo points to a
// small per-page struct { BrowserWindow*, WebView* } also leaked-stable.
struct PageClients {
    BrowserWindow* window = nullptr;
    WebView* view = nullptr;
    WKPageRef page = nullptr; // not retained; only touched while the view is alive
    WKPageUIClientV19 ui{};
    WKPageNavigationClientV3 nav{};
    WKPageStateClientV0 state{};
    WKPageFindClientV0 find{};
    bool installed = false;
};

// view -> its PageClients. When a tab goes away the struct is first
// invalidated (every callback no-ops on a null window/view), the page's
// clients are reset so WebKit can no longer call into it, and the struct is
// freed on a LATER loop turn (we may be inside one of its own callbacks).
static std::unordered_map<WebView*, PageClients*>& pageClientRegistry()
{
    static std::unordered_map<WebView*, PageClients*> registry;
    return registry;
}
static void invalidatePageClients(WebView* view)
{
    auto& registry = pageClientRegistry();
    auto it = registry.find(view);
    if (it == registry.end())
        return;
    PageClients* c = it->second;
    c->window = nullptr;
    c->view = nullptr;
    if (c->page) { // detach: a null client resets WebKit to its default (no-op) client
        WKPageSetPageUIClient(c->page, nullptr);
        WKPageSetPageNavigationClient(c->page, nullptr);
        WKPageSetPageStateClient(c->page, nullptr);
        WKPageSetPageFindClient(c->page, nullptr);
        c->page = nullptr;
    }
    registry.erase(it);
    cutefish::ui::Application::instance()->loop().post([c] { delete c; });
}

static void uiClose(WKPageRef, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    if (c && c->window && c->view)
        c->window->onPageCloseRequested(c->view);
}
static void uiFocus(WKPageRef, const void*) {}
static void uiUnfocus(WKPageRef, const void*) {}
static void uiShowPage(WKPageRef page, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    if (c && c->window && c->view)
        c->view->setFocus();
    (void)page;
}
static void uiTakeFocus(WKPageRef, WKFocusDirection, const void*) {}
static void uiSetStatusText(WKPageRef, WKStringRef text, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    if (c && c->window && text)
        c->window->setHoverStatus(c->view, toStdString(text));
    else if (c && c->window)
        c->window->clearHoverStatus(c->view);
}
static void uiMouseOver(WKPageRef, WKHitTestResultRef hit, WKEventModifiers, WKTypeRef, const void* info)
{
    // Hovered link/image/media URL in the status row; nothing stored.
    // hit may be null when the cursor is over non-links (and WebKit does
    // not call this at all when the cursor leaves the page) -- both mean
    // "no hover URL": clear instead of leaving residual text frozen.
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    if (!c || !c->window)
        return;
    if (!hit) {
        c->window->clearHoverStatus(c->view);
        return;
    }
    WKURLRef url = WKHitTestResultCopyAbsoluteLinkURL(hit);
    if (!url)
        url = WKHitTestResultCopyAbsoluteImageURL(hit);
    if (!url)
        url = WKHitTestResultCopyAbsoluteMediaURL(hit);
    std::string text = toStdString(url);
    release(url);
    if (text.empty())
        c->window->clearHoverStatus(c->view);
    else
        c->window->setHoverStatus(c->view, text);
}
// Dynamic permission prompts: ask the user live (ConfirmDialog, origin
// shown, never persisted). While a prompt is up, further requests are
// denied until it closes (askPermission). NOTE: upstream cutefish-webkit
// builds ENABLE_GEOLOCATION/MEDIA_STREAM/WEB_RTC/NOTIFICATIONS=OFF, so
// these callbacks may never fire in practice -- Meet/Zoom/maps need an
// upstream rebuild; this is the correct handling whenever they do fire,
// and a no-op otherwise (privacy_script.js denials remain the backstop).
static void uiGeo(WKPageRef, WKFrameRef, WKSecurityOriginRef origin, WKGeolocationPermissionRequestRef req, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    if (!req) return;
    if (!c || !c->window) { WKGeolocationPermissionRequestDeny(req); return; }
    WKRetain(req);
    c->window->askPermission(origin, "location", [req](bool allowed) {
        if (allowed) WKGeolocationPermissionRequestAllow(req);
        else WKGeolocationPermissionRequestDeny(req);
        WKRelease(req);
    });
}
static void uiNotif(WKPageRef, WKSecurityOriginRef origin, WKNotificationPermissionRequestRef req, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    if (!req) return;
    if (!c || !c->window) { WKNotificationPermissionRequestDeny(req); return; }
    WKRetain(req);
    c->window->askPermission(origin, "notifications", [req](bool allowed) {
        if (allowed) WKNotificationPermissionRequestAllow(req);
        else WKNotificationPermissionRequestDeny(req);
        WKRelease(req);
    });
}
static void uiUserMedia(WKPageRef, WKFrameRef, WKSecurityOriginRef mainOrigin, WKSecurityOriginRef origin, WKUserMediaPermissionRequestRef req, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    if (!req) return;
    if (!c || !c->window) { WKUserMediaPermissionRequestDeny(req, kWKPermissionDenied); return; }
    // Strict windows never grant capture; media windows only while the
    // TOP-LEVEL page is allowlisted (not for an embedded third-party frame).
    // Both the top-level page AND the frame actually asking must be allowlisted.
    if (!c->window->mediaPermissionAllowed(mainOrigin) ||
        !c->window->mediaPermissionAllowed(origin)) {
        WKUserMediaPermissionRequestDeny(req, kWKPermissionDenied);
        return;
    }
    std::string what;
    if (WKUserMediaPermissionRequestRequiresCameraCapture(req)) what = "camera";
    if (WKUserMediaPermissionRequestRequiresMicrophoneCapture(req))
        what = what.empty() ? "microphone" : what + " and microphone";
    if (WKUserMediaPermissionRequestRequiresDisplayCapture(req))
        what = what.empty() ? "screen sharing" : what + " and screen sharing";
    if (what.empty()) what = "camera/microphone";
    WKRetain(req);
    c->window->askPermission(origin ? origin : mainOrigin, what, [req](bool allowed) {
        if (!allowed) {
            WKUserMediaPermissionRequestDeny(req, kWKPermissionDenied);
        } else {
            // Allow with the first offered device UID (or null = default).
            auto firstUID = [](WKArrayRef uids) -> WKStringRef {
                if (!uids) return nullptr;
                size_t n = WKArrayGetSize(uids);
                WKStringRef uid = n ? static_cast<WKStringRef>(const_cast<void*>(WKArrayGetItemAtIndex(uids, 0))) : nullptr;
                if (uid) WKRetain(uid); // caller releases after Allow
                return uid;
            };
            WKStringRef audioUID = firstUID(WKUserMediaPermissionRequestAudioDeviceUIDs(req));
            WKStringRef videoUID = firstUID(WKUserMediaPermissionRequestVideoDeviceUIDs(req));
            WKUserMediaPermissionRequestAllow(req, audioUID, videoUID);
            if (audioUID) WKRelease(audioUID);
            if (videoUID) WKRelease(videoUID);
        }
        WKRelease(req);
    });
}
static WKPageRef uiCreateNewPage(WKPageRef, WKPageConfigurationRef config, WKNavigationActionRef action, WKWindowFeaturesRef, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    if (c && c->window)
        return c->window->onCreateNewPage(config, action);
    return nullptr;
}
static void uiAlert(WKPageRef, WKStringRef alertText, WKFrameRef, WKSecurityOriginRef, WKPageRunJavaScriptAlertResultListenerRef listener, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    if (c && c->window && listener && alertText) {
        c->window->showJsAlert(toStdString(alertText), listener);
        return;
    }
    if (listener) WKPageRunJavaScriptAlertResultListenerCall(listener); // never leave the page's JS blocked
}
static void uiConfirm(WKPageRef, WKStringRef message, WKFrameRef, WKSecurityOriginRef, WKPageRunJavaScriptConfirmResultListenerRef listener, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    if (c && c->window && listener && message) {
        c->window->showJsConfirm(toStdString(message), listener);
        return;
    }
    if (listener) WKPageRunJavaScriptConfirmResultListenerCall(listener, false);
}
static void uiPrompt(WKPageRef, WKStringRef message, WKStringRef defaultValue, WKFrameRef, WKSecurityOriginRef, WKPageRunJavaScriptPromptResultListenerRef listener, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    if (c && c->window && listener && message) {
        c->window->showJsPrompt(toStdString(message), toStdString(defaultValue), listener);
        return;
    }
    if (listener) WKPageRunJavaScriptPromptResultListenerCall(listener, nullptr);
}
static void uiBeforeUnload(WKPageRef, WKStringRef, WKFrameRef, WKPageRunBeforeUnloadConfirmPanelResultListenerRef listener, const void*)
{
    if (listener) WKPageRunBeforeUnloadConfirmPanelResultListenerCall(listener, true);
}
static void uiStorageAccess(WKPageRef, WKFrameRef, WKStringRef, WKStringRef, WKPageRequestStorageAccessConfirmResultListenerRef listener, const void*)
{
    // Third-party storage access: deny (no cross-site cookies/tracking).
    if (listener) WKPageRequestStorageAccessConfirmResultListenerCall(listener, false);
}
static bool uiShouldAllowOrientation(WKPageRef, WKSecurityOriginRef, WKFrameInfoRef, const void*)
{
    return false; // device orientation/motion is a fingerprint vector
}
static void uiPrint(WKPageRef, WKFrameRef, const void*) {} // no printing UI (minimal)

static void navDecideAction(WKPageRef page, WKNavigationActionRef action, WKFramePolicyListenerRef listener, WKTypeRef, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    if (!listener) return;
    if (!action) { WKFramePolicyListenerUse(listener); return; }
    if (WKNavigationActionShouldPerformDownload(action)) {
        WKFramePolicyListenerDownload(listener);
        return;
    }
    // External schemes (mailto:, tel:, etc.): ignore here; real hand-off is
    // out of scope for minimal browser. http/https/file load normally.
    WKURLRequestRef req = WKNavigationActionCopyRequest(action);
    std::string url;
    if (req) {
        // WKURLRequestCopyURL
        WKURLRef u = WKURLRequestCopyURL(req);
        url = toStdString(u);
        release(u);
        release(req);
    }
    if (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0 ||
        url.rfind("file:", 0) == 0 || url.rfind("about:", 0) == 0 || url.empty()) {
        // New-tab target (target=_blank / window.open): create tab in SAME window.
        // Top-level = main-frame target, or no target frame (new tab/window).
        // Iframes never cross modes; only the top-level site decides.
        WKFrameInfoRef target = WKNavigationActionCopyTargetFrameInfo(action);
        bool topLevel = target == nullptr || WKFrameInfoGetIsMainFrame(target);
        release(target);
        // Only a click on a link moves a navigation to a window of the other
        // kind. Redirects, scripted and form navigations stay where they are:
        // sign-in chains (Gmail) bounce between sites of both kinds, and
        // routing each hop opened new windows until the server said "bad
        // request".
        const bool userClick = WKNavigationActionGetNavigationType(action) == kWKFrameNavigationTypeLinkClicked;
        if (topLevel && userClick && !url.empty() && c && c->window && c->view &&
            c->window->routeIfCrossingMode(url, c->view)) {
            WKFramePolicyListenerIgnore(listener); // it opened in the right kind of window
            return;
        }
        (void)page;
        WKFramePolicyListenerUse(listener);
        return;
    }
    WKFramePolicyListenerIgnore(listener);
}

static void navDecideResponse(WKPageRef, WKNavigationResponseRef response, WKFramePolicyListenerRef listener, WKTypeRef, const void*)
{
    if (!listener) return;
    if (response && !WKNavigationResponseCanShowMIMEType(response)) {
        // Only a response for the page the person is looking at becomes a
        // download. Hidden iframes of sites (Google's "previd-server"
        // frames, for one) answer with types we cannot show, and each of
        // those used to land in Downloads.
        WKFrameInfoRef frame = WKNavigationResponseCopyFrameInfo(response);
        const bool mainFrame = !frame || WKFrameInfoGetIsMainFrame(frame);
        release(frame);
        if (mainFrame)
            WKFramePolicyListenerDownload(listener);
        else
            WKFramePolicyListenerIgnore(listener);
        return;
    }
    WKFramePolicyListenerUse(listener);
}

static void navChanged(WKPageRef, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    if (c && c->window && c->view)
        c->window->onPageNavigationChanged(c->view);
}
static void navSameDoc(WKPageRef, WKNavigationRef, WKSameDocumentNavigationType, WKTypeRef, const void* info) { navChanged(nullptr, info); }
// One adapter per callback shape in WKPageNavigationClient.h.
static void navEvent(WKPageRef, WKNavigationRef, WKTypeRef, const void* info) { navChanged(nullptr, info); }
static void navFailEvent(WKPageRef, WKNavigationRef, WKErrorRef, WKTypeRef, const void* info) { navChanged(nullptr, info); }
static void navCrash(WKPageRef, const void* info)
{
    // Web process died. BrowserWindow::onWebProcessCrashed clears the
    // tab's back/forward list first (no restoring the corrupt state),
    // auto-reloads -- and stops after 3 crashes in 10 s, showing a
    // static native panel instead of looping forever.
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    if (c && c->window && c->view)
        c->window->onWebProcessCrashed(c->view);
}

static void navTerminate(WKPageRef page, WKProcessTerminationReason, const void* info) { navCrash(page, info); }

static void navActionDownload(WKPageRef, WKNavigationActionRef, WKDownloadRef download, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    setupDownload(download, c ? c->window : nullptr);
}
static void navResponseDownload(WKPageRef, WKNavigationResponseRef, WKDownloadRef download, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    setupDownload(download, c ? c->window : nullptr);
}
static void navContextDownload(WKPageRef, WKDownloadRef download, const void* info)
{
    auto* c = static_cast<PageClients*>(const_cast<void*>(info));
    setupDownload(download, c ? c->window : nullptr);
}

static PageClients* pageClientsOf(const void* info)
{
    return static_cast<PageClients*>(const_cast<void*>(info));
}
static void stateProgressChanged(const void* info)
{
    auto* c = pageClientsOf(info);
    if (c && c->window && c->view)
        c->window->onPageProgressChanged(c->view);
}
static void stateLoadingFinished(const void* info)
{
    // Loading ended: hide the bar (progress read is 1.0 / stopped).
    auto* c = pageClientsOf(info);
    if (c && c->window && c->view)
        c->window->onPageProgressChanged(c->view);
}
static void findDidCount(WKPageRef, WKStringRef, unsigned count, const void* info)
{
    auto* c = pageClientsOf(info);
    if (c && c->window && c->view)
        c->window->onFindCount(c->view, count);
}
static void findDidFail(WKPageRef, WKStringRef, const void* info)
{
    auto* c = pageClientsOf(info);
    if (c && c->window && c->view)
        c->window->onFindCount(c->view, 0);
}

static PageClients* installPageClients(BrowserWindow* window, WebView* view, WKPageRef page)
{
    auto* c = new PageClients{};
    c->window = window;
    c->view = view;
    c->page = page;
    pageClientRegistry()[view] = c;
    c->ui.base.version = 19;
    c->ui.base.clientInfo = c;
    c->ui.close = uiClose;
    c->ui.showPage = uiShowPage;
    c->ui.takeFocus = uiTakeFocus;
    c->ui.focus = uiFocus;
    c->ui.unfocus = uiUnfocus;
    c->ui.setStatusText = uiSetStatusText;
    c->ui.mouseDidMoveOverElement = uiMouseOver;
    c->ui.decidePolicyForGeolocationPermissionRequest = uiGeo;
    c->ui.decidePolicyForNotificationPermissionRequest = uiNotif;
    c->ui.decidePolicyForUserMediaPermissionRequest = uiUserMedia;
    c->ui.createNewPage = uiCreateNewPage;
    c->ui.runJavaScriptAlert = uiAlert;
    c->ui.runJavaScriptConfirm = uiConfirm;
    c->ui.runJavaScriptPrompt = uiPrompt;
    c->ui.runBeforeUnloadConfirmPanel = uiBeforeUnload;
    c->ui.requestStorageAccessConfirm = uiStorageAccess;
    c->ui.shouldAllowDeviceOrientationAndMotionAccess = uiShouldAllowOrientation;
    c->ui.printFrame = uiPrint;
    c->ui.tooltipDidChange = [](WKPageRef, WKStringRef text, const void* info) {
        auto* cc = static_cast<PageClients*>(const_cast<void*>(info));
        if (cc && cc->window && cc->view)
            cc->view->setToolTip(toStdString(text));
    };
    c->ui.didClickAutoFillButton = nullptr; // no autofill/password saving, ever

    c->nav.base.version = 3;
    c->nav.base.clientInfo = c;
    c->nav.decidePolicyForNavigationAction = navDecideAction;
    c->nav.decidePolicyForNavigationResponse = navDecideResponse;
    c->nav.didStartProvisionalNavigation = navEvent;
    c->nav.didCommitNavigation = navEvent;
    c->nav.didFinishNavigation = navEvent;
    c->nav.didFailNavigation = navFailEvent;
    c->nav.didFailProvisionalNavigation = navFailEvent;
    c->nav.didFinishDocumentLoad = navEvent;
    c->nav.didSameDocumentNavigation = navSameDoc;
    c->nav.webProcessDidCrash = navCrash;
    c->nav.webProcessDidTerminate = navTerminate;
    c->nav.navigationActionDidBecomeDownload = navActionDownload;
    c->nav.navigationResponseDidBecomeDownload = navResponseDownload;
    c->nav.contextMenuDidCreateDownload = navContextDownload;

    c->state.base.version = 0;
    c->state.base.clientInfo = c;
    c->state.willChangeEstimatedProgress = [](const void*) {};
    c->state.didChangeEstimatedProgress = stateProgressChanged;
    c->state.willChangeIsLoading = [](const void*) {};
    c->state.didChangeIsLoading = stateLoadingFinished;
    c->find.base.version = 0;
    c->find.base.clientInfo = c;
    c->find.didFindString = [](WKPageRef, WKStringRef, unsigned, const void*) {};
    c->find.didFailToFindString = findDidFail;
    c->find.didCountStringMatches = findDidCount;

    WKPageSetPageUIClient(page, &c->ui.base);
    WKPageSetPageNavigationClient(page, &c->nav.base);
    WKPageSetPageStateClient(page, &c->state.base);
    WKPageSetPageFindClient(page, &c->find.base);
    c->installed = true;
    return c;
}

// --- BrowserWindow ---
BrowserWindow::BrowserWindow(const BrowserSettings& settings, const std::string& initialUrl, bool mediaMode)
    : m_settings(settings), m_mediaMode(mediaMode)
{
    // Fresh per window process and never stored: the canvas/WebGL noise is
    // stable inside this window but differs between windows (unlinkable).
    m_privacySeed = std::random_device{}();
    m_window = std::make_unique<Window>();
    m_window->setTitle(m_mediaMode ? "Cutefish Browser (calls)" : "Cutefish Browser");
    m_window->setMinimumSize({720, 480});
    m_window->resize({1100, 750});
    // Enforce bubblewrap BEFORE any WebKit object exists: the fork silently
    // runs web processes unsandboxed in some environments and aborts the
    // whole process when bwrap is broken (see sandbox_guard.h).
    {
        sandbox_guard::Result sb = sandbox_guard::preflight();
        if (!sb.ok)
            m_sandboxError = sb.message;
        else {
            media_decode::configure(); // env for the web process; must precede its first launch
            buildWebKitContext(); // may set m_sandboxError itself
        }
        if (m_sandboxError.empty() && !m_context)
            m_sandboxError = "The WebKit context could not be created.";
    }
    buildUI();
    if (!m_sandboxError.empty()) {
        std::fprintf(stderr, "[cutefish-browser] refusing to load web content: %s\n", m_sandboxError.c_str());
        showFatalPanel();
        applyChromeState();
        return;
    }
    if (!m_tabs.empty())
        selectTab(0);
    std::string start = !initialUrl.empty() ? initialUrl
                        : !m_settings.homepage.empty() ? m_settings.homepage
                                                       : std::string("about:blank");
    if (newTab(start))
        selectTab(int(m_tabs.size()) - 1);
    applyChromeState();
    m_themeSubscription = Theme::changed().connect([this] {
        bool dark = Theme::current().darkMode;
        if (m_window) m_window->setHeaderDarkMode(dark);
        for (auto& tab : m_tabs) {
            if (tab.view) tab.view->setDarkAppearance(dark);
        }
        if (m_tabBar) m_tabBar->setDarkMode(dark);
        if (m_tabBar) m_tabBar->requestPaint();
    });
}

void BrowserWindow::requestClose()
{
    if (m_closePosted || !m_window)
        return;
    m_closePosted = true;
    // Destruction must not happen inside the callback stack of the
    // button / compositor event that asked for it; post to the loop.
    // The owner (main) erases this BrowserWindow, which runs the
    // destructor: wipeEphemeralData + window/context/store teardown.
    cutefish::ui::Application::instance()->loop().post([this] {
        wipeEphemeralData();
        if (m_window)
            m_window->hide();
        if (onWindowClosed)
            onWindowClosed(this);
    });
}

BrowserWindow* BrowserWindow::createWindow(const BrowserSettings& settings, const std::string& url, bool mediaMode)
{
    // When main has installed a handler it creates AND registers the
    // window (main owns every window); otherwise ownership is the
    // caller's.
    if (newWindowHandler)
        return newWindowHandler(settings, url);
    return new BrowserWindow(settings, url, mediaMode);
}

std::function<void(const std::string&, bool)> BrowserWindow::routeToWindowHandler;

bool BrowserWindow::routeIfCrossingMode(const std::string& url, WebView* origin)
{
    if (m_closing || !routeToWindowHandler)
        return false;
    // Only real web addresses are classified; about:, file: etc. stay put.
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0)
        return false;
    const bool wantsMedia = media_policy::isMediaUrl(url, m_settings);
    if (wantsMedia == m_mediaMode)
        return false;
    // Safety net against ping-pong: at most 3 routed windows per 20 s.
    {
        const auto now = std::chrono::steady_clock::now();
        while (!m_routeTimes.empty() && now - m_routeTimes.front() > std::chrono::seconds(20))
            m_routeTimes.pop_front();
        if (m_routeTimes.size() >= 3)
            return false;
        m_routeTimes.push_back(now);
    }
    routeToWindowHandler(url, wantsMedia);
    // If the navigation came from a tab that never showed anything, it
    // would be left blank: close it, deferred (we are inside WebKit's
    // navigation-policy callback; closeTab/requestClose handle the
    // "last tab closes the window" case).
    cutefish::ui::Application::instance()->loop().post([this, origin, alive = std::weak_ptr<bool>(m_alive)] {
        auto a = alive.lock();
        if (!a || !*a || m_closing)
            return;
        for (int i = 0; i < int(m_tabs.size()); ++i) {
            if (m_tabs[i].view != origin)
                continue;
            std::string committed = origin->committedUrl();
            if (committed.empty() || committed == "about:blank")
                closeTab(i);
            return;
        }
    });
    return true;
}

bool BrowserWindow::mediaPermissionAllowed(WKSecurityOriginRef mainOrigin) const
{
    if (!m_mediaMode)
        return false;
    return media_policy::isMediaUrl(originToString(mainOrigin), m_settings);
}

void BrowserWindow::openSettingsDialog()
{
    // Only the most needed settings, and the only things persisted:
    // homepage, search engine, JavaScript on/off -- in
    // cutefishConfig("cutefish-browser"), never any browsing data
    // (no history, cookies, storage, passwords, form data or downloads).
    // Gallery pattern: heading() helper (Label weight 600), row() helper
    // (Row, largeSpacing, fillWidth), ScrollView content Column,
    // Switch for the JavaScript toggle, dialog kept alive in a member.
    m_settingsDialog = std::make_unique<DialogWindow>(m_window.get(), "Settings", 380);
    if (m_settingsAlive) *m_settingsAlive = false;
    m_settingsAlive = std::make_shared<bool>(true);
    DialogWindow* dialog = m_settingsDialog.get();

    auto heading = [](Column* column, const std::string& text) {
        Label* label = column->addChild<Label>(text);
        label->setWeight(600);
        label->setLayoutHints({.fillWidth = true});
        return label;
    };
    auto row = [](Column* column) {
        Row* r = column->addChild<Row>();
        r->setSpacing(Theme::current().largeSpacing);
        r->setLayoutHints({.fillWidth = true});
        return r;
    };

    ScrollView* scroll = dialog->setContent<ScrollView>();
    scroll->setLayoutHints({.fillWidth = true, .fillHeight = true});
    scroll->setBottomCornerRadius(Theme::current().windowRadius);
    Column* page = scroll->setContent<Column>();
    page->setMargins(Margins::all(24));
    page->setSpacing(14);

    heading(page, "General");
    Row* homeRow = row(page);
    homeRow->addChild<Label>("Homepage");
    auto* homeField = homeRow->addChild<TextField>();
    homeField->setText(m_settings.homepage);
    homeField->setPlaceholder("Blank = new tab");
    homeField->setLayoutHints({.fillWidth = true});

    heading(page, "Search");
    Row* searchRow = row(page);
    auto* searchCombo = searchRow->addChild<ComboBox>(
        std::vector<std::string>{"DuckDuckGo", "Google", "Bing"});
    searchCombo->setCurrentIndex(m_settings.searchEngine);
    searchCombo->setLayoutHints({.fillWidth = true});

    heading(page, "Privacy");
    auto* note = page->addChild<Label>(
        "Cookies are first-party only, nothing is saved when a window closes, "
        "and downloads are never recorded.");
    note->setWrap(true);
    note->setLayoutHints({.fillWidth = true});

    TextField* sourcesField = nullptr;
    Switch* autoSwitch = nullptr;
    heading(page, "Ad blocking");
    {
        Row* abRow = row(page);
        abRow->addChild<Label>("List URLs (separate with ;, https only)");
        sourcesField = page->addChild<TextField>();
        std::string joined;
        for (auto& u : m_settings.adBlockSources) {
            if (!joined.empty()) joined += "; ";
            joined += u;
        }
        sourcesField->setText(joined);
        sourcesField->setLayoutHints({.fillWidth = true});
        auto* abNote = page->addChild<Label>(
            "EasyList/EasyPrivacy or WebKit rule JSON. The bundled list always applies; "
            "updates are cached locally and swapped in live.");
        abNote->setWrap(true);
        abNote->setLayoutHints({.fillWidth = true});
        Row* abToggle = row(page);
        autoSwitch = abToggle->addChild<Switch>("Auto-update weekly");
        autoSwitch->setChecked(m_settings.adBlockAutoUpdate);
        auto* statusLabel = abToggle->addChild<Label>("");
        auto* updateBtn = abToggle->addChild<Button>("Update now");
        // Stash widgets for the Save lambda below via capture of locals
        // (dialog keeps page alive until closed).
        updateBtn->onClicked = [this, sourcesField, statusLabel] {
            std::string text = sourcesField->text();
            std::vector<std::string> urls;
            std::string cur;
            std::istringstream ss(text + ";");
            while (std::getline(ss, cur, ';')) {
                // trim
                size_t a = cur.find_first_not_of(" \t\r\n");
                if (a == std::string::npos) continue;
                size_t b = cur.find_last_not_of(" \t\r\n");
                urls.push_back(cur.substr(a, b - a + 1));
            }
            for (auto& u : urls) {
                if (!adblock_detail::validListUrl(u)) {
                    statusLabel->setText("https URLs only: " + u);
                    return;
                }
            }
            if (urls.empty()) { statusLabel->setText("No sources."); return; }
            statusLabel->setText("Updating...");
            std::weak_ptr<bool> winAlive = m_alive, dlgAlive = m_settingsAlive;
            updateAdBlockLists(urls, [this, statusLabel, urls, winAlive, dlgAlive](bool ok, const std::string& msg) {
                // The window and the Settings dialog may be gone by now: touch neither then.
                auto w = winAlive.lock();
                if (!w || !*w || m_closing)
                    return;
                if (auto d = dlgAlive.lock(); d && *d)
                    statusLabel->setText(msg);
                if (ok) {
                    m_settings.adBlockSources = urls; // parsed before the update started, not re-read from the field
                    auto now = std::chrono::duration_cast<std::chrono::seconds>(
                                   std::chrono::system_clock::now().time_since_epoch()).count();
                    m_settings.adBlockLastUpdate = now;
                    cutefish::base::Settings st(cutefish::base::paths::cutefishConfig("cutefish-browser"));
                    st.setValue("adBlockSources", m_settings.adBlockSources);
                    st.setValue("adBlockLastUpdate", m_settings.adBlockLastUpdate);
                    st.sync();
                }
            });
        };
        abToggle->addStretch();
    }

    TextField* mediaField = nullptr;
    Switch* mediaDefaultsSwitch = nullptr;
    ComboBox* iceCombo = nullptr;
    heading(page, "Calls and WebGL");
    {
        auto* mediaNote = page->addChild<Label>(
            "Camera, microphone, WebRTC and WebGL only work in a separate \"calls\" window. "
            "It opens automatically for the sites below and only shows those sites; "
            "everything else stays in strict windows. Changes apply to new windows.");
        mediaNote->setWrap(true);
        mediaNote->setLayoutHints({.fillWidth = true});
        Row* defRow = row(page);
        mediaDefaultsSwitch = defRow->addChild<Switch>("Built-in sites (Jitsi, Zoom, Meet, Teams, Webex, Whereby)");
        mediaDefaultsSwitch->setChecked(m_settings.mediaDefaultDomains);
        Row* domRow = row(page);
        domRow->addChild<Label>("Your sites (separate with ;)");
        mediaField = page->addChild<TextField>();
        mediaField->setText(media_policy::joinDomainList(m_settings.mediaDomains));
        mediaField->setPlaceholder("meet.example.org; bbb.example.com");
        mediaField->setLayoutHints({.fillWidth = true});
        Row* iceRow = row(page);
        iceRow->addChild<Label>("WebRTC network privacy");
        iceCombo = iceRow->addChild<ComboBox>(std::vector<std::string>{
            "Default (peers see a masked address)", "Relay only (hides IP, needs TURN)"});
        iceCombo->setCurrentIndex(m_settings.webrtcIpPolicy == 1 ? 1 : 0);
        iceCombo->setLayoutHints({.fillWidth = true});
    }

    heading(page, "Web content");
    Row* toggles = row(page);
    auto* jsSwitch = toggles->addChild<Switch>("JavaScript");
    jsSwitch->setChecked(m_settings.javaScriptEnabled);

    Row* buttons = row(page);
    buttons->addStretch();
    auto* cancel = buttons->addChild<Button>("Cancel");
    auto* save = buttons->addChild<Button>("Save");
    // close() releases the dialog window itself next loop turn (toolkit
    // DialogWindow::close posts the release); onClosed (below) drops
    // this member. Capture dialog, not this, for the close calls.
    cancel->onClicked = [dialog] { dialog->close(); };
    save->onClicked = [this, dialog, homeField, searchCombo, jsSwitch, sourcesField, autoSwitch,
                       mediaField, mediaDefaultsSwitch, iceCombo] {
        m_settings.homepage = homeField->text();
        m_settings.searchEngine = searchCombo->currentIndex();
        m_settings.javaScriptEnabled = jsSwitch->isChecked();
        if (m_preferences)
            WKPreferencesSetJavaScriptEnabled(m_preferences, m_settings.javaScriptEnabled);
        // Persist ONLY these three non-sensitive settings.
        cutefish::base::Settings settings(cutefish::base::paths::cutefishConfig("cutefish-browser"));
        settings.setValue("homepage", m_settings.homepage);
        settings.setValue("searchEngine", m_settings.searchEngine);
        settings.setValue("javaScriptEnabled", m_settings.javaScriptEnabled);
        if (autoSwitch) {
            m_settings.adBlockAutoUpdate = autoSwitch->isChecked();
            settings.setValue("adBlockAutoUpdate", m_settings.adBlockAutoUpdate);
        }
        if (sourcesField) {
            std::vector<std::string> urls;
            std::string cur;
            std::istringstream ss(sourcesField->text() + ";");
            while (std::getline(ss, cur, ';')) {
                size_t a = cur.find_first_not_of(" \t\r\n");
                if (a == std::string::npos) continue;
                size_t b = cur.find_last_not_of(" \t\r\n");
                urls.push_back(cur.substr(a, b - a + 1));
            }
            if (!urls.empty()) {
                m_settings.adBlockSources = urls;
                settings.setValue("adBlockSources", urls);
            }
        }
        if (mediaDefaultsSwitch) {
            m_settings.mediaDefaultDomains = mediaDefaultsSwitch->isChecked();
            settings.setValue("mediaDefaultDomains", m_settings.mediaDefaultDomains);
        }
        if (mediaField) {
            m_settings.mediaDomains = media_policy::parseDomainList(mediaField->text());
            settings.setValue("mediaDomains", m_settings.mediaDomains);
        }
        if (iceCombo) {
            m_settings.webrtcIpPolicy = iceCombo->currentIndex() == 1 ? 1 : 0;
            settings.setValue("webrtcIpPolicy", m_settings.webrtcIpPolicy);
        }
        settings.sync();
        dialog->close();
    };
    dialog->onClosed = [this] {
        if (m_settingsAlive) *m_settingsAlive = false; // its widgets die with it
        // close() runs onClosed() on its own stack; post the reset.
        cutefish::ui::Application::instance()->loop().post([this] { m_settingsDialog.reset(); });
    };
    dialog->show();
}

void BrowserWindow::showJsAlert(const std::string& text, WKPageRunJavaScriptAlertResultListenerRef listener)
{
    if (m_jsDialog || m_closing) { // already have a pending dialog: dismiss this one, don't hang the page
        if (listener) WKPageRunJavaScriptAlertResultListenerCall(listener);
        return;
    }
    // retain caller's listener; release when answered
    WKRetain(listener);
    m_jsAlertListener = listener;
    m_jsDialog = std::make_unique<cutefish::ui::ConfirmDialog>(m_window.get(), "Cutefish Browser", text);
    m_jsDialog->setCancelVisible(false);
    m_jsDialog->setConfirmText("OK");
    m_jsDialog->onAccepted = [this, listener]() {
        if (m_jsAlertListener) {
            WKPageRunJavaScriptAlertResultListenerCall(m_jsAlertListener);
            release(m_jsAlertListener);
            m_jsAlertListener = nullptr;
        }
        // post reset to avoid destroying ConfirmDialog mid-finish()
        cutefish::ui::Application::instance()->loop().post([this] { m_jsDialog.reset(); });
    };
    m_jsDialog->show();
}

void BrowserWindow::showJsConfirm(const std::string& message, WKPageRunJavaScriptConfirmResultListenerRef listener)
{
    if (m_jsDialog || m_closing) {
        if (listener) WKPageRunJavaScriptConfirmResultListenerCall(listener, false);
        return;
    }
    WKRetain(listener);
    m_jsConfirmListener = listener;
    m_jsDialog = std::make_unique<cutefish::ui::ConfirmDialog>(m_window.get(), "Cutefish Browser", message);
    m_jsDialog->setCancelVisible(true);
    m_jsDialog->setConfirmText("OK");
    m_jsDialog->setCancelText("Cancel");
    m_jsDialog->onAccepted = [this, listener]() {
        if (m_jsConfirmListener) {
            WKPageRunJavaScriptConfirmResultListenerCall(m_jsConfirmListener, true);
            release(m_jsConfirmListener);
            m_jsConfirmListener = nullptr;
        }
        cutefish::ui::Application::instance()->loop().post([this] { m_jsDialog.reset(); });
    };
    m_jsDialog->onRejected = [this, listener]() {
        if (m_jsConfirmListener) {
            WKPageRunJavaScriptConfirmResultListenerCall(m_jsConfirmListener, false);
            release(m_jsConfirmListener);
            m_jsConfirmListener = nullptr;
        }
        cutefish::ui::Application::instance()->loop().post([this] { m_jsDialog.reset(); });
    };
    m_jsDialog->show();
}

void BrowserWindow::showJsPrompt(const std::string& message, const std::string& defaultValue,
                                 WKPageRunJavaScriptPromptResultListenerRef listener)
{
    if (m_jsPromptDialog || m_closing) {
        if (listener) WKPageRunJavaScriptPromptResultListenerCall(listener, nullptr);
        return;
    }
    // retain listener and prepare text field
    WKRetain(listener);
    m_jsPromptListener = listener;
    m_jsPromptInput = defaultValue;
    m_jsPromptDialog = std::make_unique<cutefish::ui::DialogWindow>(m_window.get(), "Cutefish Browser", 360);
    auto* dlg = m_jsPromptDialog.get();
    auto* col = dlg->setContent<cutefish::ui::Column>();
    col->setMargins({16, 16, 16, 16});
    col->setSpacing(8);
    col->addChild<cutefish::ui::Label>(message);
    auto* field = col->addChild<cutefish::ui::TextField>(defaultValue);
    field->setLayoutHints({.fillWidth = true, .stretch = 1});
    Row* btns = col->addChild<cutefish::ui::Row>();
    btns->addStretch();
    auto* cancelBtn = btns->addChild<cutefish::ui::Button>("Cancel");
    auto* okBtn = btns->addChild<cutefish::ui::Button>("OK");
    // For DialogWindow, onAccepted/onRejected run after release(m_window) post,
    // so safely reset after the fact
    cancelBtn->onClicked = [dlg] { dlg->close(); };
    okBtn->onClicked = [this, dlg, field]() {
        const std::string val = field->text();
        if (m_jsPromptListener) {
            WKStringRef str = wkString(val);
            WKPageRunJavaScriptPromptResultListenerCall(m_jsPromptListener, str);
            if (str) release(str);
            release(m_jsPromptListener);
            m_jsPromptListener = nullptr;
        }
        dlg->close();
        cutefish::ui::Application::instance()->loop().post([this] { m_jsPromptDialog.reset(); });
    };
    dlg->onClosed = [this] {
        if (m_jsPromptListener) {
            WKPageRunJavaScriptPromptResultListenerCall(m_jsPromptListener, nullptr);
            release(m_jsPromptListener);
            m_jsPromptListener = nullptr;
        }
        cutefish::ui::Application::instance()->loop().post([this] { m_jsPromptDialog.reset(); });
    };
    dlg->show();
}

// The global menu: handed to the desktop's menu bar while this window is
// active (Window::setMainMenu), in place of an in-window hamburger button.
void BrowserWindow::buildMainMenu()
{
    auto currentView = [this]() -> WebView* {
        return (m_currentTab >= 0 && m_currentTab < int(m_tabs.size())) ? m_tabs[m_currentTab].view : nullptr;
    };
    m_mainMenu = std::make_unique<Menu>();

    Menu* app = m_mainMenu->addSubmenu("Cutefish Browser");
    app->setRole(MenuRole::Application);
    app->addItem("Settings…", [this] { openSettingsDialog(); });
    app->addSeparator();
    app->addItem("Quit", [this] { requestClose(); }, "Ctrl+Q");

    Menu* file = m_mainMenu->addSubmenu("File");
    file->addItem("New Tab", [this] { newTab(m_settings.homepage); }, "Ctrl+T");
    file->addItem("New Window", [this] { createWindow(m_settings); });
    file->addSeparator();
    file->addItem("Close Tab", [this] { if (m_currentTab >= 0) closeTab(m_currentTab); }, "Ctrl+W");

    Menu* edit = m_mainMenu->addSubmenu("Edit");
    edit->addItem("Find in Page", [this] { toggleFindBar(true); }, "Ctrl+F");

    Menu* view = m_mainMenu->addSubmenu("View");
    view->addItem("Reload", [currentView] { if (WebView* v = currentView()) v->reload(); });
    view->addItem("Stop Loading", [currentView] { if (WebView* v = currentView()) v->stopLoading(); });

    Menu* history = m_mainMenu->addSubmenu("History");
    history->addItem("Back", [currentView] { if (WebView* v = currentView()) v->goBack(); });
    history->addItem("Forward", [currentView] { if (WebView* v = currentView()) v->goForward(); });

    if (m_window)
        m_window->setMainMenu(m_mainMenu.get());
}

void BrowserWindow::showTabMenu(int index, View* anchor)
{
    m_tabMenu = std::make_unique<Menu>();
    m_tabMenu->addItem("Close Tab", [this, index] { closeTab(index); });
    m_tabMenu->addItem("Reload", [this, index] {
        if (index >= 0 && index < int(m_tabs.size()) && m_tabs[index].view)
            m_tabs[index].view->reload();
    });
    m_tabMenu->onClosed = [this] {
        cutefish::ui::Application::instance()->loop().post([this] { m_tabMenu.reset(); });
    };
    m_tabMenu->popupFor(anchor);
}

std::function<BrowserWindow*(const BrowserSettings&, const std::string&)> BrowserWindow::newWindowHandler;

BrowserWindow::~BrowserWindow()
{
    m_closing = true;
    *m_alive = false;
    if (m_settingsAlive) *m_settingsAlive = false;
    for (auto& t : m_tabs)
        if (t.view) invalidatePageClients(t.view);
    if (m_gateTimer) Application::instance()->loop().stopTimer(m_gateTimer);
    if (m_watchTimer) Application::instance()->loop().stopTimer(m_watchTimer);
    m_gateTimer = m_watchTimer = 0;
    m_themeSubscription.reset();
    if (m_contentController)
        unregisterAdBlocker(m_contentController);
    for (auto& e : m_downloads) {
        if (e.download) {
            WKDownloadCancel(e.download, nullptr, [](WKDataRef, const void*) {});
            WKRelease(e.download);
            e.download = nullptr;
        }
    }
    m_downloads.clear();
    // Pending JS dialogs: answer them so no page stays blocked / leaks a listener.
    if (m_jsAlertListener) {
        WKPageRunJavaScriptAlertResultListenerCall(m_jsAlertListener);
        release(m_jsAlertListener); m_jsAlertListener = nullptr;
    }
    if (m_jsConfirmListener) {
        WKPageRunJavaScriptConfirmResultListenerCall(m_jsConfirmListener, false);
        release(m_jsConfirmListener); m_jsConfirmListener = nullptr;
    }
    if (m_jsPromptListener) {
        WKPageRunJavaScriptPromptResultListenerCall(m_jsPromptListener, nullptr);
        release(m_jsPromptListener); m_jsPromptListener = nullptr;
    }
    m_permissionDialog.reset();
    if (m_pendingPermission) { // window dying: deny so WebKit can't hang
        m_pendingPermission(false);
        m_pendingPermission = nullptr;
    }
    m_settingsDialog.reset();
    wipeEphemeralData();
    // Tabs/views die with the content view when the window is reset below.
    m_tabs.clear();
    m_window.reset();
    release(m_preferences); m_preferences = nullptr;
    release(m_contentController); m_contentController = nullptr;
    release(m_context); m_context = nullptr;
    release(m_dataStore); m_dataStore = nullptr;
}

void BrowserWindow::buildWebKitContext()
{
    m_dataStore = WKWebsiteDataStoreCreateNonPersistentDataStore();
    WKContextConfigurationRef config = WKContextConfigurationCreate();
    m_context = WKContextCreateWithConfiguration(config);
    release(config);
    if (!m_context)
        return;
    WKContextSetCacheModel(m_context, kWKCacheModelDocumentViewer);
    // Sandbox stays enabled; grant Downloads read-write for downloads only.
    WKContextSetSandboxEnabled(m_context, true);
    if (!WKContextGetSandboxEnabled(m_context)) {
        m_sandboxError = "WebKit did not enable its sandbox for this window.";
        return;
    }
    WKContextAddPathToSandbox(m_context, downloadsDir().c_str(), false);
    if (m_mediaMode) {
        // Only media windows get the extra reach that WebGL, capture and
        // hardware decode need; strict windows keep the minimal sandbox.
        // Best guesses -- VERIFY against the rebuilt fork's sandbox (it may
        // already open some of these itself when ENABLE_WEBGL/MEDIA_STREAM
        // are on, in which case the redundant entries are harmless):
        //  /dev/dri             GPU render nodes (WebGL, VA-API decode)
        //  $XDG_RUNTIME_DIR/pipewire-0  PipeWire socket (audio/video streams).
        //                       The raw D-Bus session bus is deliberately NOT
        //                       bound: it would let a compromised web process
        //                       call any session service. On this port capture
        //                       runs in the WEB process (UserMediaCaptureManager),
        //                       and portals are reached through the fork's
        //                       filtered xdg-dbus-proxy session bus, not the
        //                       raw socket.
        //  ~/.cache/gstreamer-1.0  plugin registry cache
        WKContextAddPathToSandbox(m_context, "/dev/dri", false);
        if (const char* xdg = std::getenv("XDG_RUNTIME_DIR"); xdg && *xdg) {
            WKContextAddPathToSandbox(m_context, (std::string(xdg) + "/pipewire-0").c_str(), false);
        }
        WKContextAddPathToSandbox(
            m_context, (cutefish::base::paths::cacheHome() + "/gstreamer-1.0").c_str(), false);
    }

    // Cookies: exclusively first-party (main document domain), never third-party.
    if (m_dataStore) {
        WKHTTPCookieStoreRef cookies = WKWebsiteDataStoreGetHTTPCookieStore(m_dataStore);
        if (cookies) {
            WKHTTPCookieStoreSetHTTPCookieAcceptPolicy(
                cookies, kWKHTTPCookieAcceptPolicyExclusivelyFromMainDocumentDomain, nullptr,
                [](void*) {});
        }
    }

    m_preferences = WKPreferencesCreate();
    if (m_preferences) {
        WKPreferencesSetJavaScriptEnabled(m_preferences, m_settings.javaScriptEnabled);
        WKPreferencesSetJavaScriptCanOpenWindowsAutomatically(m_preferences, false);
        WKPreferencesSetJavaScriptCanAccessClipboard(m_preferences, false);
        WKPreferencesSetDeveloperExtrasEnabled(m_preferences, false);
        // WebRTC / capture devices are on ONLY in media windows. This needs
        // the rebuilt cutefish-webkit (ENABLE_WEB_RTC / ENABLE_MEDIA_STREAM
        // + a backend); on the old build the setters are harmless no-ops.
        // Notifications stay off everywhere.
        WKPreferencesSetPeerConnectionEnabled(m_preferences, m_mediaMode);
        WKPreferencesSetMediaDevicesEnabled(m_preferences, m_mediaMode);
        WKPreferencesSetNotificationsEnabled(m_preferences, false);
        // In a media window the capture-in-UI-process prefs keep the build's
        // default (forcing them off could break capture under the sandbox);
        // strict windows have no capture at all.
        if (!m_mediaMode) {
            WKPreferencesSetCaptureAudioInUIProcessEnabled(m_preferences, false);
            WKPreferencesSetCaptureVideoInUIProcessEnabled(m_preferences, false);
        }
#ifdef CUTEFISH_WEBKIT_HAS_WEBGL_PREF
        // CMake defines CUTEFISH_WEBKIT_HAS_WEBGL_PREF when the installed
        // engine declares WKPreferencesSetWebGLEnabled (patch 0003 of the
        // cutefish-webkit spec). Strict windows then have WebGL off in the
        // engine itself; privacy_script's JS removal stays as a backstop.
        WKPreferencesSetWebGLEnabled(m_preferences, m_mediaMode);
#endif
        WKPreferencesSetWebSQLDisabled(m_preferences, true);
        WKPreferencesSetFullScreenEnabled(m_preferences, true);
        WKPreferencesSetStorageBlockingPolicy(m_preferences, kWKBlockThirdPartyStorage);
        WKPreferencesSetLocalStorageEnabled(m_preferences, true); // ephemeral store only
        WKPreferencesSetDatabasesEnabled(m_preferences, false);
        // Hardening (verified against cutefish-webkit WKPreferencesRef.h):
        // no hyperlink auditing / DNS prefetch leaks, no spellcheck
        // dictionary probing, no autofill-ish behaviors, no media
        // capabilities / remote playback fingerprint surface, and no
        // offline application cache of any kind.
        WKPreferencesSetHyperlinkAuditingEnabled(m_preferences, false);
        WKPreferencesSetDNSPrefetchingEnabled(m_preferences, false);
        WKPreferencesSetAsynchronousSpellCheckingEnabled(m_preferences, false);
        // MediaCapabilities stays at the engine default: players (YouTube) use it to pick a codec.
        WKPreferencesSetRemotePlaybackEnabled(m_preferences, false);
        WKPreferencesSetApplePayEnabled(m_preferences, false);
        // WebGL is a build-time feature of the fork (ENABLE_WEBGL);
        // see CUTEFISH_WEBKIT_HAS_WEBGL_PREF above.
        // The engine is built with WebGL (ANGLE) by the COPR spec; media windows
        // get it, strict windows do not (preference above + privacy script).
    }

    m_contentController = WKUserContentControllerCreate();
    if (m_contentController) {
        m_blockerStoreDir = runtimeBlockerDir();
        // Diagnosis: CUTEFISH_NO_ADBLOCK=1 / CUTEFISH_NO_PRIVACY_SCRIPT=1.
        if (!std::getenv("CUTEFISH_NO_ADBLOCK"))
            installAdBlocker(m_contentController, m_blockerStoreDir);
        WKStringRef src = std::getenv("CUTEFISH_NO_PRIVACY_SCRIPT") ? nullptr
            : wkString(buildPrivacyScript(m_mediaMode, m_privacySeed, m_settings.webrtcIpPolicy));
        // nullptr = the PAGE's own world. In cutefish-webkit "" is the default
        // client world, an ISOLATED world: overrides installed there are
        // invisible to page scripts (WKContentWorld.h).
        WKStringRef emptyWorld = nullptr;
        if (src) {
            WKUserScriptRef script = WKUserScriptCreateWithSourceInWorld(
                src, kWKInjectAtDocumentStart, false, emptyWorld);
            if (script) {
                WKUserContentControllerAddUserScript(m_contentController, script);
                release(script);
            }
        }
        release(src);
        release(emptyWorld);
    }
}

WKPageConfigurationRef BrowserWindow::makePageConfiguration()
{
    WKPageConfigurationRef config = WKPageConfigurationCreate();
    if (!config)
        return nullptr;
    if (m_context) WKPageConfigurationSetContext(config, m_context);
    if (m_dataStore) WKPageConfigurationSetWebsiteDataStore(config, m_dataStore);
    if (m_preferences) WKPageConfigurationSetPreferences(config, m_preferences);
    if (m_contentController) WKPageConfigurationSetUserContentController(config, m_contentController);
    WKWebsitePoliciesRef policies = WKWebsitePoliciesCreate();
    if (policies) {
        WKWebsitePoliciesSetContentBlockersEnabled(policies, true);
        WKWebsitePoliciesSetPopUpPolicy(policies, kWKWebsitePopUpPolicyBlock);
        // Autoplay is denied by default (CUTEFISH_AUTOPLAY=muted|all to change).
        {
            // CUTEFISH_AUTOPLAY=deny|muted|all (default deny: muted autoplay
            // heroes made Apple-style pages decode several videos at once in
            // software and stall).
            const char* mode = std::getenv("CUTEFISH_AUTOPLAY");
            const std::string m = mode ? mode : "deny";
            WKWebsitePoliciesSetAutoplayPolicy(policies,
                m == "deny" ? kWKWebsiteAutoplayPolicyDeny
                : m == "all" ? kWKWebsiteAutoplayPolicyAllow
                : kWKWebsiteAutoplayPolicyAllowWithoutSound);
        }
        WKPageConfigurationSetDefaultWebsitePolicies(config, policies);
        release(policies);
    }
    return config;
}

void BrowserWindow::buildUI()
{
    // Root column: row1 = nav + address + window controls, row2 = tabs, then web view.
    // No title bar: row1 itself handles window drag.
    auto root = std::make_unique<BlurColumn>();
    Column* column = root.get();
    column->setSpacing(0);
    m_root = column;

    // The window's own header, as the native apps have it: close, minimize and
    // maximize at the start, at the toolkit's size, centred in the bar. The
    // navigation buttons and the address bar are its content.
    m_header = column->addChild<WindowHeader>(40);
    m_header->setLayoutHints({.fillWidth = true});
    m_header->setButtonsCentered(true);
    auto* topRow = m_header->setContent<DraggableRow>();
    topRow->setSpacing(6);
    topRow->setMargins({0, 4, 6, 4});

    // Left spacer, then back/forward/reload right beside the address bar
    // (they used to sit by the window buttons); spacers still drag the window.
    topRow->addStretch(17.5);
    m_navButtons = topRow->addChild<NavigationButtons>();
    if (m_navButtons->back())
        m_navButtons->back()->onClicked = [this] {
            if (WebView* v = (m_currentTab >= 0 && m_currentTab < int(m_tabs.size())) ? m_tabs[m_currentTab].view : nullptr)
                v->goBack();
        };
    if (m_navButtons->forward())
        m_navButtons->forward()->onClicked = [this] {
            if (WebView* v = (m_currentTab >= 0 && m_currentTab < int(m_tabs.size())) ? m_tabs[m_currentTab].view : nullptr)
                v->goForward();
        };

    m_reloadButton = topRow->addChild<HeaderButton>();
    m_reloadButton->setGlyph("refresh", 16);
    m_reloadButton->onClicked = [this] {
        if (WebView* v = (m_currentTab >= 0 && m_currentTab < int(m_tabs.size())) ? m_tabs[m_currentTab].view : nullptr)
            v->reload();
    };

    // The address bar takes 65% of the room (a third less than before),
    // centred; the spacers around it still drag the window.
    m_addressField = topRow->addChild<AddressField>();
    m_addressField->setPlaceholder("Search or enter address");
    m_addressField->setFontWeight(700);
    // Almost white on the dark translucent field.
    m_addressField->setFrameVisible(false);
    m_addressField->setTextColor(ColorRecipe(Color::rgb(0xf4f4f6)));
    m_addressField->setPlaceholderColor(ColorRecipe(Color::rgb(0xf4f4f6).withAlpha(0.55)));
    {
        // A little shorter than the stock field.
        const double height = std::max(22.0, m_addressField->sizeHint().height - 4);
        m_addressField->setLayoutHints({.fillWidth = true, .stretch = 65, .preferredHeight = height});
    }
    m_addressField->onAccepted = [this] {
        loadAddressText(m_addressField->text());
        // Back to the page, so the bar shows the domain again.
        if (m_currentTab >= 0 && m_currentTab < int(m_tabs.size()) && m_tabs[m_currentTab].view)
            m_tabs[m_currentTab].view->setFocus();
    };
    m_addressField->onTextChanged = []() {};
    m_addressField->onFocusChanged = [this](bool focused) {
        m_addressFocused = focused;
        refreshAddressText();
        if (focused)
            m_addressField->selectAll();
    };
    topRow->addStretch(17.5);

    // Row 2: tabs, as the text editor draws them (the toolkit's WindowTabBar
    // with its track as wide as its tabs and the "+" right after it).
    auto* tabsRow = column->addChild<TabsRow>();
    tabsRow->setLayoutHints({.fillWidth = true});
    m_tabsRow = tabsRow;
    m_tabBar = tabsRow->bar();
    m_tabBar->setTabWidthRange(140, 220);
    m_tabBar->setLoneTabDraggable(false);
    m_tabBar->onCurrentChanged = [this](int index) { selectTab(index); };
    m_tabBar->onCloseRequested = [this](int index) { closeTab(index); };
    m_tabBar->onContextMenuRequested = [this](int index, PointF) { showTabMenu(index, m_tabBar); };

    m_addTabButton = tabsRow->addButton();
    m_addTabButton->setGlyph("window-add", 16);
    m_addTabButton->onClicked = [this] { newTab(m_settings.homepage); };

    // Find bar (ctrl+f / F3): hidden until requested.
    auto* findRow = column->addChild<FindBubble>();
    findRow->setSpacing(6);
    findRow->setMargins({10, 6, 10, 6});
    // Zero room in the column: BlurColumn places it over the page.
    findRow->setLayoutHints({.preferredHeight = 0});
    static_cast<BlurColumn*>(column)->setFloating(findRow, tabsRow);
    m_findBar = findRow;
    m_findField = findRow->addChild<TextField>();
    m_findField->setPlaceholder("Find in page");
    m_findField->setLayoutHints({.fillWidth = true});
    m_findField->onTextChanged = [this] { setFindText(m_findField->text()); };
    m_findCountLabel = findRow->addChild<Label>("");
    auto* findPrev = findRow->addChild<Button>("<");
    findPrev->onClicked = [this] { findStep(true); };
    auto* findNext = findRow->addChild<Button>(">");
    findNext->onClicked = [this] { findStep(false); };
    auto* findClose = findRow->addChild<Button>("X");
    findClose->onClicked = [this] { toggleFindBar(false); };
    findRow->setVisible(false);

    // Downloads panel: hidden until a download starts; rows are
    // (re)built by refreshDownloadsPanel(). Nothing persists.
    auto* dlBar = column->addChild<Column>();
    dlBar->setSpacing(2);
    dlBar->setMargins({6, 2, 6, 2});
    dlBar->setLayoutHints({.fillWidth = true});
    m_downloadsBar = dlBar;
    m_downloadsList = dlBar;
    dlBar->setVisible(false);

    // WebViews are added directly to the root column with fill hints;
    // only the current one is visible (selectTab).
    m_window->setContentView(std::move(root));
    // Transparent, blurred app background (the page itself stays opaque).
    if (m_window->backgroundGlassAvailable())
        m_window->setBackgroundColor(ColorRecipe([](const ColorProvider&) {
            return Theme::current().background.withAlpha(0.8);
        }));
    m_window->setHeaderDarkMode(Theme::current().darkMode);
    buildMainMenu();

    m_window->onCloseRequested = [this] { requestClose(); };
    m_window->onActiveChanged = [this] {
        bool active = m_window->isActive();
        for (auto& tab : m_tabs)
            if (tab.view) WKViewSetActive(tab.view->wkView(), active);
    };

    // Shortcuts (only when no view takes the key, e.g. address bar up).
    // Control, and Super (the Command key of a Mac keyboard) for the same.
    for (uint32_t modifier : {uint32_t(ControlModifier), uint32_t(SuperModifier)}) {
        m_window->addShortcut(modifier, key::letter('t'), [this] { newTab(m_settings.homepage); });
        m_window->addShortcut(modifier, key::letter('w'), [this] { if (m_currentTab >= 0) closeTab(m_currentTab); });
        m_window->addShortcut(modifier, key::letter('l'), [this] {
            if (m_addressField) { m_addressField->setFocus(); m_addressField->selectAll(); }
        });
        m_window->addShortcut(modifier, key::letter('q'), [this] { requestClose(); });
        m_window->addShortcut(modifier, key::letter('f'), [this] { toggleFindBar(true); });
    }
    m_window->addShortcut(NoModifier, (key::F1 + 2), [this] { findStep(false); });
    m_window->addShortcut(ShiftModifier, (key::F1 + 2), [this] { findStep(true); });
    m_window->addShortcut(NoModifier, key::Escape, [this] {
        if (m_findBar && m_findBar->isVisible()) { toggleFindBar(false); return; }
        if (m_currentTab >= 0 && m_currentTab < int(m_tabs.size()) && m_tabs[m_currentTab].view
            && WKViewIsFullScreen(m_tabs[m_currentTab].view->wkView()))
            WKViewRequestExitFullScreen(m_tabs[m_currentTab].view->wkView());
    });
    m_window->addShortcut(ControlModifier, key::letter('r'), [this] {
        if (WebView* v = (m_currentTab >= 0 && m_currentTab < int(m_tabs.size())) ? m_tabs[m_currentTab].view : nullptr)
            v->reload();
    });
}

void BrowserWindow::applyChromeState()
{
    if (!m_window) return;
    m_window->setTitle(m_mediaMode ? "Cutefish Browser (calls)" : "Cutefish Browser");
}

void BrowserWindow::show()
{
    if (m_window) m_window->show();
    selectTab(m_currentTab >= 0 ? m_currentTab : 0);
    if (m_focusAddressOnShow)
        focusAddressBar();
}

WebView* BrowserWindow::newTab(const std::string& url)
{
    if (!m_sandboxError.empty() || m_closing)
        return nullptr; // no web content without the sandbox
    WKPageConfigurationRef config = makePageConfiguration();
    if (!config)
        return nullptr;
    double w = m_window ? m_window->size().width : 1100;
    double h = m_window ? m_window->size().height - 90 : 650;
    if (w < 100) w = 800;
    if (h < 100) h = 600;
    auto view = std::make_unique<WebView>(config, w, h);
    release(config);
    WebView* raw = view.get();
    if (!raw->page())
        return nullptr;

    view->setLayoutHints({.fillWidth = true, .fillHeight = true, .stretch = 1});
    view->setDarkAppearance(Theme::current().darkMode);
    if (m_window) view->setDeviceScale(m_window->scale());
    view->onNavigationChanged = [this, raw] { onPageNavigationChanged(raw); };
    view->onCloseRequested = [this, raw] { onPageCloseRequested(raw); };
    view->onPointerLeft = [this, raw] { clearHoverStatus(raw); };
    // onCreateNewPage is wired through PageClients (UI client), not here.

    installPageClients(this, raw, raw->page());

    m_tabs.push_back(Tab{ raw, {} });
    int index = int(m_tabs.size()) - 1;
    if (m_tabBar)
        { m_tabBar->insertTab(index, url.empty() ? "New Tab" : url); if (m_tabsRow) m_tabsRow->requestLayout(); }
    if (m_root)
        { m_root->addChild(std::move(view)); raiseFindBar(); } // view tree owns it; Tab::view is non-owning
    selectTab(index);
    std::string target;
    if (!url.empty()) target = normalizeAddress(url, m_settings);
    else if (!m_settings.homepage.empty()) target = m_settings.homepage;
    if (!m_sandboxVerified) {
        // Fail closed: about:blank makes the web process start; the real
        // page loads only after that process is verified inside bubblewrap.
        raw->loadURL("about:blank");
        if (!target.empty() && target != "about:blank")
            m_pendingLoads.push_back({raw, target});
        startSandboxGate();
    } else if (!target.empty()) {
        raw->loadURL(target);
    }
    if (url.empty()) {
        // A blank new tab / new window: the cursor goes to the address bar.
        m_focusAddressOnShow = true;
        cutefish::ui::Application::instance()->loop().post([this, alive = std::weak_ptr<bool>(m_alive)] {
            auto a = alive.lock();
            if (a && *a && !m_closing)
                focusAddressBar();
        });
    }
    return raw;
}

void BrowserWindow::focusAddressBar()
{
    if (!m_addressField)
        return;
    m_addressField->setFocus();
    m_addressField->selectAll();
}

// Destroys `view` on a later loop turn. The loop's task type must be copyable,
// so the move-only owner travels inside a shared_ptr.
static void deferDestroy(std::unique_ptr<cutefish::ui::View> view)
{
    auto holder = std::make_shared<std::unique_ptr<cutefish::ui::View>>(std::move(view));
    cutefish::ui::Application::instance()->loop().post([holder] { holder->reset(); });
}

void BrowserWindow::closeTab(int index)
{
    if (m_closing || index < 0 || index >= int(m_tabs.size()))
        return;
    WebView* view = m_tabs[index].view;
    View* crashPanel = m_tabs[index].crashPanel;
    m_pendingLoads.erase(std::remove_if(m_pendingLoads.begin(), m_pendingLoads.end(),
                             [view](const PendingLoad& p) { return p.view == view; }),
                         m_pendingLoads.end());
    if (index == m_currentTab) {
        m_tabs[index].hoverStatus.clear();
    }
    // Detach from the tab list FIRST: WKPageClose is synchronous enough
    // that the UI client's close callback can re-enter here, and it must
    // find this tab already gone instead of double-closing it.
    m_tabs.erase(m_tabs.begin() + index);
    invalidatePageClients(view); // late WebKit callbacks must not reach this window/view
    if (view && view->page()) {
        WKBackForwardListClear(WKPageGetBackForwardList(view->page()));
        WKPageClose(view->page());
    }
    // Detach from the tree now (so it is never painted or found again),
    // but do NOT destroy the WebView here: closeTab can be running inside
    // WebKit's UI-client close dispatch (script window.close()), with
    // WebKit frames still on the stack expecting the WKView/WKPage to
    // survive until they unwind. Letting the takeChild() temporary die
    // at the end of this statement would release the WKView (and thus
    // the WKPage) mid-dispatch. Move it into a posted task that destroys
    // it on the next loop turn instead -- the same deferral Menu/DialogWindow
    // use for their own teardown. Posted BEFORE requestClose() below, and
    // runPosted() preserves queue order, so on the last-tab path the view
    // is gone before the window task erases this BrowserWindow.
    std::unique_ptr<View> closingView; // takeChild returns the base type; ~View is virtual
    if (m_root && view)
        closingView = m_root->takeChild(view);
    if (closingView) {
        deferDestroy(std::move(closingView));
    }
    // Same deferred teardown for this tab's crash panel, if it had one.
    std::unique_ptr<View> closingPanel;
    if (m_root && crashPanel)
        closingPanel = m_root->takeChild(crashPanel);
    if (closingPanel) {
        deferDestroy(std::move(closingPanel));
    }
    if (m_tabBar)
        { m_tabBar->removeTab(index); if (m_tabsRow) m_tabsRow->requestLayout(); }
    if (m_tabs.empty()) {
        m_currentTab = -1;
        if (!m_sandboxError.empty()) { // lockdown: keep the window to show why
            showFatalPanel();
            return;
        }
        // Closing the last tab closes the window.
        requestClose();
        return;
    }
    int next = std::min(index, int(m_tabs.size()) - 1);
    selectTab(next);
}

void BrowserWindow::selectTab(int index)
{
    if (index < 0 || index >= int(m_tabs.size()))
        return;
    m_currentTab = index;
    if (m_tabBar)
        m_tabBar->setCurrentIndex(index);
    for (int i = 0; i < int(m_tabs.size()); ++i) {
        WebView* v = m_tabs[i].view;
        if (!v) continue;
        bool current = (i == index);
        // A tab in a crash loop shows its native panel, not the dead view.
        bool showView = current && !m_tabs[i].crashLoop;
        v->setVisible(showView);
        if (m_tabs[i].crashPanel)
            m_tabs[i].crashPanel->setVisible(m_tabs[i].crashLoop && current);
        if (auto* wv = v->wkView()) {
            WKViewSetVisible(wv, showView);
            WKViewSetInWindow(wv, current && !m_tabs[i].crashLoop);
            if (current && m_window) {
                WKViewSetActive(wv, m_window->isActive());
                v->setDeviceScale(m_window->scale());
                if (!m_tabs[i].crashLoop) v->applySize();
            }
        }
    }
    // Switching tabs: progress bar follows the newly visible tab,
    // and any find count belonged to the previous page.
    m_findCount = 0;
    if (m_findCountLabel) m_findCountLabel->setText("");
    refreshProgressBar();
    updateAddressBar();
    refreshStatusLabel(); // switching tabs must not keep the old tab's hover URL
    if (WebView* v = m_tabs[index].view) {
        if (!m_tabs[index].crashLoop) {
            v->requestPaint();
            // Keep keyboard/web focus in the page when switching to a tab.
            if (m_window && m_window->isActive())
                v->setFocus();
        } else if (m_tabs[index].crashPanel) {
            m_tabs[index].crashPanel->requestPaint();
        }
    }
}

int BrowserWindow::currentTabIndex() const { return m_currentTab; }

WebView* BrowserWindow::webViewForPage(WKPageRef page)
{
    for (auto& tab : m_tabs)
        if (tab.view && tab.view->page() == page)
            return tab.view;
    return nullptr;
}

void BrowserWindow::onPageNavigationChanged(WebView* view)
{
    if (m_closing || !view)
        return;
    int idx = -1;
    for (int i = 0; i < int(m_tabs.size()); ++i)
        if (m_tabs[i].view == view) idx = i;
    if (idx < 0)
        return;
    // A navigation that actually commits breaks the crash loop: the
    // page survived, so forget recent crashes and drop any panel.
    {
        WKURLRef committed = view->page() ? WKPageCopyCommittedURL(view->page()) : nullptr;
        std::string committedStr = committed ? toStdString(committed) : std::string();
        bool committedAny = !committedStr.empty() && committedStr != "about:blank";
        release(committed);
        if (committedAny && m_tabs[idx].crashLoop && !m_tabs[idx].crashes.empty()) {
            m_tabs[idx].crashes.clear();
            m_tabs[idx].crashLoop = false;
            hideCrashPanel(idx);
        }
    }
    std::string title = view->title();
    std::string url = view->committedUrl();
    if (url.empty()) url = view->activeUrl();
    if (title.empty()) title = url.empty() ? "New Tab" : url;
    if (m_tabBar)
        m_tabBar->setTabTitle(idx, title);
    if (idx == m_currentTab) {
        m_tabs[idx].hoverStatus.clear();
        // Navigation events also drive progress (state client is the
        // primary source; this covers finishes/fails too).
        if (view->page()) {
            double prog = WKPageGetEstimatedProgress(view->page());
            // didFinish/didFail: WebKit reports ~1.0 or resets to 0.
            m_tabs[idx].progress = prog;
            m_tabs[idx].loading = prog > 0.0 && prog < 1.0;
        }
        refreshProgressBar();
        updateAddressBar();
        refreshStatusLabel();
    }
}


// --- Smart crash recovery ----------------------------------------------
// A dead web process normally just needs a reload, but a page that
// crashes on load would loop crash->reload forever and can wedge the UI.
// Per tab we keep the timestamps of recent crashes: the first two are
// auto-reloaded (back/forward list cleared first, so WebKit cannot
// restore the corrupt state that crashed), the third within 10 s stops
// the loop and shows a static native panel. The "Recargar manualmente"
// button (and any fresh navigation) resets the counter.

void BrowserWindow::onWebProcessCrashed(WebView* view)
{
    if (m_closing || !view || !view->page())
        return;
    int idx = -1;
    for (int i = 0; i < int(m_tabs.size()); ++i)
        if (m_tabs[i].view == view) { idx = i; break; }
    if (idx < 0)
        return;
    Tab& tab = m_tabs[idx];

    // Destroy the corrupt state before any reload: dropping the whole
    // back/forward list forces a fresh load instead of WebKit trying to
    // restore/restore-state the exact memory that just died. Same call
    // closeTab()/wipeEphemeralData() already use, scoped to this tab.
    if (WKBackForwardListRef list = WKPageGetBackForwardList(view->page()))
        WKBackForwardListClear(list);

    const auto now = std::chrono::steady_clock::now();
    // Prune crashes older than the 10 s window, then record this one.
    while (!tab.crashes.empty() && now - tab.crashes.front() > std::chrono::seconds(10))
        tab.crashes.erase(tab.crashes.begin());
    tab.crashes.push_back(now);

    if (int(tab.crashes.size()) >= 3) {
        // Crash loop: stop auto-reloading, show the static native panel.
        tab.crashLoop = true;
        tab.loading = false;
        tab.progress = 0;
        if (idx == m_currentTab) {
            refreshProgressBar();
            setStatusText("");
        }
        if (m_tabBar) {
            std::string title = view->title();
            if (title.empty()) title = view->committedUrl();
            if (title.empty()) title = "New Tab";
            m_tabBar->setTabTitle(idx, title);
        }
        showCrashPanel(idx);
        return;
    }
    // Isolated crash: reload the page in a fresh web process.
    view->reload();
}

void BrowserWindow::showCrashPanel(int index)
{
    if (!m_root || index < 0 || index >= int(m_tabs.size()))
        return;
    Tab& tab = m_tabs[index];
    if (tab.crashPanel) { // already shown (further crashes while dead)
        tab.crashPanel->setVisible(index == m_currentTab);
        if (tab.view) tab.view->setVisible(false);
        return;
    }
    // Hide the dead web view, but keep it in the tree: its WKView/WKPage
    // must survive (same reentrancy rule as closeTab) and manual reload
    // brings it back. The panel takes its place in the column.
    if (tab.view) tab.view->setVisible(false);

    auto panel = std::make_unique<Column>();
    panel->setSpacing(14);
    panel->setMargins(Margins::all(32));
    panel->setLayoutHints({.fillWidth = true, .fillHeight = true, .stretch = 1});
    panel->addStretch();
    auto* label = panel->addChild<Label>(
        "Esta pestaña se ha roto de forma continua.");
    label->setWrap(true);
    label->setWeight(600);
    label->setLayoutHints({.fillWidth = true});
    auto* buttonRow = panel->addChild<Row>();
    buttonRow->addStretch();
    auto* reloadButton = buttonRow->addChild<Button>("Recargar manualmente");
    // Capture the view, not the index: indices shift when other tabs
    // close. manualReload() re-resolves the tab by view pointer.
    WebView* view = tab.view;
    reloadButton->onClicked = [this, view] {
        for (int i = 0; i < int(m_tabs.size()); ++i)
            if (m_tabs[i].view == view) { manualReload(i); return; }
    };
    buttonRow->addStretch();
    panel->addStretch();
    tab.crashPanel = panel.get();
    panel->setVisible(index == m_currentTab); // only the selected tab shows it
    m_root->addChild(std::move(panel));
    // Panel is visible only while its tab is selected (selectTab also
    // enforces this); make the web view's invisibility stick too.
    if (index == m_currentTab && tab.view)
        if (tab.view->wkView()) WKViewSetVisible(tab.view->wkView(), false);
}

void BrowserWindow::hideCrashPanel(int index)
{
    if (index < 0 || index >= int(m_tabs.size()))
        return;
    Tab& tab = m_tabs[index];
    if (!tab.crashPanel)
        return;
    // Detach now; destroy deferred (posted), like closeTab()'s view:
    // we may be inside a button callback still on this panel's stack.
    std::unique_ptr<View> closing;
    if (m_root) closing = m_root->takeChild(tab.crashPanel);
    tab.crashPanel = nullptr;
    if (closing) {
        deferDestroy(std::move(closing));
    }
    if (tab.view) tab.view->setVisible(index == m_currentTab);
}

void BrowserWindow::manualReload(int index)
{
    if (m_closing || index < 0 || index >= int(m_tabs.size()))
        return;
    Tab& tab = m_tabs[index];
    if (!tab.view || !tab.view->page())
        return;
    // User explicitly asked: reset the loop counter and clear history
    // again, so the reload cannot restore the corrupt state.
    tab.crashes.clear();
    tab.crashLoop = false;
    if (WKBackForwardListRef list = WKPageGetBackForwardList(tab.view->page()))
        WKBackForwardListClear(list);
    hideCrashPanel(index);
    tab.view->setVisible(index == m_currentTab);
    if (index == m_currentTab && tab.view->wkView())
        WKViewSetVisible(tab.view->wkView(), true);
    tab.view->reload();
    if (index == m_currentTab) {
        tab.view->requestPaint();
        refreshProgressBar();
    }
}

// --- Loading progress -------------------------------------------------
void BrowserWindow::onPageProgressChanged(WebView* view)
{
    if (m_closing || !view || !view->page())
        return;
    double progress = WKPageGetEstimatedProgress(view->page());
    for (auto& tab : m_tabs) {
        if (tab.view == view) {
            tab.progress = progress;
            tab.loading = progress > 0.0 && progress < 1.0;
            break;
        }
    }
    if (view == (m_currentTab >= 0 && m_currentTab < int(m_tabs.size()) ? m_tabs[m_currentTab].view : nullptr))
        refreshProgressBar();
}

void BrowserWindow::refreshProgressBar()
{
    if (!m_addressField)
        return;
    double progress = 0;
    bool loading = false;
    if (m_currentTab >= 0 && m_currentTab < int(m_tabs.size())) {
        progress = m_tabs[m_currentTab].progress;
        loading = m_tabs[m_currentTab].loading;
    }
    // A thin line along the bottom of the address bar, drawn over it: the bar
    // keeps its height. Nothing is drawn once loading has finished; a load
    // whose progress is not known yet shows a short stub.
    if (loading)
        m_addressField->setProgress(progress > 0.0 && progress < 1.0 ? progress : 0.08);
    else
        m_addressField->setProgress(0);
}

// --- Find in page ------------------------------------------------------
void BrowserWindow::raiseFindBar()
{
    // The bubble must paint over the pages, which are added after it.
    if (m_root && m_findBar)
        m_root->raiseChild(m_findBar);
}

void BrowserWindow::toggleFindBar(bool show)
{
    if (!m_findBar)
        return;
    m_findBar->setVisible(show);
    raiseFindBar();
    if (m_root) m_root->requestLayout();
    if (!show) {
        m_findText.clear();
        m_findCount = 0;
        if (m_findCountLabel) m_findCountLabel->setText("");
    } else if (m_findField) {
        m_findField->setFocus();
        m_findField->selectAll();
    }
}

void BrowserWindow::setFindText(const std::string& text)
{
    m_findText = text;
    m_findCount = 0;
    if (m_findCountLabel) m_findCountLabel->setText(text.empty() ? "" : "...");
    if (m_currentTab < 0 || m_currentTab >= int(m_tabs.size()))
        return;
    WebView* v = m_tabs[m_currentTab].view;
    if (!v || !v->page())
        return;
    if (text.empty()) {
        WKPageHideFindUI(v->page());
        return;
    }
    WKStringRef needle = wkString(text);
    WKPageFindString(v->page(), needle,
                     kWKFindOptionsCaseInsensitive | kWKFindOptionsWrapAround |
                         kWKFindOptionsShowHighlight | kWKFindOptionsShowFindIndicator,
                     1000);
    release(needle);
}

void BrowserWindow::findStep(bool backwards)
{
    if (m_currentTab < 0 || m_currentTab >= int(m_tabs.size()))
        return;
    WebView* v = m_tabs[m_currentTab].view;
    if (!v || !v->page())
        return;
    if (!m_findBar || !m_findBar->isVisible())
        toggleFindBar(true);
    if (m_findText.empty())
        return;
    WKStringRef needle = wkString(m_findText);
    uint32_t options = kWKFindOptionsCaseInsensitive | kWKFindOptionsWrapAround |
                       kWKFindOptionsShowHighlight | kWKFindOptionsShowFindIndicator;
    if (backwards)
        options |= kWKFindOptionsBackwards;
    WKPageFindString(v->page(), needle, options, 1000);
    release(needle);
}

void BrowserWindow::onFindCount(WebView* view, unsigned count)
{
    if (m_closing || !view)
        return;
    if (view != (m_currentTab >= 0 && m_currentTab < int(m_tabs.size()) ? m_tabs[m_currentTab].view : nullptr))
        return;
    m_findCount = count;
    if (m_findCountLabel) {
        if (m_findText.empty())
            m_findCountLabel->setText("");
        else if (count == 0)
            m_findCountLabel->setText("Not found");
        else
            m_findCountLabel->setText(std::to_string(count) + " found");
    }
}

// --- Downloads panel ---------------------------------------------------
std::string BrowserWindow::formatBytes(long long bytes)
{
    if (bytes < 0) return "?";
    const char* units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    double v = double(bytes);
    int i = 0;
    while (v >= 1024.0 && i < 4) { v /= 1024.0; ++i; }
    if (i == 0) return std::to_string(bytes) + " B";
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f %s", v, units[i]);
    return buf;
}

void BrowserWindow::onDownloadStarted(WKDownloadRef download, const std::string& suggestedName)
{
    if (m_closing || !download)
        return;
    std::erase_if(m_downloads, [](const DownloadEntry& e) { return e.done; });
    DownloadEntry e;
    e.download = static_cast<WKDownloadRef>(WKRetain(download));
    e.filename = suggestedName.empty() ? "download" : suggestedName;
    m_downloads.push_back(std::move(e));
    refreshDownloadsPanel();
}

void BrowserWindow::onDownloadProgress(WKDownloadRef download, long long written, long long expected)
{
    if (m_closing || !download)
        return;
    for (auto& e : m_downloads) {
        if (e.download != download) continue;
        e.written = written;
        e.expected = expected;
        if (e.bar) {
            if (expected > 0) {
                e.bar->setIndeterminate(false);
                double frac = double(written) / double(expected);
                if (frac < 0) frac = 0;
                if (frac > 1) frac = 1;
                e.bar->setValue(frac);
            } else {
                e.bar->setIndeterminate(true);
            }
        }
        if (e.label)
            e.label->setText(e.filename + "  " + formatBytes(written) +
                             (expected > 0 ? " / " + formatBytes(expected) : ""));
        break;
    }
}

void BrowserWindow::onDownloadFinished(WKDownloadRef download, bool success)
{
    if (!download)
        return;
    for (size_t i = 0; i < m_downloads.size(); ++i) {
        if (m_downloads[i].download != download) continue;
        m_downloads[i].done = true;
        if (m_downloads[i].label)
            m_downloads[i].label->setText(m_downloads[i].filename + (success ? "  done" : "  failed/cancelled"));
        if (m_downloads[i].bar) {
            m_downloads[i].bar->setIndeterminate(false);
            if (success) m_downloads[i].bar->setValue(1);
        }
        if (m_downloads[i].cancelButton)
            m_downloads[i].cancelButton->setVisible(false);
        if (m_downloads[i].download) {
            WKRelease(m_downloads[i].download);
            m_downloads[i].download = nullptr;
        }
        break;
    }
    // Keep finished rows briefly visible, then drop them -- but never
    // persist a record: entries live only in this window.
    refreshDownloadsPanel();
}

void BrowserWindow::cancelDownload(WKDownloadRef download)
{
    if (!download)
        return;
    WKDownloadCancel(download, nullptr, [](WKDataRef, const void*) {});
    // didFailWithError follows and updates the row via onDownloadFinished.
}

void BrowserWindow::refreshDownloadsPanel()
{
    if (!m_downloadsBar || !m_downloadsList)
        return;
    // Pruning happens in onDownloadStarted() (a finished row stays
    // visible until the next download begins).
    // Drop finished entries from a previous refresh cycle: rebuild
    // rows from scratch each time (downloads are rare/small-N).
    while (!m_downloadsList->children().empty()) {
        // takeChild(0-child): rebuild rows; let each row die with its
        // unique_ptr at scope end (matches closeTab deferral pattern
        // only where reentrancy matters -- here we are on the loop).
        auto* first = m_downloadsList->children().front().get();
        auto owned = m_downloadsList->takeChild(first);
        (void)owned;
    }
    bool anyActive = false;
    bool anyRow = false;
    for (auto& e : m_downloads) {
        if (e.done && e.written == 0 && e.download == nullptr)
            continue;
        anyRow = true;
        auto* row = m_downloadsList->addChild<Row>();
        row->setSpacing(6);
        row->setLayoutHints({.fillWidth = true});
        e.label = row->addChild<Label>(e.filename);
        e.label->setLayoutHints({.fillWidth = true});
        e.bar = row->addChild<ProgressBar>();
        e.bar->setLayoutHints({.fillWidth = true});
        if (e.expected > 0) {
            e.bar->setIndeterminate(false);
            double frac = e.expected ? double(e.written) / double(e.expected) : 0;
            if (frac < 0) frac = 0;
            if (frac > 1) frac = 1;
            e.bar->setValue(frac);
        } else {
            e.bar->setIndeterminate(true);
        }
        if (e.done) {
            if (e.label) e.label->setText(e.filename + "  done");
        } else {
            anyActive = true;
        }
        e.cancelButton = row->addChild<Button>("Cancel");
        WKDownloadRef dl = e.download;
        e.cancelButton->onClicked = [this, dl] { if (dl) cancelDownload(dl); };
        if (e.done) e.cancelButton->setVisible(false);
    }
    (void)anyActive;
    m_downloadsBar->setVisible(anyRow);
}

void BrowserWindow::setStatusText(const std::string&)
{
    // The status bar is gone; hover URLs show as the page's tooltip.
}

void BrowserWindow::setHoverStatus(WebView* view, const std::string& text)
{
    if (m_closing || !view)
        return;
    for (auto& tab : m_tabs) {
        if (tab.view == view) {
            tab.hoverStatus = text;
            view->setHoverLink(text);
            break;
        }
    }
    refreshStatusLabel();
}

void BrowserWindow::clearHoverStatus(WebView* view)
{
    if (!view)
        return;
    for (auto& tab : m_tabs) {
        if (tab.view == view) {
            tab.hoverStatus.clear();
            view->setHoverLink({});
        }
    }
    refreshStatusLabel();
}

void BrowserWindow::refreshStatusLabel()
{
    // Nothing to redraw: each page carries its own hover link (tooltip and
    // hand cursor).
}

// --- Dynamic permission prompt (geolocation / camera / mic / notifications) ---
std::string BrowserWindow::originToString(WKSecurityOriginRef origin)
{
    if (!origin)
        return "(unknown origin)";
    WKStringRef str = WKSecurityOriginCopyToString(origin);
    std::string out = toStdString(str);
    release(str);
    if (!out.empty())
        return out;
    WKStringRef protocolRef = WKSecurityOriginCopyProtocol(origin);
    std::string protocol = toStdString(protocolRef);
    release(protocolRef);
    WKStringRef hostRef = WKSecurityOriginCopyHost(origin);
    std::string host = toStdString(hostRef);
    release(hostRef);
    unsigned short port = WKSecurityOriginGetPort(origin);
    if (host.empty())
        return "(unknown origin)";
    out = protocol.empty() ? host : protocol + "://" + host;
    if (port)
        out += ":" + std::to_string(port);
    return out;
}

void BrowserWindow::askPermission(WKSecurityOriginRef origin, const std::string& what,
                                  std::function<void(bool allowed)> answer)
{
    if (!answer)
        return;
    if (m_closing || !m_window) { answer(false); return; }
    if (m_permissionDialog || m_pendingPermission) { // one at a time
        answer(false);
        return;
    }
    m_pendingPermission = std::move(answer);
    auto originStr = originToString(origin);
    m_permissionDialog = std::make_unique<cutefish::ui::ConfirmDialog>(
        m_window.get(), "Permission requested",
        originStr + " is asking for " + what + ". Allow only if you trust this site. "
        "Nothing is saved: the answer dies with this window.");
    m_permissionDialog->setConfirmText("Allow");
    m_permissionDialog->setCancelText("Block");
    m_permissionDialog->setCancelVisible(true);
    // Captured answer runs exactly once; dialog reset is posted (finish()
    // is still on the stack inside the button handler).
    m_permissionDialog->onAccepted = [this] {
        if (m_pendingPermission) { auto a = std::move(m_pendingPermission); m_pendingPermission = nullptr; a(true); }
        cutefish::ui::Application::instance()->loop().post([this] { m_permissionDialog.reset(); });
    };
    m_permissionDialog->onRejected = [this] {
        if (m_pendingPermission) { auto a = std::move(m_pendingPermission); m_pendingPermission = nullptr; a(false); }
        cutefish::ui::Application::instance()->loop().post([this] { m_permissionDialog.reset(); });
    };
    m_permissionDialog->show();
}

void BrowserWindow::onPageCloseRequested(WebView* view)
{
    if (m_closing)
        return;
    for (int i = 0; i < int(m_tabs.size()); ++i) {
        if (m_tabs[i].view == view) {
            closeTab(i);
            return;
        }
    }
}

WKPageRef BrowserWindow::onCreateNewPage(WKPageConfigurationRef config, WKNavigationActionRef action)
{
    if (m_closing)
        return nullptr;
    // Popup / target=_blank: already-configured config handed to us.
    // Create the page, wrap it in a new tab in THIS window, load the action URL.
    std::string url;
    if (action) {
        WKURLRequestRef req = WKNavigationActionCopyRequest(action);
        if (req) {
            WKURLRef u = WKURLRequestCopyURL(req);
            url = toStdString(u);
            release(u);
            release(req);
        }
    }
    // config is +0 (borrowed); our WebView creator expects ownership of a config.
    // WKViewCreate copies what it needs; create view then release our ref if we made one.
    double w = m_window ? m_window->size().width : 1000;
    double h = m_window ? m_window->size().height - 90 : 650;
    auto view = std::make_unique<WebView>(config, w > 0 ? w : 800, h > 0 ? h : 600);
    WebView* raw = view.get();
    if (!raw->page())
        return nullptr;
    view->setLayoutHints({.fillWidth = true, .fillHeight = true, .stretch = 1});
    view->setDarkAppearance(Theme::current().darkMode);
    if (m_window) view->setDeviceScale(m_window->scale());
    view->onNavigationChanged = [this, raw] { onPageNavigationChanged(raw); };
    view->onCloseRequested = [this, raw] { onPageCloseRequested(raw); };
    view->onPointerLeft = [this, raw] { clearHoverStatus(raw); };
    installPageClients(this, raw, raw->page());
    m_tabs.push_back(Tab{ raw, {} });
    int index = int(m_tabs.size()) - 1;
    if (m_tabBar)
        { m_tabBar->insertTab(index, url.empty() ? "New Tab" : url); if (m_tabsRow) m_tabsRow->requestLayout(); }
    if (m_root) {
        m_root->addChild(std::move(view));
        raiseFindBar();
    }
    selectTab(index);
    raw->setFocus();
    // The engine adopts the returned page (it expects +1). Without this the
    // page was released once too often and later used after free (the
    // WKPageCopyActiveURL crash on tab select).
    WKRetain(raw->page());
    return raw->page();
}

void BrowserWindow::syncWebViewVisibility(WebView* view)
{
    if (!view || !view->wkView())
        return;
    bool visible = view == (m_currentTab >= 0 ? m_tabs[m_currentTab].view : nullptr);
    for (auto& tab : m_tabs)
        if (tab.view == view && tab.crashLoop)
            visible = false; // crash panel owns this tab's area now
    WKViewSetVisible(view->wkView(), visible);
}

void BrowserWindow::updateAddressBar()
{
    if (!m_addressField || m_suppressAddressUpdate)
        return;
    if (m_currentTab < 0 || m_currentTab >= int(m_tabs.size()))
        return;
    WebView* v = m_tabs[m_currentTab].view;
    if (!v) return;
    std::string url = v->activeUrl();
    if (url.empty()) url = v->committedUrl();
    m_addressUrl = url;
    refreshAddressText();
}

// Unfocused: the domain only, bold. Focused: the whole address, regular
// weight. While the user is editing, their text is left alone.
void BrowserWindow::refreshAddressText()
{
    if (!m_addressField)
        return;
    m_suppressAddressUpdate = true;
    m_addressField->setFontWeight(m_addressFocused ? 400 : 700);
    if (!m_addressFocused || m_addressField->text().empty() || m_addressField->text() == displayDomain(m_addressUrl))
        m_addressField->setText(m_addressFocused ? m_addressUrl : displayDomain(m_addressUrl));
    m_suppressAddressUpdate = false;
}

void BrowserWindow::loadAddressText(const std::string& text)
{
    if (m_currentTab < 0 || m_currentTab >= int(m_tabs.size())) {
        newTab(text);
        return;
    }
    // Typing a fresh address in a crash-looped tab is an explicit user
    // navigation: reset the counter and drop the panel, like manual reload.
    if (m_tabs[m_currentTab].crashLoop) {
        m_tabs[m_currentTab].crashes.clear();
        m_tabs[m_currentTab].crashLoop = false;
        if (WebView* v = m_tabs[m_currentTab].view)
            if (WKBackForwardListRef list = WKPageGetBackForwardList(v->page()))
                WKBackForwardListClear(list);
        hideCrashPanel(m_currentTab);
    }
    std::string url = normalizeAddress(text, m_settings);
    if (WebView* v = m_tabs[m_currentTab].view)
        v->loadURL(url);
}

void BrowserWindow::showFatalPanel()
{
    if (!m_root || m_fatalPanel)
        return;
    auto panel = std::make_unique<Column>();
    panel->setSpacing(14);
    panel->setMargins(Margins::all(32));
    panel->setLayoutHints({.fillWidth = true, .fillHeight = true, .stretch = 1});
    panel->addStretch();
    auto* title = panel->addChild<Label>("The browser cannot run safely here");
    title->setWrap(true);
    title->setWeight(600);
    title->setLayoutHints({.fillWidth = true});
    auto* detail = panel->addChild<Label>(m_sandboxError);
    detail->setWrap(true);
    detail->setLayoutHints({.fillWidth = true});
    auto* buttonRow = panel->addChild<Row>();
    buttonRow->addStretch();
    auto* closeButton = buttonRow->addChild<Button>("Close");
    closeButton->onClicked = [this] { requestClose(); };
    buttonRow->addStretch();
    panel->addStretch();
    m_fatalPanel = panel.get();
    m_root->addChild(std::move(panel));
}

void BrowserWindow::sandboxLockdown(const std::string& why)
{
    if (m_closing || !m_sandboxError.empty())
        return;
    m_sandboxError = why;
    std::fprintf(stderr, "[cutefish-browser] sandbox lockdown: %s\n", why.c_str());
    m_pendingLoads.clear();
    // Drop every page; the last closeTab() shows the fatal panel (it sees
    // m_sandboxError) instead of closing the window.
    while (!m_tabs.empty())
        closeTab(0);
    showFatalPanel();
}

void BrowserWindow::startSandboxGate()
{
    if (m_gateTimer || m_sandboxVerified || !m_sandboxError.empty())
        return;
    m_gateStart = std::chrono::steady_clock::now();
    m_gateTimer = Application::instance()->loop().startTimer(
        std::chrono::milliseconds(100), false, [this] { m_gateTimer = 0; pollSandboxGate(); });
}

void BrowserWindow::pollSandboxGate()
{
    if (m_closing || m_sandboxVerified || !m_sandboxError.empty())
        return;
    const sandbox_guard::ScanResult scan = sandbox_guard::scanWebProcesses();
    if (!scan.unsandboxed.empty()) {
        sandboxLockdown("A web process is running WITHOUT the bubblewrap sandbox (pid " +
                        std::to_string(scan.unsandboxed.front()) +
                        "). cutefish-webkit may have been built without ENABLE_BUBBLEWRAP_SANDBOX, or it fell back "
                        "to unsandboxed launch. No page was loaded.");
        return;
    }
    if (scan.sandboxed > 0) {
        m_sandboxVerified = true;
        std::vector<PendingLoad> pending;
        pending.swap(m_pendingLoads);
        for (auto& p : pending) {
            for (auto& tab : m_tabs) {
                if (tab.view == p.view) { p.view->loadURL(p.url); break; }
            }
        }
        armSandboxWatch();
        return;
    }
    if (std::chrono::steady_clock::now() - m_gateStart > std::chrono::seconds(20)) {
        sandboxLockdown("No web process could be confirmed inside the bubblewrap sandbox within 20 seconds "
                        "(looking for a process named " CUTEFISH_WEBPROCESS_COMM "* with a seccomp filter and its own "
                        "PID namespace). No page was loaded.");
        return;
    }
    m_gateTimer = Application::instance()->loop().startTimer(
        std::chrono::milliseconds(100), false, [this] { m_gateTimer = 0; pollSandboxGate(); });
}

void BrowserWindow::armSandboxWatch()
{
    if (m_watchTimer)
        return;
    m_watchTimer = Application::instance()->loop().startTimer(
        std::chrono::milliseconds(3000), false, [this] {
            m_watchTimer = 0;
            if (m_closing || !m_sandboxError.empty())
                return;
            const sandbox_guard::ScanResult scan = sandbox_guard::scanWebProcesses();
            if (!scan.unsandboxed.empty()) {
                sandboxLockdown("A web process started outside the bubblewrap sandbox (pid " +
                                std::to_string(scan.unsandboxed.front()) + "). All pages were closed.");
                return;
            }
            armSandboxWatch();
        });
}

void BrowserWindow::wipeEphemeralData()
{
    if (m_wiped)
        return;
    m_wiped = true;
    for (auto& tab : m_tabs) {
        if (tab.view && tab.view->page()) {
            WKBackForwardListClear(WKPageGetBackForwardList(tab.view->page()));
        }
    }
    if (m_context)
        WKContextClearVisitedLinks(m_context);
    if (m_dataStore) {
        WKHTTPCookieStoreRef cookies = WKWebsiteDataStoreGetHTTPCookieStore(m_dataStore);
        if (cookies) {
            WKHTTPCookieStoreDeleteAllCookies(cookies, nullptr, [](void*) {});
        }
        uint32_t all = kWKWebsiteDataCookies | kWKWebsiteDataDiskCache | kWKWebsiteDataMemoryCache |
                       kWKWebsiteDataSessionStorage | kWKWebsiteDataLocalStorage | kWKWebsiteDataWebSQLDatabases |
                       kWKWebsiteDataIndexedDBDatabases | kWKWebsiteDataMediaKeys | kWKWebsiteDataHSTSCache |
                       kWKWebsiteDataSearchFieldRecentSearches | kWKWebsiteDataServiceWorkerRegistrations |
                       kWKWebsiteDataDOMCache | kWKWebsiteDataFileSystem;
        // Records live only inside the fetch callback: copy the display
        // names, then remove those records (async; the non-persistent
        // store is discarded with the window anyway -- belt and braces).
        // The completion runs later; ~BrowserWindow releases m_dataStore right
        // after this wipe, so the callback owns its own reference.
        WKRetain(m_dataStore);
        WKWebsiteDataStoreFetchDataRecords(
            m_dataStore, all, const_cast<void*>(static_cast<const void*>(m_dataStore)),
            [](const WKWebsiteDataRecord* records, size_t count, void* context) {
                auto* store = static_cast<WKWebsiteDataStoreRef>(context);
                struct StoreRef { WKWebsiteDataStoreRef s; ~StoreRef() { if (s) WKRelease(s); } } storeRef{store};
                std::vector<std::string> names;
                names.reserve(count);
                for (size_t i = 0; i < count; ++i)
                    if (records[i].displayName)
                        names.emplace_back(records[i].displayName);
                if (names.empty() || !store)
                    return;
                uint32_t types = kWKWebsiteDataCookies | kWKWebsiteDataDiskCache | kWKWebsiteDataMemoryCache |
                                 kWKWebsiteDataSessionStorage | kWKWebsiteDataLocalStorage | kWKWebsiteDataWebSQLDatabases |
                                 kWKWebsiteDataIndexedDBDatabases | kWKWebsiteDataMediaKeys | kWKWebsiteDataHSTSCache |
                                 kWKWebsiteDataSearchFieldRecentSearches | kWKWebsiteDataServiceWorkerRegistrations |
                                 kWKWebsiteDataDOMCache | kWKWebsiteDataFileSystem;
                // The header gives no lifetime guarantee for `displayNames`:
                // upstream currently copies them synchronously, but nothing
                // promises that. Heap-own the names AND the pointer array
                // together, and build the pointers only after the heap
                // allocation exists (never move `names` afterwards -- for
                // short SSO hostnames c_str() points inside the string
                // object itself, so moving/reallocating would leave the
                // pointers dangling at moved-from empties). Both stay alive
                // until WebKit invokes the completion callback.
                struct OwnedNames {
                    std::vector<std::string> names;
                    std::vector<const char*> pointers;
                    WKWebsiteDataStoreRef store = nullptr; // released in the completion
                };
                auto* owned = new OwnedNames();
                WKRetain(store);
                owned->store = store;
                owned->names = std::move(names);
                owned->pointers.reserve(owned->names.size());
                for (auto& n : owned->names)
                    owned->pointers.push_back(n.c_str());
                WKWebsiteDataStoreRemoveDataRecords(
                    store, types, owned->pointers.data(), owned->pointers.size(), owned,
                    [](void* context) {
                        auto* o = static_cast<OwnedNames*>(context);
                        if (o->store) WKRelease(o->store);
                        delete o;
                    });
            });
        // Also remove via typed APIs (no display-name dependency):
        WKWebsiteDataStoreRemoveLocalStorage(m_dataStore, nullptr, [](void*) {});
        WKWebsiteDataStoreRemoveAllIndexedDatabases(m_dataStore, nullptr, [](void*) {});
        WKWebsiteDataStoreRemoveAllServiceWorkerRegistrations(m_dataStore, nullptr, [](void*) {});
        WKWebsiteDataStoreRemoveNetworkCache(m_dataStore, nullptr, [](void*) {});
        WKWebsiteDataStoreRemoveMemoryCaches(m_dataStore, nullptr, [](void*) {});
    }
    if (m_contentController)
        WKUserContentControllerRemoveAllUserScripts(m_contentController);
    if (!m_blockerStoreDir.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(m_blockerStoreDir, ec);
        m_blockerStoreDir.clear();
    }
}
