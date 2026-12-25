#include "MpvVideoItem.h"
#include "MpvCore.h"
#if defined(SPOOL_APPLE_MOBILE)
#include "platform/apple/AppleMobileRuntime.h"
#endif

#include <QColor>
#include <QDeadlineTimer>
#include <QEventLoop>
#include <QMetaObject>
#include <QMutexLocker>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFramebufferObjectFormat>
#include <QOpenGLFunctions>
#include <QPointer>
#include <QQuickOpenGLUtils>
#include <QQuickWindow>
#include <QTimer>
#include <QtDebug>

#if SPOOL_MPV_ITEM_RHI
#include <QSGRendererInterface>
#include <rhi/qrhi.h>
#include <rhi/qrhi_platform.h>
// Whether this build can actually compile Vulkan, asked of both halves of what
// that needs. Qt having the feature is not enough -- the Windows Qt has
// QVulkanInstance while the Vulkan headers themselves are absent -- and
// QT_CONFIG is no help either, since it reads a feature macro that a mixed set
// of include paths can answer for a different Qt than the one supplying the
// headers.
#if __has_include(<QVulkanInstance>) && __has_include(<vulkan/vulkan.h>)
#define SPOOL_MPV_ITEM_VULKAN 1
#include <QVersionNumber>
#include <QVulkanInstance>
#include <vulkan/vulkan.h>
#endif
#if defined(Q_OS_WIN) && __has_include(<d3d11.h>)
#define SPOOL_MPV_ITEM_D3D11 1
#include <d3d11.h>
#endif
#endif

#include <algorithm>
#include <chrono>
#include <future>
#include <utility>
#include <vector>

extern "C" {
#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>
#if defined(SPOOL_MPV_ITEM_VULKAN)
#include <mpv/render_vk.h>
#endif
#if defined(SPOOL_MPV_ITEM_D3D11)
#include <mpv/render_d3d11.h>
#endif
}

namespace Spool {

namespace {

    void *getProcAddressGl(void *, const char *name)
    {
        QOpenGLContext *gl = QOpenGLContext::currentContext();
        if (!gl)
            return nullptr;
        return reinterpret_cast<void *>(gl->getProcAddress(QByteArray(name)));
    }

    // Render-thread ownership shared by both Qt item backends. GPU work stays
    // in the renderers, including the external-command boundary around a handoff.
    class RenderLifecycle final {
    public:
        explicit RenderLifecycle(MpvVideoItem *item)
            : m_link(item->m_renderLink)
        {
        }

        ~RenderLifecycle()
        {
            finish();
            completeHandoff();
        }

        RenderLifecycle(const RenderLifecycle&) = delete;
        RenderLifecycle& operator=(const RenderLifecycle&) = delete;

        QQuickWindow *window() const
        {
            return m_window;
        }
        mpv_render_context *context() const
        {
            return m_link->context.load();
        }

        void synchronize(MpvVideoItem *item)
        {
            setWindow(item->window());
            auto pending = item->takePendingHandle();
            if (pending.dirty)
                m_pending = std::move(pending);
        }

        bool hasPendingHandle() const
        {
            return m_pending.dirty;
        }
        bool needsHandoff() const
        {
            return m_pending.dirty || std::any_of(m_released.cbegin(), m_released.cend(), [](const auto& released) {
                return ready(released);
            });
        }
        mpv_handle *nextHandle() const
        {
            return m_pending.core ? m_pending.core->handle() : nullptr;
        }
        const QByteArray& nextRenderBackend() const
        {
            return m_pending.renderBackend;
        }

        // Queue one GUI-owned acknowledgement only after GPU cleanup/handoff.
        // Publishing completion there keeps stack waiters out of renderer state.
        void completeHandoff()
        {
            m_pending.core.reset();
            m_pending.dirty = false;
            if (m_pending.releaseCompleted || m_pending.attachCompleted) {
                m_link->post([released = std::move(m_pending.releaseCompleted),
                                 attached = std::move(m_pending.attachCompleted)](MpvVideoItem *item) {
                    if (released)
                        released->store(true);
                    if (attached)
                        attached->store(true);
                    emit item->renderContextHandoffCompleted();
                });
            }
        }

        void reportError(const QString& message)
        {
            qCritical() << "MpvVideoItem:" << message;
            m_link->post(
                [message, serial = m_pending.serial](MpvVideoItem *item) { item->reportRenderError(serial, message); });
        }

        void publishContext(mpv_render_context *context)
        {
            mpv_render_context_set_update_callback(context, &RenderLifecycle::onMpvUpdate, m_link.get());
            m_link->context.store(context);
            m_core = m_pending.core;
        }

        // Lets go of the last film at once, and frees its context as soon as
        // that does not mean waiting for its core.
        void releaseContext()
        {
            if (m_pending.dirty)
                detachContext();
            freeContexts();
        }

        // The graphics device may go next. A core that has not let go of its
        // context by then keeps it until the app ends, and mpv aborts when a
        // core goes before its context, so it is kept as well.
        void finish()
        {
            disconnectWindow();
            detachContext();
            const QDeadlineTimer limit(2000);
            for (const Released& released : m_released)
                released.done.wait_for(std::chrono::milliseconds(limit.remainingTime()));
            freeContexts();
            for (Released& released : m_released)
                new std::shared_ptr<MpvCore>(std::move(released.core));
            m_released.clear();
        }

        void invalidateFrame()
        {
            m_hasRenderedFrame = false;
        }

        void resetFrames()
        {
            m_hasRenderedFrame = false;
            m_hasRenderedVideoFrame = false;
            m_swapPending = false;
            m_firstVideoFrameSwapPending = false;
        }

        bool needsFrame(uint64_t updateFlags) const
        {
            return !m_hasRenderedFrame || (updateFlags & MPV_RENDER_UPDATE_FRAME);
        }

        void frameRendered(uint64_t updateFlags)
        {
            m_hasRenderedFrame = true;
            m_swapPending = true;
            if (!m_hasRenderedVideoFrame && (updateFlags & MPV_RENDER_UPDATE_FRAME)) {
                m_hasRenderedVideoFrame = true;
                m_firstVideoFrameSwapPending = true;
                qInfo() << "player: first video frame rendered";
            }
        }

        // RHI disconnects before destroying its GL framebuffer; context
        // destruction still follows that backend-specific cleanup.
        void disconnectWindow()
        {
            QObject::disconnect(m_frameSwappedConnection);
        }

    private:
        void detachContext()
        {
            resetFrames();
            if (auto *context = m_link->context.exchange(nullptr)) {
                mpv_render_context_set_update_callback(context, nullptr, nullptr);
                auto done
                    = m_core->releaseVideo([link = m_link] { link->post([](MpvVideoItem *item) { item->update(); }); });
                m_released.push_back({ context, std::move(m_core), std::move(done) });
            }
            m_core.reset();
        }

        // A context of a film that is over, with the core that still uses it.
        struct Released {
            mpv_render_context *context;
            std::shared_ptr<MpvCore> core;
            std::shared_future<void> done;
        };

        static bool ready(const Released& released)
        {
            return released.done.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        }

        void freeContexts()
        {
            std::erase_if(m_released, [](const Released& released) {
                if (!ready(released))
                    return false;
                mpv_render_context_free(released.context);
                released.core->videoReleased();
                return true;
            });
        }

        void setWindow(QQuickWindow *window)
        {
            if (m_window == window)
                return;

            disconnectWindow();
            m_window = window;
            if (!m_window)
                return;

            m_frameSwappedConnection = QObject::connect(
                m_window, &QQuickWindow::frameSwapped, m_window,
                [this] {
                    if (!m_swapPending)
                        return;

                    m_swapPending = false;
                    if (auto *ctx = context()) {
                        mpv_render_context_report_swap(ctx);
                        if (m_firstVideoFrameSwapPending) {
                            m_firstVideoFrameSwapPending = false;
                            qInfo() << "player: first video frame swapped";
                        }
                    }
                },
                Qt::DirectConnection);
        }

        static void onMpvUpdate(void *ctx)
        {
            auto *link = static_cast<MpvVideoItem::RenderLink *>(ctx);
            QMutexLocker locker(&link->mutex);
            if (link->item)
                link->item->scheduleMpvUpdate();
        }

        QMetaObject::Connection m_frameSwappedConnection;
        const std::shared_ptr<MpvVideoItem::RenderLink> m_link;
        QQuickWindow *m_window = nullptr;
        MpvVideoItem::HandleSnapshot m_pending {};
        // The core the render context belongs to.
        std::shared_ptr<MpvCore> m_core;
        std::vector<Released> m_released;
        bool m_hasRenderedFrame = false;
        bool m_hasRenderedVideoFrame = false;
        bool m_swapPending = false;
        bool m_firstVideoFrameSwapPending = false;
    };

#if !SPOOL_MPV_ITEM_RHI

    class MpvFboRenderer final : public QQuickFramebufferObject::Renderer {
    public:
        explicit MpvFboRenderer(MpvVideoItem *item)
            : m_lifecycle(item)
        {
        }

        QOpenGLFramebufferObject *createFramebufferObject(const QSize& size) override
        {
            m_lifecycle.resetFrames();
            QOpenGLFramebufferObjectFormat fmt;
            fmt.setAttachment(QOpenGLFramebufferObject::CombinedDepthStencil);
            return new QOpenGLFramebufferObject(size, fmt);
        }

        void synchronize(QQuickFramebufferObject *fbo) override
        {
            m_lifecycle.synchronize(static_cast<MpvVideoItem *>(fbo));
        }

        void render() override
        {
#if defined(SPOOL_APPLE_MOBILE)
            if (!appleMobileRenderingAllowed())
                return;
#endif
            // Qt owns the external-command bracket and binds this item's FBO.
            // Nested begin/end calls enqueue RHI state inside that bracket.
            if (m_lifecycle.needsHandoff()) {
                QQuickOpenGLUtils::resetOpenGLState();
                m_lifecycle.releaseContext();
                if (auto *next = m_lifecycle.nextHandle())
                    createRenderContext(next);
                QQuickOpenGLUtils::resetOpenGLState();
                if (auto *fbo = framebufferObject())
                    fbo->bind();
                m_lifecycle.completeHandoff();
            }

            mpv_render_context *ctx = m_lifecycle.context();
            if (!ctx)
                return;

            const uint64_t updateFlags = mpv_render_context_update(ctx);
            if (!m_lifecycle.needsFrame(updateFlags))
                return;

            QOpenGLFramebufferObject *fbo = framebufferObject();
            if (!fbo)
                return;

            // Qt's QQuickFramebufferObject boundary does not restore all GL
            // raster/VAO/blend/scissor state between frames; libmpv requires
            // default OpenGL state before every render pass.
            QQuickOpenGLUtils::resetOpenGLState();
            fbo->bind();
#ifdef Q_OS_ANDROID
            // The emulator's GLES translator can leave error flags after Qt
            // restores state. libplacebo checks the shared context's error
            // queue at frame start and would discard that frame.
            auto *functions = QOpenGLContext::currentContext()->functions();
            for (int i = 0; i < 8 && functions->glGetError() != GL_NO_ERROR; ++i) {
            }
#endif

            mpv_opengl_fbo mpfbo {};
            mpfbo.fbo = static_cast<int>(fbo->handle());
            mpfbo.w = fbo->width();
            mpfbo.h = fbo->height();
            mpfbo.internal_format = 0;

            mpv_render_param params[] = {
                { MPV_RENDER_PARAM_OPENGL_FBO, &mpfbo },
                { MPV_RENDER_PARAM_INVALID, nullptr },
            };

            mpv_render_context_render(ctx, params);
            QQuickOpenGLUtils::resetOpenGLState();
            m_lifecycle.frameRendered(updateFlags);
        }

    private:
        void createRenderContext(mpv_handle *next)
        {
            if (auto *gl = QOpenGLContext::currentContext()) {
                auto *functions = gl->functions();
                qInfo() << "player: OpenGL context" << gl->format()
                        << "vendor=" << reinterpret_cast<const char *>(functions->glGetString(GL_VENDOR))
                        << "renderer=" << reinterpret_cast<const char *>(functions->glGetString(GL_RENDERER))
                        << "version=" << reinterpret_cast<const char *>(functions->glGetString(GL_VERSION));
            }
            mpv_opengl_init_params glInit {};
            glInit.get_proc_address = &getProcAddressGl;
            // Deliberately do NOT set MPV_RENDER_PARAM_ADVANCED_CONTROL.
            //
            // advanced_control routes VOCTRL_PERFORMANCE_DATA (and SCREENSHOT)
            // through mp_dispatch_run on the render context's dispatch queue,
            // which is a *synchronous* call that blocks the caller until the
            // render thread next enters mpv_render_context_render. mpv's stats
            // overlay queries vo_passes (= VOCTRL_PERFORMANCE_DATA) on a
            // periodic lua timer while holding the core dispatch lock, so any
            // delay on the render thread (Wayland frame-callback throttling
            // under nixGL on this user's setup) stalls the core, freezing
            // playback. Without advanced_control the control falls through to
            // control_cb (null here) and returns VO_NOTIMPL immediately — stats
            // simply don't show GPU pass timings, and direct rendering / mpv
            // screenshots are disabled, neither of which we use.
#ifdef SPOOL_WEBOS
            const QByteArray& requestedBackend = m_lifecycle.nextRenderBackend();
            const char *backends[]
                = { requestedBackend.isEmpty() || requestedBackend == "auto" ? "gpu" : requestedBackend.constData() };
#else
            static constexpr const char *backends[] = { "gpu-next", "gpu" };
#endif

            mpv_render_context *newCtx = nullptr;
            int err = MPV_ERROR_UNSUPPORTED;
            for (const char *backend : backends) {
                mpv_render_param params[] = {
                    { MPV_RENDER_PARAM_API_TYPE, const_cast<char *>(MPV_RENDER_API_TYPE_OPENGL) },
                    { MPV_RENDER_PARAM_BACKEND, const_cast<char *>(backend) },
                    { MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glInit },
                    { MPV_RENDER_PARAM_INVALID, nullptr },
                };

                newCtx = nullptr;
                err = mpv_render_context_create(&newCtx, next, params);
                if (err >= 0) {
                    qInfo() << "player: render backend" << backend;
                    break;
                }
                qWarning() << "player: render backend" << backend << "unavailable:" << mpv_error_string(err);
            }
            if (err < 0) {
                const QString message = QStringLiteral("Failed to initialize video rendering: %1")
                                            .arg(QString::fromUtf8(mpv_error_string(err)));
                m_lifecycle.reportError(message);
                return;
            }
            m_lifecycle.publishContext(newCtx);
        }

        RenderLifecycle m_lifecycle;
    };

#else // SPOOL_MPV_ITEM_RHI

    class MpvRhiRenderer final : public QQuickRhiItemRenderer {
    public:
        explicit MpvRhiRenderer(MpvVideoItem *item)
            : m_lifecycle(item)
        {
        }

        ~MpvRhiRenderer() override
        {
            m_lifecycle.disconnectWindow();
            destroyGlFramebuffer();
            // Release while backend-owned state (including Vulkan features)
            // is still alive, before member destruction reaches the lifecycle.
            m_lifecycle.finish();
        }

    protected:
        void initialize(QRhiCommandBuffer *) override
        {
            // Qt may initialize on every synchronization, not just on resize.
            // Invalidate the cached frame only when its backing image changes.
            QRhiTexture *target = colorTexture();
            const quint64 object = target ? target->nativeTexture().object : 0;
            const QSize size = target ? target->pixelSize() : QSize();
            const int format = target ? int(target->format()) : -1;
            if (object != m_targetObject || size != m_targetSize || format != m_targetFormat) {
                m_targetObject = object;
                m_targetSize = size;
                m_targetFormat = format;
                m_lifecycle.invalidateFrame();
                destroyGlFramebuffer();
            }
        }

        void synchronize(QQuickRhiItem *rhiItem) override
        {
            m_lifecycle.synchronize(static_cast<MpvVideoItem *>(rhiItem));
        }

        void render(QRhiCommandBuffer *cb) override
        {
            // Creating or destroying either an OpenGL or D3D11 renderer changes
            // shared native state, not just drawing a frame. Flush Qt's commands
            // before the handover and invalidate its cached bindings afterwards.
            const bool handoff = m_lifecycle.needsHandoff();
            const bool nativeStateHandoff
                = handoff && cb && rhi() && (rhi()->backend() == QRhi::OpenGLES2 || rhi()->backend() == QRhi::D3D11);
            if (nativeStateHandoff) {
                cb->beginExternal();
                if (rhi()->backend() == QRhi::OpenGLES2)
                    QQuickOpenGLUtils::resetOpenGLState();
            }
            if (handoff) {
                m_renderFailed = m_renderFailed && !m_lifecycle.hasPendingHandle();
                m_lifecycle.releaseContext();
                if (auto *next = m_lifecycle.nextHandle())
                    createRenderContext(next);
                if (nativeStateHandoff)
                    cb->endExternal();
                m_lifecycle.completeHandoff();
            }

            mpv_render_context *ctx = m_lifecycle.context();
            if (!ctx || m_renderFailed)
                return;

            const uint64_t updateFlags = mpv_render_context_update(ctx);
            if (!m_lifecycle.needsFrame(updateFlags))
                return;

            QRhiTexture *target = colorTexture();
            if (!target || !cb)
                return;

            // This texture is the item's own and it outlives the frame: Qt
            // allocates it once and reuses it until the item is resized, so
            // whatever mpv does not draw over stays on screen. The letterbox
            // bars are that region, and what was last written there is the
            // stats page the viewer just closed -- it sat in the bars until a
            // resize reallocated the texture. Clear the target first; mpv draws
            // the picture over it.
            //
            // Not on Vulkan: mpv is handed the image layout Qt is tracking, and
            // a pass of our own moves the image out from under that handover.
            if (rhi() && rhi()->backend() != QRhi::Vulkan) {
                if (QRhiRenderTarget *renderTarget = this->renderTarget()) {
                    cb->beginPass(renderTarget, QColor(Qt::black), { 1.0f, 0 });
                    cb->endPass();
                }
            }

            // D3D11 executes Qt's pending commands before mpv uses the shared
            // immediate context; endExternal() invalidates Qt's state cache.
            // Vulkan uses the render API's semaphore handover on the shared queue.
            cb->beginExternal();
            // Qt's external boundary does not restore all GL raster state.
            // libmpv requires default blend/depth/scissor/color-mask state.
            if (rhi()->backend() == QRhi::OpenGLES2)
                QQuickOpenGLUtils::resetOpenGLState();
            const bool drew = renderInto(ctx, target);
            cb->endExternal();
            if (!drew)
                return;

            m_lifecycle.frameRendered(updateFlags);
        }

    private:
        bool renderInto(mpv_render_context *ctx, QRhiTexture *target)
        {
            const QSize size = target->pixelSize();
            if (size.isEmpty())
                return false;

#if defined(SPOOL_MPV_ITEM_D3D11)
            if (m_d3d11) {
                const QRhiTexture::NativeTexture native = target->nativeTexture();
                if (!native.object)
                    return false;
                // mpv takes the size from the texture itself.
                mpv_d3d11_fbo fbo {};
                fbo.tex = reinterpret_cast<void *>(native.object);

                mpv_render_param params[] = {
                    { MPV_RENDER_PARAM_D3D11_FBO, &fbo },
                    { MPV_RENDER_PARAM_INVALID, nullptr },
                };
                return checkRenderResult(mpv_render_context_render(ctx, params));
            }
#endif
#if defined(SPOOL_MPV_ITEM_VULKAN)
            if (m_vulkan) {
                const QRhiTexture::NativeTexture native = target->nativeTexture();
                if (!native.object)
                    return false;
                mpv_vulkan_image image {};
                image.image = native.object;
                image.format = vulkanFormat(target);
                // Only what mpv is actually asked to do with it. Claiming usage
                // the image was not created with is how libplacebo ends up
                // advertising a capability the driver will refuse.
                image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                    | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
                image.w = size.width();
                image.h = size.height();
                image.layout = native.layout;

                mpv_render_param params[] = {
                    { MPV_RENDER_PARAM_VULKAN_IMAGE, &image },
                    { MPV_RENDER_PARAM_INVALID, nullptr },
                };
                const int err = mpv_render_context_render(ctx, params);
                // The API updates layout after a successful handover even if
                // drawing failed; a failure before handover leaves it intact.
                target->setNativeLayout(image.layout);
                return checkRenderResult(err);
            }
#endif
            const GLuint texture = static_cast<GLuint>(target->nativeTexture().object);
            if (!texture || !ensureGlFramebuffer(texture, size))
                return false;

            mpv_opengl_fbo mpfbo {};
            mpfbo.fbo = static_cast<int>(m_glFbo);
            mpfbo.w = size.width();
            mpfbo.h = size.height();
            mpfbo.internal_format = 0;
            // A framebuffer object has OpenGL's bottom-left origin, and the
            // scene graph samples this texture with the RHI's top-left one.
            // The framebuffer item used to reconcile that itself; here mpv is
            // asked to write the image the way it will be read.
            int flipY = 1;

            mpv_render_param params[] = {
                { MPV_RENDER_PARAM_OPENGL_FBO, &mpfbo },
                { MPV_RENDER_PARAM_FLIP_Y, &flipY },
                { MPV_RENDER_PARAM_INVALID, nullptr },
            };
            return checkRenderResult(mpv_render_context_render(ctx, params));
        }

        bool checkRenderResult(int err)
        {
            if (err >= 0)
                return true;
            // No VO exists yet before a file starts playing.
            if (err == MPV_ERROR_UNINITIALIZED)
                return false;
            m_renderFailed = true;
            const QString message
                = QStringLiteral("Video rendering failed on %1: %2")
                      .arg(QString::fromLatin1(graphicsApiName()), QString::fromUtf8(mpv_error_string(err)));
            m_lifecycle.reportError(message);
            return false;
        }

        bool ensureGlFramebuffer(GLuint texture, const QSize& size)
        {
            if (m_glFbo && m_glFboTexture == texture && m_glFboSize == size)
                return true;

            QOpenGLContext *gl = QOpenGLContext::currentContext();
            if (!gl)
                return false;
            destroyGlFramebuffer();

            QOpenGLFunctions *functions = gl->functions();
            functions->glGenFramebuffers(1, &m_glFbo);
            if (!m_glFbo)
                return false;
            GLint previous = 0;
            functions->glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous);
            functions->glBindFramebuffer(GL_FRAMEBUFFER, m_glFbo);
            functions->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
            const GLenum status = functions->glCheckFramebufferStatus(GL_FRAMEBUFFER);
            functions->glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previous));
            if (status != GL_FRAMEBUFFER_COMPLETE) {
                qWarning() << "player: incomplete framebuffer over the scene graph texture" << status;
                destroyGlFramebuffer();
                return false;
            }
            m_glFboTexture = texture;
            m_glFboSize = size;
            return true;
        }

        void destroyGlFramebuffer()
        {
            if (!m_glFbo)
                return;
            if (QOpenGLContext *gl = QOpenGLContext::currentContext())
                gl->functions()->glDeleteFramebuffers(1, &m_glFbo);
            m_glFbo = 0;
            m_glFboTexture = 0;
            m_glFboSize = QSize();
        }

        void createRenderContext(mpv_handle *next)
        {
            std::vector<mpv_render_param> params;
            mpv_opengl_init_params glInit {};
            glInit.get_proc_address = &getProcAddressGl;
#if defined(SPOOL_MPV_ITEM_D3D11)
            mpv_d3d11_init_params d3d11Init {};
            m_d3d11 = false;
#endif
#if defined(SPOOL_MPV_ITEM_VULKAN)
            mpv_vulkan_init_params vkInit {};
            m_vulkan = false;
#endif
            QRhi *rhi = this->rhi();
            if (!rhi) {
                qCritical() << "MpvVideoItem: no RHI to render through";
                return;
            }

#if defined(SPOOL_MPV_ITEM_D3D11)
            if (rhi->backend() == QRhi::D3D11) {
                const auto *native = static_cast<const QRhiD3D11NativeHandles *>(rhi->nativeHandles());
                if (!native || !native->dev) {
                    qCritical() << "MpvVideoItem: the Direct3D 11 device is not available";
                    return;
                }
                d3d11Init.device = native->dev;
                m_d3d11 = true;
                params.push_back({ MPV_RENDER_PARAM_API_TYPE, const_cast<char *>(MPV_RENDER_API_TYPE_D3D11) });
                params.push_back({ MPV_RENDER_PARAM_D3D11_INIT_PARAMS, &d3d11Init });
            }
#endif
#if defined(SPOOL_MPV_ITEM_VULKAN)
            if (params.empty() && rhi->backend() == QRhi::Vulkan) {
                const auto *native = static_cast<const QRhiVulkanNativeHandles *>(rhi->nativeHandles());
                if (!native || !native->inst || !native->physDev || !native->dev) {
                    qCritical() << "MpvVideoItem: the Vulkan device is not available";
                    return;
                }
                if (native->gfxQueueIdx != 0) {
                    // mpv takes the family's first queue and orders its frame
                    // against the caller's submissions on it. A different index
                    // would be a different queue and no ordering at all.
                    qCritical() << "MpvVideoItem: Qt is on queue index" << native->gfxQueueIdx
                                << "which mpv cannot share";
                    return;
                }
                vkInit.instance = native->inst->vkInstance();
                vkInit.get_instance_proc_addr
                    = reinterpret_cast<void *>(native->inst->getInstanceProcAddr("vkGetInstanceProcAddr"));
                vkInit.physical_device = native->physDev;
                vkInit.device = native->dev;
                vkInit.queue_family_index = native->gfxQueueFamilyIdx;
                vkInit.device_features = queryDeviceFeatures(native->inst, native->physDev);
                if (!vkInit.device_features) {
                    qCritical() << "MpvVideoItem: cannot describe Qt's enabled Vulkan features";
                    return;
                }
                m_vulkan = true;
                params.push_back({ MPV_RENDER_PARAM_API_TYPE, const_cast<char *>(MPV_RENDER_API_TYPE_VULKAN) });
                params.push_back({ MPV_RENDER_PARAM_VULKAN_INIT_PARAMS, &vkInit });
            }
#endif
            if (params.empty()) {
                if (rhi->backend() != QRhi::OpenGLES2) {
                    qCritical() << "MpvVideoItem: no mpv render backend for this graphics API";
                    return;
                }
                if (auto *gl = QOpenGLContext::currentContext()) {
                    auto *functions = gl->functions();
                    qInfo() << "player: OpenGL context" << gl->format()
                            << "vendor=" << reinterpret_cast<const char *>(functions->glGetString(GL_VENDOR))
                            << "renderer=" << reinterpret_cast<const char *>(functions->glGetString(GL_RENDERER))
                            << "version=" << reinterpret_cast<const char *>(functions->glGetString(GL_VERSION));
                }
                params.push_back({ MPV_RENDER_PARAM_API_TYPE, const_cast<char *>(MPV_RENDER_API_TYPE_OPENGL) });
                params.push_back({ MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glInit });
            }

            // Deliberately do NOT set MPV_RENDER_PARAM_ADVANCED_CONTROL.
            //
            // advanced_control routes VOCTRL_PERFORMANCE_DATA (and SCREENSHOT)
            // through mp_dispatch_run on the render context's dispatch queue,
            // which is a *synchronous* call that blocks the caller until the
            // render thread next enters mpv_render_context_render. mpv's stats
            // overlay queries vo_passes (= VOCTRL_PERFORMANCE_DATA) on a
            // periodic lua timer while holding the core dispatch lock, so any
            // delay on the render thread (Wayland frame-callback throttling
            // under nixGL on this user's setup) stalls the core, freezing
            // playback. Without advanced_control the control falls through to
            // control_cb (null here) and returns VO_NOTIMPL immediately -- stats
            // simply don't show GPU pass timings, and direct rendering / mpv
            // screenshots are disabled, neither of which we use.
            static constexpr const char *backends[] = { "gpu-next", "gpu" };

            mpv_render_context *newCtx = nullptr;
            int err = MPV_ERROR_UNSUPPORTED;
            for (const char *backend : backends) {
                // The legacy renderer implements only the OpenGL and D3D11
                // render APIs.
                if (backend == backends[1] && rhi->backend() != QRhi::OpenGLES2 && rhi->backend() != QRhi::D3D11)
                    break;
                std::vector<mpv_render_param> attempt = params;
                attempt.push_back({ MPV_RENDER_PARAM_BACKEND, const_cast<char *>(backend) });
                attempt.push_back({ MPV_RENDER_PARAM_INVALID, nullptr });

                newCtx = nullptr;
                if (rhi->backend() == QRhi::OpenGLES2)
                    QQuickOpenGLUtils::resetOpenGLState();
                err = mpv_render_context_create(&newCtx, next, attempt.data());
                if (err >= 0) {
                    qInfo() << "player: render backend" << backend << "on" << graphicsApiName();
                    break;
                }
                qWarning() << "player: render backend" << backend << "unavailable:" << mpv_error_string(err);
            }
            if (err < 0) {
                const QString message = QStringLiteral("Failed to initialize video rendering: %1")
                                            .arg(QString::fromUtf8(mpv_error_string(err)));
                m_lifecycle.reportError(message);
                return;
            }
            m_lifecycle.publishContext(newCtx);
        }

#if defined(SPOOL_MPV_ITEM_VULKAN)
        // libplacebo checks the features it requires against what the caller
        // says the device was created with -- not against the device. Passing
        // nothing is read as "nothing is enabled", and the import is refused
        // for want of hostQueryReset even though Qt did enable it.
        //
        // Qt enables every feature the device reports as supported, less the
        // two robustness ones it turns off, so that is what this reports.
        const void *queryDeviceFeatures(QVulkanInstance *instance, VkPhysicalDevice physicalDevice)
        {
            auto getFeatures = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
                instance->getInstanceProcAddr("vkGetPhysicalDeviceFeatures2"));
            if (!getFeatures)
                return nullptr;

            const auto getProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
                instance->getInstanceProcAddr("vkGetPhysicalDeviceProperties"));
            if (!getProperties)
                return nullptr;
            VkPhysicalDeviceProperties properties {};
            getProperties(physicalDevice, &properties);
            const QVersionNumber deviceVersion(
                VK_VERSION_MAJOR(properties.apiVersion), VK_VERSION_MINOR(properties.apiVersion));
            const QVersionNumber apiVersion = qMin(instance->apiVersion(), deviceVersion);
            if (apiVersion < QVersionNumber(1, 2))
                return nullptr;

            m_vkFeatures = {};
            m_vkFeatures.features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            m_vkFeatures.v11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
            m_vkFeatures.v12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
            m_vkFeatures.v13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
            m_vkFeatures.features.pNext = &m_vkFeatures.v11;
            m_vkFeatures.v11.pNext = &m_vkFeatures.v12;
            // Only ask for a struct the implementation understands; a newer
            // one in the chain is not something older drivers have to ignore.
            if (apiVersion >= QVersionNumber(1, 3))
                m_vkFeatures.v12.pNext = &m_vkFeatures.v13;
            getFeatures(physicalDevice, &m_vkFeatures.features);

            m_vkFeatures.features.features.robustBufferAccess = VK_FALSE;
            m_vkFeatures.v13.robustImageAccess = VK_FALSE;
            return &m_vkFeatures.features;
        }

        // Qt does not say which VkFormat it gave the texture, so this mirrors
        // the mapping its Vulkan backend uses for the formats the item offers.
        static int vulkanFormat(QRhiTexture *texture)
        {
            if (!texture)
                return VK_FORMAT_R8G8B8A8_UNORM;
            switch (texture->format()) {
            case QRhiTexture::RGBA16F:
                return VK_FORMAT_R16G16B16A16_SFLOAT;
            case QRhiTexture::RGBA32F:
                return VK_FORMAT_R32G32B32A32_SFLOAT;
            case QRhiTexture::RGB10A2:
                return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
            default:
                break;
            }
            return texture->flags().testFlag(QRhiTexture::sRGB) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        }
#endif

        RenderLifecycle m_lifecycle;
        bool m_renderFailed = false;
        quint64 m_targetObject = 0;
        QSize m_targetSize;
        int m_targetFormat = -1;
        const char *graphicsApiName() const
        {
#if defined(SPOOL_MPV_ITEM_D3D11)
            if (m_d3d11)
                return "Direct3D 11";
#endif
            return m_vulkan ? "Vulkan" : "OpenGL";
        }

        bool m_vulkan = false;
        bool m_d3d11 = false;
#if defined(SPOOL_MPV_ITEM_VULKAN)
        // Kept alive because libplacebo is handed a pointer into it.
        struct VulkanFeatures {
            VkPhysicalDeviceFeatures2 features;
            VkPhysicalDeviceVulkan11Features v11;
            VkPhysicalDeviceVulkan12Features v12;
            VkPhysicalDeviceVulkan13Features v13;
        };
        VulkanFeatures m_vkFeatures {};
#endif
        GLuint m_glFbo = 0;
        GLuint m_glFboTexture = 0;
        QSize m_glFboSize;
    };
#endif // SPOOL_MPV_ITEM_RHI
} // namespace

MpvVideoItem *MpvVideoItem::s_instance = nullptr;

MpvVideoItem::MpvVideoItem(QQuickItem *parent)
    : SPOOL_MPV_ITEM_BASE(parent)
{
#if SPOOL_MPV_ITEM_RHI
    // SDR stays in an 8-bit target. FP16 is reserved for a verified HDR
    // presentation surface, not selected from the video's metadata.
    setColorBufferFormat(TextureFormat::RGBA8);
    setAlphaBlending(false);
#endif
    if (s_instance)
        qWarning() << "MpvVideoItem: replacing existing singleton instance";
    s_instance = this;
}

MpvVideoItem::~MpvVideoItem()
{
    {
        QMutexLocker locker(&m_renderLink->mutex);
        m_renderLink->item = nullptr;
    }
    if (s_instance == this)
        s_instance = nullptr;
}

void MpvVideoItem::setHdrOutput(bool enabled)
{
    if (m_hdrOutput == enabled)
        return;
    m_hdrOutput = enabled;
#if SPOOL_MPV_ITEM_RHI
    setColorBufferFormat(enabled ? TextureFormat::RGBA16F : TextureFormat::RGBA8);
#endif
    emit hdrOutputChanged();
    update();
}

MpvVideoItem *MpvVideoItem::instance()
{
    return s_instance;
}

void MpvVideoItem::setMpvHandle(std::shared_ptr<MpvCore> core)
{
    Q_ASSERT(core && core->handle());
    {
        QMutexLocker locker(&m_handleMutex);
        ++m_attachSerial;
        m_pendingCore = std::move(core);
        m_pendingRenderBackend = m_renderBackend;
        m_handleDirty = true;
        m_releaseCompleted.reset();
        m_attachCompleted = std::make_shared<std::atomic_bool>(false);
    }
    update();
}

void MpvVideoItem::scheduleMpvUpdate()
{
    if (!m_updateScheduled.exchange(true, std::memory_order_acq_rel))
        QMetaObject::invokeMethod(this, &MpvVideoItem::handleMpvUpdate, Qt::QueuedConnection);
}

void MpvVideoItem::handleMpvUpdate()
{
    m_updateScheduled.store(false, std::memory_order_release);
    update();
}

void MpvVideoItem::setRenderBackend(const QByteArray& backend)
{
    m_renderBackend = backend;
}

void MpvVideoItem::logRenderContextTimeout(int timeoutMs, bool handedOff) const
{
    // The handoff runs on the render thread, so it only happens once the
    // scene graph draws this item. Report what kept it from being drawn.
    qWarning() << "player: render context handoff did not complete within" << timeoutMs << "ms handedOff=" << handedOff
               << "visible=" << isVisible() << "size=" << width() << "x" << height()
               << "window=" << (window() != nullptr) << "windowExposed=" << (window() && window()->isExposed());
}

void MpvVideoItem::whenRenderContextReady(QObject *context, int timeoutMs, std::function<void(bool)> callback)
{
    if (!callback)
        return;
    std::shared_ptr<std::atomic_bool> completed;
    quint64 serial = 0;
    {
        QMutexLocker locker(&m_handleMutex);
        completed = m_attachCompleted;
        serial = m_attachSerial;
    }
    if (!completed || completed->load()) {
        callback(m_renderLink->context.load() != nullptr);
        return;
    }

    struct WaitState {
        std::shared_ptr<std::atomic_bool> completed;
        quint64 serial = 0;
        int timeoutMs = 0;
        QPointer<QObject> context;
        bool hasContext = false;
        std::function<void(bool)> callback;
        bool settled = false;
        QMetaObject::Connection handoffConnection;
        QMetaObject::Connection timeoutConnection;
        QMetaObject::Connection destroyedConnection;
        QPointer<QTimer> timer;
    };
    auto state = std::make_shared<WaitState>();
    state->completed = std::move(completed);
    state->serial = serial;
    state->timeoutMs = timeoutMs;
    state->context = context;
    state->hasContext = context != nullptr;
    state->callback = std::move(callback);
    auto *timer = new QTimer(this);
    timer->setSingleShot(true);
    state->timer = timer;

    const auto finish = [this, state](bool timedOut) {
        if (state->settled)
            return;
        state->settled = true;
        QObject::disconnect(state->handoffConnection);
        QObject::disconnect(state->timeoutConnection);
        QObject::disconnect(state->destroyedConnection);
        if (state->timer) {
            state->timer->stop();
            state->timer->deleteLater();
        }
        if (state->hasContext && !state->context)
            return;
        quint64 currentSerial = 0;
        {
            QMutexLocker locker(&m_handleMutex);
            currentSerial = m_attachSerial;
        }
        const bool handedOff = state->completed->load();
        const bool ready = currentSerial == state->serial && handedOff && m_renderLink->context.load() != nullptr;
        if (!ready && (timedOut || currentSerial == state->serial))
            logRenderContextTimeout(state->timeoutMs, handedOff);
        state->callback(ready);
    };

    state->handoffConnection = connect(this, &MpvVideoItem::renderContextHandoffCompleted, this, [this, state, finish] {
        quint64 currentSerial = 0;
        {
            QMutexLocker locker(&m_handleMutex);
            currentSerial = m_attachSerial;
        }
        if (state->completed->load() || currentSerial != state->serial)
            finish(false);
    });
    state->timeoutConnection = connect(timer, &QTimer::timeout, this, [finish] { finish(true); });
    if (context) {
        state->destroyedConnection = connect(context, &QObject::destroyed, this, [state] {
            if (state->settled)
                return;
            state->settled = true;
            QObject::disconnect(state->handoffConnection);
            QObject::disconnect(state->timeoutConnection);
            QObject::disconnect(state->destroyedConnection);
            if (state->timer) {
                state->timer->stop();
                state->timer->deleteLater();
            }
        });
    }
    timer->start(timeoutMs);
}

bool MpvVideoItem::waitForRenderContext(int timeoutMs)
{
    std::shared_ptr<std::atomic_bool> completed;
    {
        QMutexLocker locker(&m_handleMutex);
        completed = m_attachCompleted;
    }
    if (!completed)
        return m_renderLink->context.load() != nullptr;

    QEventLoop waitLoop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &waitLoop, &QEventLoop::quit);
    QObject::connect(this, &MpvVideoItem::renderContextHandoffCompleted, &waitLoop, [&] {
        if (completed->load())
            waitLoop.quit();
    });
    timeout.start(timeoutMs);
    if (!completed->load())
        waitLoop.exec(QEventLoop::ExcludeUserInputEvents);
    const bool ready = completed->load() && m_renderLink->context.load() != nullptr;
    if (!ready)
        logRenderContextTimeout(timeoutMs, completed->load());
    return ready;
}

bool MpvVideoItem::releaseMpvHandle(int timeoutMs)
{
    std::shared_ptr<std::atomic_bool> completed;
    quint64 serial = 0;
    QEventLoop releaseLoop;
    {
        QMutexLocker locker(&m_handleMutex);
        serial = ++m_attachSerial;
        // A nested teardown can arrive while the render thread is freeing
        // the context. The null context pointer alone cannot acknowledge it.
        if (!m_releaseCompleted) {
            if (!m_renderLink->context.load() && !m_pendingCore)
                return true;
            m_releaseCompleted = std::make_shared<std::atomic_bool>(false);
            m_pendingCore.reset();
            m_handleDirty = true;
        }
        completed = m_releaseCompleted;
    }
    update();
    if (!window() || !window()->isExposed())
        return false;

    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &releaseLoop, &QEventLoop::quit);
    QObject::connect(this, &MpvVideoItem::renderContextHandoffCompleted, &releaseLoop, [&] {
        // The next film may have attached meanwhile and taken the place of this
        // release. It is done then, too.
        if (completed->load() || serial != m_attachSerial)
            releaseLoop.quit();
    });
    timeout.start(timeoutMs);
    if (!completed->load())
        releaseLoop.exec(QEventLoop::ExcludeUserInputEvents);
    return completed->load();
}

#if SPOOL_MPV_ITEM_RHI
QQuickRhiItemRenderer *MpvVideoItem::createRenderer()
{
    return new MpvRhiRenderer(this);
}
#else
QQuickFramebufferObject::Renderer *MpvVideoItem::createRenderer() const
{
    return new MpvFboRenderer(const_cast<MpvVideoItem *>(this));
}
#endif

MpvVideoItem::HandleSnapshot MpvVideoItem::takePendingHandle()
{
    QMutexLocker locker(&m_handleMutex);
    HandleSnapshot snap { m_pendingCore, m_handleDirty, m_releaseCompleted, m_attachCompleted, m_pendingRenderBackend,
        m_attachSerial };
    m_handleDirty = false;
    return snap;
}

void MpvVideoItem::reportRenderError(quint64 serial, const QString& message)
{
    if (serial == m_attachSerial)
        emit renderError(message);
}

} // namespace Spool
