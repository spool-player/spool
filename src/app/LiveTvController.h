#pragma once

#include "../common/RequestGeneration.h"
#include "../media/MediaTypes.h"
#include "../models/MovieGridModel.h"
#include "LiveTvGuideModel.h"

#include <QCoroTask>
#include <QObject>
#include <QTimer>
#include <QVariantList>

#include <functional>

namespace Spool {

class Catalog;
class LiveTvSource;

// Live TV for the shell: the lineup of one account, what is on now across
// all of them, the guide over that lineup, and channel zapping. Lineups are
// never merged across accounts; zapping walks the playing channel's own.
class LiveTvController final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList accounts READ accounts NOTIFY accountsChanged)
    Q_PROPERTY(QString accountId READ accountId WRITE setAccountId NOTIFY accountChanged)
    Q_PROPERTY(Spool::MovieGridModel *channels READ channels NOTIFY queryChanged)
    Q_PROPERTY(Spool::MovieGridModel *onNow READ onNow CONSTANT)
    Q_PROPERTY(Spool::LiveTvGuideModel *guide READ guide CONSTANT)
    Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
    Q_PROPERTY(bool loadFailed READ loadFailed NOTIFY loadErrorChanged)
    Q_PROPERTY(QString loadError READ loadError NOTIFY loadErrorChanged)
    Q_PROPERTY(bool favoritesOnly READ favoritesOnly WRITE setFavoritesOnly NOTIFY queryChanged)
    // The channel last asked for: the one being tuned, else the playing one.
    Q_PROPERTY(Spool::MovieItem targetChannel READ targetChannel NOTIFY targetChannelChanged)
    Q_PROPERTY(bool hasPrevious READ hasPrevious NOTIFY previousChannelChanged)
    Q_PROPERTY(Spool::MovieItem previousChannel READ previousChannel NOTIFY previousChannelChanged)
    Q_PROPERTY(QString pendingNumber READ pendingNumber NOTIFY pendingNumberChanged)
    // A channel key or number asked for a channel that is not in yet.
    Q_PROPERTY(bool waitingForChannels READ waitingForChannels NOTIFY waitingForChannelsChanged)
    // Where the account's guide data ends; 0 until known.
    Q_PROPERTY(qint64 guideEndMs READ guideEndMs NOTIFY guideRangeChanged)

public:
    static constexpr int kPageSize = 100;
    static constexpr int kMaximumChannels = 20000;
    // Each row is a full MovieItem, which a television's memory feels.
    static constexpr int kMaximumTelevisionChannels = 5000;
    static constexpr int kNumberEntryMs = 2000;
    // Channel up/down presses gather for this long, so only the channel the
    // viewer stops on is resolved.
    static constexpr int kZapSettleMs = 500;
    // How far ahead the banner asks for programmes, and when it asks again
    // after a failure or an answer without any.
    static constexpr qint64 kAiringAheadMs = 6 * 3600 * 1000LL;
    static constexpr qint64 kAiringRetryMs = 5 * 60 * 1000LL;
    static constexpr qint64 kAiringEmptyMs = 30 * 60 * 1000LL;

    struct Hooks {
        // The accounts offering Live TV, {id, name, server}, in order.
        std::function<QVariantList()> accounts;
        // The account a scoped item ID belongs to.
        std::function<QString(const QString&)> accountOf;
        // Tunes a channel item: one the viewer pressed, or a step from the
        // channel before it.
        std::function<void(const MovieItem&, bool pressed)> play;
        // A step away from this channel, which tunes a moment later.
        std::function<void(const QString& from)> stepped = {};
        int maximumChannels = kMaximumChannels;
    };

    LiveTvController(LiveTvSource *source, ItemStateLedger *ledger, Hooks hooks, Catalog *catalog = nullptr,
        QObject *parent = nullptr);

    QVariantList accounts() const
    {
        return m_accounts;
    }
    QString accountId() const
    {
        return m_accountId;
    }
    void setAccountId(const QString& accountId);
    MovieGridModel *channels()
    {
        return m_favoritesOnly ? &m_favorites : &m_channels;
    }
    MovieGridModel *onNow()
    {
        return &m_onNow;
    }
    LiveTvGuideModel *guide()
    {
        return &m_guide;
    }
    bool loading() const
    {
        return m_loading;
    }
    bool loadFailed() const
    {
        return !m_loadError.isEmpty();
    }
    QString loadError() const
    {
        return m_loadError;
    }
    bool favoritesOnly() const
    {
        return m_favoritesOnly;
    }
    void setFavoritesOnly(bool favoritesOnly);
    MovieItem targetChannel() const
    {
        return m_target.id.isEmpty() ? m_current : m_target;
    }
    QString pendingNumber() const
    {
        return m_pendingNumber;
    }
    bool waitingForChannels() const
    {
        return m_waitingForChannels;
    }
    qint64 guideEndMs() const
    {
        return m_guideEndMs;
    }

    // The account is gone, or someone else may be watching. Nothing of its
    // channels stays; what another account has on is left alone.
    void dropAccount(const QString& accountId);
    void dropOnNow(const QString& accountId);
    // Accounts and the lineup again, as after Live TV comes and goes.
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void refreshGuideRangeIfStale();
    // Whether the account a scoped ID belongs to offers Live TV now.
    Q_INVOKABLE bool offers(const QString& scopedId) const;
    Q_INVOKABLE Spool::MovieItem channelForProgramme(const Spool::MovieItem& programme) const;
    Q_INVOKABLE void refreshOnNow(int limit = 24);
    Q_INVOKABLE void playChannel(int row);
    Q_INVOKABLE void playChannelId(const QString& channelId);
    Q_INVOKABLE bool channelUp();
    Q_INVOKABLE bool channelDown();
    bool hasPrevious() const
    {
        return !m_previous.id.isEmpty();
    }
    MovieItem previousChannel() const
    {
        return m_previous;
    }
    Q_INVOKABLE bool lastChannel();
    // Channel number entry: digits gather until a pause or a unique match.
    Q_INVOKABLE void enterDigit(int digit, bool focusOnly = false);
    Q_INVOKABLE void enterSeparator();
    Q_INVOKABLE void cancelNumber();
    Q_INVOKABLE bool commitNumber();
    Q_INVOKABLE int rowOfChannel(const QString& channelId) const;
    // In the lineup, but not among the favourites on show.
    Q_INVOKABLE bool hiddenByFilter(const QString& channelId) const;

    // A programme sheet has its own request scope, independent of item pages.
    Q_INVOKABLE void requestProgramme(const QString& itemId);
    Q_INVOKABLE void cancelProgramme();

    // What started playing; a channel becomes the one zapping moves from.
    void notePlaying(const MovieItem& item);
    // Stop or Back: presses and digits still gathering tune nothing once the
    // viewer has left.
    void cancelPending();
    // The same once something else is on its way: that came after the presses.
    void dropPending();
    // Another channel is about to open for the presses so far.
    bool stepping() const
    {
        return m_zapTimer.isActive() || m_pendingZap;
    }

signals:
    void accountsChanged();
    void accountChanged();
    void loadingChanged();
    void loadErrorChanged();
    void loadErrorToast(const QString& message);
    // The same for a channel key or number, which needs its answer over the player.
    void keyFailed(const QString& message);
    void queryChanged();
    void targetChannelChanged();
    void previousChannelChanged();
    void pendingNumberChanged();
    void waitingForChannelsChanged();
    void numberNotFound(const QString& number);
    void guideRangeChanged();
    void programmeDetailsReady(const Spool::MovieItem& item, bool failed);
    void channelSelected(int row);

private:
    friend struct LiveTvModelsTestAccess;

    void loadAccount(const QString& accountId);
    void loadLineup();
    QCoro::Task<bool> readLineup(RequestGeneration::Token generation);
    void publishChannels(const std::vector<MovieItem>& page, bool first);
    void showChannels(const std::vector<MovieItem>& page, bool first);
    void showFavorite(int row);
    void ensureLineup();
    bool uniqueNumber() const;
    void loadGuideRange();
    void refreshAiring();
    void scheduleAiring(qint64 atMs);
    void stopAiring();
    bool zap(int step);
    bool takePendingZap();
    void dropPendingZap();
    void takeWaitingKeys();
    void updateWaiting();
    void setPrevious(const MovieItem& channel);
    void tune(const MovieItem& channel, bool pressed = false);
    void setTarget(const MovieItem& channel);
    void setLoading(bool loading);
    void setLoadError(const QString& message);
    void clearLoadError();

    LiveTvSource *m_source;
    ItemStateLedger *m_ledger;
    Hooks m_hooks;
    Catalog *m_catalog;
    RequestGeneration m_programmeGeneration;
    QVariantList m_accounts;
    QString m_accountId;
    MovieGridModel m_channels;
    MovieGridModel m_favorites { nullptr };
    MovieGridModel m_onNow;
    LiveTvGuideModel m_guide;
    RequestGeneration m_lineupGeneration;
    RequestGeneration m_onNowGeneration;
    RequestGeneration m_rangeGeneration;
    QElapsedTimer m_rangeAge;
    RequestGeneration m_airingGeneration;
    QString m_airingChannel;
    QTimer m_airingTimer;
    qint64 m_guideEndMs = 0;
    QString m_loadError;
    bool m_loading = false;
    // The rows that are there are not the whole lineup.
    bool m_incomplete = false;
    bool m_waitingForChannels = false;
    bool m_favoritesOnly = false;
    MovieItem m_current;
    MovieItem m_previous;
    bool m_focusOnly = false;
    QString m_pendingNumber;
    QTimer m_numberTimer;
    MovieItem m_target;
    QTimer m_zapTimer;
    // A zap asked for before the playing channel's lineup has loaded.
    int m_pendingZap = 0;
    // A step was about to tune when the next one had to wait for the lineup.
    bool m_stepHeld = false;
};

} // namespace Spool
