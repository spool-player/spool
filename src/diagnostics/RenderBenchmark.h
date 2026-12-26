#pragma once

#include <QChronoTimer>
#include <QElapsedTimer>
#include <QObject>
#include <QStringList>
#include <QTimer>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>

#include <algorithm>
#include <atomic>
#include <functional>
#include <optional>

class QQuickWindow;
class QQuickItem;

namespace Spool {
namespace RenderBenchmarkDetail {

    struct RowSwapSample {
        bool first = false;
        double keyToSwapMs = -1.0; // set only on first swap after keypress
        double frameMs = -1.0; // set only on consecutive swaps (swap-to-swap)
        double guiMs = 0.0;
    };

    // Tracks swaps within a single row step: rejects stale swaps whose sync
    // started before the key, keeps first swaps strictly in key latency, and
    // measures consecutive swaps from the previous swap (capturing GUI stalls).
    struct RowSwapTracker {
        bool firstSwapped = false;
        qint64 prevSwappedNs = -1;

        void reset()
        {
            *this = {};
        }

        std::optional<RowSwapSample> record(qint64 stepStartNs, qint64 syncBeginNs, qint64 swappedNs)
        {
            if (syncBeginNs < stepStartNs)
                return std::nullopt;
            const auto toMs = [](qint64 ns) { return static_cast<double>(std::max<qint64>(0, ns)) / 1e6; };
            const bool first = !std::exchange(firstSwapped, true);
            const qint64 originNs = first ? stepStartNs : prevSwappedNs;
            prevSwappedNs = swappedNs;
            RowSwapSample out;
            out.first = first;
            if (first)
                out.keyToSwapMs = toMs(swappedNs - stepStartNs);
            else
                out.frameMs = toMs(swappedNs - originNs);
            out.guiMs = toMs(syncBeginNs - originNs);
            return out;
        }
    };

    struct CardsReadinessSnapshot {
        bool ready = false;
        int visibleCount = 0;
        qint64 decodedImages = 0;
    };

    // Unlatches whenever readiness drops or visible/decoded counts change,
    // requiring a fresh beforeSynchronizing >= readyAtNs + frameSwapped.
    struct CardsReadinessLatch {
        qint64 readyAtNs = 0;
        bool postReadySwapped = false;
        int visibleCount = 0;
        qint64 decodedImages = 0;

        void reset()
        {
            *this = {};
        }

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
                if (syncBeginNs >= readyAtNs)
                    postReadySwapped = true;
                else if (needsUpdate)
                    *needsUpdate = true;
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

struct RenderBenchmarkHooks {
    LibraryListModel *libraries = nullptr;
    std::function<void(int index)> openLibrary;
    std::function<int()> outstandingArtworkRequests;
    std::function<QVariantMap()> artworkDecodeTotals;
    QString providerId;
    QString providerRuntime;
    std::function<void()> forceColdCaches;
    std::function<void(const QString& query)> setSearchQuery;
    std::function<bool()> cardsDataReady;
};

// Drives scripted route switches and card walks in the real shell when SPOOL_BENCH is set.
class RenderBenchmark final : public QObject {
    Q_OBJECT

public:
    static RenderBenchmark *createIfRequested(RenderBenchmarkHooks hooks, RouterController *router,
        InputLatencyMonitor *latency, QQuickWindow *window, QObject *parent);
    void start();

private:
    RenderBenchmark(RenderBenchmarkHooks hooks, RouterController *router, InputLatencyMonitor *latency,
        QQuickWindow *window, QObject *parent);

    void step();
    void recordSample();
    qint64 budgetNs() const;
    bool openLibraryNamed(const QString& name);
    QQuickItem *activePage() const;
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
    void finalizeRouteSample();
    void beginRowWalk();
    void rowWalkStep();
    void recordRowWalkFrame(qint64 syncBeginNs, qint64 swappedNs);
    void pollRowSettle();
    void finish();

    RenderBenchmarkHooks m_hooks;
    RouterController *m_router = nullptr;
    InputLatencyMonitor *m_latency = nullptr;
    QQuickWindow *m_window = nullptr;
    QTimer *m_pump = nullptr;
    QTimer *m_stepDeadline = nullptr;
    int m_pumpIntervalMs = 8;
    QVariantList m_failures;

    QChronoTimer *m_idleProbe = nullptr;
    qint64 m_idleExpectedNs = 0;
    qint64 m_idleWorstNs = 0;
    QElapsedTimer m_idleClock;
    QVariantList m_idleGaps;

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

    std::atomic_bool m_firstFrameSeen { false };
    std::atomic_bool m_waitingArtwork { false };
    std::atomic_bool m_routeReadyActive { false };
    RenderBenchmarkDetail::CardsReadinessLatch m_routeLatch;
    QVariantMap m_pendingSample;
    quint64 m_stepDelegatesBefore = 0;
    bool m_enteringRowWalk = false;
    bool m_rowWalkActive = false;
    int m_rowWalkPosition = 0;
    quint64 m_rowWalkDelegatesBefore = 0;
    std::atomic<qint64> m_rowStepStartNs { 0 };
    std::atomic_bool m_rowCaptureFrames { false };
    RenderBenchmarkDetail::RowSwapTracker m_rowSwaps;
    int m_rowIndexBefore = -1;
    qint64 m_rowCpuBeforeNs = 0;
    quint64 m_rowDelegatesBefore = 0;
    RenderBenchmarkDetail::CardsReadinessLatch m_rowLatch;
    QTimer *m_rowPoll = nullptr;
    std::atomic<qint64> m_frameSyncBeginNs { -1 };
    QVariantList m_rowFrames;
    QVariantList m_rowSteps;

    QStringList m_script;
    QString m_outputPath;
    int m_iterations = 3;
    int m_warmup = 1;
    int m_stepTimeoutMs = 8000;
    int m_settleMs = 120;
    bool m_forceCold = false;
    int m_position = -1;
    int m_pass = 0;
    bool m_awaitingSample = false;
    QVariantList m_samples;
    QElapsedTimer m_stepTimer;
};

} // namespace Spool
