#pragma once

#include "../common/RequestGeneration.h"
#include "../models/MovieGridModel.h"
#include "../provider/SearchSource.h"

#include <QObject>
#include <QString>
#include <QTimer>

#include <vector>
namespace Spool {

class LibraryPrefetchController;

class SearchController final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString query READ query NOTIFY queryChanged)
    // Typing searches from here on; fewer characters need submitting.
    Q_PROPERTY(int minimumQueryLength READ minimumQueryLength CONSTANT)
    Q_PROPERTY(bool submitted READ submitted NOTIFY resultsChanged)
    Q_PROPERTY(QString limitNotice READ limitNotice NOTIFY resultsChanged)
    Q_PROPERTY(QString warning READ warning NOTIFY resultsChanged)
    Q_PROPERTY(bool needsAccounts READ needsAccounts NOTIFY resultsChanged)
    Q_PROPERTY(bool canRetry READ canRetry NOTIFY resultsChanged)
    Q_PROPERTY(bool needsSignIn READ needsSignIn NOTIFY resultsChanged)
    Q_PROPERTY(QStringList clipped READ clipped NOTIFY resultsChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    // Query-owned failure state: it survives page eviction and debounce, and
    // clears when the next query starts.
    Q_PROPERTY(bool failed READ failed NOTIFY failedChanged)
    Q_PROPERTY(Spool::MovieGridModel *movieResults READ movieResults CONSTANT)
    Q_PROPERTY(Spool::MovieGridModel *seriesResults READ seriesResults CONSTANT)
    Q_PROPERTY(Spool::MovieGridModel *episodeResults READ episodeResults CONSTANT)
    Q_PROPERTY(Spool::MovieGridModel *peopleResults READ peopleResults CONSTANT)
    Q_PROPERTY(Spool::MovieGridModel *musicResults READ musicResults CONSTANT)
    Q_PROPERTY(Spool::MovieGridModel *otherResults READ otherResults CONSTANT)
    Q_PROPERTY(int resultCount READ resultCount NOTIFY resultsChanged)
    Q_PROPERTY(Spool::MovieGridModel *suggestions READ suggestions CONSTANT)
    Q_PROPERTY(bool suggestionsBusy READ suggestionsBusy NOTIFY suggestionsChanged)

public:
    SearchController(
        SearchSource *source, ItemStateLedger *ledger, LibraryPrefetchController *prefetch, QObject *parent = nullptr);

    QString query() const
    {
        return m_query;
    }
    int minimumQueryLength() const
    {
        return kMinimumQueryLength;
    }
    bool submitted() const
    {
        return m_submitted;
    }
    QString limitNotice() const
    {
        return m_limitNotice;
    }
    QString warning() const
    {
        return m_warning;
    }
    bool needsAccounts() const
    {
        return m_needsAccounts;
    }
    bool canRetry() const
    {
        return m_canRetry;
    }
    bool needsSignIn() const
    {
        return m_needsSignIn;
    }
    QStringList clipped() const
    {
        return m_clipped;
    }
    bool busy() const
    {
        return m_busy;
    }
    bool failed() const
    {
        return m_failed;
    }
    bool suggestionsBusy() const
    {
        return m_suggestionsBusy;
    }
    MovieGridModel *movieResults()
    {
        return &m_movieResults;
    }
    MovieGridModel *seriesResults()
    {
        return &m_seriesResults;
    }
    MovieGridModel *episodeResults()
    {
        return &m_episodeResults;
    }
    MovieGridModel *peopleResults()
    {
        return &m_peopleResults;
    }
    MovieGridModel *musicResults()
    {
        return &m_musicResults;
    }
    MovieGridModel *otherResults()
    {
        return &m_otherResults;
    }
    int resultCount() const
    {
        return m_movieResults.count() + m_seriesResults.count() + m_episodeResults.count() + m_peopleResults.count()
            + m_musicResults.count() + m_otherResults.count();
    }
    MovieGridModel *suggestions()
    {
        return &m_suggestions;
    }

    void showKind(const QString& query, const QString& kind, MovieGridModel *grid)
    {
        m_grid = grid;
        m_kind = kind;
        search(query);
    }
    Q_INVOKABLE void setQuery(const QString& query);
    Q_INVOKABLE void submit();
    Q_INVOKABLE void retry();
    Q_INVOKABLE void search(const QString& query);
    Q_INVOKABLE void clear();
    Q_INVOKABLE void loadSuggestions();

    void reset();

signals:
    void queryChanged();
    void busyChanged();
    void failedChanged();
    void resultsChanged();
    void suggestionsChanged();
    void errorOccurred(const QString& message);

private:
    static constexpr int kMinimumQueryLength = 2;

    bool authenticated() const;
    void setBusy(bool busy);
    void setSuggestionsBusy(bool busy);

    void start(bool retry);
    void clearStatus();
    void clearResults();
    void setResults(SearchSource::Results& results);
    MovieGridModel *m_grid = nullptr;
    QString m_kind;
    SearchSource *m_api = nullptr;
    LibraryPrefetchController *m_prefetch = nullptr;
    MovieGridModel m_movieResults;
    MovieGridModel m_seriesResults;
    MovieGridModel m_episodeResults;
    MovieGridModel m_peopleResults;
    MovieGridModel m_musicResults;
    MovieGridModel m_otherResults;
    MovieGridModel m_suggestions;
    QString m_query;
    bool m_submitted = false;
    bool m_needsSignIn = false;
    bool m_needsAccounts = false;
    bool m_canRetry = false;
    QString m_limitNotice;
    QString m_warning;
    QStringList m_clipped;
    bool m_busy = false;
    bool m_failed = false;
    bool m_suggestionsBusy = false;
    bool m_suggestionsLoaded = false;
    RequestGeneration m_searchGeneration;
    RequestGeneration m_suggestionsGeneration;
    QTimer m_debounceTimer;
};

} // namespace Spool
