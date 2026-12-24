#pragma once

#include "../media/MediaTypes.h"

#include <QCoroTask>

#include <QSet>
#include <QString>

#include <functional>
#include <utility>
#include <vector>

namespace Spool {

// Text search over a media source. Plain abstract class for the same reason
// as Catalog: the implementing facade is already a QObject through
// PlaybackSource.
class SearchSource {
public:
    virtual ~SearchSource() = default;

    virtual bool signedIn() const = 0;
    virtual QCoro::Task<std::vector<MovieItem>> searchItems(QString searchTerm, int limit = 80) = 0;
    // Separate scope for callers that must not cancel or be cancelled by UI search.
    virtual QCoro::Task<std::vector<MovieItem>> searchItemsInScope(QString searchTerm, int limit, QString)
    {
        return searchItems(std::move(searchTerm), limit);
    }
    virtual QCoro::Task<std::vector<MovieItem>> fetchSearchSuggestions(int limit = 20) = 0;

    // Hands `update` everything found so far each time more arrives, so one
    // slow source does not hold back the rest. A single source answers once.
    struct Results {
        std::vector<MovieItem> value;
        QSet<QString> unanswered;
        QSet<QString> signIn;
        bool answered = false;
        QSet<QString> atLimit;
        QSet<QString> stopped;
    };
    using SearchUpdate = std::function<void(Results)>;
    // Keep user edits in the source rows that a progressive update or retry will merge again.
    virtual void editSearchItems(const std::function<void(MovieItem&)>&) { }
    virtual QString searchSourceName(const QString&) const
    {
        return {};
    }
    virtual QCoro::Task<void> searchProgressively(QString searchTerm, int limit, SearchUpdate update, bool = false)
    {
        Results results;
        results.value = co_await searchItems(std::move(searchTerm), limit);
        results.answered = true;
        update(std::move(results));
    }
};

} // namespace Spool
