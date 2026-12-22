#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <chrono>
#include <deque>
#include <vector>

#include <WebKit/WKBase.h> // WKContextRef (no WKContextRef.h upstream)
#include <WebKit/WKPageConfigurationRef.h>
#include <WebKit/WKPreferencesRef.h>
#include <WebKit/WKUserContentControllerRef.h>
#include <WebKit/WKWebsiteDataStoreRef.h>
#include <WebKit/WKDownloadRef.h>

#include "webkit_util.h"
#include "base/signal.h"
#include "ui/dialog_window.h" // DialogWindow, ConfirmDialog
#include "ui/layout.h" // Row (DraggableRow base)
#include "ui/view.h"
#include "ui/window.h"

namespace cutefish::ui {
class Button;
class HeaderButton;
class Label;
class NavigationButtons;
class ProgressBar;
class Menu;
class TextField;
class WindowTabBar;
class WindowHeader;
}

class WebView;

// A chrome row whose empty areas drag the window (demo TitleBar /
// DialogWindow pattern): presses that reach the row itself — not its
// buttons or address field, which sit on top — call Window::startMove().
// Double-click toggles maximize like a WindowHeader bar.
class DraggableRow : public cutefish::ui::Row {
public:
    DraggableRow();
    bool acceptsPointer() const override { return true; }
protected:
    void pointerPress(const cutefish::ui::PointerEvent& event) override;
};




// One window = one isolated instance: its own WKContext, WKWebsiteDataStore
// (non-persistent), WKUserContentController and preferences. Tabs inside
// the window share that context/store; nothing is shared with other
// windows, and everything is discarded when the window closes.
class BrowserWindow {
public:
    // `mediaMode`: this window is a "media window" (WebRTC / camera / mic /
    // WebGL on, top-level navigation limited to the media allowlist; see
    // media_policy.h). Fixed for the life of the window/process.
    explicit BrowserWindow(const BrowserSettings& settings, const std::string& initialUrl = {},
                           bool mediaMode = false);
    ~BrowserWindow();

    bool mediaMode() const { return m_mediaMode; }
    // Non-empty when the bubblewrap sandbox could not be confirmed (see
    // sandbox_guard.h): the window then shows only an error and loads no page.
    const std::string& sandboxError() const { return m_sandboxError; }
    // True (and the caller must Ignore the navigation) when a top-level
    // navigation to `url` belongs in the other kind of window: it has
    // then already been opened there, and a blank originating tab is closed.
    bool routeIfCrossingMode(const std::string& url, WebView* origin);
    // getUserMedia / display capture gate: only media windows, and only
    // while the TOP-LEVEL origin is allowlisted (a third-party iframe on
    // an allowlisted page does not get to ask for the camera).
    bool mediaPermissionAllowed(WKSecurityOriginRef mainOrigin) const;

    BrowserWindow(const BrowserWindow&) = delete;
    BrowserWindow& operator=(const BrowserWindow&) = delete;

    cutefish::ui::Window& window() { return *m_window; }
    void show();

    // Create a tab in this window (shared context/store with siblings).
    WebView* newTab(const std::string& url = {});
    void closeTab(int index);
    void selectTab(int index);
    int tabCount() const { return int(m_tabs.size()); }
    int currentTabIndex() const;

    // Called by WebView callbacks / UI client.
    WebView* webViewForPage(WKPageRef page);
    void onPageNavigationChanged(WebView* view);
    // Hover-status ownership: each tab's last hover text is remembered so a
    // background tab's events can't clobber the visible tab's status, and
    // leaving a link / switching tabs / navigating / closing a tab clears
    // (or restores) the label instead of leaving residual text frozen.
    void setHoverStatus(WebView* view, const std::string& text);
    // Loading progress (WKPageStateClient / WKPageGetEstimatedProgress):
    // only the visible tab drives the bar; finish/fail hides it.
    void onPageProgressChanged(WebView* view);
    void refreshProgressBar(); // draws into the address bar
    // Downloads: live panel entries fed by WKDownloadClient didWriteData;
    // nothing is persisted -- complete entries vanish with the window.
    void onDownloadStarted(WKDownloadRef download, const std::string& suggestedName);
    void onDownloadProgress(WKDownloadRef download, long long written, long long expected);
    void onDownloadFinished(WKDownloadRef download, bool success);
    void cancelDownload(WKDownloadRef download);
    // Find-in-page (WKPageFindClient didCountStringMatches).
    void onFindCount(WebView* view, unsigned count);
    void setFindText(const std::string& text);
    void clearHoverStatus(WebView* view); // clears if `view` owned the label
    void refreshStatusLabel();
    void onPageCloseRequested(WebView* view);
    // Smart crash recovery (WKPageNavigationClient webProcessDidCrash):
    // clears the tab's back/forward list first (so WebKit cannot restore
    // the corrupt state that crashed), then auto-reloads -- unless this
    // is the 3rd crash within 10 s, in which case auto-reload stops and
    // a static native panel ("Esta pestaña se ha roto de forma continua."
    // + Recargar manualmente) replaces the dead web view until the user
    // asks for a manual reload (which resets the counter).
    void onWebProcessCrashed(WebView* view);
    void setStatusText(const std::string& text);
    WKPageRef onCreateNewPage(WKPageConfigurationRef configuration, WKNavigationActionRef action);

    // Called (posted to the loop) when this window is asked to close:
    // invoked by the header close button / compositor close / last tab.
    void requestClose();
    // Main owns every BrowserWindow and erases it when this fires.
    std::function<void(BrowserWindow*)> onWindowClosed;

    static BrowserWindow* createWindow(const BrowserSettings& settings, const std::string& url = {},
                                       bool mediaMode = false);
    // Set by main: open `url` in a NEW window process of the given kind
    // (media = true -> media window). Used for cross-mode navigation.
    static std::function<void(const std::string& url, bool media)> routeToWindowHandler;
    // Set by main: creates AND registers a window (main owns them all).
    // createWindow() delegates here when set, so "New Window" from any
    // window is tracked and destroyed by main like the first one.
    static std::function<BrowserWindow*(const BrowserSettings&, const std::string&)> newWindowHandler;

private:
    void buildUI();
    void buildWebKitContext();
    WKPageConfigurationRef makePageConfiguration();
    void applyChromeState();
    void updateAddressBar();
    void loadAddressText(const std::string& text);
    void openSettingsDialog();
    void wipeEphemeralData();
    void syncWebViewVisibility(WebView* view);
    void toggleFindBar(bool show);
    void raiseFindBar();
    void focusAddressBar();
    bool m_focusAddressOnShow = false;
    void findStep(bool backwards);
    void refreshDownloadsPanel();
    // Crash recovery (per tab): show/hide the native dead-tab panel.
    // Tab's crashPanel is owned by the root column via addChild(); the
    // raw pointer is only valid while the tab exists in m_tabs.
    void showCrashPanel(int index);
    void hideCrashPanel(int index);
    void manualReload(int index); // clear history, reset crashes, reload
    static std::string formatBytes(long long bytes);

    // Alive tokens: async callbacks (ad-block update, posted tasks) hold a
    // weak_ptr and skip work once this window / its Settings dialog is gone,
    // instead of touching a dead `this` or dead widgets.
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    std::shared_ptr<bool> m_settingsAlive;

    // --- bubblewrap enforcement (sandbox_guard.h) ---
    // Fail closed: until a web process has been seen INSIDE the sandbox only
    // about:blank loads; real URLs wait in m_pendingLoads. A later unsandboxed
    // web process locks the window down.
    void showFatalPanel();
    void sandboxLockdown(const std::string& why);
    void startSandboxGate();
    void pollSandboxGate();
    void armSandboxWatch();
    std::string m_sandboxError;
    bool m_sandboxVerified = false;
    struct PendingLoad { WebView* view; std::string url; };
    std::vector<PendingLoad> m_pendingLoads;
    std::chrono::steady_clock::time_point m_gateStart;
    int m_gateTimer = 0;
    int m_watchTimer = 0;
    cutefish::ui::View* m_fatalPanel = nullptr;

    BrowserSettings m_settings;
    bool m_mediaMode = false;
    uint32_t m_privacySeed = 0; // random per window, never persisted (canvas/WebGL noise)

    // Per-window WebKit state (released in destructor / wipe).
    WKWebsiteDataStoreRef m_dataStore = nullptr;
    WKContextRef m_context = nullptr;
    WKUserContentControllerRef m_contentController = nullptr;
    WKPreferencesRef m_preferences = nullptr;
    std::string m_blockerStoreDir; // runtime-ephemeral; removed in wipe

    std::unique_ptr<cutefish::ui::Window> m_window;
    cutefish::ui::View* m_root = nullptr;
    cutefish::ui::WindowTabBar* m_tabBar = nullptr;
    cutefish::ui::NavigationButtons* m_navButtons = nullptr;
    cutefish::ui::HeaderButton* m_reloadButton = nullptr;
    cutefish::ui::HeaderButton* m_addTabButton = nullptr;
    cutefish::ui::WindowHeader* m_header = nullptr;
    cutefish::ui::View* m_tabsRow = nullptr; // relaid out when tabs come and go
    class AddressField* m_addressField = nullptr;
    // The page's address and whether the field is being edited: unfocused it
    // shows only the domain, focused the whole address.
    std::string m_addressUrl;
    bool m_addressFocused = false;
    std::unique_ptr<cutefish::ui::Menu> m_mainMenu; // the global menu
    // Find bar (hidden until Ctrl/Cmd+F): field + count + prev/next/close.
    cutefish::ui::View* m_findBar = nullptr;
    cutefish::ui::TextField* m_findField = nullptr;
    cutefish::ui::Label* m_findCountLabel = nullptr;
    std::string m_findText;
    unsigned m_findCount = 0;
    // Downloads panel (hidden row under the tabs): one row per live
    // download, each with its own ProgressBar + Cancel button.
    cutefish::ui::View* m_downloadsBar = nullptr;
    cutefish::ui::Column* m_downloadsList = nullptr;
    struct DownloadEntry {
        WKDownloadRef download = nullptr; // retained while live
        std::string filename;
        long long written = 0;
        long long expected = -1;
        bool done = false;
        cutefish::ui::ProgressBar* bar = nullptr;
        cutefish::ui::Label* label = nullptr;
        cutefish::ui::Button* cancelButton = nullptr;
    };
    std::vector<DownloadEntry> m_downloads;

    struct Tab {
        WebView* view = nullptr; // owned by the root view tree
        std::string pendingTitle;
        std::string hoverStatus; // this tab's current hover URL; "" = none
        double progress = 0;     // estimated load progress 0..1 (0 = idle)
        bool loading = false;
        // Crash recovery: timestamps of consecutive web-process crashes.
        // >=3 within any 10 s window stops auto-reload (crash panel).
        std::vector<std::chrono::steady_clock::time_point> crashes;
        bool crashLoop = false; // auto-reload stopped; panel shown
        // Native panel replacing the dead web view (owned by root column).
        cutefish::ui::View* crashPanel = nullptr;
    };
    std::vector<Tab> m_tabs;
    int m_currentTab = -1;
    bool m_suppressAddressUpdate = false;
    bool m_wiped = false;
    bool m_closePosted = false;
    std::deque<std::chrono::steady_clock::time_point> m_routeTimes;
    bool m_closing = false; // destructor running: ignore WebKit callbacks

    // Kept alive while shown (gallery pattern); set from openSettingsDialog.
    std::unique_ptr<cutefish::ui::DialogWindow> m_settingsDialog;
    // Menus must outlive popupFor(); held until they close / next open.
    std::unique_ptr<cutefish::ui::Menu> m_menu;
    std::unique_ptr<cutefish::ui::Menu> m_tabMenu;
    void buildMainMenu();
    void refreshAddressText();
    void showTabMenu(int index, cutefish::ui::View* anchor);

    // Permission prompts (geolocation / camera-mic / notifications): shown
    // live via ConfirmDialog, never persisted -- the answer dies with the
    // window. One at a time; further requests are denied until it closes.
    std::unique_ptr<cutefish::ui::ConfirmDialog> m_permissionDialog;
    std::function<void(bool allowed)> m_pendingPermission; // retained request answer
public: // called from the file-local WebKit client trampolines
    void askPermission(WKSecurityOriginRef origin, const std::string& what,
                       std::function<void(bool allowed)> answer);
private:
    static std::string originToString(WKSecurityOriginRef origin);

    // JS alert/confirm/prompt dialogs (gallery pattern with ConfirmDialog / DialogWindow).
public: // called from the file-local WebKit client trampolines
    void showJsAlert(const std::string& text, WKPageRunJavaScriptAlertResultListenerRef listener);
    void showJsConfirm(const std::string& message, WKPageRunJavaScriptConfirmResultListenerRef listener);
    void showJsPrompt(const std::string& message, const std::string& defaultValue,
                      WKPageRunJavaScriptPromptResultListenerRef listener);
private:

    std::unique_ptr<cutefish::ui::ConfirmDialog> m_jsDialog;
    std::unique_ptr<cutefish::ui::DialogWindow> m_jsPromptDialog;
    std::string m_jsPromptInput;
    WKPageRunJavaScriptAlertResultListenerRef   m_jsAlertListener   = nullptr;
    WKPageRunJavaScriptConfirmResultListenerRef m_jsConfirmListener = nullptr;
    WKPageRunJavaScriptPromptResultListenerRef  m_jsPromptListener  = nullptr;

    // Theme::changed subscription; must outlive the connection.
    cutefish::base::Subscription m_themeSubscription;
};
