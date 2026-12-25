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

SearchController::SearchController(
    SearchSource *source, ItemStateLedger *ledger, LibraryPrefetchController *prefetch, QObject *parent)
    : QObject(parent)
    , m_api(source)
    , m_prefetch(prefetch)
    , m_movieResults(ledger)
    , m_seriesResults(ledger)
    , m_episodeResults(ledger)
    , m_peopleResults(ledger)
    , m_musicResults(ledger)
    , m_otherResults(ledger)
    , m_suggestions(ledger)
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

    if (m_query.size() < kMinimumQueryLength) {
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
        QStringList notices;
        auto addNotice = [&](const QSet<QString>& accounts, const QString& what) {
            if (accounts.isEmpty())
                return;
            QStringList names;
            for (const auto& account : accounts)
                if (const auto name = m_api->searchSourceName(account); !name.isEmpty())
                    names.append(name);
            names.sort();
            notices.append(names.isEmpty()
                    ? QStringLiteral("Some %1 may be missing.").arg(what)
                    : QStringLiteral("Some %1 from %2 may be missing.").arg(what, names.join(QStringLiteral(", "))));
        };
        addNotice(results.atLimit, QStringLiteral("films, series or people"));
        addNotice(results.episodesAtLimit, QStringLiteral("episodes"));
        m_limitNotice = notices.join(QLatin1Char(' '));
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
        setResults(std::move(results.value), !results.atLimit.isEmpty(), !results.episodesAtLimit.isEmpty());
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

void SearchController::setResults(std::vector<MovieItem> items, bool moreOther, bool moreEpisodes)
{
    struct Bucket {
        QLatin1StringView kind;
        MovieGridModel *model;
        std::vector<MovieItem> rows;
    };
    Bucket buckets[] = {
        { QLatin1StringView("movies"), &m_movieResults, {} },
        { QLatin1StringView("series"), &m_seriesResults, {} },
        { QLatin1StringView("episodes"), &m_episodeResults, {} },
        { QLatin1StringView("people"), &m_peopleResults, {} },
        { QLatin1StringView("music"), &m_musicResults, {} },
        { QLatin1StringView("other"), &m_otherResults, {} },
    };
    m_clipped.clear();
    auto mark = [this](const QString& kind) {
        if (!m_clipped.contains(kind))
            m_clipped.append(kind);
    };
    for (MovieItem& item : items) {
        const QString kind = searchKindOf(item.itemType);
        for (Bucket& b : buckets) {
            if (kind == b.kind) {
                if (b.rows.size() < kRowLimit)
                    b.rows.push_back(std::move(item));
                else
                    mark(kind);
                break;
            }
        }
    }
    for (Bucket& b : buckets) {
        if ((moreOther && b.rows.size() >= kRowLimit)
            || (moreEpisodes && b.kind == QLatin1StringView("episodes") && !b.rows.empty()))
            mark(QString(b.kind));
        if (m_prefetch && !b.rows.empty())
            m_prefetch->prefetchPosters(b.rows);
        b.model->setMovies(std::move(b.rows));
    }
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
