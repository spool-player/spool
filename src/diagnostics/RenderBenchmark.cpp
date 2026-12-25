#include "RenderBenchmark.h"

#include "../app/RouterController.h"
#include "../models/LibraryListModel.h"
#include "InputLatencyMonitor.h"

#include <QChronoTimer>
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
#include <QTimer>
#include <QtGlobal>

#include <utility>

#include <algorithm>
#include <chrono>
#ifndef Q_OS_WIN
#include <time.h>
#endif

namespace Spool {
namespace {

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

    // Routes that stand up without a library behind them, so the same script runs
    // on a developer's machine against a real server and in CI against nothing.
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

} // namespace

RenderBenchmark *RenderBenchmark::createIfRequested(RenderBenchmarkHooks hooks, RouterController *router,
    InputLatencyMonitor *latency, QQuickWindow *window, QObject *parent)
{
    const QString script = qEnvironmentVariable("SPOOL_BENCH").trimmed();
    if (script.isEmpty())
        return nullptr;
    auto *benchmark = new RenderBenchmark(std::move(hooks), router, latency, window, parent);
    // "library" walks one library's grid instead of the route set: open it,
    // then page down through it waiting for the artwork on each screen. That
    // is the part of this application that costs the most on a television and
    // the part the route walk cannot see, because a route switch reveals a
    // page that is already built and already holding its pictures.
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
    // Every route switch ends by publishing what it cost. That is the signal
    // the walk advances on, so the harness measures the same transition the
    // diagnostics overlay shows rather than a stopwatch of its own.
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
        // QWindow::requestUpdate() does not dirty a clean Qt Quick scene graph,
        // so a content_ready mark that raced an in-flight frame can stall until
        // timeout. Keep empty routes untouched; only cards mode forces update().
        if (m_cardsMode
            && (m_awaitingSample || m_enteringRowWalk || m_routeReadyActive.load(std::memory_order_acquire)))
            m_window->update();
        else
            m_window->requestUpdate();
    });

    // One owned timer, stopped on success. Previously each step left an
    // uncancelled singleShot behind, which could time out a later transition.
    m_stepDeadline = new QTimer(this);
    m_stepDeadline->setSingleShot(true);
    connect(m_stepDeadline, &QTimer::timeout, this, [this] {
        if (m_enteringRowWalk) {
            m_enteringRowWalk = false;
            m_waitingArtwork.store(false, std::memory_order_release);
            m_pump->stop();
            m_failures.append(QVariantMap { { QStringLiteral("route"), QStringLiteral("libraryGrid") },
                { QStringLiteral("reason"), QStringLiteral("row_walk_enter_timeout") } });
            finish();
            return;
        }
        if (m_rowWalkActive) {
            m_rowCaptureFrames.store(false, std::memory_order_release);
            if (m_rowPoll)
                m_rowPoll->stop();
            m_failures.append(QVariantMap { { QStringLiteral("route"), QStringLiteral("libraryGrid") },
                { QStringLiteral("row"), m_rowWalkPosition },
                { QStringLiteral("reason"), QStringLiteral("row_timeout") } });
            m_rowWalkActive = false;
            finish();
            return;
        }
        if (m_waitingArtwork.load(std::memory_order_acquire)) {
            m_failures.append(QVariantMap { { QStringLiteral("route"), m_script.value(m_position) },
                { QStringLiteral("pass"), m_pass }, { QStringLiteral("step"), m_position },
                { QStringLiteral("reason"), QStringLiteral("artwork_timeout") } });
            finalizeRouteSample();
            return;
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

    // A screen of a library is settled when every image it asked for has
    // arrived. Polling the artwork service is what makes that observable
    // without the harness knowing anything about the page it is driving.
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
    return static_cast<qint64>((budgetMs > 0.0 ? budgetMs : 16.67) * 1000000.0);
}

bool RenderBenchmark::openLibraryNamed(const QString& name)
{
    LibraryListModel *libraries = m_hooks.libraries;
    if (!libraries || !m_hooks.openLibrary) {
        qWarning() << "render benchmark: no library list to search";
        return false;
    }
    for (int index = 0; index < libraries->count(); ++index) {
        if (libraries->libraryAt(index).name.compare(name, Qt::CaseInsensitive) == 0) {
            qInfo() << "render benchmark: opening library" << name;
            m_hooks.openLibrary(index);
            return true;
        }
    }
    QStringList available;
    for (int index = 0; index < libraries->count(); ++index)
        available.append(libraries->libraryAt(index).name);
    qWarning() << "render benchmark: no library named" << name << "- have" << available;
    return false;
}

QQuickItem *RenderBenchmark::routeStackItem()
{
    if (!m_window)
        return nullptr;
    // AppShell already names the instance; this is not a hook added for the
    // benchmark, just the one handle it needs.
    return m_window->findChild<QQuickItem *>(QStringLiteral("shellRouteStack"));
}

QVariant RenderBenchmark::invokeOnActivePage(const QString& function)
{
    QQuickItem *stack = routeStackItem();
    if (!stack)
        return {};
    QVariant result;
    // The QML function declares its parameter as `string`, so the meta-method
    // takes a QString: handing it a QVariant silently matches nothing.
    QMetaObject::invokeMethod(
        stack, "invokeOnActivePage", Qt::DirectConnection, Q_RETURN_ARG(QVariant, result), Q_ARG(QString, function));
    return result;
}

// Toggling is a flip rather than a set, so it has to happen exactly once.
void RenderBenchmark::applyViewMode()
{
    if (!m_listMode || m_viewModeApplied)
        return;
    qInfo() << "render benchmark: switching to list mode";
    invokeOnActivePage(QStringLiteral("toggleViewMode"));
    m_viewModeApplied = true;
}

void RenderBenchmark::beginScrollWalk()
{
    qInfo() << "render benchmark: walking" << m_libraryName << (m_listMode ? "as a list" : "as a grid");
    applyViewMode();
    m_scrollPosition = 0;
    if (m_pumpIntervalMs > 0)
        m_pump->start();
    // Times how long the library has had to arrive, which is what the first
    // step's patience is measured against.
    m_scrollClock.start();
    QTimer::singleShot(m_settleMs * 4, this, [this] { scrollStep(); });
}

void RenderBenchmark::scrollStep()
{
    if (m_scrollPosition >= m_scrollSteps) {
        m_pump->stop();
        finish();
        return;
    }
    const QVariant moved = invokeOnActivePage(QStringLiteral("scrollPageDown"));
    if (!moved.toBool()) {
        // Before the first screen, "nowhere to scroll" means the library has
        // not finished arriving rather than that it is one screen long. Wait
        // for it; afterwards the same answer really is the end.
        if (m_scrollPosition == 0 && m_scrollClock.elapsed() < m_stepTimeoutMs) {
            QTimer::singleShot(100, this, [this] { scrollStep(); });
            return;
        }
        qInfo() << "render benchmark: reached the end of the library after" << m_scrollPosition << "screens";
        m_pump->stop();
        finish();
        return;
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
    QVariantMap sample;
    sample.insert(QStringLiteral("screen"), m_scrollPosition);
    if (m_hooks.artworkDecodeTotals)
        sample.insert(m_hooks.artworkDecodeTotals());
    sample.insert(QStringLiteral("settleMs"), static_cast<double>(m_scrollClock.nsecsElapsed()) / 1000000.0);
    sample.insert(QStringLiteral("maxGapMs"), static_cast<double>(m_scrollWorstGapNs) / 1000000.0);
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
    // Warmup passes are not recorded, and neither is their noise: the two
    // have to describe the same stretch of the run to be comparable.
    if (m_pass >= 0)
        m_idleGaps.append(static_cast<double>(m_idleWorstNs) / 1000000.0);
}

void RenderBenchmark::start()
{
    if (m_script.isEmpty()) {
        finish();
        return;
    }
    // The timeline is off unless somebody asked for it, which is right for a
    // normal run and wrong here: measuring is the entire job.
    m_latency->setEnabled(true);
    qInfo() << "render benchmark: script" << m_script << "iterations" << m_iterations << "warmup" << m_warmup;
    // Measurement refuses to run against a window nobody can see, which is
    // easy to arrive at by accident on a headless machine. Say so plainly
    // rather than producing an empty report.
    if (m_window) {
        qInfo() << "render benchmark: window visible=" << m_window->isVisible() << "exposed=" << m_window->isExposed();
    }
    // One pass before the first recorded one, so a cold cache and a
    // just-in-time compile do not get counted as the steady state.
    m_pass = -m_warmup;
    m_position = -1;
    if (m_libraryName.isEmpty()) {
        QTimer::singleShot(0, this, [this] { step(); });
        return;
    }

    // The library list arrives from the server some time after the window
    // does, so asking for one at startup finds an empty list. Wait for it
    // rather than reporting that the library does not exist.
    auto *waiter = new QTimer(this);
    waiter->setInterval(50);
    const qint64 deadline = QDateTime::currentMSecsSinceEpoch() + m_stepTimeoutMs;
    const auto opened = std::make_shared<bool>(false);
    connect(waiter, &QTimer::timeout, this, [this, waiter, deadline, opened] {
        LibraryListModel *libraries = m_hooks.libraries;
        const int minLibs = m_cardsMode ? 3 : 1;
        const bool libsReady = libraries && libraries->count() >= minLibs;
        if (!*opened) {
            if (!libsReady && QDateTime::currentMSecsSinceEpoch() < deadline)
                return;
            if (!libsReady || !openLibraryNamed(m_libraryName)) {
                waiter->stop();
                waiter->deleteLater();
                m_failures.append(
                    QVariantMap { { QStringLiteral("reason"), QStringLiteral("libraries_unavailable") } });
                finish();
                return;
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
            finish();
            return;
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
                    m_window->requestUpdate();
                return;
            }
            if (!m_cardsMode && m_scrollSteps > 0 && m_scrollSamples.isEmpty()) {
                beginScrollWalk();
                return;
            }
            finish();
            return;
        }
    }

    const QString route = m_script.at(m_position);
    // Replacing the route you are already on is not a transition, so nothing
    // would report and the walk would sit waiting for a frame that is never
    // coming. Step over it rather than time out.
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
    const auto stamp = [this](std::atomic<qint64>& target) {
        return [this, &target] {
            if (m_rowCaptureFrames.load(std::memory_order_acquire) || m_waitingArtwork.load(std::memory_order_acquire))
                target.store(steadyNowNs(), std::memory_order_release);
        };
    };
    connect(m_window, &QQuickWindow::beforeSynchronizing, this, stamp(m_frameSyncBeginNs), Qt::DirectConnection);
    connect(m_window, &QQuickWindow::afterSynchronizing, this, stamp(m_frameSyncEndNs), Qt::DirectConnection);
    connect(m_window, &QQuickWindow::afterRendering, this, stamp(m_frameRenderEndNs), Qt::DirectConnection);
    connect(
        m_window, &QQuickWindow::frameSwapped, this,
        [this] {
            m_firstFrameSeen.store(true, std::memory_order_release);
            const qint64 swappedNs = steadyNowNs();
            const qint64 sb = m_frameSyncBeginNs.load(std::memory_order_acquire);
            if (m_rowCaptureFrames.load(std::memory_order_acquire)
                && sb >= m_rowStepStartNs.load(std::memory_order_acquire)) {
                const qint64 se = m_frameSyncEndNs.load(std::memory_order_acquire);
                const qint64 re = m_frameRenderEndNs.load(std::memory_order_acquire);
                QMetaObject::invokeMethod(
                    this, [this, sb, se, re, swappedNs] { recordRowWalkFrame(sb, se, re, swappedNs); },
                    Qt::QueuedConnection);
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
    QQuickItem *stack = m_window ? m_window->findChild<QQuickItem *>(QStringLiteral("shellRouteStack")) : nullptr;
    auto *page = stack ? stack->property("activeItem").value<QQuickItem *>() : nullptr;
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

QSet<const QObject *> RenderBenchmark::liveGridItems() const
{
    QSet<const QObject *> seen;
    QQuickItem *stack = m_window ? m_window->findChild<QQuickItem *>(QStringLiteral("shellRouteStack")) : nullptr;
    auto *page = stack ? stack->property("activeItem").value<QQuickItem *>() : nullptr;
    if (!page)
        return seen;
    QQuickItem *grid = nullptr;
    const auto findGrid = [&](auto&& self, QQuickItem *node) -> void {
        if (grid || !node)
            return;
        if (node->objectName() == QLatin1String("libraryResultsGrid")) {
            grid = node;
            return;
        }
        for (QQuickItem *child : node->childItems())
            self(self, child);
    };
    findGrid(findGrid, page);
    if (!grid)
        return seen;
    const auto collect = [&](auto&& self, QQuickItem *node) -> void {
        if (!node || seen.contains(node))
            return;
        seen.insert(node);
        for (QQuickItem *child : node->childItems())
            self(self, child);
    };
    collect(collect, grid);
    return seen;
}

int RenderBenchmark::gridCurrentIndex() const
{
    QQuickItem *stack = m_window ? m_window->findChild<QQuickItem *>(QStringLiteral("shellRouteStack")) : nullptr;
    auto *page = stack ? stack->property("activeItem").value<QQuickItem *>() : nullptr;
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
    // A timed-out transition may publish late while a different route is now
    // awaited. It must not stand in for the current step's result.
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
        const double elapsedMs = static_cast<double>(m_stepTimer.nsecsElapsed()) / 1000000.0;
        m_pendingSample.insert(QStringLiteral("requestToSampleMs"), elapsedMs);
        if (m_cardsMode)
            m_pendingSample.insert(QStringLiteral("delegatesTotal"),
                m_latency ? m_latency->totalCardDelegatesCreated() - m_stepDelegatesBefore : 0);
        m_pendingSample.insert(QStringLiteral("pass"), m_pass);
        m_pendingSample.insert(QStringLiteral("step"), m_position);
        m_samples.append(m_pendingSample);
    }
    m_pendingSample.clear();
    // Let the frame settle before asking for the next route, so one
    // transition's tail is not charged to the next one's head.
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
    m_rowWalkStartIndex = gridCurrentIndex();
    m_rowWalkDelegatesBefore = m_latency ? m_latency->totalCardDelegatesCreated() : 0;
    m_rowWalkDecodeBefore = m_hooks.artworkDecodeTotals ? m_hooks.artworkDecodeTotals() : QVariantMap {};
    rowWalkStep();
}

void RenderBenchmark::rowWalkStep()
{
    const int totalRows = m_scrollSteps + m_scrollUpSteps;
    if (m_rowWalkPosition >= totalRows) {
        m_rowWalkActive = false;
        m_rowCaptureFrames.store(false, std::memory_order_release);
        if (m_rowPoll)
            m_rowPoll->stop();
        finish();
        return;
    }
    ++m_rowWalkPosition;
    const bool goingUp = m_rowWalkPosition > m_scrollSteps;
    m_rowFirstSwapped = false;
    m_rowPrevSwappedNs = -1;
    m_rowLatch.reset();
    m_rowIndexBefore = gridCurrentIndex();
    m_rowCpuBeforeNs = threadCpuNowNs();
    m_rowDelegatesBefore = m_latency ? m_latency->totalCardDelegatesCreated() : 0;
    m_rowItemsBefore = liveGridItems();
    m_frameSyncBeginNs.store(-1, std::memory_order_relaxed);
    m_frameSyncEndNs.store(-1, std::memory_order_relaxed);
    m_frameRenderEndNs.store(-1, std::memory_order_relaxed);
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

void RenderBenchmark::recordRowWalkFrame(qint64 syncBeginNs, qint64 syncEndNs, qint64 renderEndNs, qint64 swappedNs)
{
    if (!m_rowWalkActive)
        return;
    const bool first = !std::exchange(m_rowFirstSwapped, true);
    const qint64 stepStartNs = m_rowStepStartNs.load(std::memory_order_acquire);
    const auto timing = RenderBenchmarkDetail::computeRowFrameSample(
        first, stepStartNs, m_rowPrevSwappedNs, syncBeginNs, syncEndNs, renderEndNs, swappedNs);
    m_rowPrevSwappedNs = swappedNs;
    QVariantMap entry { { QStringLiteral("row"), m_rowWalkPosition }, { QStringLiteral("first"), first },
        { QStringLiteral("frameMs"), timing.frameMs }, { QStringLiteral("activeMs"), timing.activeMs },
        { QStringLiteral("guiMs"), timing.guiMs }, { QStringLiteral("syncMs"), timing.syncMs },
        { QStringLiteral("renderMs"), timing.renderMs }, { QStringLiteral("swapWaitMs"), timing.swapWaitMs } };
    if (timing.keyToSwapMs >= 0.0)
        entry.insert(QStringLiteral("keyToSwapMs"), timing.keyToSwapMs);
    m_rowFrames.append(entry);

    bool needsUpdate = false;
    m_rowLatch.noteSwap(syncBeginNs, visibleCardsSnapshot(), steadyNowNs(), &needsUpdate);
    if (needsUpdate && m_window)
        m_window->update();
}

void RenderBenchmark::pollRowSettle()
{
    if (!m_rowWalkActive || !m_rowFirstSwapped)
        return;
    bool needsUpdate = false;
    const bool settled = m_rowLatch.settled(visibleCardsSnapshot(), steadyNowNs(), &needsUpdate);
    if (needsUpdate && m_window)
        m_window->update();
    if (!settled)
        return;
    // Keep below LibraryGridPage's fast-scroll threshold (3*height/s) so every
    // row decodes and draws its posters rather than deferring them.
    if (steadyNowNs() >= m_rowStepStartNs.load(std::memory_order_acquire) + 140'000'000LL) {
        m_stepDeadline->stop();
        m_rowPoll->stop();
        m_rowCaptureFrames.store(false, std::memory_order_release);
        const bool goingUp = m_rowWalkPosition > m_scrollSteps;
        const int indexAfter = gridCurrentIndex();
        const bool moved = goingUp ? (indexAfter < m_rowIndexBefore) : (indexAfter > m_rowIndexBefore);
        const double rowCpuMs = static_cast<double>(std::max<qint64>(0, threadCpuNowNs() - m_rowCpuBeforeNs)) / 1e6;
        const QSet<const QObject *> afterItems = liveGridItems();
        int itemsCreated = 0;
        for (const QObject *item : afterItems) {
            if (!m_rowItemsBefore.contains(item))
                ++itemsCreated;
        }
        int itemsDestroyed = 0;
        for (const QObject *item : m_rowItemsBefore) {
            if (!afterItems.contains(item))
                ++itemsDestroyed;
        }
        const quint64 delDelta = m_latency ? m_latency->totalCardDelegatesCreated() - m_rowDelegatesBefore : 0;
        m_rowSteps.append(QVariantMap { { QStringLiteral("row"), m_rowWalkPosition },
            { QStringLiteral("direction"), goingUp ? QStringLiteral("up") : QStringLiteral("down") },
            { QStringLiteral("indexBefore"), m_rowIndexBefore }, { QStringLiteral("indexAfter"), indexAfter },
            { QStringLiteral("moved"), moved }, { QStringLiteral("guiCpuMs"), rowCpuMs },
            { QStringLiteral("itemsCreated"), itemsCreated }, { QStringLiteral("itemsDestroyed"), itemsDestroyed },
            { QStringLiteral("delegatesCreated"), static_cast<qint64>(delDelta) } });
        if (!moved) {
            m_failures.append(QVariantMap { { QStringLiteral("route"), QStringLiteral("libraryGrid") },
                { QStringLiteral("row"), m_rowWalkPosition },
                { QStringLiteral("reason"), QStringLiteral("row_no_movement") } });
            m_rowWalkActive = false;
            finish();
            return;
        }
        rowWalkStep();
    }
}

void RenderBenchmark::finish()
{
    QJsonArray samples;
    for (const QVariant& sample : std::as_const(m_samples))
        samples.append(QJsonObject::fromVariantMap(sample.toMap()));

    QJsonObject report;
    // Schema 2 includes synchronous route construction. Do not compare its
    // route totals to schema-1 reports that started timing after construction.
    report.insert(QStringLiteral("schemaVersion"), 2);
    report.insert(QStringLiteral("measurementScope"), QStringLiteral("route-transition"));
    report.insert(QStringLiteral("timingOrigin"), QStringLiteral("before-page-construction"));
    report.insert(QStringLiteral("presentationObservable"), QStringLiteral("qt-frameSwapped"));
    report.insert(QStringLiteral("providerPipelineMeasured"), false);
    report.insert(QStringLiteral("providerId"), m_hooks.providerId);
    report.insert(QStringLiteral("providerRuntime"), m_hooks.providerRuntime);
    report.insert(QStringLiteral("qtVersion"), QString::fromLatin1(qVersion()));
    report.insert(QStringLiteral("qpaPlatform"), QGuiApplication::platformName());
    report.insert(QStringLiteral("cpuArchitecture"), QSysInfo::currentCpuArchitecture());
    report.insert(QStringLiteral("buildAbi"), QSysInfo::buildAbi());
    report.insert(QStringLiteral("deviceLabel"), qEnvironmentVariable("SPOOL_BENCH_DEVICE_LABEL"));
    report.insert(QStringLiteral("framePumpMs"), m_pumpIntervalMs);
    report.insert(QStringLiteral("warmupPasses"), m_warmup);
    report.insert(QStringLiteral("settleMs"), m_settleMs);
    report.insert(QStringLiteral("stepTimeoutMs"), m_stepTimeoutMs);
    report.insert(QStringLiteral("cacheMode"),
        m_forceCold ? QStringLiteral("memory-pressure-eviction") : QStringLiteral("resident-after-warmup"));
    report.insert(QStringLiteral("interpreterRequested"), qEnvironmentVariable("QV4_FORCE_INTERPRETER"));
    report.insert(QStringLiteral("complete"), m_failures.isEmpty());
    report.insert(QStringLiteral("failures"), QJsonArray::fromVariantList(m_failures));
    if (m_window) {
        report.insert(QStringLiteral("windowWidth"), m_window->width());
        report.insert(QStringLiteral("windowHeight"), m_window->height());
        report.insert(QStringLiteral("devicePixelRatio"), m_window->devicePixelRatio());
        report.insert(QStringLiteral("graphicsApi"), static_cast<int>(m_window->rendererInterface()->graphicsApi()));
    }
    report.insert(QStringLiteral("recordedAt"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    report.insert(QStringLiteral("script"), QJsonArray::fromStringList(m_script));
    report.insert(QStringLiteral("iterations"), m_iterations);
    report.insert(QStringLiteral("cold"), m_forceCold);
    report.insert(QStringLiteral("frameBudgetMs"), m_latency ? m_latency->frameBudgetMs() : 16.67);
    // Preserve the requested backend alongside the actual renderer API.
    // Qt Quick's software adaptation is not the Mesa llvmpipe OpenGL driver;
    // neither offscreen swap callbacks nor timer lateness prove display pacing.
    report.insert(QStringLiteral("quickBackend"), qEnvironmentVariable("QT_QUICK_BACKEND"));
    // What a frame-budget timer drifted by while the app was doing nothing.
    // A transition gap only means something when it is worse than this.
    QJsonArray idleGaps;
    for (const QVariant& gap : std::as_const(m_idleGaps))
        idleGaps.append(gap.toDouble());
    report.insert(QStringLiteral("idleGapsMs"), idleGaps);
    report.insert(QStringLiteral("samples"), samples);
    QJsonArray scrollSamples;
    for (const QVariant& sample : std::as_const(m_scrollSamples))
        scrollSamples.append(QJsonObject::fromVariantMap(sample.toMap()));
    report.insert(QStringLiteral("scrollSamples"), scrollSamples);
    if (m_cardsMode && !m_rowFrames.isEmpty()) {
        QJsonArray framesJson;
        for (const QVariant& entry : std::as_const(m_rowFrames))
            framesJson.append(QJsonObject::fromVariantMap(entry.toMap()));
        QJsonArray stepsJson;
        for (const QVariant& entry : std::as_const(m_rowSteps))
            stepsJson.append(QJsonObject::fromVariantMap(entry.toMap()));
        QJsonObject walk;
        walk.insert(QStringLiteral("rows"), m_rowWalkPosition);
        walk.insert(QStringLiteral("rowsDown"), std::min(m_rowWalkPosition, m_scrollSteps));
        walk.insert(QStringLiteral("rowsUp"), std::max(0, m_rowWalkPosition - m_scrollSteps));
        walk.insert(QStringLiteral("startIndex"), m_rowWalkStartIndex);
        walk.insert(QStringLiteral("endIndex"), gridCurrentIndex());
        walk.insert(QStringLiteral("delegatesCreated"),
            static_cast<qint64>(m_latency ? m_latency->totalCardDelegatesCreated() - m_rowWalkDelegatesBefore : 0));
        if (m_hooks.artworkDecodeTotals) {
            const QVariantMap after = m_hooks.artworkDecodeTotals();
            walk.insert(QStringLiteral("decodeMsDelta"),
                std::max(0.0,
                    after.value(QStringLiteral("decodeMsTotal")).toDouble()
                        - m_rowWalkDecodeBefore.value(QStringLiteral("decodeMsTotal")).toDouble()));
            walk.insert(QStringLiteral("decodedImagesDelta"),
                std::max<qint64>(0,
                    after.value(QStringLiteral("decodedImagesTotal")).toLongLong()
                        - m_rowWalkDecodeBefore.value(QStringLiteral("decodedImagesTotal")).toLongLong()));
        }
        walk.insert(QStringLiteral("frameSamples"), framesJson);
        walk.insert(QStringLiteral("rowSteps"), stepsJson);
        report.insert(QStringLiteral("rowWalk"), walk);
    }
    report.insert(QStringLiteral("library"), m_libraryName);
    report.insert(QStringLiteral("listMode"), m_listMode);

    const QByteArray json = QJsonDocument(report).toJson(QJsonDocument::Indented);
    bool written = true;
    if (m_outputPath.isEmpty()) {
        qInfo().noquote() << json;
    } else {
        QDir().mkpath(QFileInfo(m_outputPath).absolutePath());
        QFile file(m_outputPath);
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            written = file.write(json) == json.size() && file.flush();
            qInfo() << "render benchmark: wrote" << m_samples.size() << "samples to" << m_outputPath;
        } else {
            written = false;
            qWarning() << "render benchmark: could not write" << m_outputPath;
        }
    }
    QCoreApplication::exit(
        !written || !m_failures.isEmpty() || (m_samples.isEmpty() && m_scrollSamples.isEmpty()) ? 1 : 0);
}

} // namespace Spool
