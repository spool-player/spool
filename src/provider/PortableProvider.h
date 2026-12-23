#pragma once

#include "ArtworkSource.h"
#include "Catalog.h"
#include "DownloadSource.h"
#include "LiveTvSource.h"
#include "PlaybackSource.h"
#include "Provider.h"
#include "SearchSource.h"
#include "UserItemStateSink.h"

#include "ProviderMediaPage.h"
#include <QFuture>
#include <QHash>

namespace Spool {

class ProviderRegistry;

// One account on a JavaScript provider, seen as native interfaces. Listing
// and details are decoded on the provider's worker; artwork templates and
// per-playback preview descriptors draw without calling back into JS.
class PortableProvider final : public Provider,
                               public Catalog,
                               public SearchSource,
                               public UserItemStateSink,
                               public ArtworkSource,
                               public DownloadSource,
                               public LiveTvSource {
    Q_OBJECT

public:
    // `description` is the source's describe() result.
    PortableProvider(ProviderRegistry *registry, QString accountId, QString label, Capabilities capabilities,
        const QVariantMap& description, QObject *parent = nullptr);
    ~PortableProvider() override;
    void setCapabilities(Capabilities capabilities);

    QString id() const override
    {
        return m_accountId;
    }
    QString displayName() const override
    {
        return m_label;
    }
    Capabilities capabilities() const override
    {
        return m_capabilities;
    }
    PlaybackSource *playback() override;
    Catalog *catalog() override
    {
        return this;
    }
    ArtworkSource *artwork() override
    {
        return this;
    }
    SearchSource *search() override
    {
        return m_capabilities.testFlag(Search) ? this : nullptr;
    }
    UserItemStateSink *itemState() override
    {
        return this;
    }
    DownloadSource *downloads() override
    {
        return m_capabilities.testFlag(Downloads) ? this : nullptr;
    }
    LiveTvSource *liveTv() override
    {
        return m_capabilities.testFlag(LiveTv) ? this : nullptr;
    }
    QCoro::Task<PagedMovieItems> fetchChannels(
        QString accountId, int offset, int limit, LiveTvChannelQuery query, QString scope = {}) override;
    QCoro::Task<std::vector<LiveProgramme>> fetchGuide(
        QStringList channelIds, qint64 startMs, qint64 endMs, QString scope = {}) override;
    QCoro::Task<std::vector<MovieItem>> fetchOnNow(int limit = 24) override;
    QCoro::Task<LiveGuideRange> fetchGuideRange(QString accountId) override;
    void cancelLiveTvRequests(const QString& scope) override;
    QCoro::Task<DownloadPlan> negotiateDownload(DownloadRequest request, QString scope) override;
    QCoro::Task<void> releaseDownload(QVariantMap cleanup) override;
    bool ready() const override
    {
        return true;
    }

    bool signedIn() const override
    {
        return true;
    }
    QString libraryScopeKey() const override
    {
        return m_accountId;
    }
    QCoro::Task<PagedMovieItems> fetchBrowsePage(BrowseDescriptor descriptor, int startIndex, int limit,
        QVariantMap queryOptions, std::optional<QString> cursor, QString scope = {}) override;
    void cancelBrowseJump(const BrowseDescriptor& descriptor, int startIndex) override;
    QCoro::Task<MovieItem> fetchItemDetails(QString itemId, QString scope = {}) override;
    QCoro::Task<std::vector<MovieItem>> fetchSeasons(QString seriesId, QString scope = {}) override;
    QCoro::Task<std::vector<MovieItem>> fetchEpisodes(
        QString seriesId, QString seasonId = {}, QString scope = {}) override;
    QCoro::Task<std::vector<MovieItem>> fetchResumeItems(int limit = 24) override;
    QCoro::Task<std::vector<MovieItem>> fetchNextUpEpisodes(int limit = 24) override;
    QCoro::Task<std::vector<MovieItem>> fetchLatestItems(QString parentId = {}, int limit = 24) override;
    QCoro::Task<std::vector<MovieItem>> fetchSimilarItems(QString itemId, int limit = 24, QString scope = {}) override;
    QCoro::Task<std::vector<MovieItem>> fetchRelatedMedia(QString itemId, QString kind, QString scope = {}) override;
    QCoro::Task<PersonCredits> fetchItemsByPerson(
        QString personId, int maximumItems = 4000, QString scope = {}) override;
    QCoro::Task<std::vector<LibraryItem>> fetchLibraries() override;
    QCoro::Task<QVariantMap> fetchLibraryFilterOptions(QString libraryId, QString collectionType = {}) override;
    QCoro::Task<std::vector<BrowseIndexEntry>> fetchBrowseIndex(
        BrowseDescriptor descriptor, QVariantMap queryOptions, QString scope = {}) override;
    QCoro::Task<std::vector<MovieItem>> fetchItemsByIds(QStringList itemIds) override;

    QCoro::Task<std::vector<MovieItem>> searchItems(QString searchTerm, int limit = 80) override;
    QCoro::Task<std::vector<MovieItem>> searchItemsInScope(QString searchTerm, int limit, QString scope) override;
    QCoro::Task<std::vector<MovieItem>> fetchSearchSuggestions(int limit = 20) override;

    QCoro::Task<void> setItemFavorite(QString itemId, bool favorite) override;
    QCoro::Task<void> setItemPlayed(QString itemId, bool played) override;
    QCoro::Task<void> setItemPlaybackPosition(QString itemId, qint64 positionTicks) override;
    // Oldest first, at most MaximumPastPlays; one result per play, in order.
    // An older source throws unsupported_operation.
    static constexpr qsizetype MaximumPastPlays = 50;
    QCoro::Task<std::vector<PastPlayResult>> recordPastPlays(std::vector<PastPlay> plays);

    QString imageUrl(const ImageRequest& request) const override;
    // With the source's artwork headers, for an address imageUrl() gave that
    // this account may reach.
    ImageResource resolveImage(const QUrl& url) const override;

    // Group playback and anything else a provider exposes by name.
    QCoro::Task<QVariantMap> call(QString operation, QVariantMap arguments = {});
    // Quality ceiling and decodable codecs, merged into every resolve call.
    void setPlaybackContext(QVariantMap context);
    // SourceHub supplies one account-filtered immutable snapshot per revision.
    void setPlaybackQueueContext(QVariantMap snapshot, int index);

private:
    class Playback;
    // `unsupported`, when given, is set if the source has no such operation.
    QCoro::Task<ProviderMediaPage> listPage(QString operation, QVariantMap arguments, int limit,
        std::optional<QString> cursor, QString scope = {}, bool *unsupported = nullptr);
    QCoro::Task<std::vector<MovieItem>> list(QString operation, QVariantMap arguments, std::optional<int> limit,
        QString scope = {}, bool *unsupported = nullptr);

    ProviderRegistry *m_registry;
    QString m_accountId;
    QString m_label;
    Capabilities m_capabilities;
    QString m_artworkTemplate;
    QByteArray m_artworkHeaders;
    QVariantMap m_playbackContext;
    QVariantMap m_queueSnapshot;
    int m_queueIndex = -1;
    QFuture<void> m_itemsTail;
    Playback *m_playback = nullptr;
    // Raw ID to collection type of the last listing's Home-only libraries.
    QHash<QString, QString> m_homeOnlyLibraries;
};

} // namespace Spool
