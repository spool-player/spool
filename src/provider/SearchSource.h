#pragma once

#include "../media/MediaTypes.h"

#include <QCoroTask>

#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace Spool {

// An unrecognised type belongs in More, including on a server newer than the host.
inline const QMap<QString, QStringList> searchKinds { { "movies", { "Movie" } }, { "series", { "Series" } },
    { "episodes", { "Episode" } }, { "people", { "Person" } },
    { "music", { "Audio", "MusicAlbum", "MusicArtist", "MusicVideo" } },
    { "other",
        { "Video", "BoxSet", "Playlist", "Season", "Folder", "Book", "AudioBook", "Photo", "PhotoAlbum", "Trailer",
            "TvChannel", "TvProgram" } } };

inline QString searchKindOf(const QString& type)
{
    for (auto it = searchKinds.cbegin(); it != searchKinds.cend(); ++it)
        if (it.value().contains(type))
            return it.key();
    return QStringLiteral("other");
}

struct SearchTypes {
    QStringList include, exclude;
    std::optional<QStringList> *more = nullptr;
    bool accepts(const QString& type) const
    {
        return (include.isEmpty() || include.contains(type)) && !exclude.contains(type);
    }
};

// Text search over a media source. Plain abstract class for the same reason
// as Catalog: the implementing facade is already a QObject through
// PlaybackSource.
class SearchSource {
public:
    virtual ~SearchSource() = default;

    virtual bool signedIn() const = 0;
    virtual QCoro::Task<std::vector<MovieItem>> searchItems(QString searchTerm, int limit = 80) = 0;
    // Separate scope for callers that must not cancel or be cancelled by UI search.
    virtual QCoro::Task<std::vector<MovieItem>> searchItemsInScope(
        QString searchTerm, int limit, QString scope, SearchTypes types = {})
    {
        Q_UNUSED(scope);
        Q_UNUSED(types);
        return searchItems(std::move(searchTerm), limit);
    }
    virtual QCoro::Task<std::vector<MovieItem>> fetchSearchSuggestions(int limit = 20) = 0;

    // Hands `update` everything found so far each time more arrives, so one
    // slow source does not hold back the rest.
    struct Results {
        std::vector<MovieItem> value;
        QSet<QString> unanswered;
        QSet<QString> signIn;
        bool answered = false;
        QMap<QString, QMap<QString, int>> atLimit; // row kind -> account -> matches returned
        QSet<QString> stopped;
        QMap<QString, QString> missingHalf;
    };
    using SearchUpdate = std::function<void(Results)>;
    virtual QString searchSourceName(const QString&) const
    {
        return {};
    }
    virtual QCoro::Task<void> searchProgressively(
        QString searchTerm, int limit, SearchUpdate update, bool = false, QString = {})
    {
        Results results;
        results.value = co_await searchItems(std::move(searchTerm), limit);
        results.answered = true;
        update(std::move(results));
    }
};

} // namespace Spool
