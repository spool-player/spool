#pragma once

#include "../common/Gathering.h"
#include "../common/RequestGeneration.h"
#include "../media/MediaTypes.h"
#include "../models/LibraryListModel.h"
#include "../models/MovieGridModel.h"
#include "../provider/Catalog.h"
#include "../provider/SourceHub.h"
#include <QCoroTask>
#include <QHash>
#include <QJsonObject>
#include <QSet>
#include <QSortFilterProxyModel>

#include <QObject>
#include <QStringList>
#include <QVariantList>

#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace Spool {

class DatabaseManager;
class ItemStateLedger;
class ItemStateRead;
class LibraryPrefetchController;

class SettingsController;
class HomeModelController;

class HomeLibraryModel final : public QSortFilterProxyModel {
    Q_OBJECT
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
    Q_PROPERTY(bool hasHiddenLibraries READ hasHiddenLibraries NOTIFY hiddenLibrariesChanged)

public:
    HomeLibraryModel(LibraryListModel& libraries, const HomeModelController& home);
    Q_INVOKABLE QVariantMap get(int row) const;
    Q_INVOKABLE bool moveLibrary(int from, int to);
    bool isHidden(const QString& libraryId) const;
    bool hasHiddenLibraries() const;
    void refreshScope();

signals:
    void countChanged();
    void hiddenLibrariesChanged();

private:
    bool filterAcceptsRow(int row, const QModelIndex& parent) const override;

    LibraryListModel& m_libraries;
    const HomeModelController& m_home;
};

class HomeModelController final : public QObject {
    Q_OBJECT
    Q_PROPERTY(Spool::MovieGridModel *resumeItems READ resumeItems CONSTANT)
    Q_PROPERTY(Spool::MovieGridModel *nextUpItems READ nextUpItems CONSTANT)
    Q_PROPERTY(Spool::HomeLibraryModel *libraries READ libraries CONSTANT)
    Q_PROPERTY(QVariantList latestLibraryRows READ latestLibraryRows NOTIFY latestLibraryRowsChanged)
    Q_PROPERTY(QVariantMap failedRows READ failedRows NOTIFY latestLibraryRowsChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
    // Every row has been read once: from then on an empty one stays away while
    // Home is read again.
    Q_PROPERTY(bool settled READ settled NOTIFY loadingChanged)
    // The providers someone turned off for Home, and whether Home is honouring
    // that right now: it shows everything when nothing that is left on can.
    Q_PROPERTY(QStringList hiddenProviderIds READ hiddenProviderIds NOTIFY providerScopeChanged)
    Q_PROPERTY(bool providerFilterActive READ providerFilterActive NOTIFY providerScopeChanged)
    Q_PROPERTY(QString providerScopeMessage READ providerScopeMessage NOTIFY providerScopeChanged)
    Q_PROPERTY(QVariantList providerChoices READ providerChoices NOTIFY providerScopeChanged)

public:
    // Raise it when the saved Home rows change shape or meaning.
    static constexpr int kHomePayloadSchemaVersion = 19;

    HomeModelController(DatabaseManager *database, Catalog *catalog, ItemStateLedger *ledger,
        LibraryPrefetchController *prefetch, LibraryListModel& libraries, QObject *parent = nullptr);

    MovieGridModel *resumeItems()
    {
        return &m_resumeItems;
    }
    MovieGridModel *nextUpItems()
    {
        return &m_nextUpItems;
    }
    HomeLibraryModel *libraries()
    {
        return &m_libraries;
    }
    QVariantList latestLibraryRows() const;
    QVariantMap failedRows() const
    {
        return m_failedRows;
    }
    bool loading() const
    {
        return m_refreshInFlight || m_librariesLoading;
    }
    bool settled() const
    {
        return m_settled;
    }

    QStringList hiddenProviderIds() const
    {
        return m_hiddenProviderIds;
    }
    bool providerFilterActive() const
    {
        return !m_homeQuery.hiddenModuleIds.isEmpty();
    }
    QString providerScopeMessage() const
    {
        return m_providerScopeMessage;
    }
    QVariantList providerChoices() const;
    void attachSettings(SettingsController *settings);
    Q_INVOKABLE bool includesItem(const QString& scopedId) const;
    // Refuses to turn off the last provider that can fill Home.
    Q_INVOKABLE bool setProviderShown(const QString& moduleId, bool shown);
    Q_INVOKABLE void showAllProviders();
    bool applyCachedPayload(const QJsonObject& payload, const ItemStateRead *read = nullptr);
    void loadCachedPayload();
    void refresh(const std::vector<LibraryItem>& libraries);
    void setLibrariesLoading(bool loading);
    // `complete` is false while accounts are late: more is to come.
    void publishLibraries(
        const std::vector<LibraryItem>& libraries, const QSet<QString>& unansweredAccounts, bool complete = true);
    void recordLibraryUse(const LibraryItem& library);
    void upsertResumeItem(MovieItem item, qint64 positionTicks);
    // Whether a state the source announced leaves Continue Watching and Next Up
    // as they are, so that they need not be fetched again.
    bool keepsPlaybackRows(const QString& itemId, const UserState& state) const;
    // Playback of an item ended here; its new state is about to be published.
    void notePlaybackStopped(const MovieItem& item, qint64 positionTicks, bool watched, const MovieItem& successor);
    void advanceNextUp(const MovieItem& completed, const MovieItem& successor);
    void refreshPlaybackRows();
    void invalidate(const std::function<bool(const QString&)>& isAvailable = {});
    void reset();

signals:
    void latestLibraryRowsChanged();
    void loadingChanged();
    void providerScopeChanged();

private:
    // Which rows list the item; what the rows show follows the ledger itself.
    void applyChange(const QString& itemId, const UserState& state, bool local);
    struct LatestLibrarySection {
        int order = 0;
        LibraryItem library;
        std::unique_ptr<MovieGridModel> model;
    };
    struct PendingLatestLibrarySection {
        int order = 0;
        LibraryItem library;
        std::vector<MovieItem> items;
    };
    QCoro::Task<void> refreshAsync(std::vector<LibraryItem> libraries, RequestGeneration::Token generation);
    QCoro::Task<std::vector<MovieItem>> fetchLatestLibraryItems(LibraryItem library);
    bool updateLatestLibraryRows(
        std::vector<PendingLatestLibrarySection> sections, const ItemStateRead *read = nullptr);
    using FeedItems = Async::Gathering<std::vector<MovieItem>>;
    // The rows as they stand while some have yet to answer.
    void showLatestSoFar(const std::vector<LibraryItem>& libraries, const FeedItems& latest, const ItemStateRead *read);
    // Adds the rows of accounts that have not listed their libraries.
    void keepUnansweredRows(std::vector<PendingLatestLibrarySection>& sections) const;
    bool answeredSince(const QSet<QString>& unansweredAccounts) const;
    bool knownLate() const
    {
        return m_unansweredLibraryAccounts && !m_unansweredLibraryAccounts->isEmpty();
    }
    int lateMs() const
    {
        return knownLate() ? Async::kKnownLateMs : Async::kLateMs;
    }
    QJsonObject shownPayload() const;
    friend struct HomeModelControllerTestAccess;
    QCoro::Task<void> loadCachedPayloadAsync();
    QString payloadCacheKey() const;
    // False when an empty Home was not saved because something did not answer.
    bool saveCachedPayload(bool feedsComplete);
    QCoro::Task<void> refreshPlaybackRowsAsync(RequestGeneration::Token generation);
    // Shows the row that has an answer, null for one that has none.
    void showPlaybackRows(std::vector<MovieItem> *resume, std::vector<MovieItem> *nextUp, const ItemStateRead *read);
    void reconcilePlaybackRows(
        std::vector<MovieItem>& resume, std::vector<MovieItem>& nextUp, const ItemStateRead *read);

    void updateProviderScope();
    void setHiddenProviderIds(QStringList moduleIds);
    void storeHiddenProviderIds(const QStringList& moduleIds);
    // Continue Watching and Next Up, each shown while the other or an account
    // is late, for as long as `current` holds.
    struct PlaybackFeeds {
        std::optional<std::vector<MovieItem>> resume;
        std::optional<std::vector<MovieItem>> nextUp;
        QSet<QString> resumeFailed;
        QSet<QString> nextUpFailed;
    };
    QCoro::Task<PlaybackFeeds> fetchPlaybackFeeds(
        std::function<bool()> current, std::shared_ptr<const ItemStateRead> read);
    DatabaseManager *m_database = nullptr;
    Catalog *m_api = nullptr;
    ItemStateLedger *m_ledger = nullptr;
    LibraryPrefetchController *m_prefetch = nullptr;
    SourceHub *m_sources = nullptr;
    SettingsController *m_settings = nullptr;
    SourceHub::HomeQuery m_homeQuery;
    QStringList m_hiddenProviderIds;
    QString m_providerScopeMessage;
    QString m_providerAccountScopeKey;
    HomeLibraryModel m_libraries;
    std::vector<LibraryItem> m_allLibraries;
    // The libraries Home builds rows from: all but hidden Home-only ones,
    // which have no other surface and so are not fetched at all.
    std::vector<LibraryItem> m_rowLibraries;
    std::vector<LibraryItem> rowLibraries(const std::vector<LibraryItem>& libraries) const;
    MovieGridModel m_resumeItems;
    MovieGridModel m_nextUpItems;
    std::vector<LatestLibrarySection> m_latestLibrarySections;
    RequestGeneration m_generation;
    RequestGeneration m_playbackRowsGeneration;
    RequestGeneration m_cacheGeneration;
    QHash<QString, MovieItem> m_optimisticNextUp;
    bool m_refreshInFlight = false;
    bool m_librariesLoading = false;
    // Accounts missing from the last library listing; unset while one runs.
    std::optional<QSet<QString>> m_unansweredLibraryAccounts = QSet<QString> {};
    QVariantMap m_failedRows;
    bool m_latestComplete = false;
    bool m_loaded = false;
    bool m_settled = false;
    // Home is saved once nothing it shows is still on its way.
    bool m_saveOwed = false;
    // Every row of the saved Home is in this one: it was read, or everyone has
    // answered since.
    bool m_holdsSaved = false;
    // Whose rows the last reading went without.
    QSet<QString> m_failedAccounts;
    bool m_networkResultsPublished = false;
    QStringList m_recentLibraryIds;
};

} // namespace Spool
