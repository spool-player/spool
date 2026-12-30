#pragma once

#include "../common/RequestGeneration.h"
#include "../models/MovieGridModel.h"
#include "../provider/Catalog.h"

#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <functional>

#include <memory>
#include <vector>

namespace Spool {

class ItemStateLedger;
class LibraryPrefetchController;

class ContentModelController final : public QObject, public ItemStateFollower {
    Q_OBJECT
    Q_PROPERTY(Spool::MovieItem detailItem READ detailItem NOTIFY detailItemChanged)
    Q_PROPERTY(Spool::MovieGridModel *detailSeasons READ detailSeasons CONSTANT)
    Q_PROPERTY(Spool::MovieGridModel *detailSeasonOptions READ detailSeasonOptions CONSTANT)
    Q_PROPERTY(Spool::MovieGridModel *detailSimilarItems READ detailSimilarItems CONSTANT)
    Q_PROPERTY(Spool::MovieGridModel *detailTrailers READ detailTrailers CONSTANT)
    Q_PROPERTY(Spool::MovieGridModel *detailExtras READ detailExtras CONSTANT)
    Q_PROPERTY(Spool::MovieGridModel *linkedItems READ linkedItems CONSTANT)
    Q_PROPERTY(QVariantList personItemRows READ personItemRows NOTIFY personItemsChanged)
    Q_PROPERTY(bool detailRowsBusy READ detailRowsBusy NOTIFY detailRowsChanged)
    Q_PROPERTY(bool detailItemBusy READ detailItemBusy NOTIFY detailItemChanged)
    Q_PROPERTY(QString episodePlayLabel MEMBER m_episodePlayLabel NOTIFY detailRowsChanged)
    Q_PROPERTY(int detailContextInitialIndex READ detailContextInitialIndex NOTIFY detailRowsChanged)
    // How many titles the opened collection or album has, loaded or not. 0 while unknown.
    Q_PROPERTY(int detailContextTotal MEMBER m_detailContextTotal NOTIFY detailRowsChanged)
    Q_PROPERTY(bool personItemsBusy READ personItemsBusy NOTIFY personItemsChanged)
    Q_PROPERTY(QString personItemsError MEMBER m_personItemsError NOTIFY personItemsChanged)

public:
    ContentModelController(
        Catalog *catalog, ItemStateLedger *ledger, LibraryPrefetchController *prefetch, QObject *parent = nullptr);

    MovieGridModel *detailSeasons()
    {
        return &m_detailSeasons;
    }
    MovieGridModel *detailSeasonOptions()
    {
        return &m_detailSeasonOptions;
    }
    MovieGridModel *detailSimilarItems()
    {
        return &m_detailSimilarItems;
    }
    MovieGridModel *detailTrailers()
    {
        return &m_detailTrailers;
    }
    MovieGridModel *detailExtras()
    {
        return &m_detailExtras;
    }
    QVariantList personItemRows() const;
    MovieGridModel *linkedItems()
    {
        return &m_linkedItems;
    }
    bool detailRowsBusy() const
    {
        return m_detailRowsBusy;
    }
    bool detailItemBusy() const
    {
        return m_detailItemBusy;
    }
    int detailContextInitialIndex() const
    {
        return m_detailContextInitialIndex;
    }
    bool personItemsBusy() const
    {
        return m_personItemsBusy;
    }
    MovieItem detailItem() const
    {
        return m_detailItem;
    }
    std::optional<QString> detailNextCursor() const
    {
        return m_detailNextCursor;
    }
    MovieItem detailSeasonAt(int index) const
    {
        return m_detailSeasons.movieAt(index);
    }

    Q_INVOKABLE void loadDetailRows(
        const QString& itemId, const QString& itemType, const QString& seriesId = {}, const QString& seasonId = {});
    // Row `index` of detailSeasons is on screen: loads the next page once that nears the last row.
    Q_INVOKABLE void loadDetailRowsNear(int index);
    // Reads on for a title that stood at `index`, up to a page past it. False
    // when no more is to come.
    Q_INVOKABLE bool loadDetailRowsPast(int index);
    Q_INVOKABLE void loadItemDetail(const QString& itemId);
    Q_INVOKABLE void loadPersonItems(const QString& personId);
    Q_INVOKABLE void cancelDetailRequests();
    Q_INVOKABLE void cancelPersonRequests();
    Q_INVOKABLE QVariantMap detailMediaInfo(const QString& preferredAudioLanguage) const;
    Q_INVOKABLE QVariantMap mediaInfoForItem(const Spool::MovieItem& item, const QString& preferredAudioLanguage) const;
    Q_INVOKABLE void prepareLinkedItem(const QString& itemId, const QString& title, const QString& itemType,
        const QString& seriesId = {}, const QString& seriesName = {}, const QString& seasonId = {});
    // Sources changed something, and have answered for these items. The open one
    // is fetched whole: its title may have changed too.
    void refreshItems(const QStringList& itemIds);
    void reset();

signals:
    void detailRowsChanged();
    void detailItemChanged();
    void movieDetailsLoaded(const QString& itemId);
    void personItemsChanged();
    void errorOccurred(const QString& message);
    // These loaded while sources changed something, and can be older than that.
    void loadedDuringChange(const QStringList& itemIds);

private:
    // The open item and its cached copies; the lists follow the ledger themselves.
    void applyUserState(const QString& itemId, const UserState& state) override;
    void visitItems(const ItemVisitor& visit) const override;
    // A quiet refresh keeps what is on screen and says nothing when it fails.
    void fetchDetailItem(const QString& itemId, bool quiet);
    struct PersonItemSection {
        // Names the row to the way back, whatever else comes and goes.
        QString key;
        QString title;
        QString kind;
        std::unique_ptr<MovieGridModel> model;
    };

    void finishDetailRowLoad(RequestGeneration::Token generation);
    void setDetailPage(const PagedMovieItems& page, bool append);
    void clearDetailRows();
    void setPersonCredits(PersonCredits credits);
    void clearPersonItems();

    Catalog *m_api = nullptr;
    LibraryPrefetchController *m_prefetch = nullptr;
    MovieGridModel m_detailSeasons;
    MovieGridModel m_detailSeasonOptions;
    MovieGridModel m_detailSimilarItems;
    MovieGridModel m_detailTrailers;
    MovieGridModel m_detailExtras;
    QStringList m_detailRowsKey;
    bool m_detailRowsFailed = false;
    std::vector<PersonItemSection> m_personItemSections;
    MovieGridModel m_linkedItems;
    MovieItem m_detailItem;
    // Recently fetched details, shown at once when an item is reopened while
    // the fresh copy loads. Small: a browsing session revisits a handful.
    QHash<QString, MovieItem> m_detailCache;
    bool m_detailItemBusy = false;
    bool m_detailRowsBusy = false;
    bool m_changedWhileLoading = false;
    // The collection or album in detailSeasons, and where its next page starts.
    BrowseDescriptor m_detailListing;
    std::optional<QString> m_detailNextCursor;
    bool m_detailPageBusy = false;
    int m_detailContextTotal = 0;
    QString m_episodePlayLabel;
    int m_detailContextInitialIndex = 0;
    RequestGeneration m_detailRowsGeneration;
    RequestGeneration m_detailItemGeneration;
    int m_detailRowsPending = 0;
    bool m_personItemsBusy = false;
    // Why a person's titles did not load, for the page to say.
    QString m_personItemsError;
    RequestGeneration m_personItemsGeneration;
};

} // namespace Spool
