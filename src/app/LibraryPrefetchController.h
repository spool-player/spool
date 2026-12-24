#pragma once

#include "../common/RequestGeneration.h"
#include "../media/MediaTypes.h"
#include "../provider/Catalog.h"
#include "../provider/ItemStateLedger.h"

#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QTimer>

#include <optional>
#include <vector>

namespace Spool {

class ArtworkPrefetcher;

class LibraryPrefetchController final : public QObject, public ItemStateFollower {
    Q_OBJECT

public:
    enum class ImageKind { Poster, Landscape };

    LibraryPrefetchController(
        Catalog *catalog, ItemStateLedger *ledger, ArtworkPrefetcher *artwork = nullptr, QObject *parent = nullptr);

    void stop();
    void reset();
    void setPaused(bool paused);
    void setIdleDelayMs(int ms);
    void setStepDelayMs(int ms);
    void schedule(const std::vector<LibraryItem>& libraries, const QStringList& recentLibraryIds);
    std::optional<PagedMovieItems> cachedPage(const QString& cacheKey) const;
    void storePage(const QString& cacheKey, const PagedMovieItems& page);
    // Milliseconds since the cached page was stored, or -1 when absent.
    qint64 pageAgeMs(const QString& cacheKey) const;
    // Keeps the page to show at once but no longer counts it as fresh.
    void expirePage(const QString& cacheKey);
    void expirePages();
    // `retarget`: these are around where the view now is, in place of any
    // still waiting for where it was.
    void prefetchPosters(const std::vector<MovieItem>& items, int firstIndex = 0, int visibleCount = 12,
        ImageKind imageKind = ImageKind::Poster, bool retarget = false);

    void applyUserState(const QString& itemId, const UserState& state) override;
    void visitItems(const ItemVisitor& visit) const override;

private:
    struct PrefetchRequest {
        BrowseDescriptor descriptor;
        QString cacheKey;
        QString title;
    };

    bool hasPendingUncached() const;
    void startNext();

    Catalog *m_api = nullptr;
    ArtworkPrefetcher *m_artwork = nullptr;
    QTimer m_timer;
    RequestGeneration m_generation;
    int m_index = 0;
    bool m_active = false;
    bool m_paused = false;
    int m_idleDelayMs = 10000;
    int m_stepDelayMs = 2000;
    std::vector<PrefetchRequest> m_queue;
    QHash<QString, PagedMovieItems> m_pages;
    QHash<QString, qint64> m_pageStoredAtMs;
    QSet<QString> m_cachedKeys;
    int m_imagePrefetchAheadItems = 16;
};

} // namespace Spool
