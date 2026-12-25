#pragma once

#include <QChronoTimer>
#include <QElapsedTimer>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>

#include <algorithm>
#include <atomic>
#include <functional>

class QQuickWindow;
class QQuickItem;

namespace Spool {
namespace RenderBenchmarkDetail {

    struct RowFrameSample {
        double frameMs = 0.0;
        double keyToSwapMs = -1.0;
        double activeMs = 0.0;
        double guiMs = 0.0;
        double syncMs = 0.0;
        double renderMs = 0.0;
        double swapWaitMs = 0.0;
    };

    inline RowFrameSample computeRowFrameSample(bool first, qint64 stepStartNs, qint64 prevSwappedNs,
        qint64 syncBeginNs, qint64 syncEndNs, qint64 renderEndNs, qint64 swappedNs)
    {
        const auto toMs = [](qint64 ns) { return static_cast<double>(std::max<qint64>(0, ns)) / 1000000.0; };
        const qint64 originNs = first ? stepStartNs : (prevSwappedNs >= stepStartNs ? prevSwappedNs : syncBeginNs);
        RowFrameSample out;
        out.frameMs = toMs(swappedNs - originNs);
        out.keyToSwapMs = first ? toMs(swappedNs - stepStartNs) : -1.0;
        out.activeMs = toMs((renderEndNs >= originNs ? renderEndNs : swappedNs) - originNs);
        out.guiMs = syncBeginNs >= originNs ? toMs(syncBeginNs - originNs) : 0.0;
        out.syncMs = syncBeginNs >= 0 && syncEndNs >= syncBeginNs ? toMs(syncEndNs - syncBeginNs) : 0.0;
        out.renderMs = syncEndNs >= 0 && renderEndNs >= syncEndNs ? toMs(renderEndNs - syncEndNs) : 0.0;
        out.swapWaitMs = renderEndNs >= 0 && swappedNs >= renderEndNs ? toMs(swappedNs - renderEndNs) : 0.0;
        return out;
    }

    struct CardsReadinessSnapshot {
        bool ready = false;
        int visibleCount = 0;
        qint64 decodedImages = 0;
    };

    // Unlatches whenever readiness drops or visible/decoded poster counts change,
    // requiring a fresh beforeSynchronizing >= readyAtNs + frameSwapped afterwards.
    struct CardsReadinessLatch {
        qint64 readyAtNs = 0;
        bool postReadySwapped = false;
        int visibleCount = 0;
        qint64 decodedImages = 0;

        void reset()
        {
            *this = {};
        }

        // Returns true when the caller should request a fresh frame update.
        bool observe(const CardsReadinessSnapshot& snap, qint64 nowNs)
        {
            if (!snap.ready) {
                reset();
                return false;
            }
            if (readyAtNs == 0 || snap.visibleCount != visibleCount || snap.decodedImages != decodedImages) {
                readyAtNs = nowNs;
                postReadySwapped = false;
                visibleCount = snap.visibleCount;
                decodedImages = snap.decodedImages;
                return true;
            }
            return false;
        }

        bool noteSwap(qint64 syncBeginNs, const CardsReadinessSnapshot& snap, qint64 nowNs, bool *needsUpdate = nullptr)
        {
            const bool changed = observe(snap, nowNs);
            if (needsUpdate)
                *needsUpdate = changed;
            if (changed)
                return false;
            if (readyAtNs > 0) {
                if (syncBeginNs >= readyAtNs) {
                    postReadySwapped = true;
                } else if (needsUpdate) {
                    *needsUpdate = true;
                }
            }
            return postReadySwapped;
        }

        bool settled(const CardsReadinessSnapshot& snap, qint64 nowNs, bool *needsUpdate = nullptr)
        {
            const bool changed = observe(snap, nowNs);
            if (needsUpdate)
                *needsUpdate = changed;
            return !changed && readyAtNs > 0 && postReadySwapped;
        }
    };

} // namespace RenderBenchmarkDetail

class InputLatencyMonitor;
class LibraryListModel;
class RouterController;

// The handful of things the benchmark drives in the app, handed in so the
// diagnostics layer never names the composition root.
struct RenderBenchmarkHooks {
    LibraryListModel *libraries = nullptr;
    std::function<void(int index)> openLibrary;
    std::function<int()> outstandingArtworkRequests;
    // decodeMsTotal, decodedPixelsTotal and decodedImagesTotal, as the
    // artwork service counts them.
    std::function<QVariantMap()> artworkDecodeTotals;
    // Identifies the implementation actually serving the UI, not merely a
    // registered module. Update this when the JS application path is wired.
    QString providerId;
    QString providerRuntime;
    // Requests application memory-pressure eviction. This does not flush Qt's
    // disk/AOT caches, the OS page cache, or necessarily every resident page.
    std::function<void()> forceColdCaches;
    std::function<void(const QString& query)> setSearchQuery;
    std::function<bool()> cardsDataReady;
};

// Walks the app through a scripted set of route switches and writes down what
// each one cost, so "does a page still appear in one frame" is a number in CI
// rather than an impression on somebody's desk.
//
// It drives the real shell -- real models, real artwork, real delegates --
// because the costs worth watching are the ones that only appear when all of
// that is present. Without a server it still measures what a route costs to
// build and paint, which is the part that regresses when a page gains a
// binding it did not need.
//
// Off unless SPOOL_BENCH names a script, so it is inert in a normal run.
class RenderBenchmark final : public QObject {
    Q_OBJECT

public:
    // Returns nullptr when SPOOL_BENCH is unset, which is every ordinary run.
    static RenderBenchmark *createIfRequested(RenderBenchmarkHooks hooks, RouterController *router,
        InputLatencyMonitor *latency, QQuickWindow *window, QObject *parent);

    void start();

private:
    RenderBenchmark(RenderBenchmarkHooks hooks, RouterController *router, InputLatencyMonitor *latency,
        QQuickWindow *window, QObject *parent);

    void step();
    void recordSample();
    // Between steps the app is idle, so any lateness a frame-budget timer
    // shows there is the machine's, not the app's. Measured the same way
    // maxGapMs is, so the two are directly comparable, and measured beside
    // every sample rather than once, because a shared runner is not equally
    // busy from one minute to the next.
    qint64 budgetNs() const;
    // Opens a named library and walks it, so the numbers come from a real
    // grid full of real artwork rather than an empty page. Scrolling is where
    // a library actually costs something: every screen is a fresh set of
    // delegates and a fresh set of images to decode and upload.
    bool openLibraryNamed(const QString& name);
    QQuickItem *routeStackItem();
    QVariant invokeOnActivePage(const QString& function);
    void applyViewMode();
    void beginScrollWalk();
    void scrollStep();
    void finishScrollStep();
    void beginIdleProbe();
    void finishIdleProbe();
    void connectCardsFrameSignals();
    RenderBenchmarkDetail::CardsReadinessSnapshot visibleCardsSnapshot() const;
    int gridCurrentIndex() const;
    QSet<const QObject *> liveGridItems() const;
    void finalizeRouteSample();
    void beginRowWalk();
    void rowWalkStep();
    void recordRowWalkFrame(qint64 syncBeginNs, qint64 syncEndNs, qint64 renderEndNs, qint64 swappedNs);
    void pollRowSettle();
    void finish();

    RenderBenchmarkHooks m_hooks;
    RouterController *m_router = nullptr;
    InputLatencyMonitor *m_latency = nullptr;
    // Offscreen, nothing asks for a frame on its own: no compositor is
    // driving the window and an incubating page paints nothing until it is
    // finished. A transition is only recorded once a frame carrying it has
    // been swapped, so the harness has to keep asking for one.
    QQuickWindow *m_window = nullptr;
    QTimer *m_pump = nullptr;
    QTimer *m_stepDeadline = nullptr;
    int m_pumpIntervalMs = 8;
    QVariantList m_failures;

    // The idle probe is the same kind of timer on the same interval as the
    // transition gap timer, so a pause that would show up as a dropped frame
    // shows up here too, and the two numbers mean the same thing.
    QChronoTimer *m_idleProbe = nullptr;
    qint64 m_idleExpectedNs = 0;
    qint64 m_idleWorstNs = 0;
    QElapsedTimer m_idleClock;
    QVariantList m_idleGaps;

    // Library walk state.
    bool m_cardsMode = false;
    QString m_libraryName;
    bool m_listMode = false;
    bool m_viewModeApplied = false;
    int m_scrollSteps = 0;
    int m_scrollUpSteps = 0;
    int m_scrollPosition = 0;
    bool m_scrolling = false;
    qint64 m_scrollWorstGapNs = 0;
    qint64 m_scrollExpectedGapNs = 0;
    QElapsedTimer m_scrollClock;
    QChronoTimer *m_scrollGapTimer = nullptr;
    QTimer *m_scrollPoll = nullptr;
    QVariantList m_scrollSamples;

    // Populated-cards full-draw and row focus walk state.
    std::atomic_bool m_firstFrameSeen { false };
    std::atomic_bool m_waitingArtwork { false };
    std::atomic_bool m_routeReadyActive { false };
    RenderBenchmarkDetail::CardsReadinessLatch m_routeLatch;
    QVariantMap m_pendingSample;
    quint64 m_stepDelegatesBefore = 0;
    bool m_enteringRowWalk = false;
    bool m_rowWalkActive = false;
    int m_rowWalkPosition = 0;
    int m_rowWalkStartIndex = -1;
    quint64 m_rowWalkDelegatesBefore = 0;
    QVariantMap m_rowWalkDecodeBefore;
    std::atomic<qint64> m_rowStepStartNs { 0 };
    std::atomic_bool m_rowCaptureFrames { false };
    bool m_rowFirstSwapped = false;
    qint64 m_rowPrevSwappedNs = -1;
    int m_rowIndexBefore = -1;
    qint64 m_rowCpuBeforeNs = 0;
    quint64 m_rowDelegatesBefore = 0;
    QSet<const QObject *> m_rowItemsBefore;
    RenderBenchmarkDetail::CardsReadinessLatch m_rowLatch;
    QTimer *m_rowPoll = nullptr;
    std::atomic<qint64> m_frameSyncBeginNs { -1 };
    std::atomic<qint64> m_frameSyncEndNs { -1 };
    std::atomic<qint64> m_frameRenderEndNs { -1 };
    QVariantList m_rowFrames;
    QVariantList m_rowSteps;

    QStringList m_script;
    QString m_outputPath;
    int m_iterations = 3;
    int m_warmup = 1;
    int m_stepTimeoutMs = 8000;
    // How long to sit still between steps. Doubles as the idle-probe window,
    // so the noise floor is sampled over the same span a transition occupies.
    int m_settleMs = 120;
    // Request memory-pressure eviction before each step. Record actual
    // cache-hit classification separately; this is not a fully cold process.
    bool m_forceCold = false;

    int m_position = -1;
    int m_pass = 0;
    bool m_awaitingSample = false;
    QVariantList m_samples;
    QElapsedTimer m_stepTimer;
};

} // namespace Spool
