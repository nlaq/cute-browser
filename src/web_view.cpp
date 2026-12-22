#include "web_view.h"

#include <chrono>
#include <cmath>
#include <algorithm>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>

#include <WebKit/WKBackForwardListRef.h>
#include <WebKit/WKPage.h>
#include <WebKit/WKString.h>
#include <WebKit/WKDisplaySync.h>
#include <WebKit/WKPasteboard.h>
#include <WebKit/WKURL.h>

#include "ui/clipboard.h"
#include "base/signal.h"
#include "ui/canvas_2d.h" // DmaBufImage import + Canvas2D draw (GPU canvas only)
#include "ui/event.h"
#include "ui/image.h"
#include "ui/keys.h"
#include "ui/painter.h"
#include "ui/application.h"
#include "ui/menu.h"
#include "ui/theme.h"
#include "base/event_loop.h"
#include "ui/window.h"
#include "ui/frame_client.h"

#include "webkit_util.h"

using namespace cutefish::ui;

namespace {

WebView* fromInfo(const void* info) { return static_cast<WebView*>(const_cast<void*>(info)); }

// Drives the engine's display link from this window's frames: while any page
// needs refresh callbacks the window keeps rendering frames, and each frame
// tells the engine one refresh happened. One window per process.
class DisplaySyncDriver : public cutefish::ui::FrameClient {
public:
    explicit DisplaySyncDriver(Window* window) : FrameClient(window) {}
    void run(bool on) { if (on) startTicking(); else stopTicking(); }
    static void setRate(unsigned millihz);
protected:
    void tick(uint64_t) override
    {
        if (Window* w = window()) {
            if (w->refreshNs()) {
                unsigned millihz = unsigned(1e12 / double(w->refreshNs()) + 0.5);
                if (millihz > 20000 && millihz < 1000000 && (millihz > s_rate + 1500 || millihz + 1500 < s_rate))
                    setRate(millihz); // applies to monitors created from now on
            }
        }
        WKDisplaySyncFired();
    }
private:
    static unsigned s_rate;
};
unsigned DisplaySyncDriver::s_rate = 60000;

DisplaySyncDriver* g_syncDriver = nullptr;
bool g_syncWanted = false;

void syncStart(void*)
{
    g_syncWanted = true;
    if (g_syncDriver)
        g_syncDriver->run(true);
}

void syncStop(void*)
{
    g_syncWanted = false;
    if (g_syncDriver)
        g_syncDriver->run(false);
}

void DisplaySyncDriver::setRate(unsigned millihz)
{
    s_rate = millihz;
    WKDisplaySyncClient client { nullptr, &syncStart, &syncStop, millihz };
    WKDisplaySyncSetClient(&client);
}

// --- Clipboard bridge ------------------------------------------------------
// The engine keeps pages' clipboard inside this process unless it is given a
// client (WKPasteboardSetClient). This client forwards to the session's
// clipboard through the toolkit. The toolkit reads the clipboard
// asynchronously, the engine's callbacks are synchronous: what other
// applications put on the clipboard is therefore fetched ahead (on every
// change and at start) and the callbacks answer from that copy.
struct ClipboardBridge {
    int64_t count = 1;
    uint64_t generation = 0;
    std::vector<std::pair<std::string, std::string>> items; // type, bytes
    cutefish::base::Subscription subscription;

    static ClipboardBridge& get() { static ClipboardBridge b; return b; }

    static bool isTextType(const std::string& t)
    {
        return t.rfind("text/plain", 0) == 0 || t == "UTF8_STRING" || t == "TEXT" || t == "STRING";
    }

    const std::string* find(const std::string& type) const
    {
        for (const auto& i : items)
            if (i.first == type)
                return &i.second;
        if (isTextType(type))
            for (const auto& i : items)
                if (isTextType(i.first))
                    return &i.second;
        return nullptr;
    }

    // Another application changed the clipboard: fetch the types worth having.
    void refresh()
    {
        ++count;
        const uint64_t gen = ++generation;
        items.clear();
        for (const std::string& type : cutefish::ui::Clipboard::mimeTypes()) {
            const bool wanted = isTextType(type) || type == "text/html" || type == "text/uri-list" ||
                                type == "image/png" || type == "image/jpeg";
            if (!wanted)
                continue;
            cutefish::ui::Clipboard::requestData(type, [gen, type](std::optional<std::string> data) {
                auto& b = ClipboardBridge::get();
                if (gen != b.generation || !data || data->size() > (16u << 20))
                    return;
                b.items.emplace_back(type, std::move(*data));
            });
        }
    }

    static int64_t changeCount(const void*) { return get().count; }

    static void copyTypes(WKPasteboardAddTypeFunction add, void* context, const void*)
    {
        std::vector<std::string> types = cutefish::ui::Clipboard::mimeTypes();
        bool hasPlain = false;
        for (const auto& t : types)
            if (t == "text/plain") hasPlain = true;
        for (const auto& t : types)
            add(t.c_str(), context);
        // Pages ask for plain text by this name.
        if (!hasPlain)
            for (const auto& t : types)
                if (isTextType(t)) { add("text/plain", context); break; }
    }

    static void copyData(const char* type, WKPasteboardSetDataFunction set, void* context, const void*)
    {
        if (const std::string* bytes = get().find(type ? type : ""))
            set(bytes->data(), bytes->size(), context);
    }

    static void write(size_t count, const char* const* types, const void* const* bytes, const size_t* lengths, const void*)
    {
        auto& b = get();
        ++b.generation; // drop fetches still in flight
        ++b.count;
        b.items.clear();
        if (count == 0) {
            cutefish::ui::Clipboard::clear();
            return;
        }
        cutefish::ui::MimeData data;
        for (size_t i = 0; i < count; ++i) {
            std::string type = types[i] ? types[i] : "";
            std::string value(static_cast<const char*>(bytes[i]), lengths[i]);
            b.items.emplace_back(type, value);
            if (type == "text/plain" || type == "text/plain;charset=utf-8")
                data.setText(value);
            else
                data.setData(type, std::move(value));
        }
        cutefish::ui::Clipboard::setMimeData(data);
    }

    static void install()
    {
        static bool done = false;
        if (done)
            return;
        done = true;
        static WKPasteboardClientV0 client {};
        client.base.version = 0;
        client.base.clientInfo = nullptr;
        client.changeCount = &ClipboardBridge::changeCount;
        client.copyTypes = &ClipboardBridge::copyTypes;
        client.copyData = &ClipboardBridge::copyData;
        client.write = &ClipboardBridge::write;
        WKPasteboardSetClient(&client.base);
        auto& b = get();
        b.subscription = cutefish::ui::Clipboard::changed().connect([](cutefish::ui::ClipboardMode mode) {
            if (mode != cutefish::ui::ClipboardMode::Clipboard)
                return;
            if (cutefish::ui::Clipboard::ownsData(mode))
                return; // our own write; the cache is already right
            ClipboardBridge::get().refresh();
        });
        b.refresh();
    }
};

} // namespace

void WebView::installDisplaySync()
{
    static bool done = false;
    if (done)
        return;
    done = true;
    // CUTEFISH_NO_DISPLAYSYNC=1: pages keep the engine's own timer (diagnosis).
    if (std::getenv("CUTEFISH_NO_DISPLAYSYNC"))
        return;
    WKDisplaySyncClient client { nullptr, &syncStart, &syncStop, 60000 };
    WKDisplaySyncSetClient(&client);
}

void WebView::ensureDisplaySyncDriver()
{
    if (g_syncDriver || !window())
        return;
    g_syncDriver = new DisplaySyncDriver(window()); // lives as long as the process
    if (g_syncWanted)
        g_syncDriver->run(true);
}

WebView::WebView(WKPageConfigurationRef configuration, double width, double height)
    : m_scale(window() ? window()->scale() : 1.0)
{
    installDisplaySync();
    ClipboardBridge::install();
    m_view = WKViewCreate(configuration, WKSizeMake(width > 0 ? width : 800, height > 0 ? height : 600));
    m_page = m_view ? WKViewGetPage(m_view) : nullptr;

    m_client.base.version = 1;
    m_client.base.clientInfo = this;
    m_client.bufferCreated = &WebView::bufferCreated;
    m_client.bufferDestroyed = &WebView::bufferDestroyed;
    m_client.frame = &WebView::frame;
    m_client.setCursor = &WebView::setCursor;
    m_client.toolTipChanged = &WebView::toolTip;
    m_client.enterFullScreen = &WebView::enterFullscreen;
    m_client.exitFullScreen = &WebView::exitFullscreen;
    m_client.inputMethodStateChanged = &WebView::inputMethodState;
    m_client.showPopupMenu = &WebView::showPopupMenu;
    m_client.hidePopupMenu = &WebView::hidePopupMenu;
    m_client.showContextMenu = &WebView::showContextMenu;
    m_client.wheelEventNotHandled = &WebView::wheelNotHandled;
    m_client.contentsSizeChanged = &WebView::contentsSize;
    m_client.underPageBackgroundColorChanged = &WebView::underPageBg;
    m_client.startDrag = &WebView::startDrag;
    if (m_view)
        WKViewSetViewClient(m_view, &m_client.base);
}

WebView::~WebView()
{
    *m_alive = false;
    if (m_popupMenu) { // its onClosed would reply to / post against a dying view
        m_popupMenu->onClosed = nullptr;
        m_popupMenu.reset();
    }
    // Buffers/fds from bufferCreated belong to us until bufferDestroyed;
    // shared-memory bitmaps here are copies, so just release our copies.
    m_buffers.clear();
    if (m_view) {
        WKViewSetViewClient(m_view, nullptr);
        webkit_util::release(m_view);
        m_view = nullptr;
    }
    m_page = nullptr; // page is owned by the view
}

void WebView::loadURL(const std::string& url)
{
    if (!m_page || url.empty())
        return;
    WKURLRef wkUrl = webkit_util::wkUrl(url);
    if (wkUrl) {
        WKPageLoadURL(m_page, wkUrl);
        webkit_util::release(wkUrl);
    }
}

void WebView::reload() { if (m_page) WKPageReload(m_page); }
void WebView::stopLoading() { if (m_page) WKPageStopLoading(m_page); }
void WebView::goBack() { if (m_page) WKPageGoBack(m_page); }
void WebView::goForward() { if (m_page) WKPageGoForward(m_page); }
bool WebView::canGoBack() const { return m_page && WKPageCanGoBack(m_page); }
bool WebView::canGoForward() const { return m_page && WKPageCanGoForward(m_page); }

std::string WebView::title() const
{
    if (!m_page)
        return {};
    WKStringRef t = WKPageCopyTitle(m_page);
    std::string out = webkit_util::toStdString(t);
    webkit_util::release(t);
    return out;
}

std::string WebView::activeUrl() const
{
    if (!m_page)
        return {};
    WKURLRef u = WKPageCopyActiveURL(m_page);
    std::string out = webkit_util::toStdString(u);
    webkit_util::release(u);
    return out;
}

std::string WebView::committedUrl() const
{
    if (!m_page)
        return {};
    WKURLRef u = WKPageCopyCommittedURL(m_page);
    std::string out = webkit_util::toStdString(u);
    webkit_util::release(u);
    return out;
}

void WebView::setHoverLink(const std::string& url)
{
    if (url == m_hoverLink)
        return;
    m_hoverLink = url;
    setToolTip(m_toolTipText.empty() ? m_hoverLink : m_toolTipText);
    applyCursor();
}

void WebView::applyCursor()
{
    // A link gets the pointing hand unless the page asked for another cursor.
    setCursorShape((m_engineCursor == CursorShape::Default && !m_hoverLink.empty()) ? CursorShape::Pointer : m_engineCursor);
}

void WebView::setDarkAppearance(bool dark)
{
    m_dark = dark;
    if (m_view)
        WKViewSetDarkAppearance(m_view, dark);
}

void WebView::setDeviceScale(double scale)
{
    m_scale = scale > 0 ? scale : 1.0;
    if (m_view)
        WKViewSetDeviceScaleFactor(m_view, m_scale);
    applySize();
}

// Smallest whole number of logical pixels that is also a whole number of
// device pixels (2 at scale 1.5), or 0 when there is none up to 8.
static int deviceQuantum(double scale)
{
    if (scale <= 0)
        return 0;
    for (int q = 1; q <= 8; ++q) {
        const double device = scale * q;
        if (std::fabs(device - std::round(device)) < 1e-4)
            return q;
    }
    return 0;
}

void WebView::applySize()
{
    if (!m_view)
        return;
    double w = geometry().width, h = geometry().height;
    if (w <= 0 || h <= 0)
        return;
    // Only what changed goes to the engine: every call restarts its resize
    // handling, and layout() runs far more often than the size changes.
    // The engine's surface must be a whole number of device pixels, or its
    // frames are resampled when shown (everything turns soft once the window
    // is enlarged to a size like 1101 x 677 at scale 1.5). Round DOWN to the
    // quantum; the sliver left over is background.
    if (!std::getenv("CUTEFISH_NO_SIZE_QUANTIZE")) {
        if (const int q = deviceQuantum(m_scale); q > 1) {
            w = std::max<double>(q, std::floor(w / q) * q);
            h = std::max<double>(q, std::floor(h / q) * q);
        }
    }
    if (w != m_lastW || h != m_lastH) {
        m_lastW = w; m_lastH = h;
        WKViewSetSize(m_view, WKSizeMake(w, h));
    }
    if (m_scale != m_lastScale) {
        m_lastScale = m_scale;
        WKViewSetDeviceScaleFactor(m_view, m_scale);
    }
    if (m_dark != m_lastDark) {
        m_lastDark = m_dark;
        WKViewSetDarkAppearance(m_view, m_dark);
    }
    requestPaint();
}

void WebView::layout() { applySize(); }

void WebView::paint(Painter& painter)
{
    const Theme& theme = Theme::current();
    painter.fillRect(localRect(), theme.background);
    ensureDisplaySyncDriver();

    // Take the newest frame, if one arrived since the last draw. The buffer
    // shown until now is released only after this one is queued, and the
    // engine is told a frame is displayed once per draw -- that is what keeps
    // it from rendering into a buffer we still read, and from running ahead
    // of the window's frames.
    uint64_t toRelease = 0;
    bool frameTaken = false;
    if (m_pendingBuffer) {
        auto it = m_buffers.find(m_pendingBuffer);
        if (it != m_buffers.end()) {
            BufferSlot& slot = it->second;
            Displayed next;
            if (slot.hasDmaBuf && !slot.dmaBuf.isNull()) {
                next.dmaBuf = slot.dmaBuf;
                next.hasDmaBuf = true;
            } else
                next.bitmap = copyFromSlot(slot);
            m_displayed = std::move(next);
            if (m_currentBuffer && m_currentBuffer != m_pendingBuffer)
                toRelease = m_currentBuffer;
            m_currentBuffer = m_pendingBuffer;
            m_hasFrame = true;
        }
        m_pendingBuffer = 0;
        frameTaken = true;
    }

    drawDisplayed(painter);

    if (m_view) {
        if (toRelease)
            WKViewReleaseBuffer(m_view, toRelease, -1);
        if (frameTaken)
            WKViewFrameDisplayed(m_view);
    }
}

void WebView::drawDisplayed(Painter& painter)
{
    if (!m_hasFrame)
        return;
    int pw = m_displayed.hasDmaBuf ? m_displayed.dmaBuf.width() : m_displayed.bitmap.width();
    int ph = m_displayed.hasDmaBuf ? m_displayed.dmaBuf.height() : m_displayed.bitmap.height();
    if (pw <= 0 || ph <= 0)
        return;
    // Drawn at its own size from the top left, never stretched: while the
    // window is resized the old frame keeps its shape until the page has
    // rendered at the new size.
    RectF dest = localRect();
    const double lw = pw / m_scale, lh = ph / m_scale;
    static const bool renderDebug = std::getenv("CUTEFISH_RENDER_DEBUG") != nullptr;
    if (renderDebug) {
        static double lastPw = 0, lastPh = 0, lastGw = 0, lastGh = 0, lastScale = 0;
        if (pw != lastPw || ph != lastPh || dest.width != lastGw || dest.height != lastGh || m_scale != lastScale) {
            lastPw = pw; lastPh = ph; lastGw = dest.width; lastGh = dest.height; lastScale = m_scale;
            std::fprintf(stderr, "[cutefish-browser] render: buffer %dx%d px, view %.3fx%.3f logical, scale %.4f => view in px %.2fx%.2f\n",
                         pw, ph, dest.width, dest.height, m_scale, dest.width * m_scale, dest.height * m_scale);
        }
    }
    if (std::fabs(lw - dest.width) > 0.5 || std::fabs(lh - dest.height) > 0.5)
        dest = RectF{0, 0, lw, lh};
    painter.save();
    painter.clip(localRect());
    bool drawn = false;
    if (m_displayed.hasDmaBuf) {
        Canvas2D canvas(painter);
        drawn = canvas.isValid() && canvas.drawDmaBufImage(m_displayed.dmaBuf, dest);
    }
    if (!drawn && !m_displayed.bitmap.isNull()) {
        // (software canvas or unsupported buffer: nothing to fall back to
        // for DMA-BUF frames, so those stay blank rather than wrong)
        paintWithBitmap(painter, m_displayed.bitmap, dest);
    }
    painter.restore();
}

#include <unistd.h>

void WebView::paintWithBitmap(Painter& painter, const Bitmap& bitmap, const RectF& dest)
{
    if (bitmap.isNull())
        return;
    // Skia headers/symbols are PRIVATE to cutefish-toolkit, so drawing
    // goes through the public Image overload (Painter::drawImage(Image,...)
    // does the RasterFromPixmapCopy internally). Bitmap pixels are
    // 0xAARRGGBB words (BGRA bytes, premultiplied); Image stores the
    // same words, read as unpremultiplied - identical for the opaque
    // frames WebKit produces.
    Image image(bitmap.width(), bitmap.height());
    const size_t rowBytes = size_t(bitmap.width()) * 4;
    for (int y = 0; y < bitmap.height(); ++y)
        std::memcpy(image.bits() + size_t(y) * size_t(bitmap.width()),
                    bitmap.constScanLine(y), rowBytes);
    painter.drawImage(image, dest);
}

Bitmap WebView::copyFromSlot(const BufferSlot& slot)
{
    if (slot.hasDmaBuf)
        return {}; // GPU-imported; drawn directly, never CPU-copied
    if (!slot.hasSharedMemory || !slot.rawData || slot.rawWidth == 0 || slot.rawHeight == 0 || slot.rawStride == 0)
        return {};
    return Bitmap::copyOf(slot.rawData, int(slot.rawWidth), int(slot.rawHeight),
                          size_t(slot.rawStride), Bitmap::Format::Argb32Premultiplied);
}

// --- WKViewClient trampolines ---
void WebView::bufferCreated(WKViewRef, const WKViewBuffer* buffer, const void* info)
{
    WebView* self = fromInfo(info);
    if (!self || !buffer) return;
    BufferSlot& slot = self->m_buffers[buffer->identifier];
    slot.identifier = buffer->identifier;
    if (buffer->type == kWKViewBufferTypeSharedMemory && buffer->data && buffer->planeCount >= 1) {
        slot.hasSharedMemory = true;
        slot.rawData = buffer->data;
        slot.rawWidth = buffer->width; slot.rawHeight = buffer->height; slot.rawStride = buffer->strides[0];
    }
    // DMA-BUF: import into a toolkit DmaBufImage (EGL_LINUX_DMA_BUF_EXT).
    // WKViewBuffer gives fourcc/modifier/plane fds+offsets+strides, and the
    // fds belong to us from bufferCreated on. DmaBufImage duplicates the fds
    // (same ownership protocol as the shared-memory path: we own them until
    // bufferDestroyed), so import here and note our copies -- DmaBufImage
    // keeps its own dups for the slot's lifetime. The image is drawn only
    // when the toolkit canvas has a GPU (GrDirectContext) context;
    // Canvas2D::drawDmaBufImage returns false on a software canvas, and
    // paint() then falls back to the shared-memory bitmap if one exists.
    // WebKit only offers DMA-BUF when its compositor renders into GBM
    // buffers (ENABLE_GPU_PROCESS=OFF upstream may still send shm frames);
    // both paths are handled, per buffer.
    if (buffer->type == kWKViewBufferTypeDMABuf) {
        slot.hasSharedMemory = false;
        slot.hasDmaBuf = false;
        if (buffer->planeCount >= 1 && buffer->planeCount <= 4 && buffer->width > 0 && buffer->height > 0) {
            std::vector<DmaBufImage::Plane> planes;
            planes.reserve(buffer->planeCount);
            for (uint32_t i = 0; i < buffer->planeCount; ++i)
                planes.push_back({buffer->fds[i], buffer->offsets[i], buffer->strides[i]});
            DmaBufImage image(int(buffer->width), int(buffer->height), buffer->fourcc, buffer->modifier, planes);
            if (!image.isNull()) {
                slot.dmaBuf = std::move(image);
                slot.hasDmaBuf = true;
            }
        }
        for (uint32_t i = 0; i < buffer->planeCount && i < 4; ++i) {
            if (buffer->fds[i] >= 0)
                ::close(buffer->fds[i]);
        }
    }
}

void WebView::bufferDestroyed(WKViewRef, uint64_t identifier, const void* info)
{
    WebView* self = fromInfo(info);
    if (!self) return;
    self->m_buffers.erase(identifier);
    // The picture on screen is a copy (m_displayed) and stays until the
    // next frame replaces it. A frame that was waiting to be drawn is gone.
    if (self->m_currentBuffer == identifier)
        self->m_currentBuffer = 0;
    if (self->m_pendingBuffer == identifier) {
        self->m_pendingBuffer = 0;
        if (self->m_view)
            WKViewFrameDisplayed(self->m_view); // do not stall the engine
    }
}

void WebView::frame(WKViewRef view, uint64_t identifier, const WKRect*, size_t, int renderingFence, const void* info)
{
    WebView* self = fromInfo(info);
    if (!self) return;
    // renderingFence >= 0: the descriptor is ours and signals when the web
    // process finished drawing this frame. Hand it to the DMA-BUF image
    // (setReadyFence takes ownership; one set before replaces the earlier).
    // For shared-memory frames we copy synchronously in copyFromSlot(), so
    // the fence is not needed there.
    if (renderingFence >= 0) {
        auto it = self->m_buffers.find(identifier);
        if (it != self->m_buffers.end() && it->second.hasDmaBuf)
            it->second.dmaBuf.setReadyFence(renderingFence);
        else
            ::close(renderingFence);
    }
    // Drawn at the window's next frame (paint()); the buffer and the
    // "displayed" signal are handed back there, not here.
    if (self->m_pendingBuffer && self->m_pendingBuffer != identifier && view)
        WKViewReleaseBuffer(view, self->m_pendingBuffer, -1); // superseded before it was drawn
    self->m_pendingBuffer = identifier;
    self->requestPaint();
}

void WebView::setCursor(WKViewRef, const char* name, const void* info)
{
    WebView* self = fromInfo(info);
    if (!self || !name) return;
    // Map common CSS cursors to toolkit shapes.
    std::string n(name);
    CursorShape shape = CursorShape::Default;
    if (n == "pointer") shape = (CursorShape::Pointer);
    else if (n == "text" || n == "vertical-text") shape = (CursorShape::Text);
    else if (n == "ew-resize") shape = CursorShape::ResizeHorizontal;
    else if (n == "col-resize") shape = CursorShape::ColumnResize;
    else if (n == "ns-resize") shape = CursorShape::ResizeVertical;
    else if (n == "row-resize") shape = CursorShape::RowResize;
    else if (n == "crosshair") shape = (CursorShape::Crosshair);
    else if (n == "move") shape = (CursorShape::Move);
    else if (n == "wait") shape = (CursorShape::Wait);
    else if (n == "progress") shape = (CursorShape::Progress);
    else if (n == "grab") shape = (CursorShape::Grab);
    else if (n == "grabbing") shape = (CursorShape::Grabbing);
    else if (n == "not-allowed") shape = (CursorShape::NotAllowed);
    else if (n == "no-drop") shape = CursorShape::NoDrop;
    else if (n == "help") shape = CursorShape::Help;
    else if (n == "cell") shape = CursorShape::Cell;
    else if (n == "alias") shape = CursorShape::Alias;
    else if (n == "copy") shape = CursorShape::Copy;
    else if (n == "context-menu") shape = CursorShape::ContextMenu;
    else if (n == "all-scroll") shape = CursorShape::AllScroll;
    else if (n == "zoom-in") shape = CursorShape::ZoomIn;
    else if (n == "zoom-out") shape = CursorShape::ZoomOut;
    else if (n == "none") shape = CursorShape::Blank;
    else if (n == "n-resize") shape = CursorShape::ResizeNorth;
    else if (n == "e-resize") shape = CursorShape::ResizeEast;
    else if (n == "s-resize") shape = CursorShape::ResizeSouth;
    else if (n == "w-resize") shape = CursorShape::ResizeWest;
    else if (n == "ne-resize") shape = CursorShape::ResizeNorthEast;
    else if (n == "nw-resize") shape = CursorShape::ResizeNorthWest;
    else if (n == "se-resize") shape = CursorShape::ResizeSouthEast;
    else if (n == "sw-resize") shape = CursorShape::ResizeSouthWest;
    else if (n == "nwse-resize") shape = (CursorShape::ResizeNorthWestSouthEast);
    else if (n == "nesw-resize") shape = (CursorShape::ResizeNorthEastSouthWest);
    else shape = (CursorShape::Default);
    self->m_engineCursor = shape;
    self->applyCursor();
}

void WebView::toolTip(WKViewRef, const char* toolTipText, const void* info)
{
    WebView* self = fromInfo(info);
    if (!self) return;
    self->m_toolTipText = toolTipText ? toolTipText : "";
    self->setToolTip(self->m_toolTipText.empty() ? self->m_hoverLink : self->m_toolTipText);
}

void WebView::inputMethodState(WKViewRef, bool enabled, WKRect caret, const void* info)
{
    WebView* self = fromInfo(info);
    if (!self) return;
    self->m_textInputEnabled = enabled;
    self->m_caret = caret;
    self->updateTextInput();
}

void WebView::contentsSize(WKViewRef, WKSize, const void*) {}
void WebView::underPageBg(WKViewRef, double, double, double, double, const void*) {}
void WebView::enterFullscreen(WKViewRef, const void* info)
{
    WebView* self = fromInfo(info);
    if (self && self->window()) self->window()->setFullScreen(true);
}
void WebView::exitFullscreen(WKViewRef, const void* info)
{
    WebView* self = fromInfo(info);
    if (self && self->window()) self->window()->setFullScreen(false);
}
// Shared popup/context-menu plumbing. WPViewMenuItem indices are the
// flattened item positions (submenus follow their parent one level
// deeper; we render them flat with their titles, which is enough for a
// <select> popup and for page context menus). Menu::activate() closes
// the menu before running the action, so replying from the action is
// safe; onClosed replies -1 when dismissed without a choice -- but
// activate() closes first, so guard with a `answered` flag.
void WebView::showViewMenu(WebView* self, WKViewRef view, const WKViewMenuItem* items,
                           size_t count, bool isContext, PointF anchorWindow)
{
    if (!self || !view || !items || count == 0 || !self->window()) {
        if (view) {
            if (isContext) WKViewContextMenuItemSelected(view, -1);
            else WKViewPopupMenuItemSelected(view, -1);
        }
        return;
    }
    self->m_popupMenu = std::make_unique<Menu>();
    self->m_popupIsContext = isContext;
    Menu* menu = self->m_popupMenu.get();
    std::weak_ptr<bool> alive = self->m_alive;
    auto answered = std::make_shared<bool>(false);
    auto reply = [view, isContext, answered](int32_t index) {
        if (*answered)
            return;
        *answered = true;
        if (isContext) WKViewContextMenuItemSelected(view, index);
        else WKViewPopupMenuItemSelected(view, index);
    };
    // `items` is the engine's flattened list: a Submenu row is followed by
    // its children at depth + 1. Rebuild the nesting; the index sent back is
    // the position in the flat list, which is what the engine expects.
    std::vector<Menu*> levels{menu};
    for (size_t i = 0; i < count; ++i) {
        const WKViewMenuItem& item = items[i];
        const size_t depth = std::min<size_t>(item.depth, levels.size() - 1);
        levels.resize(depth + 1);
        Menu* cur = levels.back();
        if (item.type == kWKViewMenuItemSeparator) {
            cur->addSeparator();
            continue;
        }
        const char* text = item.title ? item.title : "";
        if (item.type == kWKViewMenuItemSubmenu) {
            if (Menu* sub = cur->addSubmenu(text))
                levels.push_back(sub);
            continue;
        }
        int32_t index = int32_t(i);
        size_t row = cur->addItem(text, [reply, index] { reply(index); });
        if (!item.enabled)
            cur->setItemEnabled(row, false);
        if (item.checked)
            cur->setItemChecked(row, true);
    }
    menu->onClosed = [self, menu, reply, alive] {
        // Menu::activate() closes the menu BEFORE running the chosen item's
        // action, so replying -1 here directly would always win and cancel
        // every choice (context-menu items, <select> options). Post the
        // "dismissed" reply: it runs after the action, and is then a no-op.
        cutefish::ui::Application::instance()->loop().post([reply, alive] {
            auto a = alive.lock();
            if (a && *a) reply(-1);
        });
        // Runs inside Menu::close(): destroying the Menu here would kill
        // `this` mid-method, so post it to the loop like close() does
        // with its window. Guard: a newer popup may already own the slot.
        cutefish::ui::Application::instance()->loop().post([self, menu, alive] {
            auto a = alive.lock();
            if (!a || !*a)
                return; // the view died first
            if (self->m_popupMenu.get() == menu)
                self->m_popupMenu.reset();
        });
    };
    menu->popup(self->window(), anchorWindow);
}

void WebView::showPopupMenu(WKViewRef view, const WKViewMenuItem* items, size_t count, int32_t, WKRect rect, const void* info)
{
    WebView* self = fromInfo(info);
    if (!self || !view) return;
    PointF local{rect.origin.x, rect.origin.y};
    PointF windowPoint = self->mapToWindow(local);
    showViewMenu(self, view, items, count, false, windowPoint);
}
void WebView::hidePopupMenu(WKViewRef, const void* info)
{
    WebView* self = fromInfo(info);
    if (self && self->m_popupMenu)
        self->m_popupMenu->close(); // onClosed replies -1
}
void WebView::showContextMenu(WKViewRef view, const WKViewMenuItem* items, size_t count, WKPoint location, const void* info)
{
    WebView* self = fromInfo(info);
    if (!self || !view) return;
    PointF local{location.x, location.y};
    PointF windowPoint = self->mapToWindow(local);
    showViewMenu(self, view, items, count, true, windowPoint);
}
void WebView::wheelNotHandled(WKViewRef, WKSize, const void*) {}
void WebView::startDrag(WKViewRef view, const WKViewDragData*, uint32_t, const void*, uint32_t, uint32_t, uint32_t, WKPoint, const void* info)
{
    WebView* self = fromInfo(info);
    if (self && view) WKViewDragSourceEnded(view, WKPointMake(0,0), 0);
}

// --- Input translation ---
uint32_t WebView::wkModifiers(uint32_t m) const
{
    uint32_t out = 0;
    if (m & ShiftModifier) out |= 1u << 0;
    if (m & ControlModifier) out |= 1u << 1;
    if (m & AltModifier) out |= 1u << 2;
    if (m & SuperModifier) out |= 1u << 3;
    return out;
}

double WebView::nowSeconds() const
{
    using namespace std::chrono;
    static const auto start = steady_clock::now();
    return duration_cast<duration<double>>(steady_clock::now() - start).count();
}

static WKEventMouseButton wkButton(MouseButton b)
{
    switch (b) {
    case MouseButton::Left: return kWKEventMouseButtonLeftButton;
    case MouseButton::Middle: return kWKEventMouseButtonMiddleButton;
    case MouseButton::Right: return kWKEventMouseButtonRightButton;
    case MouseButton::Back: return kWKEventMouseButtonBackButton;
    case MouseButton::Forward: return kWKEventMouseButtonForwardButton;
    }
    return kWKEventMouseButtonLeftButton;
}

static uint16_t wkButtonsMask(uint32_t down)
{
    uint16_t out = 0;
    if (down & (1u << 0)) out |= kWKEventMouseButtonsLeft;
    if (down & (1u << 1)) out |= kWKEventMouseButtonsRight;
    if (down & (1u << 2)) out |= kWKEventMouseButtonsMiddle;
    if (down & (1u << 3)) out |= kWKEventMouseButtonsBack;
    if (down & (1u << 4)) out |= kWKEventMouseButtonsForward;
    return out;
}

static int buttonBit(MouseButton b)
{
    switch (b) {
    case MouseButton::Left: return 1 << 0;
    case MouseButton::Right: return 1 << 1;
    case MouseButton::Middle: return 1 << 2;
    case MouseButton::Back: return 1 << 3;
    case MouseButton::Forward: return 1 << 4;
    }
    return 0;
}

void WebView::pointerPress(const PointerEvent& event)
{
    if (!m_view) return;
    setFocus();
    m_buttonsDown |= uint32_t(buttonBit(event.button));
    Window* w = window();
    PointF global = w ? mapToWindow(event.position) : event.position;
    WKMouseEvent e{};
    e.type = kWKEventMouseDown;
    e.button = wkButton(event.button);
    e.buttons = wkButtonsMask(m_buttonsDown);
    m_lastPointerX = event.position.x; m_lastPointerY = event.position.y;
    e.position = WKPointMake(event.position.x, event.position.y);
    e.globalPosition = WKPointMake(global.x, global.y);
    e.clickCount = event.clickCount > 0 ? event.clickCount : 1;
    e.modifiers = wkModifiers(event.modifiers);
    e.timestamp = nowSeconds();
    WKViewSendMouseEvent(m_view, &e);
    WKViewSetFocused(m_view, true);
}

void WebView::pointerRelease(const PointerEvent& event)
{
    if (!m_view) return;
    m_buttonsDown &= ~uint32_t(buttonBit(event.button));
    Window* w = window();
    PointF global = w ? mapToWindow(event.position) : event.position;
    WKMouseEvent e{};
    e.type = kWKEventMouseUp;
    e.button = wkButton(event.button);
    e.buttons = wkButtonsMask(m_buttonsDown);
    e.position = WKPointMake(event.position.x, event.position.y);
    e.globalPosition = WKPointMake(global.x, global.y);
    e.clickCount = event.clickCount > 0 ? event.clickCount : 1;
    e.modifiers = wkModifiers(event.modifiers);
    e.timestamp = nowSeconds();
    WKViewSendMouseEvent(m_view, &e);
}

void WebView::pointerMove(const PointerEvent& event)
{
    if (!m_view) return;
    Window* w = window();
    PointF global = w ? mapToWindow(event.position) : event.position;
    WKMouseEvent e{};
    e.type = kWKEventMouseMove;
    // A move with a button held is a drag, which WebKit tells by the button
    // too (text selection ignores a drag whose button is "none").
    e.button = (m_buttonsDown & (1u << 0)) ? kWKEventMouseButtonLeftButton
             : (m_buttonsDown & (1u << 2)) ? kWKEventMouseButtonMiddleButton
             : (m_buttonsDown & (1u << 1)) ? kWKEventMouseButtonRightButton
             : kWKEventMouseButtonNoButton;
    e.buttons = wkButtonsMask(m_buttonsDown);
    m_lastPointerX = event.position.x; m_lastPointerY = event.position.y;
    e.position = WKPointMake(event.position.x, event.position.y);
    e.globalPosition = WKPointMake(global.x, global.y);
    e.clickCount = 0;
    e.modifiers = wkModifiers(event.modifiers);
    e.timestamp = nowSeconds();
    WKViewSendMouseEvent(m_view, &e);
}

void WebView::pointerEnter()
{
    // Only a tab that is actually shown may become visible; a hidden tab or one
    // covered by its crash panel must stay hidden.
    if (m_view && isVisible()) WKViewSetVisible(m_view, true);
    // The engine only reports cursor CHANGES; coming back from the address
    // bar or the tabs the last one must be asserted again.
    applyCursor();
}

void WebView::pointerLeave()
{
    // Cursor left the web view entirely: the hover URL in the status row
    // must not stay frozen. Tell the owner before anything else.
    if (onPointerLeft) onPointerLeft();
    if (!m_view) return;
    WKMouseEvent e{};
    e.type = kWKEventMouseMove;
    e.button = kWKEventMouseButtonNoButton;
    e.buttons = 0;
    e.position = WKPointMake(-1, -1);
    e.globalPosition = e.position;
    e.timestamp = nowSeconds();
    WKViewSendMouseEvent(m_view, &e);
}

bool WebView::scroll(const ScrollEvent& event)
{
    if (!m_view) return false;
    // delta: logical pixels, positive towards end => WK delta positive down/right.
    // Toolkit gives deltaX/deltaY; precise touchpad vs wheel via value120.
    WKWheelEvent e{};
    // ScrollEvent has no position; use last pointer pos, centre as fallback.
    double px = m_lastPointerX >= 0 ? m_lastPointerX : geometry().width / 2;
    double py = m_lastPointerY >= 0 ? m_lastPointerY : geometry().height / 2;
    e.position = WKPointMake(px, py);
    e.globalPosition = e.position;
    if (window()) {
        PointF g = mapToWindow(PointF{px, py});
        e.globalPosition = WKPointMake(g.x, g.y);
    }
    // Scroll positions must land on whole device pixels, and be exactly
    // representable: WebKit keeps positions in 1/64 px, so at a fractional
    // scale (1.5: one device pixel is 0.6667 px) a one-device-pixel step is
    // not a whole device pixel after all, and tiles are drawn resampled
    // (blurry text after a scroll, fixed elements flickering by a pixel).
    // Deltas are therefore rounded to the smallest whole number of logical
    // pixels that is also a whole number of device pixels (2 at scale 1.5,
    // 4 at 1.75 or 1.25, 1 at 1 or 2), the remainder carried over.
    static const bool noQuantize = std::getenv("CUTEFISH_NO_SCROLL_QUANTIZE") != nullptr;
    const double quantum = noQuantize ? 0 : deviceQuantum(m_scale);
    auto quantize = [&](double delta, double& carry) {
        const double value = delta + carry;
        double whole;
        if (quantum > 0)
            whole = std::round(value / quantum) * quantum;
        else if (!noQuantize && m_scale > 0)
            whole = std::round(value * m_scale) / m_scale;
        else
            whole = value;
        carry = value - whole;
        return whole;
    };
    e.delta = WKSizeMake(quantize(event.deltaX, m_scrollCarryX), quantize(event.deltaY, m_scrollCarryY));
    if (event.stop)
        m_scrollCarryX = m_scrollCarryY = 0;
    e.wheelTicks = WKSizeMake(event.value120X / 120.0, event.value120Y / 120.0);
    e.phase = event.stop ? kWKWheelEventPhaseEnded : (event.precise ? kWKWheelEventPhaseChanged : kWKWheelEventPhaseNone);
    e.momentumPhase = kWKWheelEventPhaseNone;
    e.hasPreciseDeltas = event.precise;
    e.modifiers = wkModifiers(event.modifiers);
    e.timestamp = nowSeconds();
    WKViewSendWheelEvent(m_view, &e);
    return true;
}

// The Command key of a Mac keyboard arrives as Super. WebKit's editing keys
// (copy, paste, select all, undo...) are bound to Control, so Command + a
// letter or Insert is sent as Control + the same key.
static uint32_t pageModifiers(const KeyEvent& event)
{
    uint32_t mods = event.modifiers;
    const bool editingKey = (event.key >= 'a' && event.key <= 'z') || event.key == key::Insert;
    if ((mods & SuperModifier) && editingKey)
        mods = (mods & ~uint32_t(SuperModifier)) | uint32_t(ControlModifier);
    return mods;
}

// Text to send with a key: printable text only. For Enter, Tab, Escape,
// Backspace and Ctrl+letter the toolkit may give a control character, which
// WebKit does not take as the key's text; with none, the engine derives the
// right one from the keysym (Enter -> "\r", Ctrl+C -> "c").
static const char* keyText(const KeyEvent& event)
{
    if (event.text.empty())
        return nullptr;
    const unsigned char first = static_cast<unsigned char>(event.text[0]);
    if (first < 0x20 || first == 0x7f)
        return nullptr;
    return event.text.c_str();
}

static void debugKey(const char* what, const KeyEvent& event, uint32_t mods)
{
    static const bool on = std::getenv("CUTEFISH_KEY_DEBUG") != nullptr;
    if (on)
        std::fprintf(stderr, "[cutefish-browser] %s key=0x%x keycode=%u text=\"%s\" mods=0x%x repeat=%d\n",
                     what, event.key, event.keycode, event.text.c_str(), mods, int(event.repeat));
}

bool WebView::keyPress(const KeyEvent& event)
{
    if (!m_view) return false;
    const uint32_t mods = pageModifiers(event);
    debugKey("down", event, mods);
    WKKeyboardEvent e{};
    e.type = kWKEventKeyDown;
    e.keysym = event.key;
    e.keycode = event.keycode ? event.keycode + 8 : 0;
    e.text = keyText(event);
    e.isAutoRepeat = event.repeat;
    e.isKeypad = false;
    e.modifiers = wkModifiers(mods);
    e.timestamp = nowSeconds();
    WKViewSendKeyboardEvent(m_view, &e);
    // If page didn't take text input, fall through to window shortcuts by returning false for non-text keys.
    return m_textInputEnabled || !event.text.empty();
}

bool WebView::keyRelease(const KeyEvent& event)
{
    if (!m_view) return false;
    const uint32_t mods = pageModifiers(event);
    debugKey("up", event, mods);
    WKKeyboardEvent e{};
    e.type = kWKEventKeyUp;
    e.keysym = event.key;
    e.keycode = event.keycode ? event.keycode + 8 : 0;
    e.text = keyText(event);
    e.isAutoRepeat = false;
    e.modifiers = wkModifiers(mods);
    e.timestamp = nowSeconds();
    WKViewSendKeyboardEvent(m_view, &e);
    return m_textInputEnabled;
}

TextInputState WebView::textInputState() const
{
    TextInputState s;
    s.cursorRectangle = RectF{m_caret.origin.x, m_caret.origin.y, m_caret.size.width, m_caret.size.height};
    return s;
}

void WebView::textInput(const TextInputEvent& event)
{
    if (!m_view) return;
    // Cancelling when nothing is being composed replaces the current
    // SELECTION with empty text (selecting text in an input erased it), so
    // only an active composition is ever cancelled.
    if (!event.commit.empty()) {
        m_composing = false;
        WKViewConfirmComposition(m_view, event.commit.c_str());
    } else if (!event.preedit.empty()) {
        m_composing = true;
        WKViewSetComposition(m_view, event.preedit.c_str(), 0);
    }
    else if (event.deleteBefore > 0 || event.deleteAfter > 0) {
        // Deletion is delivered via key events; nothing extra here.
    } else if (m_composing) {
        // The input method ended its composition with nothing to commit.
        // Without this the page keeps "composing", and handlers that ignore
        // Enter while composing (chat boxes) never see it.
        m_composing = false;
        WKViewCancelComposition(m_view);
    }
}

void WebView::focusIn(FocusReason)
{
    if (m_view) {
        WKViewSetFocused(m_view, true);
        WKViewSetActive(m_view, true);
    }
}

void WebView::focusOut()
{
    if (m_view) {
        WKViewSetFocused(m_view, false);
        if (m_composing) {
            m_composing = false;
            WKViewCancelComposition(m_view);
        }
    }
}
