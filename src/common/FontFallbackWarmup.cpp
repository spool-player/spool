#include "common/FontFallbackWarmup.h"

#include <QElapsedTimer>
#include <QFont>
#include <QFontDatabase>
#include <QFontMetricsF>
#include <QThread>

namespace Spool {

FontFallbackWarmup::FontFallbackWarmup(QObject *parent)
    : QObject(parent)
{
}

FontFallbackWarmup::~FontFallbackWarmup()
{
    stop();
}

QString FontFallbackWarmup::fallbackSample()
{
    // Latin context, as in the seek bar label, so the worker resolves the
    // same Latin-script fallback list the GUI thread asks for.
    return QStringLiteral("Ends at 2:14 AM  ");
}

void FontFallbackWarmup::start(const QStringList& primaryFamilies)
{
    if (m_thread)
        return;
    m_thread.reset(QThread::create([this, primaryFamilies] {
        QElapsedTimer timer;
        timer.start();
        QThread *const worker = QThread::currentThread();
        // families() takes the lock once and populates nothing; each
        // writingSystems() call then populates one family under its own lock.
        const QStringList families = QFontDatabase::families();
        int populated = 0;
        for (const QString& family : families) {
            if (worker->isInterruptionRequested())
                break;
            QFontDatabase::writingSystems(family);
            ++populated;
        }
        const bool interrupted = worker->isInterruptionRequested();
        if (!interrupted) {
            // Shaping text the primary font lacks makes Qt build and cache
            // its fallback list now, while every family is populated.
            const QString sample = fallbackSample();
            for (const QString& family : primaryFamilies)
                QFontMetricsF(QFont(family)).horizontalAdvance(sample);
        }
        const qint64 elapsedMs = timer.elapsed();
        QMetaObject::invokeMethod(
            this, [this, populated, elapsedMs, interrupted] { emit finished(populated, elapsedMs, interrupted); },
            Qt::QueuedConnection);
    }));
    m_thread->setObjectName(QStringLiteral("font-fallback-warmup"));
    m_thread->start(QThread::LowPriority);
}

void FontFallbackWarmup::stop()
{
    if (!m_thread)
        return;
    m_thread->requestInterruption();
    m_thread->wait();
}

} // namespace Spool
