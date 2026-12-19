#include "platform/AudioRouteLookup.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QSemaphore>
#include <QtCore/qtestsupport_core.h>

using namespace Spool;
using SpoolTests::require;

SPOOL_TEST_MAIN("audio-route-lookup")
{
    QCoreApplication app(argc, argv);
    QSemaphore started, resume;
    QStringList results;
    auto lifetime = std::make_shared<int>(0);
    std::weak_ptr<int> worker = lifetime;
    {
        AudioRouteLookup lookup(
            [&, lifetime] {
                started.release();
                require(resume.tryAcquire(1, 30000), "request or destruction waited for the audio service");
                return QStringList { QString::number(++*lifetime) };
            },
            [&](const QStringList& route) {
                require(QThread::currentThread() == app.thread(), "route delivered off the GUI thread");
                results.append(route);
            });
        lifetime.reset();
        lookup.request();
        require(started.tryAcquire(1, 30000), "lookup never started");
        for (int i = 0; i < 10; ++i)
            lookup.request();
        require(results.isEmpty(), "route changed while waiting");
        resume.release(2);
        require(QTest::qWaitFor([&] { return results.size() == 2; }, 30000), "missing coalesced refresh");
        require(results == QStringList { "1", "2" } && started.tryAcquire(), "unexpected route order");

        lookup.request();
        require(started.tryAcquire(1, 30000), "final lookup never started");
        lookup.request();
    }
    resume.release();
    require(QTest::qWaitFor([&] { return worker.expired(); }, 30000), "worker did not finish");
    QCoreApplication::processEvents();
    require(results.size() == 2 && !started.available(), "late delivery or pending refresh after destruction");
    return EXIT_SUCCESS;
}
