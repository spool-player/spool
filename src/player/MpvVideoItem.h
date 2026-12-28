#pragma once

#include <QByteArray>
#include <QMutex>
#include <QtQmlIntegration/qqmlintegration.h>

#include <atomic>
#include <functional>
#include <memory>
#include <utility>

// SPOOL_MPV_ITEM_RHI comes from a header CMake generates, which knows the
// platform before any Qt header does -- and so does moc, which would otherwise
// disagree with the compiler about which class this derives from. A generated
// header rather than a compile definition so that changing the answer is a
// file change both of them depend on; see the comment in CMakeLists.txt.
#include "MpvVideoItemBase.h"
#if !defined(SPOOL_MPV_ITEM_RHI)
#error "MpvVideoItemBase.h was not found on the include path"
#endif

#if SPOOL_MPV_ITEM_RHI
#include <QQuickRhiItem>
#define SPOOL_MPV_ITEM_BASE QQuickRhiItem
#else
#include <QQuickFramebufferObject>
#define SPOOL_MPV_ITEM_BASE QQuickFramebufferObject
#endif

struct mpv_render_context;

namespace Spool {

class MpvCore;

// The scene-graph item that hosts libmpv's render API. PlayerController hands
// us an mpv core via setMpvHandle(); the render thread then creates an
// mpv_render_context bound to Qt's graphics device and renders each frame into
// the item's own target. Used by desktop playback and the webOS software
// decoder path, where a standalone mpv Wayland window cannot be embedded.
//
// Desktop renders through the RHI, so the scene graph can be Vulkan and the
// target can be a floating-point image an HDR swapchain will accept. Android
// and webOS keep the framebuffer item: neither has an HDR swapchain to reach,
// and neither can be tested from here.
class MpvVideoItem : public SPOOL_MPV_ITEM_BASE {
    Q_OBJECT
    QML_NAMED_ELEMENT(MpvVideoItem)
    Q_PROPERTY(bool hdrOutput READ hdrOutput WRITE setHdrOutput NOTIFY hdrOutputChanged)

public:
    explicit MpvVideoItem(QQuickItem *parent = nullptr);
    ~MpvVideoItem() override;
    bool hdrOutput() const
    {
        return m_hdrOutput;
    }
    void setHdrOutput(bool enabled);

    // Schedule render-context creation on Qt's scene-graph thread. The renderer
    // holds the core for as long as its render context exists.
    void setMpvHandle(std::shared_ptr<MpvCore> core);

    // GUI-thread selection for the next handle attachment, not a live switch.
    // webOS accepts gpu/gpu-next; empty or auto keeps its gpu default.
    // Other platforms retain their existing backend selection.
    void setRenderBackend(const QByteArray& backend);

    // Wait until the scheduled render-context handoff has completed. The
    // player must make this item visible before calling this so Qt will render
    // it; media loading must not start until this returns true.
    bool waitForRenderContext(int timeoutMs = 5000);
    void whenRenderContextReady(QObject *context, int timeoutMs, std::function<void(bool)> callback);

    // At window close, keep dispatching events until the renderer has freed
    // the context, within the same handoff deadline.
    void prepareForShutdown()
    {
        m_renderLink->closing = true;
    }

    // Release the render context on Qt's render thread and wait for that short
    // handoff. False when it did not happen: the window shows nothing, so it
    // draws no frame to do it in, or the time ran out. The renderer then holds
    // on to the core until it next draws or is itself destroyed.
    bool releaseMpvHandle(int timeoutMs = 5000);

    static MpvVideoItem *instance();

#if SPOOL_MPV_ITEM_RHI
    QQuickRhiItemRenderer *createRenderer() override;
#else
    Renderer *createRenderer() const override;
#endif

    // Renderer-side: atomically read the latest handle update and clear the
    // dirty flag. `dirty` is true only on the first sync after setMpvHandle().
    struct HandleSnapshot {
        std::shared_ptr<MpvCore> core;
        bool dirty;
        std::shared_ptr<std::atomic_bool> releaseCompleted;
        std::shared_ptr<std::atomic_bool> attachCompleted;
        QByteArray renderBackend;
        quint64 serial;
    };
    HandleSnapshot takePendingHandle();
    // Dropped when it is about an attachment that has been replaced since.
    void reportRenderError(quint64 serial, const QString& message);

    // Coalesce libmpv frame wakeups so slow main-thread software renderers
    // (such as mobile simulators) cannot flood the GUI event queue.
    void scheduleMpvUpdate();

    // How the renderer and mpv's threads reach the item. Qt destroys the
    // renderer only when the window next synchronizes, after the item is gone,
    // so both share this and the item takes itself out of it first.
    struct RenderLink {
        QMutex mutex;
        MpvVideoItem *item;
        // Created and freed by the renderer alone, with its graphics context
        // current.
        std::atomic<mpv_render_context *> context { nullptr };
        std::atomic_bool closing { false };

        // Runs `call` with the item on the item's thread, if it still exists.
        template <typename Call> void post(Call&& call)
        {
            QMutexLocker locker(&mutex);
            if (item)
                QMetaObject::invokeMethod(
                    item, [item = item, call = std::forward<Call>(call)] { call(item); }, Qt::QueuedConnection);
        }
    };
    const std::shared_ptr<RenderLink> m_renderLink { new RenderLink { .mutex = {}, .item = this } };

signals:
    void renderError(const QString& message);
    void renderContextLost(const std::shared_ptr<MpvCore>& core);
    void renderContextHandoffCompleted();
    void hdrOutputChanged();

private:
    void handleMpvUpdate();
    void logRenderContextTimeout(int timeoutMs, bool handedOff) const;

    static MpvVideoItem *s_instance;
    bool m_hdrOutput = false;
    std::atomic_bool m_updateScheduled { false };

    QMutex m_handleMutex;
    std::shared_ptr<MpvCore> m_pendingCore;
    QByteArray m_renderBackend;
    QByteArray m_pendingRenderBackend;
    bool m_handleDirty = false;
    quint64 m_attachSerial = 0;
    std::shared_ptr<std::atomic_bool> m_releaseCompleted;
    std::shared_ptr<std::atomic_bool> m_attachCompleted;
};

} // namespace Spool
