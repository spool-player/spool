#include "app/SearchController.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "provider/SearchSource.h"

#include <QCoreApplication>
#include <QCoroFuture>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QPromise>
#include <QThread>

#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>

using namespace Spool;

namespace {
using SpoolTests::require;

class PendingSearch final : public SearchSource {
public:
    bool signedIn() const override
    {
        return true;
    }
    QCoro::Task<std::vector<MovieItem>> searchItems(QString query, int) override
    {
        ++requestCount;
        auto pending = std::make_shared<QPromise<std::vector<MovieItem>>>();
        pending->start();
        requests[query] = pending;
        auto future = pending->future();
        auto awaitable = qCoro(future);
        try {
            auto result = co_await awaitable.takeResult();
            ++completions;
            co_return result;
        } catch (...) {
            ++completions;
            throw;
        }
    }
    QString searchSourceName(const QString&) const override
    {
        return QStringLiteral("Study");
    }
    QCoro::Task<void> searchProgressively(QString query, int limit, SearchUpdate update, bool retry, QString) override
    {
        Results result;
        result.value = co_await searchItems(query, limit);
        if (query == "cancelled" || (query == "retry-cancelled" && retry))
            co_return;
        result.answered = true;
        if ((query == "partial" || query == "retry-cancelled") && !retry)
            result.unanswered.insert("missing");
        update(std::move(result));
    }
    QCoro::Task<std::vector<MovieItem>> fetchSearchSuggestions(int) override
    {
        co_return std::vector<MovieItem> {};
    }
    void complete(const QString& query, bool error = false)
    {
        auto pending = requests.at(query);
        if (error) {
            pending->setException(std::make_exception_ptr(std::runtime_error("fixture search failure")));
        } else {
            MovieItem item;
            item.id = query;
            item.title = query;
            item.itemType = QStringLiteral("Movie");
            pending->addResult(std::vector<MovieItem> { item });
        }
        pending->finish();
    }
    void waitForCompletion(int count)
    {
        QElapsedTimer elapsed;
        elapsed.start();
        while (completions < count && elapsed.elapsed() < 2000) {
            QCoreApplication::processEvents();
            QThread::msleep(1);
        }
        require(completions >= count, "controlled search response must settle");
    }
    int completions = 0;
    int requestCount = 0;
    std::map<QString, std::shared_ptr<QPromise<std::vector<MovieItem>>>> requests;
};
}

SPOOL_TEST_MAIN("search-controller")
{
    QCoreApplication app(argc, argv);
    PendingSearch source;
    SearchController controller(&source, nullptr, nullptr);
    int errors = 0;
    QObject::connect(&controller, &SearchController::errorOccurred, &app, [&](const QString&) { ++errors; });

    controller.search("alpha");
    controller.setQuery("beta");
    source.complete("alpha");
    source.waitForCompletion(1);
    require(controller.query() == "beta" && controller.resultCount() == 0,
        "a response for the previous query must not publish during the new query's debounce interval");

    controller.submit();
    source.complete("beta");
    source.waitForCompletion(2);
    require(controller.resultCount() == 1 && controller.movieResults()->get(0).title == "beta",
        "the current query publishes its results");

    const int requestCount = source.requestCount;
    controller.setQuery(" beta ");
    QEventLoop debounceWindow;
    QTimer::singleShot(350, &debounceWindow, &QEventLoop::quit);
    debounceWindow.exec();
    require(source.requestCount == requestCount, "an unchanged normalized query does not start another search");

    controller.search("gamma");
    controller.setQuery("delta");
    source.complete("gamma", true);
    source.waitForCompletion(3);
    require(errors == 0 && controller.movieResults()->get(0).title == "beta",
        "a stale failure must neither surface an error nor erase retained results");

    controller.submit();
    controller.clear();
    source.complete("delta");
    source.waitForCompletion(4);
    require(controller.resultCount() == 0 && controller.query().isEmpty() && !controller.busy(),
        "clearing search suppresses late completion");
    int emptyResets = 0;
    QObject::connect(controller.movieResults(), &QAbstractItemModel::modelReset, &app, [&] { ++emptyResets; });
    controller.setQuery("x");
    controller.clear();
    require(emptyResets == 0, "short queries and repeated clears leave empty result models intact");
    controller.setQuery("9");
    controller.submit();
    require(source.requests.contains("9"), "explicit submit searches a one-character title");
    source.complete("9", true);
    source.waitForCompletion(5);
    require(controller.failed() && !controller.busy(), "a failed search is not an empty answer");
    controller.submit();
    source.complete("9");
    source.waitForCompletion(6);
    require(!controller.failed() && controller.resultCount() == 1, "retry recovers the search");
    controller.search("partial");
    source.complete("partial");
    source.waitForCompletion(7);
    require(!controller.failed()
            && controller.warning() == "No answer from Study. Showing results from your other accounts."
            && controller.resultCount() == 1,
        "partial search retains results and identifies the missing source");
    controller.retry();
    source.complete("partial");
    source.waitForCompletion(8);
    require(!controller.failed() && controller.warning().isEmpty() && controller.resultCount() == 1,
        "successful retry clears the partial failure");
    controller.search("cancelled");
    source.complete("cancelled");
    source.waitForCompletion(9);
    require(!controller.busy() && !controller.failed() && controller.resultCount() == 0,
        "a run with no updates must not leave another query's rows");
    controller.search("retry-cancelled");
    source.complete("retry-cancelled");
    source.waitForCompletion(10);
    const auto warning = controller.warning();
    controller.retry();
    source.complete("retry-cancelled");
    source.waitForCompletion(11);
    require(
        !controller.busy() && controller.resultCount() == 1 && !warning.isEmpty() && controller.warning() == warning,
        "a cancelled retry leaves the last results and their warning intact");
    return 0;
}
