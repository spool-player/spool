#pragma once

#include <QImage>
#include <QMutex>
#include <QQuickImageProvider>
#include <QQuickItem>
#include <QQuickView>
#include <QVariantMap>

#include <memory>
#include <optional>

namespace Spool {

class InputLatencyMonitor;
class NativeAppWindow final : public QQuickView {
    Q_OBJECT
#ifdef Q_OS_ANDROID
    Q_PROPERTY(QPointF gestureInsets MEMBER m_gestureInsets NOTIFY gestureInsetsChanged)
#endif
    Q_PROPERTY(int overlayRevision READ overlayRevision NOTIFY overlayRevisionChanged)
    Q_PROPERTY(int overlayX READ overlayX NOTIFY overlayRevisionChanged)
    Q_PROPERTY(int overlayY READ overlayY NOTIFY overlayRevisionChanged)
    Q_PROPERTY(int overlayWidth READ overlayWidth NOTIFY overlayRevisionChanged)
    Q_PROPERTY(int overlayHeight READ overlayHeight NOTIFY overlayRevisionChanged)
    Q_PROPERTY(qint64 systemMemoryBytes READ systemMemoryBytes CONSTANT)
    Q_PROPERTY(bool touchLevelsAvailable READ touchLevelsAvailable CONSTANT)
    Q_PROPERTY(double ownScreenBrightness READ ownScreenBrightness)
    Q_PROPERTY(bool fullScreen READ fullScreen NOTIFY fullScreenChanged)
    Q_PROPERTY(bool hdrOutput READ hdrOutput NOTIFY hdrOutputChanged)
    Q_PROPERTY(qreal hdrSdrWhiteNits READ hdrSdrWhiteNits NOTIFY hdrOutputChanged)

public:
    explicit NativeAppWindow(const QString& appId, QWindow *parent = nullptr);
    ~NativeAppWindow() override;

    bool prepareForUiSurface();
    void setInputLatencyMonitor(InputLatencyMonitor *monitor);
    bool prepareForPlaybackSurface();
    // Direct playback puts video on a plane beneath this window, so the
    // window has to stop painting its own opaque background over it. A no-op
    // where video always goes through the scene graph.
    void setVideoUnderlayActive(bool active);
    // Bring the surface to the foreground. On webOS this re-issues
    // wl_webos_shell_surface_set_state(FULLSCREEN); on host Qt it
    // falls back to show()/requestActivate(). Safe to call from the
    // GUI thread at any point after prepareForUiSurface().
    void bringToFront();
    QString windowId() const;
    int overlayRevision() const;
    // The overlay is rasterised in the pixels the panel actually has, which is
    // what makes subtitles sharp, but QML is laid out in logical ones. On a
    // display that reports a ratio of one these are the same number and this
    // costs nothing; on a television reporting two, returning the raw size
    // would draw the subtitles at twice their width.
    int overlayX() const
    {
        return toLogical(m_overlayX);
    }
    int overlayY() const
    {
        return toLogical(m_overlayY);
    }
    int overlayWidth() const
    {
        return toLogical(m_overlayImage.width());
    }
    int overlayHeight() const
    {
        return toLogical(m_overlayImage.height());
    }
    bool fullScreen() const
    {
        return m_openFullScreenRequest.value_or(
            visibility() == QWindow::FullScreen || windowStates().testFlag(Qt::WindowFullScreen));
    }
    qint64 systemMemoryBytes() const
    {
        return m_systemMemoryBytes;
    }
    void setSystemMemoryBytes(qint64 bytes)
    {
        m_systemMemoryBytes = qMax<qint64>(0, bytes);
    }
    // Actual scRGB surface state, published on the GUI thread after the render
    // thread has inspected the swapchain. Independent of the playing file.
    bool hdrOutput() const
    {
        return m_hdrOutput;
    }
    qreal hdrSdrWhiteNits() const
    {
        return m_hdrSdrWhiteNits;
    }
    qreal hdrPeakNits() const
    {
        return m_hdrPeakNits;
    }
    void setHdrOutput(bool active, qreal sdrWhiteNits, qreal peakNits);
    Q_INVOKABLE void toggleFullScreen();
    // Whether the window should cover the system's own bars. Only Android
    // acts on it: elsewhere the window manager already decides, and the shell
    // asking has no meaning.
    Q_INVOKABLE void setImmersive(bool immersive);
    // Leave the app entirely and hand the screen back to whatever launched
    // it. Only a platform where that is a thing a user asks for implements
    // it; elsewhere a window is closed, not exited.
    Q_INVOKABLE void exitToLauncher();
    // On a handset Back at the top of the app is the system's to carry out, so
    // it can show where it leads; this says when that is. Elsewhere, and on a
    // handset too old for it, Back still arrives and leaveApp() answers it.
    Q_INVOKABLE void setBackLeavesApp(bool leaves);
    Q_INVOKABLE void leaveApp();
    // The buzz a handset gives when a long press takes. Silent where there is
    // no such thing, and where the user has turned it off.
    Q_INVOKABLE void hapticLongPress();
    // Whether a finger on the picture may set levels, and the panel's
    // brightness for it, 0 to 1. What this window asked for is below 0 while
    // the panel is left to the device, and asking for that hands it back.
    bool touchLevelsAvailable() const;
    double ownScreenBrightness() const
    {
        return m_ownScreenBrightness;
    }
    Q_INVOKABLE double screenBrightness() const;
    Q_INVOKABLE void setScreenBrightness(double level);
#ifdef Q_OS_MACOS
    Q_INVOKABLE void setTitlebarVisible(bool visible);
    void configureMacOSTitlebar();
#endif
    void clearOverlay();
    QQuickImageProvider *createOverlayImageProvider();
    QImage copyOverlayImage() const;
    // Fixed public visual-state allowlist, not an arbitrary QObject/QML inspector.
    QVariantMap automationVisualState() const
    {
        QVariantMap result;
        int remaining = 4096;
        const auto visit = [&result, &remaining](auto&& self, QQuickItem *item, int depth) -> void {
            if (!item || depth > 128 || --remaining < 0)
                return;
            const QString name = item->objectName();
            const bool preview = name == QStringLiteral("playerTrickplayPreview");
            const bool texture = name == QStringLiteral("playerTrickplayTexture");
            const bool seekBar = name == QStringLiteral("playerSeekBar");
            const bool playerSettings = name == QStringLiteral("playerSettingsButton");
            const bool playerOptions = name == QStringLiteral("playerOptionMenu");
            const bool playerDetail
                = name == QStringLiteral("playerRepeatDetail") || name == QStringLiteral("playerSleepDetail");
            const bool relatedRow = name == QStringLiteral("detailSimilarRow");
            const bool detailPrimaryCaption = name == QStringLiteral("detailPrimaryCaption");
            const bool libraryRow = name == QStringLiteral("libraryMediaRow");
            const bool libraryMenu = name == QStringLiteral("libraryContextMenuPanel");
            const bool libraryFilter = name == QStringLiteral("libraryFilterButton");
            const bool showHidden = name == QStringLiteral("showHiddenLibrariesButton");
            if ((preview || texture || seekBar || playerSettings || playerOptions || playerDetail || relatedRow
                    || detailPrimaryCaption || libraryRow || libraryMenu || libraryFilter || showHidden)
                && item->isVisible()) {
                QRectF geometry = item->mapRectToScene(item->boundingRect());
                if (relatedRow) {
                    auto *card = item->property("automationCurrentCard").value<QQuickItem *>();
                    geometry = card && card->isVisible()
                        ? card->mapRectToScene(card->boundingRect()).intersected(geometry)
                        : QRectF {};
                } else if (playerDetail) {
                    const QRectF content(
                        0, 0, item->property("contentWidth").toDouble(), item->property("contentHeight").toDouble());
                    geometry = item->mapRectToScene(content.intersected(item->boundingRect()));
                }
                QVariantMap state { { QStringLiteral("x"), geometry.x() }, { QStringLiteral("y"), geometry.y() },
                    { QStringLiteral("width"), geometry.width() }, { QStringLiteral("height"), geometry.height() } };
                if (preview) {
                    state.insert(QStringLiteral("active"), item->property("active").toBool());
                    state.insert(QStringLiteral("seconds"), item->property("previewSeconds").toDouble());
                    state.insert(QStringLiteral("selectionPending"), item->property("selectionPending").toBool());
                }
                if (texture)
                    state.insert(QStringLiteral("ready"), item->property("ready").toBool());
                if (playerOptions)
                    state.insert(QStringLiteral("repeatFocusIndex"), item->property("automationRepeatFocusIndex"));
                if (libraryRow) {
                    state.insert(QStringLiteral("moveMode"), item->property("moveMode").toBool());
                    state.insert(QStringLiteral("currentIndex"), item->property("currentIndex").toInt());
                    state.insert(QStringLiteral("contentX"), item->property("contentX").toDouble());
                }
                const QString key = preview                                 ? QStringLiteral("preview")
                    : texture                                               ? QStringLiteral("previewTexture")
                    : libraryRow                                            ? QStringLiteral("libraryRow")
                    : libraryMenu                                           ? QStringLiteral("libraryMenu")
                    : showHidden                                            ? QStringLiteral("showHiddenLibraries")
                    : playerSettings                                        ? QStringLiteral("playerSettings")
                    : playerOptions                                         ? QStringLiteral("playerOptions")
                    : playerDetail || detailPrimaryCaption || libraryFilter ? name
                    : relatedRow                                            ? QStringLiteral("relatedCard")
                                                                            : QStringLiteral("seekBar");
                result.insert(key, state);
            }
            const auto children = item->childItems();
            for (QQuickItem *child : children)
                self(self, child, depth + 1);
        };
        visit(visit, rootObject(), 0);
        return result;
    }

signals:
#ifdef Q_OS_ANDROID
    void gestureInsetsChanged();
#endif
    void closeRequested();
    void overlayRevisionChanged();
    void fullScreenChanged();
    void hdrOutputChanged();
    void platformSurfaceStateChanged(int state);
    void platformSurfaceExposed(bool exposed);
    void platformCloseRequested();
    void pointerBackRequested();
    void pointerForwardRequested();

protected:
    bool event(QEvent *event) override;
    void closeEvent(QCloseEvent *event) override;
    void exposeEvent(QExposeEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;

private:
#ifdef Q_OS_ANDROID
    QPointF m_gestureInsets;
#endif
    bool ensureShellSurface();
    bool ensureVideoSurface();
    bool bindPlatformGlobals();
    void releasePlatformSurface();
    void requestPlatformFullscreen();
    void applyPlatformKeyMask();
    void updateCropRegion();
    void setVideoCrop(
        int origW, int origH, int srcX, int srcY, int srcW, int srcH, int dstX, int dstY, int dstW, int dstH);
    void scheduleVideoCrop(
        int origW, int origH, int srcX, int srcY, int srcW, int srcH, int dstX, int dstY, int dstW, int dstH);
    void publishPendingVideoCrop();
    void scheduleOverlayImage(QImage image, int x = 0, int y = 0);
    void publishPendingOverlayImage();
    void handlePlatformSurfaceCreated();
    void handlePlatformSurfaceAboutToBeDestroyed();

    struct PlatformData;
    friend struct PlatformData;

    InputLatencyMonitor *m_inputLatencyMonitor = nullptr;
    QString m_appId;
    mutable QMutex m_overlayMutex;
    int toLogical(int devicePixels) const
    {
        const qreal ratio = devicePixelRatio();
        return ratio > 0 ? qRound(devicePixels / ratio) : devicePixels;
    }

    QImage m_overlayImage;
    QImage m_pendingOverlayImage;
    int m_overlayX = 0;
    int m_overlayY = 0;
    int m_pendingOverlayX = 0;
    int m_pendingOverlayY = 0;
    bool m_overlayPublishQueued = false;
    int m_overlayRevision = 0;
    // What was asked for last, while the window may still show an earlier answer.
    std::optional<bool> m_openFullScreenRequest;
    qint64 m_systemMemoryBytes = 0;
    bool m_hdrOutput = false;
    qreal m_hdrSdrWhiteNits = 203.0;
    qreal m_hdrPeakNits = 0.0;
    Qt::MouseButton m_pointerNavigationButton = Qt::NoButton;
    std::unique_ptr<PlatformData> m_platform;
    bool m_immersive = false;
    double m_ownScreenBrightness = -1;
};

} // namespace Spool
