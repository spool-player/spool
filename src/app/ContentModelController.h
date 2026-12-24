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

class ContentModelController final : public QObject {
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
    Q_PROPERTY(int detailContextInitialIndex READ detailContextInitialIndex NOTIFY detailRowsChanged)
    Q_PROPERTY(bool personItemsBusy READ personItemsBusy NOTIFY personItemsChanged)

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
    MovieItem detailSeasonAt(int index) const
    {
        return m_detailSeasons.movieAt(index);
    }

    Q_INVOKABLE void loadDetailRows(
        const QString& itemId, const QString& itemType, const QString& seriesId = {}, const QString& seasonId = {});
    Q_INVOKABLE void loadItemDetail(const QString& itemId);
    Q_INVOKABLE void loadPersonItems(const QString& personId);
    Q_INVOKABLE void cancelDetailRequests();
    Q_INVOKABLE void cancelPersonRequests();
    Q_INVOKABLE QVariantMap detailMediaInfo(const QString& preferredAudioLanguage) const;
    Q_INVOKABLE QVariantMap mediaInfoForItem(const Spool::MovieItem& item, const QString& preferredAudioLanguage) const;
    Q_INVOKABLE void prepareLinkedItem(const QString& itemId, const QString& title, const QString& itemType,
        const QString& seriesId = {}, const QString& seriesName = {}, const QString& seasonId = {});
    void updateResumeTicks(const QString& itemId, qint64 positionTicks);
    void updateFavorite(const QString& itemId, bool favorite);
    void updatePlayed(const QString& itemId, bool played);
    // Fetches these items again where the open details page shows them.
    void refreshItems(const std::function<bool(const QString&)>& changed);
    void reset();

signals:
    void detailRowsChanged();
    void detailItemChanged();
    void personItemsChanged();
    void errorOccurred(const QString& message);

private:
    // A quiet refresh keeps what is on screen and says nothing when it fails.
    void fetchDetailItem(const QString& itemId, bool quiet);
    struct PersonItemSection {
        QString title;
        QString kind;
        std::unique_ptr<MovieGridModel> model;
    };

    void finishDetailRowLoad(RequestGeneration::Token generation);
    void clearDetailRows();
    void setPersonCredits(PersonCredits credits);
    void clearPersonItems();

    Catalog *m_api = nullptr;
    ItemStateLedger *m_ledger = nullptr;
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
    bool m_refreshAfterLoad = false;
    int m_detailContextInitialIndex = 0;
    RequestGeneration m_detailRowsGeneration;
    RequestGeneration m_detailItemGeneration;
    int m_detailRowsPending = 0;
    bool m_personItemsBusy = false;
    RequestGeneration m_personItemsGeneration;
};

} // namespace Spool
