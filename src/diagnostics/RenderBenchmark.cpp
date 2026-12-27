#include "RenderBenchmark.h"

#include "../app/RouterController.h"
#include "../models/LibraryListModel.h"
#include "InputLatencyMonitor.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QSysInfo>
#include <QtGlobal>

#include <chrono>
#include <utility>
#ifndef Q_OS_WIN
#include <time.h>
#endif

namespace Spool {
namespace {

    const QStringList kDefaultScript
        = { QStringLiteral("home"), QStringLiteral("search"), QStringLiteral("settings"), QStringLiteral("home"),
              QStringLiteral("libraryGrid"), QStringLiteral("openSourceNotices"), QStringLiteral("home") };

    int envInt(const char *name, int fallback)
    {
        bool ok = false;
        const int value = qEnvironmentVariableIntValue(name, &ok);
        return ok ? value : fallback;
    }

    qint64 steadyNowNs()
    {
        return std::chrono::steady_clock::now().time_since_epoch().count();
    }

    qint64 threadCpuNowNs()
    {
#ifdef Q_OS_WIN
        return 0;
#else
        timespec value {};
        return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) == 0
            ? static_cast<qint64>(value.tv_sec) * 1000000000LL + value.tv_nsec
            : 0;
#endif
    }

} // namespace

RenderBenchmark *RenderBenchmark::createIfRequested(RenderBenchmarkHooks hooks, RouterController *router,
    InputLatencyMonitor *latency, QQuickWindow *window, QObject *parent)
{
    const QString script = qEnvironmentVariable("SPOOL_BENCH").trimmed();
    if (script.isEmpty())
        return nullptr;
    auto *benchmark = new RenderBenchmark(std::move(hooks), router, latency, window, parent);
    if (script == QStringLiteral("library")) {
        benchmark->m_script = { QStringLiteral("libraryGrid") };
        if (benchmark->m_scrollSteps <= 0)
            benchmark->m_scrollSteps = 12;
        if (benchmark->m_libraryName.isEmpty())
            benchmark->m_libraryName = QStringLiteral("Movies");
    } else if (script == QStringLiteral("cards")) {
        benchmark->m_cardsMode = true;
        benchmark->m_script = { QStringLiteral("home"), QStringLiteral("libraryGrid"), QStringLiteral("search") };
        if (benchmark->m_scrollSteps <= 0)
            benchmark->m_scrollSteps = 30;
        if (benchmark->m_libraryName.isEmpty())
            benchmark->m_libraryName = QStringLiteral("Movies");
        benchmark->connectCardsFrameSignals();
    } else if (script != QStringLiteral("routes")) {
        benchmark->m_script = script.split(QLatin1Char(','), Qt::SkipEmptyParts);
    }
    return benchmark;
}

RenderBenchmark::RenderBenchmark(RenderBenchmarkHooks hooks, RouterController *router, InputLatencyMonitor *latency,
    QQuickWindow *window, QObject *parent)
    : QObject(parent)
    , m_hooks(std::move(hooks))
    , m_router(router)
    , m_latency(latency)
    , m_window(window)
    , m_libraryName(qEnvironmentVariable("SPOOL_BENCH_LIBRARY").trimmed())
    , m_listMode(qEnvironmentVariableIntValue("SPOOL_BENCH_LIST_MODE") != 0)
    , m_scrollSteps(envInt("SPOOL_BENCH_SCROLL_STEPS", 0))
    , m_scrollUpSteps(std::max(0, envInt("SPOOL_BENCH_SCROLL_UP_STEPS", 0)))
    , m_script(kDefaultScript)
    , m_outputPath(qEnvironmentVariable("SPOOL_BENCH_OUT"))
    , m_iterations(envInt("SPOOL_BENCH_ITERATIONS", 3))
    , m_warmup(envInt("SPOOL_BENCH_WARMUP", 1))
    , m_stepTimeoutMs(envInt("SPOOL_BENCH_TIMEOUT_MS", 8000))
    , m_settleMs(envInt("SPOOL_BENCH_SETTLE_MS", 120))
    , m_forceCold(qEnvironmentVariableIntValue("SPOOL_BENCH_COLD") != 0)
{
    connect(m_latency, &InputLatencyMonitor::routeSampleChanged, this, [this] {
        if (m_enteringRowWalk && m_router->route() == QLatin1String("libraryGrid")) {
            m_routeLatch.reset();
            m_routeLatch.observe(visibleCardsSnapshot(), steadyNowNs());
            m_routeReadyActive.store(m_routeLatch.readyAtNs > 0, std::memory_order_release);
            m_waitingArtwork.store(true, std::memory_order_release);
            if (m_window)
                m_window->update();
            return;
        }
        if (m_awaitingSample)
            recordSample();
    });

    m_pump = new QTimer(this);
    m_pumpIntervalMs = std::clamp(envInt("SPOOL_BENCH_PUMP_MS", 8), 0, 1000);
    m_pump->setInterval(std::max(1, m_pumpIntervalMs));
    connect(m_pump, &QTimer::timeout, this, [this] {
        if (!m_window)
            return;
        if (m_cardsMode
            && (m_awaitingSample || m_enteringRowWalk || m_routeReadyActive.load(std::memory_order_acquire)))
            m_window->update();
        else
            m_window->requestUpdate();
    });

    m_stepDeadline = new QTimer(this);
    m_stepDeadline->setSingleShot(true);
    connect(m_stepDeadline, &QTimer::timeout, this, [this] {
        if (m_enteringRowWalk) {
            m_enteringRowWalk = false;
            m_waitingArtwork.store(false, std::memory_order_release);
            m_pump->stop();
            m_failures.append(QVariantMap { { QStringLiteral("route"), QStringLiteral("libraryGrid") },
                { QStringLiteral("reason"), QStringLiteral("row_walk_enter_timeout") } });
            return finish();
        }
        if (m_rowWalkActive) {
            m_rowCaptureFrames.store(false, std::memory_order_release);
            if (m_rowPoll)
                m_rowPoll->stop();
            m_failures.append(QVariantMap { { QStringLiteral("route"), QStringLiteral("libraryGrid") },
                { QStringLiteral("row"), m_rowWalkPosition },
                { QStringLiteral("reason"), QStringLiteral("row_timeout") } });
            m_rowWalkActive = false;
            return finish();
        }
        if (m_waitingArtwork.load(std::memory_order_acquire)) {
            m_failures.append(QVariantMap { { QStringLiteral("route"), m_script.value(m_position) },
                { QStringLiteral("pass"), m_pass }, { QStringLiteral("step"), m_position },
                { QStringLiteral("reason"), QStringLiteral("artwork_timeout") } });
            return finalizeRouteSample();
        }
        if (!m_awaitingSample)
            return;
        const QString route = m_script.value(m_position);
        qWarning() << "render benchmark: route" << route << "never reported a frame";
        m_failures.append(QVariantMap { { QStringLiteral("route"), route }, { QStringLiteral("pass"), m_pass },
            { QStringLiteral("step"), m_position }, { QStringLiteral("reason"), QStringLiteral("route_timeout") } });
        m_awaitingSample = false;
        m_pump->stop();
        QTimer::singleShot(0, this, [this] { step(); });
    });

    m_scrollGapTimer = new QChronoTimer(this);
    connect(m_scrollGapTimer, &QChronoTimer::timeout, this, [this] {
        const qint64 nowNs = m_scrollClock.nsecsElapsed();
        m_scrollWorstGapNs = std::max(m_scrollWorstGapNs, std::max<qint64>(0, nowNs - m_scrollExpectedGapNs));
        m_scrollExpectedGapNs = nowNs + budgetNs();
    });

    m_scrollPoll = new QTimer(this);
    m_scrollPoll->setInterval(4);
    connect(m_scrollPoll, &QTimer::timeout, this, [this] {
        if (!m_scrolling)
            return;
        const int outstanding = m_hooks.outstandingArtworkRequests ? m_hooks.outstandingArtworkRequests() : 0;
        if (outstanding == 0 || m_scrollClock.elapsed() > m_stepTimeoutMs)
            finishScrollStep();
    });

    m_idleProbe = new QChronoTimer(this);
    connect(m_idleProbe, &QChronoTimer::timeout, this, [this] {
        const qint64 nowNs = m_idleClock.nsecsElapsed();
        m_idleWorstNs = std::max(m_idleWorstNs, std::max<qint64>(0, nowNs - m_idleExpectedNs));
        m_idleExpectedNs = nowNs + budgetNs();
    });
}

qint64 RenderBenchmark::budgetNs() const
{
    const double budgetMs = m_latency ? m_latency->frameBudgetMs() : 16.67;
    return static_cast<qint64>((budgetMs > 0.0 ? budgetMs : 16.67) * 1e6);
}

bool RenderBenchmark::openLibraryNamed(const QString& name)
{
    LibraryListModel *libraries = m_hooks.libraries;
    if (!libraries || !m_hooks.openLibrary)
        return false;
    for (int index = 0; index < libraries->count(); ++index) {
        if (libraries->libraryAt(index).name.compare(name, Qt::CaseInsensitive) == 0) {
            m_hooks.openLibrary(index);
            return true;
        }
    }
    qWarning() << "render benchmark: no library named" << name;
    return false;
}

QQuickItem *RenderBenchmark::activePage() const
{
    QQuickItem *stack = m_window ? m_window->findChild<QQuickItem *>(QStringLiteral("shellRouteStack")) : nullptr;
    return stack ? stack->property("activeItem").value<QQuickItem *>() : nullptr;
}

QVariant RenderBenchmark::invokeOnActivePage(const QString& function)
{
    QQuickItem *stack = m_window ? m_window->findChild<QQuickItem *>(QStringLiteral("shellRouteStack")) : nullptr;
    if (!stack)
        return {};
    QVariant result;
    QMetaObject::invokeMethod(
        stack, "invokeOnActivePage", Qt::DirectConnection, Q_RETURN_ARG(QVariant, result), Q_ARG(QString, function));
    return result;
}

void RenderBenchmark::applyViewMode()
{
    if (!m_listMode || m_viewModeApplied)
        return;
    invokeOnActivePage(QStringLiteral("toggleViewMode"));
    m_viewModeApplied = true;
}

void RenderBenchmark::beginScrollWalk()
{
    applyViewMode();
    m_scrollPosition = 0;
    if (m_pumpIntervalMs > 0)
        m_pump->start();
    m_scrollClock.start();
    QTimer::singleShot(m_settleMs * 4, this, [this] { scrollStep(); });
}

void RenderBenchmark::scrollStep()
{
    if (m_scrollPosition >= m_scrollSteps) {
        m_pump->stop();
        return finish();
    }
    if (!invokeOnActivePage(QStringLiteral("scrollPageDown")).toBool()) {
        if (m_scrollPosition == 0 && m_scrollClock.elapsed() < m_stepTimeoutMs) {
            QTimer::singleShot(100, this, [this] { scrollStep(); });
            return;
        }
        m_pump->stop();
        return finish();
    }
    ++m_scrollPosition;
    m_scrollWorstGapNs = 0;
    m_scrollClock.start();
    m_scrollExpectedGapNs = budgetNs();
    m_scrollGapTimer->setInterval(std::chrono::nanoseconds(budgetNs()));
    m_scrollGapTimer->start();
    m_scrolling = true;
    m_scrollPoll->start();
}

void RenderBenchmark::finishScrollStep()
{
    m_scrolling = false;
    m_scrollPoll->stop();
    m_scrollGapTimer->stop();
    QVariantMap sample = m_hooks.artworkDecodeTotals ? m_hooks.artworkDecodeTotals() : QVariantMap {};
    sample.insert(QStringLiteral("screen"), m_scrollPosition);
    sample.insert(QStringLiteral("settleMs"), static_cast<double>(m_scrollClock.nsecsElapsed()) / 1e6);
    sample.insert(QStringLiteral("maxGapMs"), static_cast<double>(m_scrollWorstGapNs) / 1e6);
    sample.insert(QStringLiteral("frameBudgetMs"), m_latency ? m_latency->frameBudgetMs() : 16.67);
    m_scrollSamples.append(sample);
    QTimer::singleShot(m_settleMs, this, [this] { scrollStep(); });
}

void RenderBenchmark::beginIdleProbe()
{
    m_idleWorstNs = 0;
    m_idleClock.start();
    m_idleExpectedNs = budgetNs();
    m_idleProbe->setInterval(std::chrono::nanoseconds(budgetNs()));
    m_idleProbe->start();
}

void RenderBenchmark::finishIdleProbe()
{
    if (!m_idleProbe->isActive())
        return;
    m_idleProbe->stop();
    if (m_pass >= 0)
        m_idleGaps.append(static_cast<double>(m_idleWorstNs) / 1e6);
}

void RenderBenchmark::start()
{
    if (m_script.isEmpty())
        return finish();
    m_latency->setEnabled(true);
    m_pass = -m_warmup;
    m_position = -1;
    if (m_libraryName.isEmpty()) {
        QTimer::singleShot(0, this, [this] { step(); });
        return;
    }

    auto *waiter = new QTimer(this);
    waiter->setInterval(50);
    const qint64 deadline = QDateTime::currentMSecsSinceEpoch() + m_stepTimeoutMs;
    const auto opened = std::make_shared<bool>(false);
    connect(waiter, &QTimer::timeout, this, [this, waiter, deadline, opened] {
        LibraryListModel *libraries = m_hooks.libraries;
        const bool libsReady = libraries && libraries->count() >= (m_cardsMode ? 3 : 1);
        if (!*opened) {
            if (!libsReady && QDateTime::currentMSecsSinceEpoch() < deadline)
                return;
            if (!libsReady || !openLibraryNamed(m_libraryName)) {
                waiter->stop();
                waiter->deleteLater();
                m_failures.append(
                    QVariantMap { { QStringLiteral("reason"), QStringLiteral("libraries_unavailable") } });
                return finish();
            }
            *opened = true;
            if (m_cardsMode && m_hooks.setSearchQuery)
                m_hooks.setSearchQuery(QStringLiteral("Bench"));
            if (!m_cardsMode) {
                waiter->stop();
                waiter->deleteLater();
                applyViewMode();
                QTimer::singleShot(0, this, [this] { step(); });
                return;
            }
        }
        const bool ready = (!m_hooks.cardsDataReady || m_hooks.cardsDataReady())
            && (!m_window || (m_window->isExposed() && m_firstFrameSeen.load(std::memory_order_acquire)));
        if (!ready && QDateTime::currentMSecsSinceEpoch() < deadline) {
            if (m_window)
                m_window->update();
            return;
        }
        waiter->stop();
        waiter->deleteLater();
        if (!ready) {
            m_failures.append(QVariantMap { { QStringLiteral("reason"), QStringLiteral("cards_data_timeout") } });
            return finish();
        }
        applyViewMode();
        QTimer::singleShot(0, this, [this] { step(); });
    });
    waiter->start();
}

void RenderBenchmark::step()
{
    ++m_position;
    if (m_position >= m_script.size()) {
        m_position = 0;
        if (++m_pass >= m_iterations) {
            if (m_cardsMode && m_scrollSteps > 0 && m_rowFrames.isEmpty()) {
                m_enteringRowWalk = true;
                if (m_pumpIntervalMs > 0)
                    m_pump->start();
                m_stepDeadline->start(m_stepTimeoutMs);
                m_router->replace(QStringLiteral("libraryGrid"));
                if (m_window)
                    m_window->update();
                return;
            }
            if (!m_cardsMode && m_scrollSteps > 0 && m_scrollSamples.isEmpty())
                return beginScrollWalk();
            return finish();
        }
    }

    const QString route = m_script.at(m_position);
    if (m_router->route() == route) {
        QTimer::singleShot(0, this, [this] { step(); });
        return;
    }
    if (m_forceCold && m_hooks.forceColdCaches)
        m_hooks.forceColdCaches();

    m_stepDelegatesBefore = m_latency ? m_latency->totalCardDelegatesCreated() : 0;
    m_awaitingSample = true;
    m_stepTimer.start();
    if (m_pumpIntervalMs > 0)
        m_pump->start();
    m_stepDeadline->start(m_stepTimeoutMs);
    m_router->replace(route);
    if (m_window)
        m_window->requestUpdate();
}

void RenderBenchmark::connectCardsFrameSignals()
{
    if (!m_window)
        return;
    connect(
        m_window, &QQuickWindow::beforeSynchronizing, this,
        [this] {
            if (m_rowCaptureFrames.load(std::memory_order_acquire) || m_waitingArtwork.load(std::memory_order_acquire))
                m_frameSyncBeginNs.store(steadyNowNs(), std::memory_order_release);
        },
        Qt::DirectConnection);
    connect(
        m_window, &QQuickWindow::frameSwapped, this,
        [this] {
            m_firstFrameSeen.store(true, std::memory_order_release);
            const qint64 swappedNs = steadyNowNs();
            const qint64 sb = m_frameSyncBeginNs.load(std::memory_order_acquire);
            if (m_rowCaptureFrames.load(std::memory_order_acquire)
                && sb >= m_rowStepStartNs.load(std::memory_order_acquire)) {
                QMetaObject::invokeMethod(
                    this, [this, sb, swappedNs] { recordRowWalkFrame(sb, swappedNs); }, Qt::QueuedConnection);
            } else if (m_waitingArtwork.load(std::memory_order_acquire)) {
                QMetaObject::invokeMethod(
                    this,
                    [this, sb] {
                        if (!m_waitingArtwork.load(std::memory_order_acquire))
                            return;
                        bool needsUpdate = false;
                        const bool done
                            = m_routeLatch.noteSwap(sb, visibleCardsSnapshot(), steadyNowNs(), &needsUpdate);
                        m_routeReadyActive.store(m_routeLatch.readyAtNs > 0, std::memory_order_release);
                        if (done) {
                            if (m_enteringRowWalk) {
                                m_enteringRowWalk = false;
                                m_waitingArtwork.store(false, std::memory_order_release);
                                m_routeReadyActive.store(false, std::memory_order_release);
                                m_routeLatch.reset();
                                m_stepDeadline->stop();
                                m_pump->stop();
                                QTimer::singleShot(m_settleMs, this, [this] { beginRowWalk(); });
                            } else {
                                finalizeRouteSample();
                            }
                            return;
                        }
                        if (needsUpdate && m_window)
                            m_window->update();
                    },
                    Qt::QueuedConnection);
            }
        },
        Qt::DirectConnection);
    m_rowPoll = new QTimer(this);
    m_rowPoll->setInterval(8);
    connect(m_rowPoll, &QTimer::timeout, this, &RenderBenchmark::pollRowSettle);
}

RenderBenchmarkDetail::CardsReadinessSnapshot RenderBenchmark::visibleCardsSnapshot() const
{
    RenderBenchmarkDetail::CardsReadinessSnapshot snap;
    if (m_hooks.artworkDecodeTotals)
        snap.decodedImages = m_hooks.artworkDecodeTotals().value(QStringLiteral("decodedImagesTotal")).toLongLong();
    if (m_hooks.outstandingArtworkRequests && m_hooks.outstandingArtworkRequests() > 0)
        return snap;
    QQuickItem *page = activePage();
    if (!page || !m_window)
        return snap;
    const QRectF viewport(0, 0, m_window->width(), m_window->height());
    int visibleCount = 0;
    bool allReady = true;
    const auto walk = [&](auto&& self, QQuickItem *node) -> void {
        if (!allReady || !node || !node->isVisible())
            return;
        if (node->objectName() == QLatin1String("mediaCardArtwork")) {
            if (node->width() > 0 && node->height() > 0
                && node->mapRectToScene(QRectF(0, 0, node->width(), node->height())).intersects(viewport)) {
                ++visibleCount;
                if (!node->property("artworkReady").toBool())
                    allReady = false;
            }
            return;
        }
        for (QQuickItem *child : node->childItems())
            self(self, child);
    };
    walk(walk, page);
    snap.visibleCount = visibleCount;
    snap.ready = allReady && visibleCount > 0;
    return snap;
}

int RenderBenchmark::gridCurrentIndex() const
{
    QQuickItem *page = activePage();
    if (!page)
        return -1;
    QQuickItem *found = nullptr;
    const auto walk = [&](auto&& self, QQuickItem *node) -> void {
        if (found || !node)
            return;
        if (node->objectName() == QLatin1String("libraryResultsGrid")) {
            found = node;
            return;
        }
        for (QQuickItem *child : node->childItems())
            self(self, child);
    };
    walk(walk, page);
    return found ? found->property("currentIndex").toInt() : -1;
}

void RenderBenchmark::recordSample()
{
    QVariantMap metrics = m_latency->lastRouteMetrics();
    if (metrics.value(QStringLiteral("routeTo")).toString() != m_script.value(m_position))
        return;
    m_awaitingSample = false;
    m_pendingSample = std::move(metrics);
    if (m_cardsMode) {
        m_routeLatch.reset();
        m_routeLatch.observe(visibleCardsSnapshot(), steadyNowNs());
        m_routeReadyActive.store(m_routeLatch.readyAtNs > 0, std::memory_order_release);
        m_waitingArtwork.store(true, std::memory_order_release);
        if (m_window)
            m_window->update();
        return;
    }
    finalizeRouteSample();
}

void RenderBenchmark::finalizeRouteSample()
{
    m_waitingArtwork.store(false, std::memory_order_release);
    m_routeReadyActive.store(false, std::memory_order_release);
    m_routeLatch.reset();
    m_stepDeadline->stop();
    m_pump->stop();
    if (!m_pendingSample.isEmpty() && m_pass >= 0) {
        m_pendingSample.insert(
            QStringLiteral("requestToSampleMs"), static_cast<double>(m_stepTimer.nsecsElapsed()) / 1e6);
        if (m_cardsMode)
            m_pendingSample.insert(QStringLiteral("delegatesTotal"),
                m_latency ? m_latency->totalCardDelegatesCreated() - m_stepDelegatesBefore : 0);
        m_pendingSample.insert(QStringLiteral("pass"), m_pass);
        m_pendingSample.insert(QStringLiteral("step"), m_position);
        m_samples.append(m_pendingSample);
    }
    m_pendingSample.clear();
    beginIdleProbe();
    QTimer::singleShot(m_settleMs, this, [this] {
        finishIdleProbe();
        step();
    });
}

void RenderBenchmark::beginRowWalk()
{
    m_rowWalkActive = true;
    m_rowWalkPosition = 0;
    m_rowWalkDelegatesBefore = m_latency ? m_latency->totalCardDelegatesCreated() : 0;
    rowWalkStep();
}

void RenderBenchmark::rowWalkStep()
{
    if (m_rowWalkPosition >= m_scrollSteps + m_scrollUpSteps) {
        m_rowWalkActive = false;
        m_rowCaptureFrames.store(false, std::memory_order_release);
        if (m_rowPoll)
            m_rowPoll->stop();
        return finish();
    }
    ++m_rowWalkPosition;
    const bool goingUp = m_rowWalkPosition > m_scrollSteps;
    m_rowSwaps.reset();
    m_rowLatch.reset();
    m_rowIndexBefore = gridCurrentIndex();
    m_rowDelegatesBefore = m_latency ? m_latency->totalCardDelegatesCreated() : 0;
    m_frameSyncBeginNs.store(-1, std::memory_order_relaxed);
    m_rowCpuBeforeNs = threadCpuNowNs();
    m_rowStepStartNs.store(steadyNowNs(), std::memory_order_release);
    m_rowCaptureFrames.store(true, std::memory_order_release);
    m_stepDeadline->start(m_stepTimeoutMs);
    if (m_window) {
        const Qt::Key key = goingUp ? Qt::Key_Up : Qt::Key_Down;
        QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
        QKeyEvent release(QEvent::KeyRelease, key, Qt::NoModifier);
        QCoreApplication::sendEvent(m_window, &press);
        QCoreApplication::sendEvent(m_window, &release);
        m_window->requestUpdate();
    }
    if (m_rowPoll)
        m_rowPoll->start();
}

void RenderBenchmark::recordRowWalkFrame(qint64 syncBeginNs, qint64 swappedNs)
{
    if (!m_rowWalkActive)
        return;
    const auto timing = m_rowSwaps.record(m_rowStepStartNs.load(std::memory_order_acquire), syncBeginNs, swappedNs);
    if (!timing)
        return;
    QVariantMap entry { { QStringLiteral("row"), m_rowWalkPosition }, { QStringLiteral("first"), timing->first },
        { QStringLiteral("guiMs"), timing->guiMs } };
    if (timing->first)
        entry.insert(QStringLiteral("keyToSwapMs"), timing->keyToSwapMs);
    else
        entry.insert(QStringLiteral("frameMs"), timing->frameMs);
    m_rowFrames.append(entry);

    bool needsUpdate = false;
    m_rowLatch.noteSwap(syncBeginNs, visibleCardsSnapshot(), steadyNowNs(), &needsUpdate);
    if (needsUpdate && m_window)
        m_window->update();
}

void RenderBenchmark::pollRowSettle()
{
    if (!m_rowWalkActive || !m_rowSwaps.firstSwapped)
        return;
    bool needsUpdate = false;
    const bool settled = m_rowLatch.settled(visibleCardsSnapshot(), steadyNowNs(), &needsUpdate);
    if (needsUpdate && m_window)
        m_window->update();
    if (!settled || steadyNowNs() < m_rowStepStartNs.load(std::memory_order_acquire) + 140'000'000LL)
        return;

    m_stepDeadline->stop();
    m_rowPoll->stop();
    m_rowCaptureFrames.store(false, std::memory_order_release);
    const double rowCpuMs = static_cast<double>(std::max<qint64>(0, threadCpuNowNs() - m_rowCpuBeforeNs)) / 1e6;
    const bool goingUp = m_rowWalkPosition > m_scrollSteps;
    const int indexAfter = gridCurrentIndex();
    const bool moved = goingUp ? (indexAfter < m_rowIndexBefore) : (indexAfter > m_rowIndexBefore);
    const quint64 delDelta = m_latency ? m_latency->totalCardDelegatesCreated() - m_rowDelegatesBefore : 0;
    m_rowSteps.append(QVariantMap { { QStringLiteral("row"), m_rowWalkPosition },
        { QStringLiteral("direction"), goingUp ? QStringLiteral("up") : QStringLiteral("down") },
        { QStringLiteral("indexBefore"), m_rowIndexBefore }, { QStringLiteral("indexAfter"), indexAfter },
        { QStringLiteral("guiCpuMs"), rowCpuMs },
        { QStringLiteral("delegatesCreated"), static_cast<qint64>(delDelta) } });
    if (!moved) {
        m_failures.append(QVariantMap { { QStringLiteral("route"), QStringLiteral("libraryGrid") },
            { QStringLiteral("row"), m_rowWalkPosition },
            { QStringLiteral("reason"), QStringLiteral("row_no_movement") } });
        m_rowWalkActive = false;
        return finish();
    }
    rowWalkStep();
}

void RenderBenchmark::finish()
{
    QJsonObject report {
        { QStringLiteral("schemaVersion"), 2 },
        { QStringLiteral("measurementScope"), QStringLiteral("route-transition") },
        { QStringLiteral("timingOrigin"), QStringLiteral("before-page-construction") },
        { QStringLiteral("presentationObservable"), QStringLiteral("qt-frameSwapped") },
        { QStringLiteral("providerPipelineMeasured"), false },
        { QStringLiteral("providerId"), m_hooks.providerId },
        { QStringLiteral("providerRuntime"), m_hooks.providerRuntime },
        { QStringLiteral("qtVersion"), QString::fromLatin1(qVersion()) },
        { QStringLiteral("qpaPlatform"), QGuiApplication::platformName() },
        { QStringLiteral("cpuArchitecture"), QSysInfo::currentCpuArchitecture() },
        { QStringLiteral("buildAbi"), QSysInfo::buildAbi() },
        { QStringLiteral("deviceLabel"), qEnvironmentVariable("SPOOL_BENCH_DEVICE_LABEL") },
        { QStringLiteral("framePumpMs"), m_pumpIntervalMs },
        { QStringLiteral("warmupPasses"), m_warmup },
        { QStringLiteral("settleMs"), m_settleMs },
        { QStringLiteral("stepTimeoutMs"), m_stepTimeoutMs },
        { QStringLiteral("cacheMode"),
            m_forceCold ? QStringLiteral("memory-pressure-eviction") : QStringLiteral("resident-after-warmup") },
        { QStringLiteral("interpreterRequested"), qEnvironmentVariable("QV4_FORCE_INTERPRETER") },
        { QStringLiteral("complete"), m_failures.isEmpty() },
        { QStringLiteral("failures"), QJsonArray::fromVariantList(m_failures) },
        { QStringLiteral("recordedAt"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate) },
        { QStringLiteral("script"), QJsonArray::fromStringList(m_script) },
        { QStringLiteral("iterations"), m_iterations },
        { QStringLiteral("cold"), m_forceCold },
        { QStringLiteral("frameBudgetMs"), m_latency ? m_latency->frameBudgetMs() : 16.67 },
        { QStringLiteral("quickBackend"), qEnvironmentVariable("QT_QUICK_BACKEND") },
        { QStringLiteral("idleGapsMs"), QJsonArray::fromVariantList(m_idleGaps) },
        { QStringLiteral("samples"), QJsonArray::fromVariantList(m_samples) },
        { QStringLiteral("scrollSamples"), QJsonArray::fromVariantList(m_scrollSamples) },
        { QStringLiteral("library"), m_libraryName },
        { QStringLiteral("listMode"), m_listMode },
    };
    if (m_window) {
        report.insert(QStringLiteral("windowWidth"), m_window->width());
        report.insert(QStringLiteral("windowHeight"), m_window->height());
        report.insert(QStringLiteral("devicePixelRatio"), m_window->devicePixelRatio());
        report.insert(QStringLiteral("graphicsApi"), static_cast<int>(m_window->rendererInterface()->graphicsApi()));
    }
    if (m_cardsMode && !m_rowFrames.isEmpty()) {
        report.insert(QStringLiteral("rowWalk"),
            QJsonObject { { QStringLiteral("rows"), m_rowWalkPosition },
                { QStringLiteral("delegatesCreated"),
                    static_cast<qint64>(
                        m_latency ? m_latency->totalCardDelegatesCreated() - m_rowWalkDelegatesBefore : 0) },
                { QStringLiteral("frameSamples"), QJsonArray::fromVariantList(m_rowFrames) },
                { QStringLiteral("rowSteps"), QJsonArray::fromVariantList(m_rowSteps) } });
    }

    const QByteArray json = QJsonDocument(report).toJson(QJsonDocument::Indented);
    bool written = true;
    if (m_outputPath.isEmpty()) {
        qInfo().noquote() << json;
    } else {
        QDir().mkpath(QFileInfo(m_outputPath).absolutePath());
        QFile file(m_outputPath);
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            written = file.write(json) == json.size() && file.flush();
        else
            written = false;
    }
    QCoreApplication::exit(
        !written || !m_failures.isEmpty() || (m_samples.isEmpty() && m_scrollSamples.isEmpty()) ? 1 : 0);
}

} // namespace Spool
