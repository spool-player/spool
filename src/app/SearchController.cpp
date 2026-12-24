#include "SearchController.h"

#include "../common/AsyncTask.h"
#include "LibraryPrefetchController.h"

#include <QDebug>
#include <QPointer>

#include <memory>
#include <optional>
#include <utility>

namespace Spool {

namespace {
    constexpr int kRowLimit = 80;
    constexpr int kSearchDebounceMs = 260;
}

SearchController::SearchController(SearchSource *source, LibraryPrefetchController *prefetch, QObject *parent)
    : QObject(parent)
    , m_api(source)
    , m_prefetch(prefetch)
{
    m_debounceTimer.setSingleShot(true);
    m_debounceTimer.setInterval(kSearchDebounceMs);
    connect(&m_debounceTimer, &QTimer::timeout, this, &SearchController::submit);
}

void SearchController::setQuery(const QString& query)
{
    const QString trimmed = query.trimmed();
    if (m_query == trimmed)
        return;

    // A response arriving during debounce belongs to the old text, even
    // though the replacement request has not been submitted yet.
    m_searchGeneration.invalidate();
    m_query = trimmed;
    clearStatus();
    emit queryChanged();
    emit resultsChanged();

    if (m_query.size() < 2) {
        m_debounceTimer.stop();
        setBusy(false);
        clearResults();
        emit resultsChanged();
        return;
    }

    m_debounceTimer.start();
}

void SearchController::submit()
{
    start(false);
}

void SearchController::retry()
{
    start(true);
}

void SearchController::clearStatus()
{
    m_submitted = false;
    m_warning.clear();
    m_limitNotice.clear();
    m_needsSignIn = false;
    m_needsAccounts = false;
    m_canRetry = false;
    if (m_failed) {
        m_failed = false;
        emit failedChanged();
    }
}

void SearchController::start(bool retry)
{
    m_debounceTimer.stop();
    if (m_query.isEmpty() || !authenticated()) {
        clearStatus();
        m_searchGeneration.invalidate();
        setBusy(false);
        clearResults();
        emit resultsChanged();
        return;
    }

    // Until a retry publishes, its previous rows and recovery actions still describe this query.
    if (!retry)
        clearStatus();
    const auto generation = m_searchGeneration.next();
    setBusy(true);
    m_submitted = true;
    emit resultsChanged();

    QPointer<SearchController> guard(this);
    auto answered = std::make_shared<std::optional<bool>>();
    auto update = [this, guard, generation, answered](SearchSource::Results results) {
        if (!guard || !m_searchGeneration.isCurrent(generation))
            return;
        *answered = results.answered;
        QStringList limited;
        for (const auto& account : std::as_const(results.atLimit)) {
            const auto name = m_api->searchSourceName(account);
            if (!name.isEmpty())
                limited.append(name);
        }
        limited.sort();
        m_limitNotice = results.atLimit.isEmpty() ? QString()
            : limited.isEmpty()                   ? QStringLiteral("Some films, series or people may be missing.")
                                : QStringLiteral("Some films, series or people from %1 may be missing.")
                                      .arg(limited.join(QStringLiteral(", ")));
        QStringList missing;
        QStringList expired;
        for (const auto& account : std::as_const(results.unanswered)) {
            auto name = m_api->searchSourceName(account);
            if (name.isEmpty())
                name = QStringLiteral("a source");
            (results.signIn.contains(account) ? expired : missing).append(name);
        }
        missing.sort();
        expired.sort();
        QStringList messages;
        if (!missing.isEmpty())
            messages.append(QStringLiteral("No answer from %1").arg(missing.join(QStringLiteral(", "))));
        if (!expired.isEmpty())
            messages.append(QStringLiteral("Sign in again to %1").arg(expired.join(QStringLiteral(", "))));
        if (!messages.isEmpty() && !results.value.empty())
            messages.append(QStringLiteral("Showing results from your other sources."));
        m_warning = messages.join(QStringLiteral(". "));
        m_needsSignIn = !expired.isEmpty();
        m_needsAccounts = m_needsSignIn || !results.stopped.isEmpty();
        m_canRetry = !(results.unanswered - results.signIn - results.stopped).isEmpty();
        setResults(std::move(results.value));
        emit resultsChanged();
    };
    Async::runLatest(
        this, m_api->searchProgressively(m_query, kRowLimit, std::move(update), retry), m_searchGeneration, generation,
        [this, answered, retry] {
            if (!answered->has_value()) {
                if (!retry) {
                    clearResults();
                    emit resultsChanged();
                }
            } else {
                const bool failed = !answered->value() && !m_warning.isEmpty();
                if (m_failed != failed) {
                    m_failed = failed;
                    emit failedChanged();
                }
            }
            setBusy(false);
        },
        [this](const std::exception_ptr& error) {
            clearResults();
            m_canRetry = true;
            m_failed = true;
            emit failedChanged();
            setBusy(false);
            emit resultsChanged();
            emit errorOccurred(exceptionMessage(error));
        });
}

void SearchController::search(const QString& query)
{
    const QString trimmed = query.trimmed();
    if (m_query != trimmed) {
        m_searchGeneration.invalidate();
        m_query = trimmed;
        emit queryChanged();
    }
    submit();
}

void SearchController::clear()
{
    m_debounceTimer.stop();
    m_searchGeneration.invalidate();
    if (!m_query.isEmpty()) {
        m_query.clear();
        emit queryChanged();
    }
    setBusy(false);
    clearStatus();
    clearResults();
    emit resultsChanged();
}

void SearchController::loadSuggestions()
{
    if (!authenticated())
        return;
    if (m_suggestionsLoaded || m_suggestionsBusy)
        return;

    const RequestGeneration::Token generation = m_suggestionsGeneration.next();
    setSuggestionsBusy(true);

    Async::runLatest(
        this, m_api->fetchSearchSuggestions(), m_suggestionsGeneration, generation,
        [this](const std::vector<MovieItem>& items) {
            m_suggestions.setMovies(items);
            if (m_prefetch)
                m_prefetch->prefetchPosters(items);
            m_suggestionsLoaded = true;
            setSuggestionsBusy(false);
            emit suggestionsChanged();
        },
        [this](const std::exception_ptr&) {
            m_suggestions.clear();
            setSuggestionsBusy(false);
            emit suggestionsChanged();
            qWarning("search: suggestions fetch failed");
        });
}

void SearchController::updateResumeTicks(const QString& itemId, qint64 positionTicks)
{
    if (m_api)
        m_api->editSearchItems([&](MovieItem& item) {
            if (itemCoversId(item, itemId))
                item.resumeTicks = normalizedResumeTicks(positionTicks, item.runtimeTicks);
        });
    m_movieResults.updateResumeTicks(itemId, positionTicks);
    m_seriesResults.updateResumeTicks(itemId, positionTicks);
    m_episodeResults.updateResumeTicks(itemId, positionTicks);
    m_peopleResults.updateResumeTicks(itemId, positionTicks);
    m_musicResults.updateResumeTicks(itemId, positionTicks);
    m_otherResults.updateResumeTicks(itemId, positionTicks);
    m_suggestions.updateResumeTicks(itemId, positionTicks);
}

void SearchController::updateFavorite(const QString& itemId, bool favorite)
{
    if (m_api)
        m_api->editSearchItems([&](MovieItem& item) {
            if (itemCoversId(item, itemId))
                item.favorite = favorite;
        });
    m_movieResults.updateFavorite(itemId, favorite);
    m_seriesResults.updateFavorite(itemId, favorite);
    m_episodeResults.updateFavorite(itemId, favorite);
    m_peopleResults.updateFavorite(itemId, favorite);
    m_musicResults.updateFavorite(itemId, favorite);
    m_otherResults.updateFavorite(itemId, favorite);
    m_suggestions.updateFavorite(itemId, favorite);
}

void SearchController::updatePlayed(const QString& itemId, bool played)
{
    if (m_api)
        m_api->editSearchItems([&](MovieItem& item) { setItemPlayedState(item, itemId, played); });
    m_movieResults.updatePlayed(itemId, played);
    m_seriesResults.updatePlayed(itemId, played);
    m_episodeResults.updatePlayed(itemId, played);
    m_peopleResults.updatePlayed(itemId, played);
    m_musicResults.updatePlayed(itemId, played);
    m_otherResults.updatePlayed(itemId, played);
    m_suggestions.updatePlayed(itemId, played);
}

void SearchController::reset()
{
    m_debounceTimer.stop();
    m_searchGeneration.invalidate();
    m_suggestionsGeneration.invalidate();
    clearStatus();
    clearResults();
    m_suggestions.clear();
    if (!m_query.isEmpty()) {
        m_query.clear();
        emit queryChanged();
    }
    setBusy(false);
    setSuggestionsBusy(false);
    m_suggestionsLoaded = false;
    emit resultsChanged();
    emit suggestionsChanged();
}

void SearchController::clearResults()
{
    m_clipped.clear();
    m_movieResults.clear();
    m_seriesResults.clear();
    m_episodeResults.clear();
    m_peopleResults.clear();
    m_musicResults.clear();
    m_otherResults.clear();
}

void SearchController::setResults(std::vector<MovieItem> items)
{
    std::vector<MovieItem> movies, series, episodes, people, music, other;
    m_clipped.clear();
    auto append = [this](auto& row, const QString& kind, MovieItem& item) {
        if (row.size() < kRowLimit)
            row.push_back(std::move(item));
        else if (!m_clipped.contains(kind))
            m_clipped.append(kind);
    };
    for (MovieItem& item : items) {
        const auto& type = item.itemType;
        if (type == QStringLiteral("Movie"))
            append(movies, QStringLiteral("movies"), item);
        else if (type == QStringLiteral("Series"))
            append(series, QStringLiteral("series"), item);
        else if (type == QStringLiteral("Episode"))
            append(episodes, QStringLiteral("episodes"), item);
        else if (type == QStringLiteral("Person"))
            append(people, QStringLiteral("people"), item);
        else if (type == QStringLiteral("Audio") || type == QStringLiteral("MusicAlbum")
            || type == QStringLiteral("MusicArtist") || type == QStringLiteral("MusicVideo"))
            append(music, QStringLiteral("music"), item);
        else
            append(other, QStringLiteral("other"), item);
    }
    auto publish = [this](MovieGridModel& model, auto& row) {
        if (m_prefetch && !row.empty())
            m_prefetch->prefetchPosters(row);
        model.setMovies(std::move(row));
    };
    publish(m_movieResults, movies);
    publish(m_seriesResults, series);
    publish(m_episodeResults, episodes);
    publish(m_peopleResults, people);
    publish(m_musicResults, music);
    publish(m_otherResults, other);
}

bool SearchController::authenticated() const
{
    return m_api && m_api->signedIn();
}

void SearchController::setBusy(bool busy)
{
    if (m_busy == busy)
        return;
    m_busy = busy;
    emit busyChanged();
}

void SearchController::setSuggestionsBusy(bool busy)
{
    if (m_suggestionsBusy == busy)
        return;
    m_suggestionsBusy = busy;
    emit suggestionsChanged();
}

} // namespace Spool
