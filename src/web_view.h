#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

#include <memory>
#include <WebKit/WKBase.h> // WKPageRef (no WKPageRef.h upstream)
#include <WebKit/WKView.h>

#include "ui/bitmap.h"
#include "ui/canvas_2d.h" // DmaBufImage (BufferSlot member)
#include "ui/event.h"     // FocusReason, PointerEvent
#include "ui/geometry.h"  // PointF
#include "ui/view.h"

namespace cutefish::ui { class Menu; class Painter; }

// One tab's web view: owns a WKView (hence its WKPage) and paints the
// latest frame WebKit renders into -- DMA-BUF via the toolkit's GPU import
// (zero-copy) when the compositor offers it, shared memory (CPU copy) as
// the fallback when it does not or when the canvas has no GPU context.
class WebView : public cutefish::ui::View {
public:
    WebView(WKPageConfigurationRef configuration, double width, double height);
    ~WebView() override;

    WebView(const WebView&) = delete;
    WebView& operator=(const WebView&) = delete;

    WKPageRef page() const { return m_page; }
    WKViewRef wkView() const { return m_view; }

    void loadURL(const std::string& url);
    void reload();
    void stopLoading();
    void goBack();
    void goForward();
    bool canGoBack() const;
    bool canGoForward() const;
    std::string title() const;
    std::string activeUrl() const;
    std::string committedUrl() const;

    void setDarkAppearance(bool dark);
    void setDeviceScale(double scale);
    // The link under the pointer, "" for none: shown as the tooltip, and the
    // hand cursor over it when the page did not choose another cursor.
    void setHoverLink(const std::string& url);
    void applySize(); // pushes geometry * scale to WKView

    // Callbacks into BrowserWindow / tab management.
    std::function<void()> onNavigationChanged; // title/url/back-forward changed
    std::function<WKPageRef(WKPageConfigurationRef)> onCreateNewPage; // popup/new tab
    std::function<void()> onCloseRequested; // page asked to close (window.open close)
    std::function<void()> onPointerLeft; // cursor left the view (clear hover status)

    bool acceptsPointer() const override { return true; }
    bool acceptsFocus() const override { return true; }

protected:
    void paint(cutefish::ui::Painter& painter) override;
    void layout() override;
    void pointerPress(const cutefish::ui::PointerEvent& event) override;
    void pointerRelease(const cutefish::ui::PointerEvent& event) override;
    void pointerMove(const cutefish::ui::PointerEvent& event) override;
    void pointerEnter() override;
    void pointerLeave() override;
    bool scroll(const cutefish::ui::ScrollEvent& event) override;
    bool keyPress(const cutefish::ui::KeyEvent& event) override;
    bool keyRelease(const cutefish::ui::KeyEvent& event) override;
    bool acceptsTextInput() const override { return m_textInputEnabled; }
    cutefish::ui::TextInputState textInputState() const override;
    void textInput(const cutefish::ui::TextInputEvent& event) override;
    void focusIn(cutefish::ui::FocusReason reason) override;
    void focusOut() override;

private:
    // WKViewClient callbacks (static trampolines -> instance via clientInfo).
public:
    // Paces the pages' rendering to this window's frames (WKDisplaySync).
    static void installDisplaySync();
private:
    void ensureDisplaySyncDriver();
    static void bufferCreated(WKViewRef, const WKViewBuffer*, const void*);
    static void bufferDestroyed(WKViewRef, uint64_t, const void*);
    static void frame(WKViewRef, uint64_t, const WKRect*, size_t, int, const void*);
    static void setCursor(WKViewRef, const char*, const void*);
    static void toolTip(WKViewRef, const char*, const void*);
    static void inputMethodState(WKViewRef, bool, WKRect, const void*);
    static void contentsSize(WKViewRef, WKSize, const void*);
    static void underPageBg(WKViewRef, double, double, double, double, const void*);
    static void enterFullscreen(WKViewRef, const void*);
    static void exitFullscreen(WKViewRef, const void*);
    static void showPopupMenu(WKViewRef, const WKViewMenuItem*, size_t, int32_t, WKRect, const void*);
    static void hidePopupMenu(WKViewRef, const void*);
    static void showContextMenu(WKViewRef, const WKViewMenuItem*, size_t, WKPoint, const void*);
    static void showViewMenu(WebView* self, WKViewRef view, const WKViewMenuItem* items, size_t count,
                             bool isContext, cutefish::ui::PointF anchorWindow);
    static void wheelNotHandled(WKViewRef, WKSize, const void*);
    static void startDrag(WKViewRef, const WKViewDragData*, uint32_t, const void*, uint32_t, uint32_t, uint32_t, WKPoint, const void*);

    struct BufferSlot {
        uint64_t identifier = 0;
        cutefish::ui::Bitmap bitmap;    // shared-memory frame (CPU copy)
        cutefish::ui::DmaBufImage dmaBuf; // DMA-BUF frame (GPU import, zero-copy)
        bool hasDmaBuf = false;
        bool hasSharedMemory = false;
        const void* rawData = nullptr;
        uint32_t rawWidth = 0, rawHeight = 0, rawStride = 0;
    };

    void paintWithBitmap(cutefish::ui::Painter& painter, const cutefish::ui::Bitmap& bitmap, const cutefish::ui::RectF& dest);
    // Frames are shown from m_displayed, a copy independent of m_buffers, so
    // the last picture stays on screen while the engine replaces its buffers
    // (a resize) -- no blank flash.
    struct Displayed {
        cutefish::ui::DmaBufImage dmaBuf;
        cutefish::ui::Bitmap bitmap;
        bool hasDmaBuf = false;
    };
    cutefish::ui::Bitmap copyFromSlot(const BufferSlot& slot);
    void drawDisplayed(cutefish::ui::Painter& painter);
    uint32_t wkModifiers(uint32_t toolkitModifiers) const;
    double nowSeconds() const;

    WKViewRef m_view = nullptr;
    WKPageRef m_page = nullptr;
    WKViewClientV1 m_client{};

    std::unordered_map<uint64_t, BufferSlot> m_buffers;
    // m_currentBuffer is the buffer m_displayed was taken from; the engine may
    // not reuse it until the next frame has been drawn. m_pendingBuffer is a
    // frame received but not yet drawn.
    uint64_t m_currentBuffer = 0;
    uint64_t m_pendingBuffer = 0;
    Displayed m_displayed;
    bool m_hasFrame = false;

    // Popup/context menu while open; onClosed replies -1 (cancelled) if
    // the user dismissed it without choosing.
    std::unique_ptr<cutefish::ui::Menu> m_popupMenu;
    bool m_popupIsContext = false;
    // Posted tasks hold a weak_ptr: the view may die before they run.
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);

    std::string m_hoverLink;
    cutefish::ui::CursorShape m_engineCursor = cutefish::ui::CursorShape::Default;
    void applyCursor();
    double m_scrollCarryX = 0, m_scrollCarryY = 0; // sub-pixel scroll remainder
    double m_scale = 1.0;
    bool m_dark = false;
    bool m_composing = false;
    double m_lastW = -1, m_lastH = -1, m_lastScale = -1;
    bool m_lastDark = false;
    bool m_textInputEnabled = false;
    WKRect m_caret{};
    std::string m_toolTipText;
    uint32_t m_buttonsDown = 0;
    double m_lastPointerX = -1, m_lastPointerY = -1;
};
