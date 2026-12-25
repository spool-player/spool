#pragma once

#include "../media/MediaTypes.h"

#include <QCoroTask>

#include <QSet>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace Spool {

inline const QList<std::pair<QString, QStringList>>& searchKindTable()
{
    static const QList<std::pair<QString, QStringList>> table {
        { QStringLiteral("movies"), { QStringLiteral("Movie") } },
        { QStringLiteral("series"), { QStringLiteral("Series") } },
        { QStringLiteral("episodes"), { QStringLiteral("Episode") } },
        { QStringLiteral("people"), { QStringLiteral("Person") } },
        { QStringLiteral("music"),
            { QStringLiteral("Audio"), QStringLiteral("MusicAlbum"), QStringLiteral("MusicArtist"),
                QStringLiteral("MusicVideo") } },
        { QStringLiteral("other"),
            { QStringLiteral("Video"), QStringLiteral("BoxSet"), QStringLiteral("Playlist"), QStringLiteral("Season"),
                QStringLiteral("Folder"), QStringLiteral("Book"), QStringLiteral("AudioBook"), QStringLiteral("Photo"),
                QStringLiteral("PhotoAlbum"), QStringLiteral("Trailer"), QStringLiteral("TvChannel"),
                QStringLiteral("TvProgram") } },
    };
    return table;
}
inline QString searchKindOf(const QString& type)
{
    for (const auto& [kind, types] : searchKindTable())
        if (types.contains(type))
            return kind;
    return QStringLiteral("other");
}
inline QStringList searchTypesForKind(const QString& kind)
{
    for (const auto& [name, types] : searchKindTable())
        if (name == kind)
            return types;
    return {};
}
inline QStringList nonEpisodeSearchTypes()
{
    QStringList out;
    for (const auto& [kind, types] : searchKindTable())
        if (kind != QLatin1String("episodes"))
            out.append(types);
    return out;
}
inline QString canonicalSearchItemType(const QString& kind)
{
    for (const auto& [_, types] : searchKindTable())
        for (const QString& type : types)
            if (type.compare(kind, Qt::CaseInsensitive) == 0)
                return type;
    return kind;
}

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
        QString searchTerm, int limit, QString scope, QStringList includeItemTypes = {})
    {
        Q_UNUSED(scope);
        Q_UNUSED(includeItemTypes);
        return searchItems(std::move(searchTerm), limit);
    }
    virtual QCoro::Task<PagedMovieItems> searchPage(
        QString searchTerm, int limit, std::optional<QString> cursor, QStringList includeItemTypes, QString scope)
    {
        Q_UNUSED(cursor);
        auto items
            = co_await searchItemsInScope(std::move(searchTerm), limit, std::move(scope), std::move(includeItemTypes));
        const int count = static_cast<int>(items.size());
        co_return PagedMovieItems { std::move(items), count, 0, limit, std::nullopt, true };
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
        QSet<QString> episodesAtLimit;
    };
    using SearchUpdate = std::function<void(Results)>;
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
