#include "SourceHub.h"

#include "../cache/DatabaseManager.h"
#include "../common/AsyncTask.h"
#include "../common/Gathering.h"
#include "../common/UserErrorFormatter.h"
#include "ItemStateLedger.h"
#include "PortableProvider.h"
#include "ProviderRegistry.h"
#include "ScriptBridge.h"
#include <QJsonDocument>
#include <QJsonObject>

#include <QCborArray>
#include <QCoroSignal>
#include <QCoroTimer>
#include <QDateTime>
#include <QDebug>
#include <QDesktopServices>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>
#include <QUrlQuery>
#include <QUuid>

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace Spool {

namespace {
    constexpr qsizetype kPrefix = 8;
    // Accounts joining or changing in a burst are announced once, this long after the last.
    constexpr int kSettleMs = 150;

    // The titles on this device: always there, and no word of any server.
    constexpr QLatin1String kDownloadsAccount("spool-downloads");

    QString prefixOf(const QString& accountId)
    {
        return ProviderRegistry::accountScope(accountId);
    }

    void orderSeasons(std::vector<MovieItem>& items)
    {
        // Preserve the source's order within each run.
        auto extras = std::stable_partition(
            items.begin(), items.end(), [](const MovieItem& item) { return item.seasonNumber > 0; });
        std::stable_partition(extras, items.end(), [](const MovieItem& item) { return item.seasonNumber < 0; });
    }

    // Round-robin, so every account is represented near the top of a row.
    std::vector<MovieItem> interleave(std::vector<std::vector<MovieItem>> lists, int limit)
    {
        std::vector<MovieItem> merged;
        for (size_t row = 0; merged.size() < size_t(limit); ++row) {
            bool any = false;
            for (auto& list : lists) {
                if (row < list.size() && merged.size() < size_t(limit)) {
                    merged.push_back(std::move(list[row]));
                    any = true;
                }
            }
            if (!any)
                break;
        }
        return merged;
    }

    QString sourceDisplayName(const QString& name, const QString& address, const QString& provider)
    {
        const QString trimmed = name.trimmed();
        // Default service names and container/host IDs tell people less than
        // the address. Keep descriptive user-chosen names unchanged.
        static const QRegularExpression generic(
            QStringLiteral("^(?:media|server|media[ _-]*server|jellyfin(?:[ _-]*server)?|"
                           "emby(?:[ _-]*server)?|plex(?:[ _-]*media)?(?:[ _-]*server)?|localhost|default)$"),
            QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression machine(
            QStringLiteral("^(?:[0-9a-f]{10,64}|[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}|[0-9]{6,})$"),
            QRegularExpression::CaseInsensitiveOption);
        if (!address.isEmpty()
            && (trimmed.isEmpty() || generic.match(trimmed).hasMatch() || machine.match(trimmed).hasMatch()))
            return address;
        return trimmed.isEmpty() ? provider : trimmed;
    }

    // Case, accents and punctuation folded away: "Amélie" finds "amelie!".
    QString folded(const QString& text)
    {
        const QString decomposed = text.normalized(QString::NormalizationForm_KD);
        QString out;
        out.reserve(decomposed.size());
        for (const QChar c : decomposed) {
            if (c.isLetterOrNumber())
                out += c.toCaseFolded();
            else if (c.category() != QChar::Mark_NonSpacing && !out.isEmpty() && !out.endsWith(QLatin1Char(' ')))
                out += QLatin1Char(' ');
        }
        return out.trimmed();
    }

    // Lower is closer: the whole title, its start, the start of each word,
    // anywhere in it, or matched by the server on something else.
    int matchRank(const QString& title, const QString& query)
    {
        static const QStringList articles { QStringLiteral("the "), QStringLiteral("a "), QStringLiteral("an ") };
        if (query.isEmpty() || title.isEmpty())
            return 4;
        QString bare = title;
        for (const QString& article : articles) {
            if (bare.startsWith(article) && !query.startsWith(article)) {
                bare = bare.mid(article.size());
                break;
            }
        }
        if (bare == query)
            return 0;
        if (bare.startsWith(query))
            return 1;
        const QStringList words = bare.split(QLatin1Char(' '));
        const QStringList wanted = query.split(QLatin1Char(' '));
        const bool everyWord = std::all_of(wanted.begin(), wanted.end(), [&](const QString& part) {
            return std::any_of(words.begin(), words.end(), [&](const QString& word) { return word.startsWith(part); });
        });
        if (everyWord)
            return 2;
        return bare.contains(query) ? 3 : 4;
    }

    // How long a person's page waits for what the other servers have of them.
    constexpr int kPersonElsewhereMs = 4000;

    int itemRank(const MovieItem& item, const QString& query)
    {
        int rank = matchRank(folded(item.title), query);
        // An episode of the show asked for is a good answer, just not as
        // good as one whose own title matches.
        if (rank > 0 && !item.seriesName.isEmpty())
            rank = std::min(rank, matchRank(folded(item.seriesName), query) + 2);
        return std::min(rank, 4);
    }

    // The resource of a picture fetched with an account's headers says which
    // picture, not where it is. Any QML can write one, and with an address in
    // it could send the headers anywhere on the account's servers; this way
    // only the source's own template makes the address.
    constexpr auto pictureEncoding = QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals;

    QString pictureResource(const ArtworkSource::ImageRequest& request)
    {
        const QCborArray fields { request.itemId, request.tag, request.imageType, request.maxWidth, request.fillWidth,
            request.fillHeight, request.format, request.quality };
        return QString::fromLatin1(QCborValue(fields).toCbor().toBase64(pictureEncoding));
    }

    // Empty, and so without an address, for anything else.
    ArtworkSource::ImageRequest pictureRequest(const QString& resource)
    {
        const QCborArray fields
            = QCborValue::fromCbor(QByteArray::fromBase64(resource.toLatin1(), pictureEncoding)).toArray();
        const auto number = [&](qsizetype index) { return static_cast<int>(fields.at(index).toInteger()); };
        return { fields.at(0).toString(), fields.at(1).toString(), fields.at(2).toString(), number(3), number(4),
            number(5), fields.at(6).toString(), number(7) };
    }

    // An account Home may draw from: switched on, signed in and not leaving.
    bool homeEligible(const QVariantMap& account)
    {
        return account.value(QStringLiteral("enabled")).toBool() && !account.value(QStringLiteral("locked")).toBool()
            && !account.value(QStringLiteral("needsSignIn")).toBool()
            && !account.value(QStringLiteral("removing")).toBool();
    }
} // namespace

// Follows the ledger, since a later answer or a retry merges these rows again.
struct SourceHub::SearchRun final : ItemStateFollower {
    using ItemStateFollower::ItemStateFollower;

    void applyUserState(const QString& itemId, const UserState& state) override
    {
        for (auto& rows : found) {
            for (MovieItem& item : rows)
                setItemUserState(item, itemId, state);
        }
    }
    void visitItems(const ItemVisitor& visit) const override
    {
        for (const auto& rows : found)
            std::for_each(rows.cbegin(), rows.cend(), visit);
    }

    std::vector<SearchTarget> plan;
    std::vector<std::vector<MovieItem>> found;
    QString query;
    QString kind;
    QString scope;
    int providerLimit = 0;
    int limit = 0;
    quint64 serial = 0;
    SearchUpdate update;
    QSet<QString> unanswered;
    QSet<size_t> unansweredSlots;
    QMap<QString, int> atLimit;
    bool moreEpisodes = false;
    QSet<size_t> answeredSlots;
    QString rowKind;
    bool answered = false;

    // Rank before merging: the best answer wins deterministically and keeps
    // its account-scoped activation and artwork identities intact. The other
    // copies of a merged title land in `alternates`, keyed by every member,
    // best-ranked first.
    std::vector<MovieItem> merged(QHash<QString, QStringList> *alternates = nullptr) const
    {
        struct Ranked {
            int rank;
            size_t position;
            size_t target;
            const MovieItem *item;
        };
        std::vector<Ranked> ranked;
        QSet<QString> seen;
        for (size_t slot = 0; slot < found.size(); ++slot) {
            const size_t target = slot / 2;
            for (size_t position = 0; position < found[slot].size(); ++position) {
                const MovieItem& item = found[slot][position];
                if (item.id.isEmpty() || (!kind.isEmpty() && item.itemType.compare(kind, Qt::CaseInsensitive) != 0))
                    continue;
                const QString key = plan[target].server + QLatin1Char('\n') + SourceHub::rawId(item.id);
                if (seen.contains(key))
                    continue;
                seen.insert(key);
                ranked.push_back({ itemRank(item, query), position, target, &item });
            }
        }
        // Among answers as close to the query, one that can be played comes
        // before one that only describes the title.
        std::stable_sort(ranked.begin(), ranked.end(), [](const Ranked& a, const Ranked& b) {
            const bool aLookup = !a.item->playable;
            const bool bLookup = !b.item->playable;
            return std::tie(a.rank, aLookup, a.position, a.target) < std::tie(b.rank, bLookup, b.position, b.target);
        });
        struct Identity {
            size_t winner;
            QString type;
            QHash<QString, QString> ids;
            QSet<QString> titles;
            std::vector<size_t> members;
            size_t shown = 0;
        };
        const auto normalizeId = [](const QString& name, QString value) {
            value = value.trimmed();
            if (name == QStringLiteral("imdb") || name == QStringLiteral("tmdb") || name == QStringLiteral("tvdb")) {
                value = value.toLower();
                if (value.startsWith(name + QStringLiteral("://")))
                    value.remove(0, name.size() + 3);
                value = value.section(QLatin1Char('?'), 0, 0).section(QLatin1Char('#'), 0, 0);
                if (value.endsWith(QLatin1Char('/')))
                    value.chop(1);
                if (value.startsWith(QStringLiteral("https://")) || value.startsWith(QStringLiteral("http://"))) {
                    const QUrl url(value);
                    const QString host = url.host();
                    const bool recognized
                        = (name == QStringLiteral("imdb")
                              && (host == QStringLiteral("imdb.com") || host == QStringLiteral("www.imdb.com")))
                        || (name == QStringLiteral("tmdb")
                            && (host == QStringLiteral("themoviedb.org")
                                || host == QStringLiteral("www.themoviedb.org")))
                        || (name == QStringLiteral("tvdb")
                            && (host == QStringLiteral("thetvdb.com") || host == QStringLiteral("www.thetvdb.com")));
                    if (recognized)
                        value = url.path().section(QLatin1Char('/'), -1);
                }
                static const QRegularExpression imdb(QStringLiteral("^tt[0-9]+$"));
                static const QRegularExpression numeric(QStringLiteral("^[0-9]+$"));
                if (name == QStringLiteral("imdb"))
                    return imdb.match(value).hasMatch() ? value : QString();
                if (!numeric.match(value).hasMatch())
                    return QString();
                while (value.size() > 1 && value.front() == QLatin1Char('0'))
                    value.remove(0, 1);
                if (value == QStringLiteral("0"))
                    return QString();
            }
            return value;
        };
        std::vector<Identity> identities;
        identities.reserve(ranked.size());
        using Key = std::pair<QString, QString>; // empty namespace for title and year
        QMultiHash<Key, size_t> byKey;
        for (size_t index = 0; index < ranked.size(); ++index) {
            const MovieItem& item = *ranked[index].item;
            Identity candidate { index, item.itemType.toCaseFolded(), {}, {}, { index } };
            // A file holding E01-E02 keeps E01's IDs but is not another copy of E01.
            if (item.episodeNumberEnd > item.episodeNumber)
                candidate.type += QLatin1Char('-') + QString::number(item.episodeNumberEnd - item.episodeNumber);
            const auto addId = [&](const QString& name, const QString& value) {
                const QString key = name.trimmed().toCaseFolded();
                const QString id = normalizeId(key, value);
                if (!key.isEmpty() && !id.isEmpty())
                    candidate.ids.insert(key, id);
            };
            for (auto id = item.externalIds.cbegin(); id != item.externalIds.cend(); ++id)
                addId(id.key(), id.value().toString());
            if (!candidate.ids.contains(QStringLiteral("imdb")))
                addId(QStringLiteral("imdb"), item.imdbId);
            if (!candidate.ids.contains(QStringLiteral("tmdb")))
                addId(QStringLiteral("tmdb"), item.tmdbId);
            // Episode/season names are not identities ("Pilot", "Season 1").
            // Unknown years likewise cannot distinguish remakes reliably.
            if ((candidate.type == QStringLiteral("movie") || candidate.type == QStringLiteral("series"))
                && item.year > 0 && !item.title.isEmpty())
                candidate.titles.insert(item.title.toCaseFolded() + QLatin1Char('\n') + QString::number(item.year));
            const auto keys = [&](auto visit) {
                for (auto [name, id] : std::as_const(candidate.ids).asKeyValueRange())
                    visit(Key { name, id });
                for (const auto& title : std::as_const(candidate.titles))
                    visit(Key { {}, title });
            };
            // A joined group may add keys that connect an earlier one. Keep the
            // original order when two groups share a title but disagree on IDs.
            for (;;) {
                size_t match = identities.size();
                keys([&](const Key& key) {
                    for (size_t pos : byKey.values(key)) {
                        const auto& other = identities[pos];
                        if (pos >= match || other.members.empty() || other.type != candidate.type)
                            continue;
                        bool conflict = false;
                        for (auto [name, id] : std::as_const(candidate.ids).asKeyValueRange())
                            conflict |= other.ids.value(name, id) != id;
                        if (!conflict)
                            match = pos;
                    }
                });
                if (match == identities.size())
                    break;
                auto& previous = identities[match];
                candidate.winner = std::min(candidate.winner, previous.winner);
                candidate.ids.insert(previous.ids);
                candidate.titles.unite(previous.titles);
                candidate.members.insert(candidate.members.end(), previous.members.begin(), previous.members.end());
                previous.members.clear();
            }
            keys([&](const Key& key) { byKey.insert(key, identities.size()); });
            identities.push_back(std::move(candidate));
        }
        std::erase_if(identities, [](const Identity& group) { return group.members.empty(); });
        // A merged title keeps its best member's place, but is shown and
        // played by default from a copy that can play: lookups come last.
        const auto lookupLast = [&](size_t a, size_t b) {
            return std::make_pair(!ranked[a].item->playable, a) < std::make_pair(!ranked[b].item->playable, b);
        };
        for (Identity& identity : identities) {
            std::sort(identity.members.begin(), identity.members.end(), lookupLast);
            identity.shown = identity.members.front();
        }
        std::sort(identities.begin(), identities.end(),
            [](const Identity& a, const Identity& b) { return a.winner < b.winner; });
        std::vector<MovieItem> items;
        items.reserve(std::min(identities.size(), size_t(limit)));
        for (const Identity& identity : identities) {
            if (!update && items.size() >= size_t(limit))
                break;
            items.push_back(*ranked[identity.shown].item);
            if (!alternates || identity.members.size() < 2)
                continue;
            QStringList ids;
            for (size_t member : identity.members)
                ids.append(ranked[member].item->id);
            for (const QString& id : std::as_const(ids))
                alternates->insert(id, ids);
        }
        return items;
    }
};

class SourceHub::Playback final : public PlaybackSource {
public:
    explicit Playback(SourceHub *hub)
        : PlaybackSource(hub)
        , m_hub(hub)
    {
    }

    PlaybackSource *active() const
    {
        Provider *provider = m_hub->source(m_account);
        return provider ? provider->playback() : nullptr;
    }
    QByteArray mediaRequestHeaders() const override
    {
        return active() ? active()->mediaRequestHeaders() : QByteArray();
    }
    QUrl mediaOrigin() const override
    {
        return active() ? active()->mediaOrigin() : QUrl();
    }
    QVariantMap playbackNetworkProfile() const override
    {
        return active() ? active()->playbackNetworkProfile() : QVariantMap();
    }
    void updatePlaybackNetworkProfile(const QUrl& origin, const QVariantMap& metrics) override
    {
        if (PlaybackSource *playback = active()) {
            const LinkEstimate before = m_hub->m_registry->linkEstimate(m_account);
            QVariantMap sample = metrics;
            // Beside Spool's own download a film that waits has only part of the line.
            if (m_hub->m_transfers > 0)
                sample.remove(QStringLiteral("starved-bits-per-second"));
            playback->updatePlaybackNetworkProfile(origin, sample);
            m_hub->linkChanged(m_account, before);
        }
    }
    bool signedIn() const override
    {
        return m_hub->signedIn();
    }
    PlaybackSource *reportingContext(const QString& itemId) override
    {
        return sourceFor(itemId);
    }

    // Media requests, credentials and quality control follow this account.
    void point(const QString& account)
    {
        Provider *provider = m_hub->source(account);
        PlaybackSource *playback = provider ? provider->playback() : nullptr;
        if (!playback)
            return;
        if (account != m_account || playback != m_source) {
            if (m_source)
                disconnect(m_source, nullptr, this, nullptr);
            m_account = account;
            m_source = playback;
            connect(playback, &PlaybackSource::credentialsChanged, this, &PlaybackSource::credentialsChanged);
        }
        m_hub->m_playbackAccount = account;
        emit m_hub->streamingQualityChanged();
    }
    void clear(const QString& account)
    {
        if (m_account != account)
            return;
        if (m_source)
            disconnect(m_source, nullptr, this, nullptr);
        m_account.clear();
        m_source.clear();
    }

    QCoro::Task<PlaybackSession> resolvePlayback(
        MovieItem item, bool forceTranscode, bool autoAdvance, StreamChoice streams) override
    {
        const QString account = m_hub->accountOf(item.id);
        const QPointer<Provider> provider(m_hub->owner(item.id));
        PlaybackSource *playback = provider ? provider->playback() : nullptr;
        if (!playback)
            throw std::runtime_error("source_unavailable");
        const QPointer<Playback> self(this);
        const QPointer<SourceHub> hub(m_hub);
        const QPointer<PlaybackSource> owner(playback);
        const quint64 generation = ++m_resolveGeneration;
        const auto current = [&] {
            return self && hub && owner && provider && generation == m_resolveGeneration
                && hub->source(account) == provider;
        };
        point(account);
        if (!current())
            throw std::runtime_error("source_changed");
        const SeriesTrackScope scope = m_hub->seriesTrackScope(item);
        // A caller without a track negotiation may still supply the full list.
        if (item.mediaSources.size() > 1) {
            const auto file = item.mediaSources.at(m_hub->versions(item).first());
            item.resumeTicks = m_hub->startIn(item, file.runtimeTicks);
            item.mediaSources = { file };
            if (file.runtimeTicks > 0)
                item.runtimeTicks = file.runtimeTicks;
        }
        item.id = rawId(item.id);
        item.seriesId = rawId(item.seriesId);
        item.seasonId = rawId(item.seasonId);
        item.albumId = rawId(item.albumId);
        if (!current())
            throw std::runtime_error("source_changed");
        m_hub->pushPlaybackContext();
        if (!current())
            throw std::runtime_error("source_changed");
        // A source learns its media origin from the plays it resolves. Before
        // the first of a session, the last one it played from stands in. Either
        // is named only if it is an origin the account was approved to reach:
        // the last file may have come from a host the next one will not.
        QUrl wanted = playback->mediaOrigin();
        if (wanted.isEmpty())
            wanted = m_hub->m_registry->lastPlaybackOrigin(account);
        else if (!m_hub->m_registry->accountOriginAllowed(account, wanted))
            wanted.clear();
        emit mediaOriginWanted(wanted, item.itemType);
        PlaybackSession session
            = co_await playback->resolvePlayback(std::move(item), forceTranscode, autoAdvance, std::move(streams));
        // What a film here needs decides whether a low estimate is worth measuring again.
        if (hub && session.sourceBitrate > 0)
            hub->m_registry->updateLinkEstimate(
                account, {}, [&](LinkEstimate& link, qint64 now) { return link.want(session.sourceBitrate, now); });
        if (!current() || hub->m_playbackAccount != account) {
            // A newer play, perhaps on another account, superseded this one.
            // A live stream it opened on the server holds a tuner until its
            // stop report closes it.
            if (session.live && owner) {
                qInfo() << "live tv: closing a live stream a newer play superseded";
                try {
                    co_await owner->reportPlaybackStopped(session, 0, false, 1.0);
                } catch (const std::exception& error) {
                    qInfo() << "live tv: closing a superseded live stream failed:" << error.what();
                }
            }
            throw std::runtime_error("source_changed");
        }
        session.seriesTrackScope = scope;
        session.itemId = scoped(account, session.itemId);
        auto& entry = hub->m_entries[prefixOf(account)];
        entry.playbackPreviews.clear();
        auto& preview = session.trickplay;
        QString resource = preview.format == QLatin1String("bif") ? preview.url : preview.urlTemplate;
        QString first = resource;
        first.replace(QLatin1String("{index}"), QStringLiteral("0"));
        QString next = resource;
        next.replace(QLatin1String("{index}"), QStringLiteral("1"));
        const QUrl firstUrl(first, QUrl::StrictMode);
        const QUrl nextUrl(next, QUrl::StrictMode);
        const auto origin
            = [](const QUrl& url) { return url.adjusted(QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment); };
        if (resource.isEmpty() || !firstUrl.isValid() || !nextUrl.isValid()
            || (firstUrl.scheme() != QLatin1String("http") && firstUrl.scheme() != QLatin1String("https"))
            || origin(firstUrl) != origin(nextUrl) || origin(firstUrl) != owner->mediaOrigin()
            || !hub->m_registry->accountOriginAllowed(account, firstUrl)
            || (preview.format != QLatin1String("bif") && !resource.contains(QLatin1String("{index}")))) {
            preview = {};
        } else {
            const QString token = QUuid::createUuid().toString(QUuid::Id128);
            entry.playbackPreviews.insert(
                token, { resource, preview.headers.isEmpty() ? owner->mediaRequestHeaders() : preview.headers, {} });
            const QString scoped = QStringLiteral("spool-artwork://account-") + prefixOf(account)
                + QStringLiteral("/preview/") + token + QStringLiteral("?index=");
            if (preview.format == QLatin1String("bif"))
                preview.url = scoped + QLatin1Char('0');
            else
                preview.urlTemplate = scoped + QStringLiteral("{index}");
            preview.headers.clear();
        }
        for (PlaybackQueueItem& entry : session.nowPlayingQueue)
            entry.itemId = scoped(account, entry.itemId);
        co_return session;
    }
    QCoro::Task<std::vector<MediaSegment>> fetchMediaSegments(QString itemId, QString scope) override
    {
        PlaybackSource *playback = sourceFor(itemId);
        if (!playback)
            co_return {};
        co_return co_await playback->fetchMediaSegments(rawId(itemId), std::move(scope));
    }
    QCoro::Task<std::vector<MovieItem>> fetchSeriesEpisodes(QString seriesId) override
    {
        return m_hub->fetchEpisodes(std::move(seriesId));
    }
    QCoro::Task<PlaybackReply> reportPlaybackStart(
        PlaybackSession session, double rate, int volume, bool muted) override
    {
        PlaybackSource *playback = sourceFor(session.itemId);
        if (!playback)
            co_return {};
        session.itemId = rawId(session.itemId);
        co_return co_await playback->reportPlaybackStart(std::move(session), rate, volume, muted);
    }
    QCoro::Task<PlaybackReply> reportPlaybackProgress(
        PlaybackSession session, qint64 positionTicks, bool paused, double rate, int volume, bool muted) override
    {
        PlaybackSource *playback = sourceFor(session.itemId);
        if (!playback)
            co_return {};
        session.itemId = rawId(session.itemId);
        co_return co_await playback->reportPlaybackProgress(
            std::move(session), positionTicks, paused, rate, volume, muted);
    }
    LastStop reserveStop(PlaybackSession session, double rate) override
    {
        auto *playback = sourceFor(session.itemId);
        session.itemId = rawId(session.itemId);
        return playback ? playback->reserveStop(std::move(session), rate) : LastStop {};
    }
    QCoro::Task<PlaybackReply> reportPlaybackStopped(
        PlaybackSession session, qint64 positionTicks, bool failed, double rate) override
    {
        PlaybackSource *playback = sourceFor(session.itemId);
        if (!playback)
            co_return {};
        session.itemId = rawId(session.itemId);
        co_return co_await playback->reportPlaybackStopped(std::move(session), positionTicks, failed, rate);
    }

private:
    PlaybackSource *sourceFor(const QString& scopedId) const
    {
        Provider *provider = m_hub->owner(scopedId);
        return provider ? provider->playback() : nullptr;
    }

    SourceHub *m_hub;
    QString m_account;
    QPointer<PlaybackSource> m_source;
    quint64 m_resolveGeneration = 0;
};

SourceHub::SourceHub(ProviderRegistry *registry, QObject *parent, std::function<bool(const QUrl&)> openBrowser)
    : Provider(parent)
    , m_registry(registry)
    , m_openBrowser(openBrowser ? std::move(openBrowser) : QDesktopServices::openUrl)
    , m_ledger(new ItemStateLedger(this))
    , m_playback(new Playback(this))
{
    m_ledger->setOwnerLookup([this](const QString& itemId) { return ownerOf(itemId); });
    m_speedTestTimer.setSingleShot(true);
    m_speedTestTimer.setInterval(kSpeedTestPauseMs);
    connect(&m_speedTestTimer, &QTimer::timeout, this, &SourceHub::startNextSpeedTest);
    // Accounts start in parallel at launch; the first home load waits for
    // the burst to settle rather than rebuilding once per account.
    m_settled.setSingleShot(true);
    m_settled.setInterval(kSettleMs);
    connect(&m_settled, &QTimer::timeout, this, [this] {
        // An immediate announcement shortened the interval; later bursts settle again.
        m_settled.setInterval(kSettleMs);
        if (!m_announced) {
            m_announced = true;
            emit sessionStarted();
        } else {
            emit contentChanged({});
        }
    });
    connect(registry, &ProviderRegistry::offlineChanged, this, &SourceHub::homeProvidersChanged);
    connect(registry, &ProviderRegistry::offlineChanged, this, &SourceHub::serversUnavailableChanged);
    // A source that was in use kept running and does not announce itself again.
    connect(registry, &ProviderRegistry::offlineChanged, this, [this] {
        if (!offline()) {
            refresh();
            emit networkRestored();
        }
    });
    connect(this, &SourceHub::browseSourcesChanged, this, [this] {
        ++m_listingGeneration;
        emit serversUnavailableChanged();
    });
    connect(registry, &ProviderRegistry::sourceStarted, this, &SourceHub::addSource);
    // Let a library read which also restores the account announce sourceAvailable first.
    connect(registry, &ProviderRegistry::catalogueRead, this, &SourceHub::catalogueRead, Qt::QueuedConnection);
    // Checked at every start too, for a removal that could not finish.
    const auto updateHomeOwners = [this] {
        if (!m_registry->retainedAccountsKnown())
            return;
        auto owners = m_registry->retainedAccountIds();
        // Sources without a saved account, such as Downloads.
        for (const Entry& entry : std::as_const(m_entries))
            owners.insert(entry.accountId);
        emit homeOwnersChanged(owners);
    };
    connect(registry, &ProviderRegistry::accountRemoved, this, &SourceHub::accountRemoved);
    connect(registry, &ProviderRegistry::accountRemoved, this, updateHomeOwners);
    connect(registry, &ProviderRegistry::restoredChanged, this, updateHomeOwners);
    connect(registry, &ProviderRegistry::startupSourcesReady, this, &SourceHub::startupSourcesReady);
    // Every saved account has started or failed by now, so the launch burst
    // is over and Home need not wait out the rest of the settle window.
    connect(registry, &ProviderRegistry::startupSourcesReady, this, [this] {
        if (m_settled.isActive())
            m_settled.start(0);
    });
    connect(registry, &ProviderRegistry::accountChanged, this, &SourceHub::accountChanged);
    connect(registry, &ProviderRegistry::accountChanged, this, [this](const AccountTransition& change) {
        // Its source runs on until the removal is saved.
        if (change.to == AccountPhase::Removing)
            emit m_playback->mediaOriginsDropped();
    });
    connect(registry, &ProviderRegistry::sourceStopped, this, &SourceHub::removeSource);
    connect(registry, &ProviderRegistry::sourceStopped, this, &SourceHub::sourceStopped);
    connect(registry, &ProviderRegistry::accountsChanged, this, [this] {
        updateHomeAccounts();
        syncBrowse();
        emit serversUnavailableChanged();
        emit homeProvidersChanged();
    });
    connect(registry, &ProviderRegistry::modulesChanged, this, &SourceHub::homeProvidersChanged);
    connect(this, &SourceHub::browseSourcesChanged, this, &SourceHub::homeProvidersChanged);
    updateHomeAccounts();
    connect(this, &SourceHub::capabilitySupportChanged, this, [this](const QString& account) {
        auto entry = m_entries.find(prefixOf(account));
        if (entry != m_entries.end()) {
            entry->downloadSupport.clear();
            ++entry->downloadRevision;
        }
    });
    connect(this, &SourceHub::accountChanged, this, [this](const AccountTransition& change) {
        if (change.from == AccountPhase::NeedsSignIn || change.to == AccountPhase::NeedsSignIn)
            emit capabilitySupportChanged(change.accountId);
    });
    const auto retrySongs = [this](const QString& account) {
        const auto entry = m_entries.constFind(prefixOf(account));
        if (entry == m_entries.cend())
            return;
        const auto songs = entry->downloadSupport.keys(Entry::Offer::Retry);
        for (const auto& id : songs)
            emit downloadSupportReady(id);
    };
    connect(this, &SourceHub::sourceAvailable, this, retrySongs);
    connect(this, &SourceHub::catalogueRead, this, retrySongs);
    const auto supportChanged = [this](const QString& account) {
        if (account == m_itemActionsAccount)
            cancelItemActions();
        emit capabilitySupportChanged(account);
    };
    connect(registry, &ProviderRegistry::capabilitiesChanged, this, supportChanged);
    connect(registry, &ProviderRegistry::sourceStopped, this, supportChanged);
    connect(registry, &ProviderRegistry::restoredChanged, this, [this] {
        if (!m_registry->restored())
            return;
        // With no saved account to wait for, announce the empty state so the
        // shell moves on. Otherwise the saved accounts are starting now, and
        // whatever joined before them settles along with them.
        const bool starting = std::any_of(m_registry->accountList().begin(), m_registry->accountList().end(),
            [](const ProviderAccount& account) { return account.enabled; });
        if (!starting)
            m_settled.start(0);
        else if (m_settlePending)
            m_settled.start();
        m_settlePending = false;
    });
}

SourceHub::~SourceHub()
{
    cancelSpeedTest();
}

QString SourceHub::displayName() const
{
    return QStringLiteral("Spool");
}

PlaybackSource *SourceHub::playback()
{
    return m_playback;
}

bool SourceHub::canDownloadInBrowser(const QString& itemId) const
{
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN) || (defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS))
    const auto *provider = owner(itemId);
    return provider && accountEnabled(provider->id()) && provider->capabilities().testFlag(BrowserDownload)
        && provider->capabilities().testFlag(Downloads);
#else
    Q_UNUSED(itemId)
    return false;
#endif
}

void SourceHub::downloadInBrowser(const QString& itemId)
{
    const auto failed = [this] { emit toastRequested(tr("Couldn’t open this download in your browser."), true); };
    if (!canDownloadInBrowser(itemId) || m_pendingBrowserDownload)
        return failed();
    DownloadRequest request;
    request.itemId = itemId;
    request.browser = true;
    const QPointer<Provider> provider = owner(itemId);
    Async::runScoped(
        this, negotiateDownload(request, QStringLiteral("browser-download")),
        [this, itemId, provider, failed](const DownloadPlan& link) {
            if (!provider || provider != owner(itemId) || !downloadOriginAllowed(itemId, link.url)
                || m_pendingBrowserDownload)
                return failed();
            auto open = [this, provider, itemId, link, failed] {
                if (!provider || provider != owner(itemId) || !canDownloadInBrowser(itemId)
                    || !downloadOriginAllowed(itemId, link.url) || !m_openBrowser(link.url))
                    return failed();
                if (link.signedIn)
                    m_browserApproved.insert(accountOf(itemId));
            };
            if (!link.signedIn || m_browserApproved.contains(accountOf(itemId)))
                return open();
            m_pendingBrowserDownload = open;
            emit confirmBrowserDownload();
        },
        [this](const std::exception_ptr& error) {
            // Closing the picker of versions is an answer, not a failure.
            const QString code = exceptionMessage(error);
            if (code != QLatin1String("download_cancelled"))
                emit toastRequested(UserErrorFormatter::format(code, UserErrorFormatter::Context::Download), true);
        },
        "browser download");
}

void SourceHub::answerBrowserDownload(bool accepted)
{
    auto open = std::exchange(m_pendingBrowserDownload, {});
    if (accepted && open)
        open();
}

QVariantList SourceHub::downloadOptions(const QString& itemId, const QString& kind)
{
    const Provider *provider = owner(itemId);
    if (!provider || !accountEnabled(provider->id()) || !provider->capabilities().testFlag(Downloads))
        return {};
    if (kind == QStringLiteral("Audio") || kind == QStringLiteral("AudioBook")) {
        // Ask only for an original. Never start a conversion or open a picker to build a menu.
        using Offer = Entry::Offer;
        auto& entry = m_entries[prefixOf(provider->id())];
        auto& support = entry.downloadSupport;
        if (support.value(itemId, Offer::Retry) == Offer::Retry) {
            if (support.size() >= 128) {
                support.clear();
                ++entry.downloadRevision;
            }
            support.insert(itemId, Offer::Checking);
            DownloadRequest request;
            request.itemId = itemId;
            request.ask = [] { return false; };
            const auto ready
                = [this, itemId, source = QPointer(owner(itemId)), revision = entry.downloadRevision](Offer offer) {
                      if (!source || owner(itemId) != source)
                          return;
                      auto& current = m_entries[prefixOf(source->id())];
                      if (revision != current.downloadRevision)
                          return;
                      current.downloadSupport.insert(itemId, offer);
                      // Do not wake a binding just to have it repeat a failed request.
                      if (offer != Offer::Retry)
                          emit downloadSupportReady(itemId);
                  };
            Async::runScoped(
                this, negotiateDownload(request, QStringLiteral("download-support")),
                [this, ready](const DownloadPlan& plan) {
                    if (!plan.cleanup.isEmpty())
                        Async::runScoped(
                            this, releaseDownload(plan.cleanup), [] { }, [](const std::exception_ptr&) { },
                            "download support cleanup");
                    ready(plan.url.isEmpty() ? Offer::Retry : Offer::Available);
                },
                [ready](const std::exception_ptr& error) {
                    // A choice of editions is itself an offer.
                    const QString code = exceptionMessage(error);
                    if (code == QStringLiteral("download_cancelled"))
                        ready(Offer::Available);
                    else if (code == QStringLiteral("download_unavailable")
                        || code == QStringLiteral("download_forbidden")
                        || code == QStringLiteral("download_permission_denied")
                        || code == QStringLiteral("download_not_permitted"))
                        ready(Offer::Refused);
                    else
                        ready(Offer::Retry);
                },
                "download support");
            return {};
        }
        if (support.value(itemId) != Offer::Available)
            return {};
    }
    QVariantList options { QVariantMap {
        { QStringLiteral("label"), tr("Original") }, { QStringLiteral("mode"), QStringLiteral("original") } } };
    if (provider->capabilities().testFlag(DownloadTranscode)) {
        const auto rungs = StreamQualityControl::defaultLadder(0);
        for (size_t index = 0; index < rungs.size(); ++index) {
            const auto& rung = rungs[index];
            if (rung.height > 1080 || (index + 1 < rungs.size() && rungs[index + 1].height == rung.height))
                continue;
            options.push_back(QVariantMap { { QStringLiteral("label"), tr("Server-converted · %1").arg(rung.label) },
                { QStringLiteral("mode"), QStringLiteral("transcoded") },
                { QStringLiteral("maxBitrate"), rung.bitrate }, { QStringLiteral("maxHeight"), rung.height } });
        }
    }
    return options;
}

QCoro::Task<DownloadPlan> SourceHub::negotiateDownload(DownloadRequest request, QString scope)
{
    QPointer<Provider> provider = owner(request.itemId);
    if (!provider || !accountEnabled(provider->id()) || !provider->downloads()
        || (request.transcode && !provider->capabilities().testFlag(DownloadTranscode)))
        throw std::runtime_error("download_unavailable");
    const QString account = provider->id();
    request.itemId = rawId(request.itemId);
    DownloadPlan plan = co_await provider->downloads()->negotiateDownload(request, scope);
    if (!plan.cleanup.isEmpty())
        plan.cleanup = { { QStringLiteral("account"), account }, { QStringLiteral("payload"), plan.cleanup } };
    co_return plan;
}

QCoro::Task<void> SourceHub::releaseDownload(QVariantMap cleanup)
{
    const QString account = cleanup.value(QStringLiteral("account")).toString();
    const QVariantMap payload = cleanup.value(QStringLiteral("payload")).toMap();
    QPointer<Provider> provider = source(account);
    if (provider && provider->downloads() && !payload.isEmpty()) {
        // The registry owns asynchronous call lifetime and source invalidation.
        if (qobject_cast<PortableProvider *>(provider.data()))
            co_await m_registry->callSource(
                account, QStringLiteral("downloadRelease"), { { QStringLiteral("cleanup"), payload } });
        else
            co_await provider->downloads()->releaseDownload(payload);
    }
}

bool SourceHub::downloadOriginAllowed(const QString& itemId, const QUrl& url) const
{
    return source(accountOf(itemId)) && accountEnabled(accountOf(itemId))
        && m_registry->accountOriginAllowed(accountOf(itemId), url);
}

void SourceHub::cancelDownloadNegotiation(const QString& itemId, const QString& scope)
{
    m_registry->cancelSourceScope(accountOf(itemId), scope);
}

bool SourceHub::offline() const
{
    return m_registry->offline();
}

void SourceHub::setInUse(std::function<QStringList()> accounts)
{
    m_registry->setInUse(std::move(accounts));
}

bool SourceHub::serversUnavailable() const
{
    if (offline() || !m_hasDownloads)
        return false;
    bool remote = false;
    for (const auto& account : m_registry->accountList()) {
        const auto *module = m_registry->module(account.module);
        if (!account.enabled || !module || module->native || m_registry->removingAccount(account.id))
            continue;
        remote = true;
        // A running source can fail one slow request and answer the next.
        if (source(account.id) ? !m_failedListings.contains(account.id)
                               : m_registry->phase(account.id) != AccountPhase::Failed)
            return false;
    }
    return remote;
}

void SourceHub::retryServers()
{
    if (!serversUnavailable())
        return;
    // A failed start has no catalog to refresh. Retry it in the registry.
    const auto ids = m_registry->expectedAccountIds();
    for (const auto& id : ids) {
        if (!source(id) && m_registry->phase(id) == AccountPhase::Failed)
            m_registry->retryAccount(id);
    }
    emit contentChanged({});
}

bool SourceHub::ready() const
{
    return m_registry->restored();
}

int SourceHub::inFlightRequests() const
{
    return (m_registry ? m_registry->inFlightOperations() : 0) + (m_settled.isActive() || m_settlePending ? 1 : 0);
}

void SourceHub::addSource(Provider *provider)
{
    const QString accountId = provider->id();
    // Every ID and route of the account already here would silently change
    // hands; the registry never gives two accounts one scope.
    const auto holder = m_entries.constFind(prefixOf(accountId));
    const bool taken = holder != m_entries.cend() && holder->accountId != accountId;
    Q_ASSERT_X(!taken, "SourceHub::addSource", "two accounts share one ID scope");
    if (taken) {
        qCritical("providers: an account was not added: its ID scope belongs to another account");
        return;
    }
    m_failedListings.removeAll(accountId);
    const bool browse = accountEnabled(accountId);
    setTransientlyUnavailable(accountId, false);
    m_entries.insert(prefixOf(accountId), { accountId, provider, browse });
    connect(provider, &Provider::capabilitiesChanged, this, [this, accountId, provider] {
        emit capabilitySupportChanged(accountId);
        if (!provider->capabilities().testFlag(Provider::SpeedTest)) {
            if (m_speedTestAccount == accountId)
                cancelSpeedTest();
            pushPlaybackContext();
        }
        refresh();
    });
    connect(provider, &Provider::contentChanged, this, [this, accountId](const QString& itemId) {
        emit contentChanged(itemId.isEmpty() ? QString() : scoped(accountId, itemId));
    });
    connect(
        provider, &Provider::userStateChanged, this, [this, accountId](const QString& itemId, const UserState& state) {
            emit userStateChanged(scoped(accountId, itemId), state);
        });
    connect(provider, &Provider::sourceEvent, this, [this, accountId](const QString& type, const QVariantMap& payload) {
        if (type == QStringLiteral("remoteChanged")) {
            const auto target = payload.value(QStringLiteral("targetId"));
            if (!m_registry->hasCapability(accountId, QStringLiteral("remoteTargets"))
                || target.metaType().id() != QMetaType::QString || target.toString().isEmpty()
                || target.toString().size() > 1024)
                return;
            emit accountEvent(
                accountId, type, { { QStringLiteral("targetId"), scoped(accountId, target.toString()) } });
            return;
        }
        if (type == QStringLiteral("playbackQueueStatus")) {
            const QString state = payload.value(QStringLiteral("state")).toString();
            const QString revision = payload.value(QStringLiteral("revision")).toString();
            if (!m_registry->hasCapability(accountId, QStringLiteral("playbackQueueReporting")) || revision.isEmpty()
                || revision != m_queueSnapshots.value(accountId).value(QStringLiteral("revision")).toString()
                || (state != QStringLiteral("preparing") && state != QStringLiteral("ready")
                    && state != QStringLiteral("unavailable")))
                return;
            emit accountEvent(
                accountId, type, { { QStringLiteral("revision"), revision }, { QStringLiteral("state"), state } });
            return;
        }
        emit accountEvent(accountId, type, payload);
    });
    connect(provider, &Provider::errorOccurred, this, &Provider::errorOccurred);
    connect(provider, &Provider::toastRequested, this, &Provider::toastRequested);
    pushPlaybackContext();
    // A set-aside account joining for search changes nothing on screen.
    if (browse) {
        emit sourceAvailable(accountId);
        emit browseSourcesChanged();
        refresh();
    }
}

bool SourceHub::detachSource(const QString& accountId)
{
    setTransientlyUnavailable(accountId, false);
    if (m_entries.value(prefixOf(accountId)).accountId != accountId)
        return false;
    m_playback->clear(accountId);
    emit m_playback->mediaOriginsDropped();
    const Entry entry = m_entries.take(prefixOf(accountId));
    if (m_speedTestAccount == accountId)
        cancelSpeedTest();
    if (m_playbackAccount == accountId) {
        m_playbackAccount.clear();
        emit m_playback->credentialsChanged();
    }
    return entry.browse;
}

void SourceHub::removeSource(const QString& accountId)
{
    if (!detachSource(accountId))
        return;
    emit browseSourcesChanged();
    refresh();
}

void SourceHub::replaceSource(const QString& accountId, const std::function<Provider *()>& rebuild)
{
    if (Provider *old = source(accountId))
        disconnect(old, nullptr, this, nullptr);
    const bool browsed = detachSource(accountId);
    if (Provider *next = rebuild ? rebuild() : nullptr) {
        addSource(next);
    } else if (browsed) {
        emit browseSourcesChanged();
        refresh();
    }
}

bool SourceHub::accountEnabled(const QString& accountId) const
{
    const auto& accounts = m_registry->accountList();
    const auto found = std::find_if(accounts.begin(), accounts.end(), [&](const auto& a) { return a.id == accountId; });
    // A native source with no saved account (tests, the local folder) is browsed.
    return !m_registry->removingAccount(accountId) && (found == accounts.end() || found->enabled);
}

bool SourceHub::signInExpired(const QString& accountId) const
{
    return m_registry->signInExpired(accountId);
}

bool SourceHub::credentialsUnavailable(const QString& accountId) const
{
    return m_registry->credentialsUnavailable(accountId);
}

void SourceHub::retryAccount(const QString& accountId)
{
    m_registry->retryAccount(accountId);
}

bool SourceHub::originAllowed(const QString& accountId, const QUrl& url) const
{
    return m_registry->accountOriginAllowed(accountId, url);
}

qint64 SourceHub::serverClockOffset(const QString& accountId) const
{
    return m_registry->serverClockOffset(accountId);
}

AccountPhase SourceHub::accountPhase(const QString& scopedId) const
{
    return m_registry->restored() ? m_registry->phase(ownerOf(scopedId)) : AccountPhase::Starting;
}

// Choosing another user of a server promotes an account that was already
// running for search, and sets the previous one aside.
void SourceHub::syncBrowse()
{
    bool changed = false;
    for (Entry& entry : m_entries) {
        const bool browse = accountEnabled(entry.accountId);
        if (entry.browse != browse) {
            changed = true;
            entry.browse = browse;
            if (browse)
                emit sourceAvailable(entry.accountId);
            if (entry.accountId == m_itemActionsAccount)
                cancelItemActions();
            emit capabilitySupportChanged(entry.accountId);
        }
    }
    if (changed) {
        emit browseSourcesChanged();
        refresh();
    }
}

void SourceHub::refresh()
{
    Capabilities capabilities;
    for (Provider *provider : sources())
        capabilities |= provider->capabilities();
    if (capabilities != m_capabilities) {
        m_capabilities = capabilities;
        emit capabilitiesChanged();
    }
    // A source that joins before the saved accounts are known (the offline
    // library does) must not announce a session they are about to replace:
    // Home would load for it alone and then load again.
    if (m_registry && !m_registry->restored())
        m_settlePending = true;
    else
        m_settled.start();
    if (!m_speedTestAccount.isEmpty() && !accountEnabled(m_speedTestAccount))
        cancelSpeedTest();
    if (!m_playbackActive && m_speedTestAccount.isEmpty())
        m_speedTestTimer.start(5000);
    emit streamingQualityChanged();
}

QString SourceHub::scoped(const QString& accountId, const QString& rawId)
{
    return rawId.isEmpty() ? QString() : prefixOf(accountId) + QLatin1Char(':') + rawId;
}

SeriesTrackScope SourceHub::seriesTrackScope(const MovieItem& item) const
{
    const QString account = accountOf(item.id);
    return item.itemType == QLatin1String("Episode") && accountOf(item.seriesId) == account
        ? SeriesTrackScope { account, item.seriesId }
        : SeriesTrackScope {};
}

QString SourceHub::accountOf(const QString& scopedId) const
{
    if (scopedId.size() <= kPrefix || scopedId.at(kPrefix) != QLatin1Char(':'))
        return {};
    return m_entries.value(scopedId.left(kPrefix)).accountId;
}

QString SourceHub::accountOf(const BrowseDescriptor& descriptor) const
{
    const QString& id = descriptor.id.isEmpty() ? descriptor.seriesId : descriptor.id;
    return id.isEmpty() ? descriptor.accountId : accountOf(id);
}

QString SourceHub::ownerOf(const QString& scopedId) const
{
    const QString running = accountOf(scopedId);
    if (!running.isEmpty() || !m_registry)
        return running;
    QString owner;
    for (const QString& account : m_registry->retainedAccountIds()) {
        if (!belongsTo(scopedId, account))
            continue;
        if (!owner.isEmpty())
            return {};
        owner = account;
    }
    return owner;
}

QVariantMap SourceHub::originOf(const QString& scopedId) const
{
    const QString accountId = accountOf(scopedId);
    if (accountId.isEmpty())
        return {};
    const QVariantList accounts = m_registry->accounts();
    QVariantMap match;
    QString matchServer;
    for (const QVariant& value : accounts) {
        const QVariantMap account = value.toMap();
        if (account.value(QStringLiteral("id")).toString() != accountId)
            continue;
        match = account;
        matchServer = sourceDisplayName(account.value(QStringLiteral("detail")).toString(),
            account.value(QStringLiteral("address")).toString(),
            account.value(QStringLiteral("providerName")).toString());
        break;
    }
    if (match.isEmpty())
        return {};
    int sameServer = 0;
    for (const QVariant& value : accounts) {
        const QVariantMap account = value.toMap();
        if (!account.value(QStringLiteral("enabled")).toBool() || account.value(QStringLiteral("locked")).toBool())
            continue;
        const QString name = sourceDisplayName(account.value(QStringLiteral("detail")).toString(),
            account.value(QStringLiteral("address")).toString(),
            account.value(QStringLiteral("providerName")).toString());
        if (name == matchServer)
            ++sameServer;
    }
    return { { QStringLiteral("providerName"), match.value(QStringLiteral("providerName")).toString() },
        { QStringLiteral("iconUrl"), match.value(QStringLiteral("iconUrl")) },
        { QStringLiteral("serverName"), matchServer },
        { QStringLiteral("address"), match.value(QStringLiteral("address")).toString() },
        { QStringLiteral("userName"), match.value(QStringLiteral("label")) },
        { QStringLiteral("duplicateServer"), sameServer > 1 } };
}

bool SourceHub::multipleSources() const
{
    // Downloads holds copies of what the accounts have: with one account
    // there is still only one place a title can be from.
    return std::count_if(m_entries.cbegin(), m_entries.cend(), [](const Entry& entry) {
        return entry.provider && entry.browse && entry.accountId != kDownloadsAccount;
    }) > 1;
}

QString SourceHub::rawId(const QString& scopedId)
{
    return scopedId.size() > kPrefix && scopedId.at(kPrefix) == QLatin1Char(':') ? scopedId.mid(kPrefix + 1) : scopedId;
}

Provider *SourceHub::source(const QString& accountId) const
{
    const auto entry = m_entries.constFind(prefixOf(accountId));
    return entry != m_entries.cend() && entry->accountId == accountId ? entry->provider.data() : nullptr;
}

Provider *SourceHub::owner(const QString& scopedId) const
{
    if (scopedId.size() <= kPrefix || scopedId.at(kPrefix) != QLatin1Char(':'))
        return nullptr;
    return m_entries.value(scopedId.left(kPrefix)).provider;
}

QStringList SourceHub::signedInSourceIds() const
{
    QStringList ids;
    for (const auto& account : m_registry->accountList()) {
        if (const auto *provider = source(account.id); provider && provider->ready())
            ids.append(prefixOf(account.id));
    }
    ids.sort();
    return ids;
}

std::vector<Provider *> SourceHub::sources() const
{
    std::vector<Provider *> list;
    for (const Entry& entry : std::as_const(m_entries)) {
        if (entry.provider && entry.browse)
            list.push_back(entry.provider);
    }
    std::sort(list.begin(), list.end(), [](Provider *a, Provider *b) { return a->id() < b->id(); });
    return list;
}

QStringList SourceHub::accountsToPoll() const
{
    QStringList ids;
    if (!offline()) {
        for (const auto& entry : std::as_const(m_entries)) {
            if (entry.browse && entry.provider && entry.provider->ready()
                && entry.provider->capabilities().testFlag(Provider::UserItemState)
                && m_registry->needsPolling(entry.accountId))
                ids.append(entry.accountId);
        }
    }
    return ids;
}

QVariantList SourceHub::homeProviderChoices() const
{
    QHash<QString, int> profiles;
    for (const QVariant& value : m_registry->accounts()) {
        const QVariantMap account = value.toMap();
        if (homeEligible(account))
            ++profiles[account.value(QStringLiteral("moduleId")).toString()];
    }
    QVariantList choices;
    for (const QVariant& value : m_registry->modules()) {
        const QVariantMap module = value.toMap();
        const QString id = module.value(QStringLiteral("id")).toString();
        const ProviderModule *installed = m_registry->module(id);
        choices.push_back(QVariantMap { { QStringLiteral("id"), id },
            { QStringLiteral("name"), module.value(QStringLiteral("name")) },
            { QStringLiteral("version"), module.value(QStringLiteral("version")) },
            { QStringLiteral("iconUrl"), module.value(QStringLiteral("iconUrl")) },
            { QStringLiteral("profiles"), installed && !installed->failed ? profiles.value(id) : 0 } });
    }
    return choices;
}

QVariantMap SourceHub::homeProviderStatus(const QStringList& hiddenModuleIds) const
{
    QStringList effective = hiddenModuleIds;
    QString message;
    if (!hiddenModuleIds.isEmpty()) {
        bool shownEligible = false;
        bool hiddenEligible = false;
        bool disconnected = false;
        for (const QVariant& value : m_registry->accounts()) {
            const QVariantMap account = value.toMap();
            const QString moduleId = account.value(QStringLiteral("moduleId")).toString();
            const ProviderModule *module = m_registry->module(moduleId);
            if (!module || module->failed || !homeEligible(account))
                continue;
            if (hiddenModuleIds.contains(moduleId)) {
                hiddenEligible = true;
                continue;
            }
            shownEligible = true;
            disconnected = disconnected || !account.value(QStringLiteral("running")).toBool();
        }
        if (!shownEligible && hiddenEligible) {
            effective.clear();
            message = tr("None of the providers turned on for Home has a signed-in profile, so Home is "
                         "showing all providers. Turn one on or reconnect in Accounts.");
        } else if (shownEligible && disconnected && homeSources({ hiddenModuleIds }).empty()) {
            message = tr("The providers turned on for Home are temporarily disconnected. "
                         "Reconnect in Accounts or turn on another provider.");
        }
    }
    return { { QStringLiteral("hiddenModuleIds"), effective }, { QStringLiteral("message"), message } };
}

void SourceHub::updateHomeAccounts()
{
    m_homeAccountModules.clear();
    m_homeUnavailableAccounts.clear();
    QHash<QString, QString> nextStates;
    QStringList recovered;
    for (const QVariant& value : m_registry->accounts()) {
        const QVariantMap account = value.toMap();
        const QString id = account.value(QStringLiteral("id")).toString();
        const QString state = account.value(QStringLiteral("connectionState")).toString();
        m_homeAccountModules.insert(id, account.value(QStringLiteral("moduleId")).toString());
        if (!homeEligible(account))
            m_homeUnavailableAccounts.insert(id);
        nextStates.insert(id, state);
        const QString previous = m_accountConnectionStates.value(id);
        if (state == QStringLiteral("active") && previous != state && accountEnabled(id)) {
            m_failedListings.removeAll(id);
            setTransientlyUnavailable(id, false);
            if (!previous.isEmpty())
                recovered.append(id);
        }
    }
    m_accountConnectionStates = std::move(nextStates);
    for (const QString& id : std::as_const(recovered))
        emit sourceAvailable(id);
}

std::vector<Provider *> SourceHub::homeSources(const HomeQuery& query) const
{
    auto selected = sources();
    std::erase_if(selected, [&](Provider *provider) {
        const QString account = provider->id();
        return (offline() && account != QStringLiteral("spool-downloads"))
            || m_homeUnavailableAccounts.contains(account)
            || query.hiddenModuleIds.contains(m_homeAccountModules.value(account));
    });
    return selected;
}

bool SourceHub::containsHomeItem(const HomeQuery& query, const QString& scopedId) const
{
    if (scopedId.size() <= kPrefix || scopedId.at(kPrefix) != QLatin1Char(':'))
        return false;
    const auto entry = m_entries.constFind(scopedId.left(kPrefix));
    return entry != m_entries.cend() && entry->provider && entry->browse
        && (!offline() || entry->accountId == QStringLiteral("spool-downloads"))
        && !m_homeUnavailableAccounts.contains(entry->accountId)
        && !query.hiddenModuleIds.contains(m_homeAccountModules.value(entry->accountId));
}

bool SourceHub::homeAccountReady(const QString& accountId, const QSet<QString>& unlisted) const
{
    const Provider *provider = source(accountId);
    return provider && provider->ready() && !unlisted.contains(accountId)
        && (onDevice(accountId) || m_accountConnectionStates.value(accountId) == QStringLiteral("active"));
}

bool SourceHub::homeAccountsReady(const HomeQuery& query) const
{
    const auto asked = homeSources(query);
    return std::all_of(asked.cbegin(), asked.cend(),
        [&](const Provider *provider) { return homeAccountReady(provider->id(), query.unlisted); });
}

QString SourceHub::homeScopeKey(const HomeQuery& query) const
{
    QStringList keys;
    for (Provider *provider : homeSources(query))
        keys.push_back(provider->id());
    return keys.join(QLatin1Char('+'));
}

template <typename Fetch> QCoro::Task<SourceHub::HomeRow> SourceHub::gatherHome(HomeQuery query, Fetch fetch, int limit)
{
    using Rows = Async::Gathering<std::vector<MovieItem>>;
    const QPointer<SourceHub> guard(this);
    const ItemStateRead read(m_ledger);
    const auto asked = homeSources(query);
    std::vector<std::pair<QString, QPointer<Provider>>> accounts;
    for (Provider *provider : asked)
        accounts.emplace_back(provider->id(), provider);
    const auto rows = std::make_shared<Rows>(asked.size());
    const auto merged = [&] {
        HomeRow row;
        std::vector<std::vector<MovieItem>> lists;
        for (size_t index = 0; index < accounts.size(); ++index) {
            const auto& [accountId, provider] = accounts[index];
            const auto& answer = rows->answers()[index];
            auto& list = lists.emplace_back();
            for (const auto& item : query.previous) {
                if (accountOf(item.id) == accountId)
                    list.push_back(item);
            }
            // Its source can be replaced while the request is in flight.
            if (answer.arrived && !answer.error && provider && source(accountId) == provider
                && (list.empty() || !answer.value.empty() || homeAccountReady(accountId, query.unlisted)))
                list = scopedRows(answer.value, accountId, read);
            else
                row.unanswered.insert(accountId);
        }
        // A viewer can be withdrawn in that time too.
        for (auto& items : lists)
            std::erase_if(items, [this, &query](const MovieItem& item) { return !containsHomeItem(query, item.id); });
        row.items = interleave(std::move(lists), limit);
        return row;
    };
    std::vector<QCoro::Task<void>> pending;
    for (size_t index = 0; index < asked.size(); ++index)
        pending.push_back(Rows::receive(rows, index, fetch(asked[index])));
    if (query.partial && !rows->complete()) {
        Rows::tellLate(rows, this, query.unlisted.isEmpty() ? Async::kLateMs : Async::kKnownLateMs, [&] {
            const auto& answers = rows->answers();
            for (size_t index = 0; guard && index < answers.size() && !rows->complete(); ++index) {
                if (answers[index].arrived && !answers[index].error && accounts[index].first != kDownloadsAccount) {
                    query.partial(merged());
                    return;
                }
            }
        });
    }
    for (auto& request : pending)
        co_await std::move(request);
    rows->stop();
    if (!guard)
        co_return {};
    for (size_t index = 0; index < accounts.size(); ++index) {
        try {
            if (const auto& error = rows->answers()[index].error)
                std::rethrow_exception(error);
        } catch (const std::exception& error) {
            qWarning().noquote() << "hub: Home feed unavailable from"
                                 << failureSource(guard, accounts[index].first, error);
        }
    }
    co_return merged();
}

QCoro::Task<SourceHub::HomeRow> SourceHub::fetchHomeResumeItems(HomeQuery query, int limit)
{
    return gatherHome(
        std::move(query), [limit](Provider *provider) { return provider->catalog()->fetchResumeItems(limit); }, limit);
}

QCoro::Task<SourceHub::HomeRow> SourceHub::fetchHomeNextUpEpisodes(HomeQuery query, int limit)
{
    return gatherHome(
        std::move(query), [limit](Provider *provider) { return provider->catalog()->fetchNextUpEpisodes(limit); },
        limit);
}

QCoro::Task<QVariantMap> SourceHub::call(QString accountId, QString operation, QVariantMap arguments)
{
    // Server-bound queues arrive scoped. Never turn another account's media
    // into a valid-looking raw ID on the selected server.
    if (operation == QStringLiteral("groupSend") || operation == QStringLiteral("remoteCommand")) {
        const bool remote = operation == QStringLiteral("remoteCommand");
        QVariantMap command = remote ? arguments.value(QStringLiteral("command")).toMap() : arguments;
        if (command.contains(QStringLiteral("itemIds"))) {
            QStringList ids = command.value(QStringLiteral("itemIds")).toStringList();
            for (QString& id : ids) {
                if (accountOf(id) != accountId)
                    throw std::runtime_error("mixed_source_queue");
                id = rawId(id);
            }
            command.insert(QStringLiteral("itemIds"), ids);
            if (remote)
                arguments.insert(QStringLiteral("command"), command);
            else
                arguments = std::move(command);
        }
    }
    auto *portable = qobject_cast<PortableProvider *>(source(accountId));
    if (!portable)
        throw std::runtime_error("source_unavailable");
    co_return co_await portable->call(std::move(operation), std::move(arguments));
}

void SourceHub::loadVersionChoices(const QString& saved)
{
    m_versionChoices = QJsonDocument::fromJson(saved.toUtf8()).object().toVariantMap();
}

qint64 SourceHub::resumeRuntime(const MovieItem& item) const
{
    // The place is on the timeline of the file chosen for this title or its series.
    const int picked = pickedVersion(item);
    const qint64 runtime = picked < 0 ? 0 : item.mediaSources.at(picked).runtimeTicks;
    return runtime > 0 ? runtime : item.runtimeTicks;
}

qint64 SourceHub::startIn(const MovieItem& item, qint64 runtime) const
{
    const qint64 timeline = resumeRuntime(item);
    if (runtime <= 0)
        runtime = timeline;
    const bool holds = SourceRanking::sameRuntime(timeline, runtime) && (runtime <= 0 || item.resumeTicks < runtime);
    return holds ? item.resumeTicks : 0;
}

bool SourceHub::hasVersionChoice(const MovieItem& item) const
{
    const auto choices = m_versionChoices.value(accountOf(item.id)).toMap();
    return choices.contains(item.id) || choices.contains(item.seriesId);
}

bool SourceHub::needsVersionDetails(const MovieItem& item) const
{
    if (!item.mediaSources.isEmpty() || (item.itemType != "Movie" && item.itemType != "Episode"))
        return false;
    if (onDevice(accountOf(item.id)))
        return false;
    // An unknown count leaves the server free to resolve immediately, unless
    // the viewer already chose a file here or an edition for this series.
    return item.versionCount > 1 || hasVersionChoice(item);
}

int SourceHub::pickedVersion(const MovieItem& item) const
{
    const auto choices = m_versionChoices.value(accountOf(item.id)).toMap();
    const QString id = choices.value(item.id).toString();
    if (id.isEmpty())
        return SourceRanking::matchingEdition(item, choices.value(item.seriesId).toString());
    for (int i = 0; i < item.mediaSources.size(); ++i)
        if (item.mediaSources.at(i).id == id)
            return i;
    return -1;
}

void SourceHub::chooseVersion(const MovieItem& item, int index, DatabaseManager *database)
{
    const QString account = accountOf(item.id);
    if (account.isEmpty() || index < -1 || index >= item.mediaSources.size() || onDevice(account))
        return;
    const auto change
        = [account, id = item.id, series = item.seriesId, file = index < 0 ? QString() : item.mediaSources.at(index).id,
              edition = index < 0 ? QString() : SourceRanking::edition(item, index)](QVariantMap& all) {
              auto choices = all.value(account).toMap();
              if (file.isEmpty()) {
                  choices.remove(id);
                  choices.remove(series);
              } else {
                  choices.insert(id, file);
                  if (!series.isEmpty())
                      choices.insert(series, edition);
              }
              all.insert(account, choices);
          };
    change(m_versionChoices);
    database->updateSetting(QString(VersionChoicesKey), [change](const QString& saved) -> std::optional<QString> {
        const auto doc = QJsonDocument::fromJson(saved.toUtf8());
        if (!saved.isEmpty() && !doc.isObject())
            return std::nullopt;
        auto all = doc.object().toVariantMap();
        change(all);
        return QString::fromUtf8(QJsonDocument::fromVariant(all).toJson(QJsonDocument::Compact));
    });
}

QList<int> SourceHub::versions(
    const MovieItem& item, bool automatic, const std::optional<SeriesTrackPreference>& audio) const
{
    const QString account = accountOf(item.id);
    if (item.mediaSources.size() < 2 || onDevice(account))
        return item.mediaSources.isEmpty() ? QList<int>() : QList<int> { 0 };
    const auto preferences = m_playbackPreferenceResolver ? m_playbackPreferenceResolver(account) : m_preferences;
    qint64 bitrate = m_bitrate;
    // With no limit at home, only the source knows whether one holds here.
    if (bitrate <= 0 && !preferences.value(QStringLiteral("unlimitedLocalNetwork")).toBool()) {
        bitrate = preferences.value(QStringLiteral("preferredMaxBitrate")).toLongLong();
        if (bitrate <= 0)
            bitrate = linkCeiling(account);
    }
    const int height = m_height > 0 ? m_height : preferences.value(QStringLiteral("preferredMaxHeight")).toInt();
    return SourceRanking::versions(item,
        { m_videoCodecs, m_restrictVideoCodecs, bitrate, height,
            m_trackPreferences ? m_trackPreferences() : SubtitlePreferences {}, audio },
        automatic ? -1 : pickedVersion(item));
}

void SourceHub::setTrackPreferences(std::function<SubtitlePreferences()> preferences)
{
    m_trackPreferences = std::move(preferences);
}

void SourceHub::setVideoCodecs(QStringList codecs, bool restrict)
{
    m_videoCodecs = std::move(codecs);
    m_restrictVideoCodecs = restrict;
    pushPlaybackContext();
}

QVariantList SourceHub::baselineItemActions(const QString& itemId, const QString& itemType) const
{
    const QString account = accountOf(itemId);
    const auto& accounts = m_registry->accountList();
    const auto owner = std::find_if(accounts.begin(), accounts.end(), [&](const auto& a) { return a.id == account; });
    const ProviderModule *module = owner == accounts.end() ? nullptr : m_registry->module(owner->module);
    QVariantList actions;
    if (!module || m_registry->grantedCapabilities(owner->module).contains(QStringLiteral("itemActions")))
        return actions;
    for (const QVariant& value : module->manifest.actions) {
        const QVariantMap action = value.toMap();
        const QStringList types = action.value(QStringLiteral("types")).toStringList();
        if (types.isEmpty() || types.contains(itemType))
            actions.append(action);
    }
    return actions;
}

QCoro::Task<QVariantList> SourceHub::fetchItemActions(
    QString itemId, QString itemType, QString containerId, QString entryId, QString scope)
{
    const QString account = accountOf(itemId);
    if (!source(account) || !accountEnabled(account))
        throw std::runtime_error("source_unavailable");
    if (!containerId.isEmpty() && accountOf(containerId) != account)
        throw std::runtime_error("mixed_source_collection");
    if (!m_registry->hasCapability(account, QStringLiteral("itemActions")))
        co_return baselineItemActions(itemId, itemType);
    QVariantMap args { { QStringLiteral("itemId"), rawId(itemId) }, { QStringLiteral("itemType"), itemType } };
    if (!containerId.isEmpty())
        args.insert(QStringLiteral("containerId"), rawId(containerId));
    if (!entryId.isEmpty())
        args.insert(QStringLiteral("entryId"), entryId);
    const auto result
        = co_await m_registry->callSource(account, QStringLiteral("itemActions"), std::move(args), std::move(scope));
    const auto actions = result.value(QStringLiteral("actions")).toList();
    if (result.value(QStringLiteral("actions")).metaType().id() != QMetaType::QVariantList)
        throw std::runtime_error("invalid_item_actions");
    if (actions.size() > 128)
        throw std::runtime_error("response_limit");
    QSet<QString> ids;
    for (const auto& value : actions) {
        const auto action = value.toMap();
        const auto id = action.value(QStringLiteral("id")).toString();
        if (id.isEmpty() || ids.contains(id) || action.value(QStringLiteral("label")).toString().isEmpty())
            throw std::runtime_error("invalid_item_actions");
        if (action.contains(QStringLiteral("enabled"))
            && action.value(QStringLiteral("enabled")).metaType().id() != QMetaType::Bool)
            throw std::runtime_error("invalid_item_actions");
        ids.insert(id);
    }
    co_return actions;
}

int SourceHub::requestItemActions(
    const QString& itemId, const QString& itemType, const QString& containerId, const QString& entryId)
{
    cancelItemActions();
    const int request = m_itemActionsRequest;
    m_itemActionsAccount = accountOf(itemId);
    // Even baseline answers arrive after QML has stored the request identity.
    QTimer::singleShot(0, this, [this, request, itemId, itemType, containerId, entryId] {
        if (request != m_itemActionsRequest)
            return;
        Async::runScoped(
            this, fetchItemActions(itemId, itemType, containerId, entryId, QStringLiteral("item-menu")),
            [this, request](QVariantList actions) {
                if (request == m_itemActionsRequest)
                    emit itemActionsReady(request, actions, {});
            },
            [this, request](const std::exception_ptr&) {
                if (request == m_itemActionsRequest)
                    emit itemActionsReady(request, {}, tr("Provider actions are unavailable. Try reopening the menu."));
            },
            "item menu");
    });
    return request;
}

void SourceHub::cancelItemActions()
{
    m_itemActionsRequest = m_itemActionsRequest == std::numeric_limits<int>::max() ? 1 : m_itemActionsRequest + 1;
    if (!m_itemActionsAccount.isEmpty())
        m_registry->cancelSourceScope(m_itemActionsAccount, QStringLiteral("item-menu"));
    m_itemActionsAccount.clear();
}

void SourceHub::runItemAction(const QString& actionId, const QString& itemId, const QString& itemType,
    const QString& containerId, const QString& entryId)
{
    const QString account = accountOf(itemId);
    const auto run = [](SourceHub *self, QString account, QString scopedItemId, QString scopedContainerId,
                         QVariantMap args) -> QCoro::Task<void> {
        QPointer<SourceHub> guard(self);
        QPointer<Provider> sourceGuard(self->source(account));
        const auto permitted = [](const QVariantList& actions, const QString& requested) {
            return std::any_of(actions.begin(), actions.end(), [&](const QVariant& value) {
                const auto action = value.toMap();
                return action.value(QStringLiteral("id")).toString() == requested
                    && action.value(QStringLiteral("enabled"), true).toBool();
            });
        };
        const auto actions
            = co_await self->fetchItemActions(scopedItemId, args.value(QStringLiteral("itemType")).toString(),
                scopedContainerId, args.value(QStringLiteral("entryId")).toString(), QStringLiteral("item-action"));
        if (!guard)
            co_return;
        if (!sourceGuard || sourceGuard != self->source(account) || !self->accountEnabled(account))
            throw std::runtime_error("source_unavailable");
        const auto requested = args.value(QStringLiteral("action")).toString();
        if (!permitted(actions, requested))
            throw std::runtime_error("action_unavailable");
        QVariantMap result = co_await self->call(account, QStringLiteral("runItemAction"), args);
        if (guard && result.contains(QStringLiteral("pick"))) {
            const QVariantMap choice
                = co_await self->m_registry->pick(account, result.value(QStringLiteral("pick")).toMap());
            if (!guard || choice.isEmpty())
                co_return;
            if (!sourceGuard || sourceGuard != self->source(account) || !self->accountEnabled(account))
                throw std::runtime_error("source_unavailable");
            args.insert(choice);
            // Permission may have been revoked while the picker was open; the
            // second execution repeats the same scoped policy check.
            const auto refreshed
                = co_await self->fetchItemActions(scopedItemId, args.value(QStringLiteral("itemType")).toString(),
                    scopedContainerId, args.value(QStringLiteral("entryId")).toString(), QStringLiteral("item-action"));
            if (!guard)
                co_return;
            if (!sourceGuard || sourceGuard != self->source(account) || !self->accountEnabled(account))
                throw std::runtime_error("source_unavailable");
            if (!permitted(refreshed, requested))
                throw std::runtime_error("action_unavailable");
            result = co_await self->call(account, QStringLiteral("runItemAction"), args);
        }
        if (!guard)
            co_return;
        if (result.value(QStringLiteral("changed")).toBool())
            emit self->contentChanged(self->scoped(account, result.value(QStringLiteral("itemId")).toString()));
        if (const QString message = result.value(QStringLiteral("message")).toString(); !message.isEmpty())
            emit self->toastRequested(message, false);
    };
    Async::runScoped(
        this,
        run(this, account, itemId, containerId,
            { { QStringLiteral("action"), actionId }, { QStringLiteral("itemId"), rawId(itemId) },
                { QStringLiteral("itemType"), itemType }, { QStringLiteral("containerId"), rawId(containerId) },
                { QStringLiteral("entryId"), entryId } }),
        [] {},
        [this](const std::exception_ptr& error) {
            const auto code = exceptionMessage(error);
            emit toastRequested(UserErrorFormatter::classify(code) == UserErrorFormatter::Family::Permission
                        || code == QLatin1String("action_unavailable")
                    ? tr("This action is not permitted for this account.")
                    : tr("The action could not be completed. Reopen the menu to refresh available actions."),
                true);
        },
        "item action");
}

bool SourceHub::userItemStateAvailable(const QString& itemId) const
{
    const auto *provider = owner(itemId);
    return provider && accountEnabled(provider->id()) && provider->capabilities().testFlag(Provider::UserItemState);
}

bool SourceHub::collectionEditingAvailable(const QString& containerId) const
{
    const auto account = accountOf(containerId);
    return source(account) && accountEnabled(account)
        && m_registry->hasCapability(account, QStringLiteral("collectionEditing"));
}

QCoro::Task<QVariantMap> SourceHub::collectionCall(
    QString containerId, QString operation, QVariantMap arguments, QString scope)
{
    if (!collectionEditingAvailable(containerId))
        throw std::runtime_error("unsupported_capability");
    if (operation != QStringLiteral("collectionInfo") && operation != QStringLiteral("collectionRemove")
        && operation != QStringLiteral("collectionMove"))
        throw std::runtime_error("unsupported_capability");
    arguments.insert(QStringLiteral("containerId"), rawId(containerId));
    co_return co_await m_registry->callSource(
        accountOf(containerId), std::move(operation), std::move(arguments), std::move(scope));
}

QCoro::Task<PagedMovieItems> SourceHub::collectionEntries(
    QString containerId, std::optional<QString> cursor, QString scope)
{
    if (!collectionEditingAvailable(containerId))
        throw std::runtime_error("unsupported_capability");
    const QString account = accountOf(containerId);
    QVariantMap args { { QStringLiteral("containerId"), rawId(containerId) }, { QStringLiteral("limit"), 50 } };
    if (cursor)
        args.insert(QStringLiteral("cursor"), *cursor);
    QPointer<SourceHub> guard(this);
    const ItemStateRead read(m_ledger);
    auto page = co_await m_registry->callSourceMediaPage(
        account, QStringLiteral("collectionEntries"), std::move(args), 50, std::move(scope));
    if (!guard)
        throw std::runtime_error("cancelled");
    PagedMovieItems result;
    result.items = scopedItems(std::move(page.items), account, read);
    result.nextCursor = std::move(page.cursor);
    result.exhausted = page.exhausted;
    result.limit = 50;
    co_return result;
}

void SourceHub::cancelCollection(const QString& containerId)
{
    m_registry->cancelSourceScope(accountOf(containerId), QStringLiteral("collection-editor"));
}

void SourceHub::collectionChanged(const QString& containerId)
{
    emit contentChanged(containerId);
}

void SourceHub::setPlaybackPreferences(
    qint64 manualMaxBitrate, bool unlimitedLocalNetwork, bool preferRemux, int maxHeight)
{
    m_preferences = { { QStringLiteral("preferredMaxBitrate"), manualMaxBitrate },
        { QStringLiteral("unlimitedLocalNetwork"), unlimitedLocalNetwork },
        { QStringLiteral("preferRemux"), preferRemux }, { QStringLiteral("preferredMaxHeight"), maxHeight } };
    pushPlaybackContext();
    emit streamingQualityChanged();
}

void SourceHub::setPlaybackPreferenceResolver(std::function<QVariantMap(const QString&)> resolver)
{
    m_playbackPreferenceResolver = std::move(resolver);
    pushPlaybackContext();
}

void SourceHub::refreshPlaybackPreferences()
{
    pushPlaybackContext();
    emit streamingQualityChanged();
}

void SourceHub::setOverride(qint64 bitrate, int height)
{
    m_bitrate = bitrate;
    m_height = height;
    pushPlaybackContext();
}

void SourceHub::setPlaybackQueue(std::vector<ReportingQueueEntry> items, int index)
{
    if (items != m_reportingQueue) {
        m_reportingQueue = std::move(items);
        m_accountQueueRows.clear();
        m_queueLocations.clear();
        m_queueLocations.reserve(m_reportingQueue.size());
        for (const auto& item : m_reportingQueue) {
            QString account = accountOf(item.itemId);
            // A stopped/restarting source still owns its queued media.
            if (account.isEmpty()) {
                for (const auto& saved : m_registry->accountList()) {
                    if (item.itemId.startsWith(prefixOf(saved.id) + QLatin1Char(':'))) {
                        account = saved.id;
                        break;
                    }
                }
            }
            if (account.isEmpty()) {
                m_queueLocations.emplace_back(QString(), -1);
                continue;
            }
            auto& rows = m_accountQueueRows[account];
            m_queueLocations.emplace_back(account, static_cast<int>(rows.size()));
            QVariantMap row { { QStringLiteral("itemId"), rawId(item.itemId) },
                { QStringLiteral("mediaType"), item.audio ? QStringLiteral("audio") : QStringLiteral("video") } };
            if (!item.entryId.isEmpty())
                row.insert(QStringLiteral("entryId"), item.entryId);
            rows.append(row);
        }
        // Keep an empty revision for accounts whose last entry was removed.
        for (auto it = m_queueSnapshots.cbegin(); it != m_queueSnapshots.cend(); ++it) {
            if (!m_accountQueueRows.contains(it.key()))
                m_accountQueueRows.insert(it.key(), {});
        }
    }
    m_queueIndexes.clear();
    if (index >= 0 && index < static_cast<int>(m_queueLocations.size())) {
        const auto& [account, localIndex] = m_queueLocations[static_cast<size_t>(index)];
        if (!account.isEmpty())
            m_queueIndexes.insert(account, localIndex);
    }
    // Sources can repeat the snapshot on every progress report. Bound it after
    // splitting by account, keeping the current occurrence inside the window.
    constexpr int limit = 1000;
    constexpr int margin = 100;
    constexpr int minShift = 250;
    for (auto it = m_accountQueueRows.cbegin(); it != m_accountQueueRows.cend(); ++it) {
        const int current = m_queueIndexes.value(it.key(), -1);
        int& first = m_queueWindowStarts[it.key()];
        if (it->size() <= limit || first >= it->size())
            first = 0;
        if (current >= 0
            && ((first > 0 && current < first + margin)
                || (first + limit < it->size() && current >= first + limit - margin))) {
            // Recenter in one jump. Near the ends allow a shorter last window
            // and avoid leaving a tiny step back to the beginning.
            first = current - limit / 2;
            if (first < minShift)
                first = 0;
        }
        if (current >= 0)
            m_queueIndexes[it.key()] = current - first;
        const auto rows = it->mid(first, limit);
        auto& snapshot = m_queueSnapshots[it.key()];
        if (snapshot.isEmpty() || snapshot.value(QStringLiteral("items")).toList() != rows) {
            snapshot = { { QStringLiteral("revision"), QString::number(++m_queueRevision) },
                { QStringLiteral("items"), rows } };
        }
    }
    for (const Entry& entry : std::as_const(m_entries)) {
        if (auto *portable = qobject_cast<PortableProvider *>(entry.provider.data()))
            portable->setPlaybackQueueContext(
                m_queueSnapshots.value(entry.accountId), m_queueIndexes.value(entry.accountId, -1));
    }
}

void SourceHub::setVideoPreviewsEnabled(bool enabled)
{
    if (m_videoPreviewsEnabled == enabled)
        return;
    m_videoPreviewsEnabled = enabled;
    pushPlaybackContext();
}

void SourceHub::pushPlaybackContext()
{
    // The viewer's pick in the player wins over the standing preference.
    QVariantMap base = m_preferences;
    base.insert(QStringLiteral("maxBitrate"), m_bitrate);
    base.insert(QStringLiteral("maxHeight"), m_height);
    base.insert(QStringLiteral("videoCodecs"), m_videoCodecs);
    base.insert(QStringLiteral("restrictVideoCodecs"), m_restrictVideoCodecs);
    base.insert(QStringLiteral("videoPreviews"), m_videoPreviewsEnabled);
    for (const Entry& entry : std::as_const(m_entries)) {
        if (auto *portable = qobject_cast<PortableProvider *>(entry.provider.data())) {
            QVariantMap context = base;
            const auto preferences
                = m_playbackPreferenceResolver ? m_playbackPreferenceResolver(entry.accountId) : m_preferences;
            for (auto it = preferences.cbegin(); it != preferences.cend(); ++it)
                context.insert(it.key(), it.value());
            context.insert(QStringLiteral("measuredBitrate"), linkCeiling(entry.accountId));
            portable->setPlaybackContext(context);
            portable->setPlaybackQueueContext(
                m_queueSnapshots.value(entry.accountId), m_queueIndexes.value(entry.accountId, -1));
        }
    }
}

qint64 SourceHub::linkCeiling(const QString& accountId) const
{
    return m_registry->linkEstimate(accountId).ceiling();
}

qint64 SourceHub::linkCarried(const QString& accountId) const
{
    return m_registry->linkEstimate(accountId).carried();
}

void SourceHub::linkChanged(const QString& accountId, const LinkEstimate& before)
{
    const LinkEstimate now = m_registry->linkEstimate(accountId);
    if (now.ceiling() != before.ceiling())
        pushPlaybackContext();
    if (now.ceiling() != before.ceiling() || now.about != before.about || now.atLeast != before.atLeast)
        emit streamingQualityChanged();
}

void SourceHub::cancelSpeedTest()
{
    m_speedTestTimer.stop();
    if (m_speedTestAccount.isEmpty())
        return;
    // What an interrupted test saw is not kept: it ran beside something else.
    // Its start still counts as this hour's test.
    const QString account = std::exchange(m_speedTestAccount, {});
    m_quietChecks = 0;
    ++m_speedTestGeneration;
    auto entry = m_entries.find(prefixOf(account));
    if (entry != m_entries.end())
        entry->speedState = Entry::SpeedState::Idle;
    m_registry->cancelSourceScope(account, QStringLiteral("speed-test"));
}

void SourceHub::setPlaybackActive(bool active)
{
    if (m_playbackActive == active)
        return;
    m_playbackActive = active;
    // A test beside a film takes from the film and measures what the film left.
    if (active)
        cancelSpeedTest();
    else if (m_speedTestAccount.isEmpty())
        m_speedTestTimer.start(kSpeedTestPauseMs);
    emit streamingQualityChanged();
}

void SourceHub::holdSpeedTests(QObject *transfer)
{
    ++m_transfers;
    cancelSpeedTest();
    connect(transfer, &QObject::destroyed, this, [this] {
        if (--m_transfers == 0)
            m_speedTestTimer.start(kSpeedTestPauseMs);
    });
    emit streamingQualityChanged();
}

void SourceHub::setPicturesLoading(bool loading)
{
    if (std::exchange(m_picturesLoading, loading) == loading || !loading)
        return;
    if (m_speedTestAccount.isEmpty() || m_speedTestByViewer)
        return;
    cancelSpeedTest();
    m_speedTestTimer.start(1000);
    emit streamingQualityChanged();
}

void SourceHub::noteDownloadSpeed(const QString& itemId, const QUrl& url, qint64 bitsPerSecond)
{
    // A download proves the line carries what it brought, never that it carries no more.
    const QString account = accountOf(itemId);
    const QUrl origin = url.adjusted(QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment);
    if (!m_entries.contains(prefixOf(account)) || origin != m_registry->lastPlaybackOrigin(account))
        return;
    const LinkEstimate before = m_registry->linkEstimate(account);
    m_registry->updateLinkEstimate(
        account, origin, [&](LinkEstimate& link, qint64 now) { return link.delivered(bitsPerSecond, now); });
    linkChanged(account, before);
}

void SourceHub::prepareMoviePlayback(const QString& itemId)
{
    // mpv sends a HEAD. Never speculate on a metered link or guess a
    // media host from the catalogue server. The registry checks consent.
    if (m_metered || offline())
        return;
    const QUrl origin = m_registry->lastPlaybackOrigin(accountOf(itemId));
    if (!origin.isEmpty())
        emit m_playback->mediaOriginWanted(origin, QStringLiteral("Movie"));
}

void SourceHub::setMetered(bool metered)
{
    if (std::exchange(m_metered, metered) == metered)
        return;
    if (metered)
        cancelSpeedTest();
    if (!metered && !m_playbackActive && m_speedTestAccount.isEmpty())
        m_speedTestTimer.start(0);
    emit streamingQualityChanged();
}

void SourceHub::refreshSpeedTests()
{
    cancelSpeedTest();
    for (Provider *provider : sources()) {
        if (!provider->capabilities().testFlag(Provider::SpeedTest))
            continue;
        Entry& entry = m_entries[prefixOf(provider->id())];
        entry.speedState = Entry::SpeedState::Idle;
        entry.speedRequested = true;
    }
    m_speedTestTimer.start(0);
    emit streamingQualityChanged();
}

void SourceHub::networkKindChanged()
{
    // A test that ran across the change measured neither line. One that
    // failed on the other network may work on this one.
    cancelSpeedTest();
    for (Entry& entry : m_entries) {
        if (entry.speedState == Entry::SpeedState::Failed)
            entry.speedState = Entry::SpeedState::Idle;
    }
    pushPlaybackContext();
    if (!m_playbackActive && m_transfers == 0)
        m_speedTestTimer.start(kSpeedTestPauseMs);
    emit streamingQualityChanged();
}

bool SourceHub::wantsSpeedTest(const Entry& entry) const
{
    if (m_metered || !entry.provider || !entry.provider->capabilities().testFlag(Provider::SpeedTest))
        return false;
    if (entry.speedRequested)
        return true;
    if (entry.speedState != Entry::SpeedState::Idle)
        return false;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 started = entry.speedTestStartedMs.value(ProviderRegistry::networkKind());
    if (started > 0 && now >= started && now - started < LinkEstimate::kTestAgainMs)
        return false;
    return m_registry->linkEstimate(entry.accountId).asksForTest(now);
}

bool SourceHub::loadingBeside() const
{
    // A running test is one operation itself.
    return m_picturesLoading || inFlightRequests() > (m_speedTestAccount.isEmpty() ? 0 : 1);
}

void SourceHub::startNextSpeedTest()
{
    if (m_playbackActive || m_transfers > 0)
        return;
    if (!m_speedTestAccount.isEmpty()) {
        // Lists that load beside a test take from what it measures.
        if (!m_speedTestByViewer && loadingBeside()) {
            cancelSpeedTest();
            emit streamingQualityChanged();
        }
        m_speedTestTimer.start(1000);
        return;
    }
    for (Provider *provider : sources()) {
        const QString account = provider->id();
        Entry& entry = m_entries[prefixOf(account)];
        if (!wantsSpeedTest(entry))
            continue;
        // A test the viewer asked for starts at once. Any other waits until
        // nothing else has loaded for a while, however long that takes.
        if (!entry.speedRequested) {
            m_quietChecks = loadingBeside() ? 0 : m_quietChecks + 1;
            if (m_quietChecks <= kQuietChecks) {
                if (std::exchange(m_waitingForQuiet, m_quietChecks == 0) != (m_quietChecks == 0))
                    emit streamingQualityChanged();
                m_speedTestTimer.start(1000);
                return;
            }
        }
        m_waitingForQuiet = false;
        m_speedTestByViewer = std::exchange(entry.speedRequested, false);
        entry.speedState = Entry::SpeedState::Running;
        // The start is written down here and with the account's number, so
        // that a test which is cancelled, or whose result lands under an
        // address nothing reads, is not started again and again.
        entry.speedTestStartedMs.insert(ProviderRegistry::networkKind(), QDateTime::currentMSecsSinceEpoch());
        m_registry->updateLinkEstimate(account, {}, [](LinkEstimate& link, qint64 now) {
            link.testedAtMs = now;
            return true;
        });
        m_speedTestAccount = account;
        const quint64 generation = ++m_speedTestGeneration;
        emit streamingQualityChanged();
        const auto finish = [this, account, generation](const QVariantMap& result) {
            if (generation != m_speedTestGeneration)
                return;
            m_speedTestAccount.clear();
            // The next server follows at once: nothing else loaded meanwhile.
            m_quietChecks = kQuietChecks;
            auto entry = m_entries.find(prefixOf(account));
            if (entry != m_entries.end()) {
                const bool valid = m_registry->recordSpeedTest(account, result);
                entry->speedState = valid ? Entry::SpeedState::Idle : Entry::SpeedState::Failed;
                if (valid)
                    pushPlaybackContext();
            }
            emit streamingQualityChanged();
            m_speedTestTimer.start(0);
        };
        Async::runScoped(
            this, m_registry->callSource(account, QStringLiteral("speedTest"), {}, QStringLiteral("speed-test")),
            finish, [finish](const std::exception_ptr&) { finish({}); }, "provider speed test");
        m_speedTestTimer.start(1000);
        return;
    }
    if (std::exchange(m_waitingForQuiet, false))
        emit streamingQualityChanged();
}

QString SourceHub::speedDescription(const Entry& entry) const
{
    const LinkEstimate link = m_registry->linkEstimate(entry.accountId);
    QString detail;
    if (link.about > 0)
        detail = tr("Connection speed: %1").arg(formatBitrate(link.about));
    else if (link.atLeast > 0)
        detail = tr("At least %1").arg(formatBitrate(link.atLeast));
    if (entry.speedState == Entry::SpeedState::Running)
        return detail.isEmpty() ? tr("Measuring connection speed…") : tr("%1 · Measuring…").arg(detail);
    if (entry.speedState == Entry::SpeedState::Failed)
        return detail.isEmpty() ? tr("Spool couldn’t measure this connection. Try the test again.")
                                : tr("%1 · Last test failed").arg(detail);
    if (!detail.isEmpty() || !entry.provider || !entry.provider->capabilities().testFlag(Provider::SpeedTest))
        return detail;
    if (m_metered)
        return tr("Spool waits for an unmetered network to save data.");
    // A test that was cut short left no number, and the next is an hour away.
    if (!wantsSpeedTest(entry))
        return tr("Not measured yet. Spool measures when nothing else is loading.");
    if (m_playbackActive)
        return tr("Speed test deferred until playback stops");
    if (m_waitingForQuiet)
        return tr("Not measured yet. Spool measures when nothing else is loading.");
    return tr("Waiting to measure connection speed…");
}

QString SourceHub::speedTestDescription() const
{
    QStringList descriptions;
    for (Provider *provider : sources()) {
        if (!provider->capabilities().testFlag(Provider::SpeedTest))
            continue;
        const auto& entry = m_entries.value(prefixOf(provider->id()));
        const LinkEstimate link = m_registry->linkEstimate(provider->id());
        if (entry.speedState == Entry::SpeedState::Failed && link.about <= 0 && link.atLeast <= 0)
            descriptions.append(
                tr("Spool couldn’t measure the connection for %1. Try the test again.").arg(provider->displayName()));
        else
            descriptions.append(provider->displayName() + QStringLiteral(": ") + speedDescription(entry));
    }
    return descriptions.join(QLatin1Char('\n'));
}

QVariantMap SourceHub::speedTestStatus() const
{
    QVariantList accounts;
    for (Provider *provider : sources()) {
        if (!provider->capabilities().testFlag(Provider::SpeedTest))
            continue;
        const auto entry = m_entries.constFind(prefixOf(provider->id()));
        if (entry == m_entries.cend())
            continue;
        const LinkEstimate link = m_registry->linkEstimate(provider->id());
        QString moduleId;
        for (const ProviderAccount& account : m_registry->accountList()) {
            if (account.id == provider->id()) {
                moduleId = account.module;
                break;
            }
        }
        // What the transport learned of its own requests while films played.
        const QVariantMap profile = m_registry->playbackNetworkProfile(provider->id());
        QVariantList curve;
        for (const QVariant& value : profile.value(QStringLiteral("transport-samples")).toList()) {
            const QVariantMap sample = value.toMap();
            curve.append(QVariantMap { { QStringLiteral("requests"), sample.value(QStringLiteral("requests")).toInt() },
                { QStringLiteral("httpVersion"), sample.value(QStringLiteral("http-version")).toInt() },
                { QStringLiteral("receiveProfile"), sample.value(QStringLiteral("receive-profile")).toInt() },
                { QStringLiteral("receiveBytes"), sample.value(QStringLiteral("receive-bytes")).toLongLong() },
                { QStringLiteral("rangeBytes"), sample.value(QStringLiteral("range-bytes")).toLongLong() },
                { QStringLiteral("mbps"),
                    sample.value(QStringLiteral("ordered-bytes-per-second")).toDouble() * 8.0 / 1'000'000.0 } });
        }
        accounts.append(QVariantMap { { QStringLiteral("index"), int(accounts.size()) },
            { QStringLiteral("measuredMbps"), link.ceiling() / 1'000'000.0 },
            { QStringLiteral("aboutMbps"), link.about / 1'000'000.0 },
            { QStringLiteral("atLeastMbps"), link.atLeast / 1'000'000.0 },
            { QStringLiteral("accountId"), provider->id() }, { QStringLiteral("moduleId"), moduleId },
            { QStringLiteral("selectedRequests"), profile.value(QStringLiteral("last-selected-requests"), 1).toInt() },
            { QStringLiteral("laneMbps"), curve },
            { QStringLiteral("running"), entry->speedState == Entry::SpeedState::Running },
            { QStringLiteral("pending"), wantsSpeedTest(*entry) },
            { QStringLiteral("failed"), entry->speedState == Entry::SpeedState::Failed } });
    }
    return { { QStringLiteral("pausedForPlayback"), m_playbackActive }, { QStringLiteral("accounts"), accounts } };
}

QVariantList SourceHub::accountStatus() const
{
    QSet<QString> browsed;
    for (Provider *provider : sources())
        browsed.insert(provider->id());
    QVariantList accounts;
    for (const QVariant& value : m_registry->accounts()) {
        const QVariantMap account = value.toMap();
        accounts.append(QVariantMap { { QStringLiteral("moduleId"), account.value(QStringLiteral("moduleId")) },
            { QStringLiteral("connectionState"), account.value(QStringLiteral("connectionState")) },
            { QStringLiteral("enabled"), account.value(QStringLiteral("enabled")) },
            { QStringLiteral("browsed"), browsed.contains(account.value(QStringLiteral("id")).toString()) } });
    }
    return accounts;
}

QString SourceHub::autoDescription() const
{
    const auto entry = m_entries.constFind(prefixOf(m_playbackAccount));
    QStringList details;
    const auto preferences
        = m_playbackPreferenceResolver ? m_playbackPreferenceResolver(m_playbackAccount) : m_preferences;
    const qint64 preferred = preferences.value(QStringLiteral("preferredMaxBitrate")).toLongLong();
    if (preferred > 0)
        details.append(tr("Settings limit: %1").arg(formatBitrate(preferred)));
    if (entry != m_entries.cend() && entry->provider && entry->provider->capabilities().testFlag(Provider::SpeedTest)) {
        if (const QString speed = speedDescription(*entry); !speed.isEmpty())
            details.append(speed);
    }
    if (details.isEmpty())
        return tr("Original quality");
    return details.join(QStringLiteral(" · "));
}

MovieItem SourceHub::scopedItem(MovieItem item, const QString& accountId) const
{
    item.id = scoped(accountId, item.id);
    item.seriesId = scoped(accountId, item.seriesId);
    item.seasonId = scoped(accountId, item.seasonId);
    item.albumId = scoped(accountId, item.albumId);
    item.backdropItemId = scoped(accountId, item.backdropItemId);
    item.thumbItemId = scoped(accountId, item.thumbItemId);
    item.mediaFileId = scoped(accountId, item.mediaFileId);
    item.channelId = scoped(accountId, item.channelId);
    item.airingId = scoped(accountId, item.airingId);
    for (QString& coveredId : item.coveredItemIds)
        coveredId = scoped(accountId, coveredId);
    for (PersonItem& person : item.people)
        person.id = scoped(accountId, person.id);
    if (item.itemType == QStringLiteral("TvChannel") || item.itemType == QStringLiteral("TvProgram")) {
        Provider *owner = source(accountId);
        item.tunable = owner && owner->liveTv();
    }
    return item;
}

std::vector<MovieItem> SourceHub::scopedItems(
    std::vector<MovieItem> items, const QString& accountId, const ItemStateRead& read) const
{
    for (MovieItem& item : items) {
        item = scopedItem(std::move(item), accountId);
        m_ledger->overlay(item, &read);
    }
    return items;
}

std::vector<MovieItem> SourceHub::scopedRows(
    std::vector<MovieItem> items, const QString& accountId, const ItemStateRead& read) const
{
    for (MovieItem& item : items)
        item = scopedItem(std::move(item), accountId);
    return m_ledger->joinEpisodes(std::move(items), &read);
}

template <typename Fetch> QCoro::Task<std::vector<MovieItem>> SourceHub::gather(Fetch fetch, int limit, bool searchOnly)
{
    const QPointer<SourceHub> guard(this);
    const ItemStateRead read(m_ledger);
    // Tasks start eagerly, so every account is asked before any is awaited.
    std::vector<std::pair<QString, QCoro::Task<std::vector<MovieItem>>>> pending;
    for (Provider *provider : sources()) {
        if (searchOnly && !provider->search())
            continue;
        pending.emplace_back(provider->id(), fetch(provider));
    }
    std::vector<std::pair<QString, std::vector<MovieItem>>> answers;
    for (auto& [accountId, task] : pending) {
        try {
            auto items = co_await std::move(task);
            if (!guard)
                co_return {};
            answers.emplace_back(accountId, std::move(items));
        } catch (const std::exception& error) {
            qWarning().noquote() << "hub: merged list unavailable from" << failureSource(guard, accountId, error);
        }
    }
    if (!guard)
        co_return {};
    // Scoped once all are in: an item can change while a slower account answers.
    std::vector<std::vector<MovieItem>> lists;
    // Its viewer can have stepped aside since, or be on their way out.
    for (auto& [accountId, items] : answers) {
        if (accountEnabled(accountId))
            lists.push_back(scopedRows(std::move(items), accountId, read));
    }
    co_return interleave(std::move(lists), limit);
}

bool SourceHub::signedIn() const
{
    return !sources().empty();
}

QString SourceHub::libraryScopeKey() const
{
    QStringList keys;
    for (Provider *provider : sources())
        keys.append(prefixOf(provider->id()));
    return keys.join(QLatin1Char('+'));
}

QCoro::Task<std::vector<MovieItem>> SourceHub::fetchPlayableList(QString id, QString type, QString scope, int limit)
{
    const QPointer<SourceHub> guard(this);
    const auto descriptor = type == u"Playlist" ? BrowseDescriptor::playlist(id) : BrowseDescriptor::folderChildren(id);
    std::vector<MovieItem> rows;
    std::optional<QString> cursor;
    QSet<QString> seen;
    int offset = 0;
    for (;;) {
        PagedMovieItems page;
        for (bool again = false;; again = true) {
            if (again)
                co_await QCoro::sleepFor(std::chrono::seconds(2));
            if (!guard)
                throw std::runtime_error("source_changed");
            // Without its account a list would look empty.
            if (!source(accountOf(id)))
                throw std::runtime_error("source_unavailable");
            try {
                page = co_await fetchBrowsePage(descriptor, offset, 100, {}, cursor, scope);
                break;
            } catch (const std::exception& error) {
                if (again || QByteArrayView(error.what()) == "action_cancelled")
                    throw;
            }
        }
        if (!guard)
            throw std::runtime_error("source_changed");
        offset += int(page.items.size());
        for (auto& item : page.items)
            if (!item.id.isEmpty() && item.playable && item.isPlayable())
                rows.push_back(std::move(item));
        if (limit > 0 && int(rows.size()) >= limit) {
            rows.resize(size_t(limit));
            co_return rows;
        }
        if (page.exhausted)
            co_return rows;
        cursor = std::move(page.nextCursor);
        if (!cursor || cursor->isEmpty() || seen.contains(*cursor))
            throw std::runtime_error("invalid_pagination");
        seen.insert(*cursor);
    }
}

QCoro::Task<PagedMovieItems> SourceHub::fetchBrowsePage(BrowseDescriptor descriptor, int startIndex, int limit,
    QVariantMap queryOptions, std::optional<QString> cursor, QString scope)
{
    const QString account = accountOf(descriptor);
    Provider *provider = source(account);
    if (!provider)
        co_return PagedMovieItems { {}, 0, startIndex, limit };
    descriptor.id = rawId(descriptor.id);
    descriptor.seriesId = rawId(descriptor.seriesId);
    descriptor.seasonId = rawId(descriptor.seasonId);
    descriptor.openedFrom = rawId(descriptor.openedFrom);
    const QPointer<SourceHub> guard(this);
    const ItemStateRead read(m_ledger);
    PagedMovieItems page = co_await provider->catalog()->fetchBrowsePage(
        descriptor, startIndex, limit, std::move(queryOptions), std::move(cursor), std::move(scope));
    if (!guard)
        throw std::runtime_error("source_changed");
    // Rows stay one per provider item: offsets and totals count those, and a
    // file split across a page boundary is joined where pages are stitched.
    page.items = scopedItems(std::move(page.items), account, read);
    co_return page;
}

void SourceHub::cancelBrowseJump(const BrowseDescriptor& descriptor, int startIndex)
{
    if (Provider *provider = source(accountOf(descriptor))) {
        BrowseDescriptor raw = descriptor;
        raw.id = rawId(raw.id);
        raw.seriesId = rawId(raw.seriesId);
        provider->catalog()->cancelBrowseJump(raw, startIndex);
    }
}

void SourceHub::cancelRequests(const QString& scope)
{
    if (scope.isEmpty())
        return;
    QStringList accounts;
    for (const Entry& entry : std::as_const(m_entries))
        accounts.append(entry.accountId);
    for (const auto& account : accounts)
        m_registry->cancelSourceReadScope(account, scope);
}

QCoro::Task<std::vector<BrowseIndexEntry>> SourceHub::fetchBrowseIndex(
    BrowseDescriptor descriptor, QVariantMap queryOptions, QString scope)
{
    Provider *provider = source(accountOf(descriptor));
    if (!provider)
        co_return {};
    descriptor.id = rawId(descriptor.id);
    co_return co_await provider->catalog()->fetchBrowseIndex(
        std::move(descriptor), std::move(queryOptions), std::move(scope));
}

QCoro::Task<MovieItem> SourceHub::fetchItemDetails(QString itemId, QString scope)
{
    const QString account = accountOf(itemId);
    Provider *provider = source(account);
    if (!provider)
        throw std::runtime_error("source_unavailable");
    const QPointer<SourceHub> guard(this);
    const ItemStateRead read(m_ledger);
    auto item = co_await provider->catalog()->fetchItemDetails(rawId(itemId), std::move(scope));
    if (!guard)
        throw std::runtime_error("source_changed");
    item = scopedItem(std::move(item), account);
    m_ledger->overlay(item, &read);
    co_return item;
}

QCoro::Task<std::vector<MovieItem>> SourceHub::fetchSeasons(QString seriesId, QString scope)
{
    const QString account = accountOf(seriesId);
    Provider *provider = source(account);
    if (!provider)
        co_return {};
    const QPointer<SourceHub> guard(this);
    const ItemStateRead read(m_ledger);
    auto items = co_await provider->catalog()->fetchSeasons(rawId(seriesId), std::move(scope));
    orderSeasons(items);
    co_return guard ? scopedItems(std::move(items), account, read) : std::vector<MovieItem> {};
}

QCoro::Task<std::vector<MovieItem>> SourceHub::fetchEpisodes(QString seriesId, QString seasonId, QString scope)
{
    const QString account = accountOf(seriesId);
    Provider *provider = source(account);
    if (!provider)
        co_return {};
    const QPointer<SourceHub> guard(this);
    const ItemStateRead read(m_ledger);
    auto items = co_await provider->catalog()->fetchEpisodes(rawId(seriesId), rawId(seasonId), std::move(scope));
    orderSeasons(items);
    co_return guard ? scopedRows(std::move(items), account, read) : std::vector<MovieItem> {};
}

QCoro::Task<std::vector<MovieItem>> SourceHub::fetchResumeItems(int limit)
{
    co_return co_await gather([limit](Provider *p) { return p->catalog()->fetchResumeItems(limit); }, limit);
}

QCoro::Task<std::vector<MovieItem>> SourceHub::fetchNextUpEpisodes(int limit)
{
    co_return co_await gather([limit](Provider *p) { return p->catalog()->fetchNextUpEpisodes(limit); }, limit);
}

QVariantList SourceHub::liveTvAccounts() const
{
    QVariantList accounts;
    for (Provider *provider : sources()) {
        if (!provider->liveTv())
            continue;
        const QVariantMap origin = originOf(scoped(provider->id(), QStringLiteral("x")));
        accounts.append(
            QVariantMap { { QStringLiteral("id"), provider->id() }, { QStringLiteral("name"), provider->displayName() },
                { QStringLiteral("server"), origin.value(QStringLiteral("serverName")) } });
    }
    return accounts;
}

QCoro::Task<PagedMovieItems> SourceHub::fetchChannels(
    QString accountId, int offset, int limit, LiveTvChannelQuery query, QString scope)
{
    Provider *provider = source(accountId);
    LiveTvSource *live = provider ? provider->liveTv() : nullptr;
    if (!live)
        co_return PagedMovieItems { {}, 0, offset, limit };
    const QPointer<SourceHub> guard(this);
    const ItemStateRead read(m_ledger);
    PagedMovieItems page = co_await live->fetchChannels(accountId, offset, limit, std::move(query), std::move(scope));
    if (!guard)
        co_return PagedMovieItems { {}, 0, offset, limit };
    page.items = scopedItems(std::move(page.items), accountId, read);
    co_return page;
}

QCoro::Task<std::vector<LiveProgramme>> SourceHub::fetchGuide(
    QStringList channelIds, qint64 startMs, qint64 endMs, QString scope)
{
    if (channelIds.isEmpty())
        co_return {};
    const QString account = accountOf(channelIds.constFirst());
    QStringList raw;
    raw.reserve(channelIds.size());
    for (const QString& channelId : std::as_const(channelIds)) {
        // One lineup per request: a guide never mixes accounts.
        if (accountOf(channelId) != account)
            throw std::runtime_error("invalid_channels");
        raw.append(rawId(channelId));
    }
    Provider *provider = source(account);
    LiveTvSource *live = provider ? provider->liveTv() : nullptr;
    if (!live)
        co_return {};
    const QPointer<SourceHub> guard(this);
    std::vector<LiveProgramme> cells = co_await live->fetchGuide(raw, startMs, endMs, std::move(scope));
    if (!guard)
        co_return {};
    for (LiveProgramme& cell : cells) {
        cell.id = scoped(account, cell.id);
        cell.channelId = scoped(account, cell.channelId);
    }
    co_return cells;
}

QCoro::Task<std::vector<MovieItem>> SourceHub::fetchOnNow(int limit)
{
    co_return co_await gather(
        [limit](Provider *p) {
            LiveTvSource *live = p->liveTv();
            return live ? live->fetchOnNow(limit) : []() -> QCoro::Task<std::vector<MovieItem>> { co_return {}; }();
        },
        limit);
}

QCoro::Task<LiveGuideRange> SourceHub::fetchGuideRange(QString accountId)
{
    Provider *provider = source(accountId);
    LiveTvSource *live = provider ? provider->liveTv() : nullptr;
    if (!live) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        co_return LiveGuideRange { now - 3600000, now + 7 * 24 * 3600000LL };
    }
    co_return co_await live->fetchGuideRange(accountId);
}

void SourceHub::cancelLiveTvRequests(const QString& scope)
{
    for (Provider *provider : sources()) {
        if (LiveTvSource *live = provider->liveTv())
            live->cancelLiveTvRequests(scope);
    }
}

QCoro::Task<std::vector<MovieItem>> SourceHub::fetchLatestItems(QString parentId, int limit)
{
    if (parentId.isEmpty())
        co_return co_await gather([limit](Provider *p) { return p->catalog()->fetchLatestItems({}, limit); }, limit);
    const QString account = accountOf(parentId);
    Provider *provider = source(account);
    if (!provider)
        co_return {};
    const QPointer<SourceHub> guard(this);
    const ItemStateRead read(m_ledger);
    auto items = co_await provider->catalog()->fetchLatestItems(rawId(parentId), limit);
    co_return guard ? scopedRows(std::move(items), account, read) : std::vector<MovieItem> {};
}

QCoro::Task<std::vector<MovieItem>> SourceHub::fetchSimilarItems(QString itemId, int limit, QString scope)
{
    const QString account = accountOf(itemId);
    Provider *provider = source(account);
    if (!provider)
        co_return {};
    const QPointer<SourceHub> guard(this);
    const ItemStateRead read(m_ledger);
    auto items = co_await provider->catalog()->fetchSimilarItems(rawId(itemId), limit, std::move(scope));
    co_return guard ? scopedItems(std::move(items), account, read) : std::vector<MovieItem> {};
}

QCoro::Task<std::vector<MovieItem>> SourceHub::fetchRelatedMedia(QString itemId, QString kind, QString scope)
{
    const QString account = accountOf(itemId);
    Provider *provider = source(account);
    if (!provider)
        co_return {};
    const QPointer<SourceHub> guard(this);
    const ItemStateRead read(m_ledger);
    auto items = co_await provider->catalog()->fetchRelatedMedia(rawId(itemId), kind, std::move(scope));
    co_return guard ? scopedItems(std::move(items), account, read) : std::vector<MovieItem> {};
}

QCoro::Task<PersonCredits> SourceHub::fetchItemsByPerson(QString personId, int maximumItems, QString scope)
{
    const QString account = accountOf(personId);
    Provider *provider = source(account);
    if (!provider)
        co_return PersonCredits {};
    const QPointer<SourceHub> guard(this);
    const ItemStateRead read(m_ledger);
    PersonCredits credits = co_await provider->catalog()->fetchItemsByPerson(rawId(personId), maximumItems, scope);
    if (!guard)
        co_return PersonCredits {};
    credits.items = scopedItems(std::move(credits.items), account, read);
    credits.relatedSeries = scopedItems(std::move(credits.relatedSeries), account, read);

    // Servers have no ID for a person in common. A title does, and names its
    // people: the same name in the same title is the same person.
    std::vector<MovieItem> titles;
    for (const MovieItem& item : credits.items) {
        if (titles.size() < 3 && (item.itemType == QLatin1String("Movie") || item.itemType == QLatin1String("Series")))
            titles.push_back(item);
    }
    auto plan = co_await searchPlan();
    if (!guard)
        co_return PersonCredits {};
    const auto own = std::ranges::find(plan, account, &SearchTarget::accountId);
    if (titles.empty() || own == plan.end())
        co_return credits;
    const QString server = own->server;
    std::erase_if(plan, [&](const SearchTarget& target) {
        return target.server == server || !target.saved || !accountReachable(target.accountId);
    });
    if (plan.empty())
        co_return credits;
    QString name;
    try {
        const MovieItem details = co_await provider->catalog()->fetchItemDetails(rawId(titles.front().id), scope);
        for (const PersonItem& person : details.people) {
            if (person.id == rawId(personId))
                name = person.name;
        }
    } catch (const std::exception& error) {
        qWarning().noquote() << "hub: person's name unavailable from" << failureSource(guard, account, error);
    }
    if (!guard)
        co_return PersonCredits {};
    if (name.isEmpty())
        co_return credits;

    // Its own server has answered: the others get a few seconds to add theirs.
    struct Elsewhere {
        std::vector<PersonCredits> found;
        size_t pending = 0;
        QTimer wait;
    };
    const auto others = std::make_shared<Elsewhere>();
    others->found.resize(plan.size());
    others->pending = plan.size();
    others->wait.setSingleShot(true);
    others->wait.start(kPersonElsewhereMs);
    const auto answered = [others] {
        if (--others->pending == 0)
            others->wait.start(0);
    };
    for (size_t index = 0; index < plan.size(); ++index) {
        Async::runDetached(
            fetchCreditsElsewhere(plan[index].accountId, name, titles, scope),
            [others, index, answered](PersonCredits more) {
                others->found[index] = std::move(more);
                answered();
            },
            [answered](const std::exception_ptr&) { answered(); }, "a person's titles elsewhere");
    }
    co_await qCoro(&others->wait, &QTimer::timeout);
    if (!guard)
        co_return PersonCredits {};

    // One title on several servers is one row with a choice of sources, as in
    // a search. A show's episodes come from the first server that has any.
    SearchRun run(m_ledger);
    run.limit = std::numeric_limits<int>::max();
    run.plan.push_back({ account, server });
    run.found.push_back(std::move(credits.items));
    std::vector<MovieItem> episodes;
    QSet<QString> shows;
    const auto takeEpisodes = [&](std::vector<MovieItem>& items) {
        QSet<QString> added;
        std::erase_if(items, [&](MovieItem& item) {
            if (item.itemType != QLatin1String("Episode"))
                return false;
            const QString show = folded(item.seriesName);
            if (!shows.contains(show)) {
                added.insert(show);
                episodes.push_back(std::move(item));
            }
            return true;
        });
        shows.unite(added);
    };
    takeEpisodes(run.found.front());
    for (size_t index = 0; index < plan.size(); ++index) {
        takeEpisodes(others->found[index].items);
        run.plan.push_back(plan[index]);
        run.found.emplace_back();
        run.found.push_back(std::move(others->found[index].items));
        credits.relatedSeries.insert(credits.relatedSeries.end(), others->found[index].relatedSeries.begin(),
            others->found[index].relatedSeries.end());
    }
    QHash<QString, QStringList> copies;
    credits.items = run.merged(&copies);
    // As on one server, a credit for the whole show stands for its episodes.
    std::erase_if(episodes, [&](const MovieItem& episode) {
        return std::ranges::any_of(credits.items, [&](const MovieItem& item) {
            return item.itemType == QLatin1String("Series") && accountOf(item.id) != accountOf(episode.id)
                && folded(item.title) == folded(episode.seriesName);
        });
    });
    credits.items.insert(credits.items.end(), episodes.begin(), episodes.end());
    // What a search found of a title may be more than what these servers have.
    for (auto& items : run.found) {
        std::erase_if(items,
            [&](const MovieItem& item) { return copies.value(item.id).size() <= m_alternates.value(item.id).size(); });
    }
    rememberAlternates(run, copies);
    co_return credits;
}

QCoro::Task<PersonCredits> SourceHub::fetchCreditsElsewhere(
    QString accountId, QString person, std::vector<MovieItem> titles, QString scope)
{
    const QPointer<SourceHub> guard(this);
    const QPointer<Provider> provider(source(accountId));
    const ItemStateRead read(m_ledger);
    const auto current = [&] { return guard && provider && source(accountId) == provider; };
    try {
        for (const MovieItem& title : titles) {
            SearchTypes types;
            if (provider->capabilities().testFlag(Provider::SearchItemTypes))
                types.include = { title.itemType };
            SearchRun run(m_ledger);
            run.limit = std::numeric_limits<int>::max();
            run.plan = { { accountOf(title.id), {} }, { accountId, accountId } };
            run.found
                = { { title }, {}, co_await provider->search()->searchItemsInScope(title.title, 20, scope, types) };
            if (!current())
                co_return PersonCredits {};
            for (MovieItem& item : run.found.back())
                item.id = scoped(accountId, item.id);
            QHash<QString, QStringList> copies;
            run.merged(&copies);
            for (const QString& copy : copies.value(title.id)) {
                if (copy == title.id)
                    continue;
                const MovieItem details = co_await provider->catalog()->fetchItemDetails(rawId(copy), scope);
                if (!current())
                    co_return PersonCredits {};
                const auto same = std::ranges::find(details.people, person, &PersonItem::name);
                if (same == details.people.end())
                    continue;
                PersonCredits credits = co_await provider->catalog()->fetchItemsByPerson(same->id, 4000, scope);
                if (!current())
                    co_return PersonCredits {};
                credits.items = scopedItems(std::move(credits.items), accountId, read);
                credits.relatedSeries = scopedItems(std::move(credits.relatedSeries), accountId, read);
                co_return credits;
            }
        }
    } catch (const std::exception& error) {
        qWarning().noquote() << "hub: a person's titles unavailable from" << failureSource(guard, accountId, error);
    }
    co_return PersonCredits {};
}

QCoro::Task<std::vector<LibraryItem>> SourceHub::fetchLibraries()
{
    co_return (co_await fetchLibraryListing()).libraries;
}

QCoro::Task<SourceHub::LibraryListing> SourceHub::fetchLibraryListing(
    std::vector<LibraryItem> previous, QSet<QString> confirmEmpty, std::function<void(const LibraryListing&)> partial)
{
    using Libraries = Async::Gathering<std::vector<LibraryItem>>;
    const auto generation = ++m_listingGeneration;
    const QPointer<SourceHub> guard(this);
    const auto asked = sources();
    QStringList accounts;
    for (Provider *provider : asked)
        accounts.append(provider->id());
    const auto libraries = std::make_shared<Libraries>(asked.size());
    const auto listed = [&] {
        LibraryListing listing;
        const auto retain = [&](const QString& accountId) {
            const auto before = listing.libraries.size();
            for (const auto& library : previous) {
                if (accountOf(library.id) == accountId)
                    listing.libraries.push_back(library);
            }
            return listing.libraries.size() != before;
        };
        for (qsizetype index = 0; index < accounts.size(); ++index) {
            const QString& accountId = accounts[index];
            const auto& answer = libraries->answers()[size_t(index)];
            if (!answer.arrived || answer.error) {
                // One unreachable server must not hide the others' libraries.
                listing.unavailableAccounts.append(accountId);
                retain(accountId);
                // A failure says nothing either way, so an earlier empty
                // answer still waits for its confirmation.
                if (confirmEmpty.contains(accountId))
                    listing.unconfirmedEmptyAccounts.insert(accountId);
                continue;
            }
            if (answer.value.empty() && !confirmEmpty.contains(accountId) && retain(accountId))
                listing.unconfirmedEmptyAccounts.insert(accountId);
            for (LibraryItem library : answer.value) {
                library.id = scoped(accountId, library.id);
                listing.libraries.push_back(std::move(library));
            }
        }
        return listing;
    };
    std::vector<QCoro::Task<void>> pending;
    for (size_t index = 0; index < asked.size(); ++index)
        pending.push_back(Libraries::receive(libraries, index, asked[index]->catalog()->fetchLibraries()));
    if (partial && !libraries->complete()) {
        Libraries::tellLate(libraries, this, Async::kLateMs, [&] {
            const auto& answers = libraries->answers();
            for (size_t index = 0; guard && index < answers.size() && !libraries->complete(); ++index) {
                if (answers[index].arrived && !answers[index].error
                    && accounts[qsizetype(index)] != kDownloadsAccount) {
                    partial(listed());
                    return;
                }
            }
        });
    }
    for (auto& request : pending)
        co_await std::move(request);
    libraries->stop();
    if (!guard)
        co_return LibraryListing {};
    // A later listing knows better who can be reached.
    if (generation != m_listingGeneration)
        co_return listed();

    bool downloads = false;
    QStringList recovered;
    for (qsizetype index = 0; index < accounts.size(); ++index) {
        const QString& accountId = accounts[index];
        const auto& answer = libraries->answers()[size_t(index)];
        try {
            if (answer.error)
                std::rethrow_exception(answer.error);
            if (accountId == kDownloadsAccount)
                downloads = !answer.value.empty();
            if (setTransientlyUnavailable(accountId, false))
                recovered.append(accountId);
        } catch (const std::exception& error) {
            qWarning().noquote() << "hub: libraries unavailable from" << failureSource(guard, accountId, error);
            if (classifyItemLookupFailure(QString::fromUtf8(error.what())) == ItemLookupFailure::Transient)
                setTransientlyUnavailable(accountId, true);
        }
    }
    const LibraryListing listing = listed();
    m_hasDownloads = downloads;
    m_failedListings = listing.unavailableAccounts;
    emit serversUnavailableChanged();
    for (const QString& accountId : std::as_const(recovered)) {
        if (guard)
            emit sourceAvailable(accountId);
    }
    co_return listing;
}

QCoro::Task<QVariantMap> SourceHub::fetchLibraryFilterOptions(QString libraryId, QString collectionType)
{
    Provider *provider = owner(libraryId);
    if (!provider)
        co_return QVariantMap {};
    co_return co_await provider->catalog()->fetchLibraryFilterOptions(rawId(libraryId), collectionType);
}

QString SourceHub::failureSource(const QPointer<SourceHub>& hub, const QString& accountId, const std::exception& error)
{
    // A provider's own message can carry a URL, a token or a response body.
    // Only a code it threw on purpose is fit for the log; the account is
    // named by its module, which says which provider failed. A request can
    // fail after the hub is gone, so it is asked for the module only if alive.
    static const QRegularExpression code(QStringLiteral("\\A[a-z][a-z0-9_]{0,47}\\z"));
    const QString what = QString::fromUtf8(error.what());
    const QString module = hub ? hub->m_homeAccountModules.value(accountId) : QString();
    return QStringLiteral("%1: %2").arg(module.isEmpty() ? QStringLiteral("unknown provider") : module,
        code.match(what).hasMatch() ? what : QStringLiteral("provider_error"));
}

SourceHub::ItemLookupFailure SourceHub::classifyItemLookupFailure(const QString& detail)
{
    // Unmounted local storage and DNS "host/server ... not found" messages stay transient
    // so saved queues are never pruned on a disconnected drive or lookup failure.
    static const QRegularExpression storageOrDns(
        QStringLiteral(
            R"(\b(?:media[_ ]unavailable|file[_ ]not[_ ]found)\b|\b(?:host|server)\b[^\r\n]{0,128}\bnot found\b)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression accountState(
        QStringLiteral(R"(\b(?:account[_ ]locked|signed[_ ]out|not[_ ]signed[_ ]in|logged[_ ]out)\b)"),
        QRegularExpression::CaseInsensitiveOption);
    const QString head = detail.trimmed().left(512);
    if (storageOrDns.match(head).hasMatch())
        return ItemLookupFailure::Transient;
    const auto family = UserErrorFormatter::classify(head);
    if (family == UserErrorFormatter::Family::SignIn || family == UserErrorFormatter::Family::Permission
        || accountState.match(head).hasMatch())
        return ItemLookupFailure::AccountLevel;
    if (family == UserErrorFormatter::Family::NotFound)
        return ItemLookupFailure::Authoritative;
    return ItemLookupFailure::Transient;
}

QCoro::Task<std::vector<MovieItem>> SourceHub::fetchItemsByIds(QStringList itemIds)
{
    co_return (co_await fetchItemLookup(std::move(itemIds))).items;
}

QCoro::Task<std::vector<MovieItem>> SourceHub::fetchSourceItems(QStringList itemIds)
{
    const QString account = accountOf(itemIds.value(0));
    Provider *provider = source(account);
    if (!provider || !accountEnabled(account))
        throw std::runtime_error("source_unavailable");
    for (QString& id : itemIds)
        id = rawId(id);
    const QPointer<SourceHub> guard(this);
    auto items = co_await provider->catalog()->fetchItemsByIds(std::move(itemIds));
    if (!guard)
        throw std::runtime_error("source_changed");
    for (MovieItem& item : items)
        item = scopedItem(std::move(item), account);
    co_return items;
}

QCoro::Task<std::vector<MovieItem>> SourceHub::glanceAtItems(QStringList itemIds, bool playback)
{
    const QString account = accountOf(itemIds.value(0));
    // A download reports locally. Its origin is compared separately by the outbox.
    if (account == kDownloadsAccount)
        co_return {};
    for (QString& id : itemIds)
        id = rawId(id);
    const int count = std::min(int(itemIds.size()), 100);
    const QVariantMap arguments { { QStringLiteral("ids"), itemIds }, { QStringLiteral("limit"), count } };
    const QPointer<SourceHub> guard(this);
    auto page = co_await m_registry->callSourceMediaPage(
        account, QStringLiteral("items"), arguments, count, playback ? PlaybackPlaceScope : SingleTryScope);
    if (!guard)
        throw std::runtime_error("source_changed");
    // The place of another title is no answer.
    std::erase_if(page.items, [&](const MovieItem& item) { return !itemIds.contains(item.id); });
    for (MovieItem& item : page.items)
        item = scopedItem(std::move(item), account);
    co_return std::move(page.items);
}

QCoro::Task<SourceHub::ItemLookup> SourceHub::fetchItemLookup(QStringList itemIds)
{
    const QPointer<SourceHub> guard(this);
    const ItemStateRead read(m_ledger);
    ItemLookup lookup;
    // Disabled profiles still own their saved items. Never ask a background
    // source to resolve a title for a different viewer.
    const auto expected = m_registry ? m_registry->keptAccountIds() : QSet<QString>();
    QHash<QString, QStringList> byAccount;
    for (const QString& id : std::as_const(itemIds)) {
        if (const QString account = accountOf(id); source(account) && accountEnabled(account)) {
            byAccount[account].append(rawId(id));
            continue;
        }
        // Not started, for example because its server is off. That says nothing about the item.
        for (const QString& account : expected) {
            if (belongsTo(id, account) && !lookup.transientFailedAccounts.contains(account))
                lookup.transientFailedAccounts.append(account);
        }
    }
    lookup.hadTransientFailures
        = !lookup.transientFailedAccounts.isEmpty() || (m_registry && m_registry->accountListUnreadable());
    std::vector<std::pair<QString, QCoro::Task<std::vector<MovieItem>>>> pending;
    for (auto it = byAccount.cbegin(); it != byAccount.cend(); ++it)
        pending.emplace_back(it.key(), source(it.key())->catalog()->fetchItemsByIds(it.value()));
    std::vector<std::pair<QString, std::vector<MovieItem>>> answers;
    for (auto& [accountId, task] : pending) {
        try {
            auto items = co_await std::move(task);
            if (!guard)
                co_return ItemLookup { {}, {}, {}, {}, true };
            setTransientlyUnavailable(accountId, false);
            // Its viewer can have stepped aside since, or be on their way out.
            if (accountEnabled(accountId)) {
                answers.emplace_back(accountId, std::move(items));
            } else {
                lookup.transientFailedAccounts.append(accountId);
                lookup.hadTransientFailures = true;
            }
        } catch (const std::exception& error) {
            lookup.failure = std::current_exception();
            const ItemLookupFailure kind = classifyItemLookupFailure(QString::fromUtf8(error.what()));
            if (kind == ItemLookupFailure::Transient) {
                qWarning().noquote() << "hub: items transiently unavailable from"
                                     << failureSource(guard, accountId, error);
                if (guard)
                    setTransientlyUnavailable(accountId, true);
                lookup.transientFailedAccounts.append(accountId);
                lookup.hadTransientFailures = true;
            } else if (kind == ItemLookupFailure::Authoritative) {
                qWarning().noquote() << "hub: items authoritatively missing from"
                                     << failureSource(guard, accountId, error);
                if (guard)
                    setTransientlyUnavailable(accountId, false);
                lookup.authoritativeFailedAccounts.append(accountId);
            } else {
                qWarning().noquote() << "hub: items skipped from" << failureSource(guard, accountId, error);
                if (guard)
                    setTransientlyUnavailable(accountId, false);
                lookup.accountFailedAccounts.append(accountId);
            }
        }
    }
    if (!guard)
        co_return ItemLookup { {}, {}, {}, {}, true };
    // Scoped once all are in: an item can change while a slower account answers.
    QHash<QString, MovieItem> found;
    for (auto& [accountId, items] : answers) {
        for (MovieItem& item : scopedItems(std::move(items), accountId, read)) {
            const QString id = item.id;
            found.insert(id, std::move(item));
        }
    }
    lookup.items.reserve(itemIds.size());
    for (const QString& id : std::as_const(itemIds)) {
        const auto it = found.constFind(id);
        if (it != found.cend())
            lookup.items.push_back(*it);
    }
    co_return lookup;
}

QCoro::Task<std::vector<SourceHub::SearchTarget>> SourceHub::searchPlan()
{
    // Search the same viewers as Home. Saved alternate profiles are not a
    // permission union: a restricted viewer must not search an adult's libraries.
    std::vector<SearchTarget> plan;
    QSet<QString> saved;
    for (const auto& value : m_registry->accounts()) {
        const auto account = value.toMap();
        const auto id = account.value(QStringLiteral("id")).toString();
        saved.insert(id);
        if (!account.value(QStringLiteral("enabled")).toBool() || account.value(QStringLiteral("locked")).toBool()
            || account.value(QStringLiteral("removing")).toBool())
            continue;
        // A saved viewer whose source failed to open still owes an answer.
        auto *provider = source(id);
        if (provider && !provider->search())
            continue;
        const auto group = account.value(QStringLiteral("group")).toString();
        plan.push_back({ id,
            group.isEmpty() ? id : account.value(QStringLiteral("moduleId")).toString() + QLatin1Char('/') + group });
    }
    // An unloaded module has no entry in accounts(), but its enabled accounts are still saved.
    for (const auto& id : m_registry->expectedAccountIds()) {
        if (!saved.contains(id))
            plan.push_back({ id, id });
    }
    for (const Entry& entry : std::as_const(m_entries)) {
        if (entry.browse && entry.provider && entry.provider->search() && !saved.contains(entry.accountId))
            plan.push_back({ entry.accountId, entry.accountId, false });
    }
    std::sort(plan.begin(), plan.end(), [](const SearchTarget& a, const SearchTarget& b) {
        return std::tie(a.server, a.accountId) < std::tie(b.server, b.accountId);
    });
    co_return plan;
}

QString SourceHub::searchSourceName(const QString& accountId) const
{
    // The regular source badge can use a host or address. Error messages cannot.
    static const QRegularExpression address(QStringLiteral(R"([:/@]|\S+\.\S+)"));
    QHash<QString, QString> names;
    QString viewer;
    for (const auto& value : m_registry->accounts()) {
        const auto account = value.toMap();
        const auto id = account.value(QStringLiteral("id")).toString();
        if (!account.value(QStringLiteral("enabled")).toBool() || account.value(QStringLiteral("locked")).toBool())
            continue;
        const auto provider = account.value(QStringLiteral("providerName")).toString();
        const auto host = account.value(QStringLiteral("address")).toString();
        const auto name = sourceDisplayName(account.value(QStringLiteral("detail")).toString(), host, provider);
        names.insert(id, name == host || address.match(name).hasMatch() ? provider : name);
        if (id == accountId)
            viewer = account.value(QStringLiteral("label")).toString();
    }
    const auto name = names.value(accountId);
    if (!viewer.isEmpty() && !address.match(viewer).hasMatch() && names.values().count(name) > 1)
        return QStringLiteral("%1 (%2)").arg(name, viewer);
    if (name.isEmpty()) {
        for (const auto& value : m_registry->waitingAccounts()) {
            const auto waiting = value.toMap();
            if (waiting.value(QStringLiteral("id")).toString() != accountId)
                continue;
            const auto label = waiting.value(QStringLiteral("label")).toString();
            if (!address.match(label).hasMatch())
                return label;
            const auto viewerName = waiting.value(QStringLiteral("viewer")).toString();
            if (!address.match(viewerName).hasMatch())
                return viewerName;
        }
        if (auto *provider = source(accountId))
            return provider->displayName();
    }
    return name;
}

QCoro::Task<void> SourceHub::searchProgressively(
    QString searchTerm, int limit, SearchUpdate update, bool retry, QString rowKind)
{
    const QPointer<SourceHub> guard(this);
    const bool grid = !rowKind.isEmpty();
    const QString scope = grid ? QStringLiteral("search-grid") : QStringLiteral("search");
    const quint64 serial = ++m_searchSerial[grid];
    auto previous = std::exchange(m_retrySearch[grid], {});
    for (const Entry& entry : std::as_const(m_entries))
        m_registry->cancelSourceScope(entry.accountId, scope);
    auto plan = co_await searchPlan();
    if (!guard || serial != m_searchSerial[grid])
        co_return;
    // Retain each successful account's original rows so a retry still ranks
    // and merges all copies together. Never reuse another viewer's rows.
    const bool resume = retry && previous && !previous->update && previous->plan == plan && previous->rowKind == rowKind
        && previous->query == folded(searchTerm);
    auto run = resume ? std::move(previous) : std::make_shared<SearchRun>(m_ledger);
    run->plan = std::move(plan);
    run->query = folded(searchTerm);
    run->limit = limit;
    run->providerLimit = limit;
    run->serial = serial;
    run->scope = scope;
    run->rowKind = std::move(rowKind);
    run->update = std::move(update);
    if (run->plan.empty()) {
        run->update({});
        co_return;
    }
    m_retrySearch[grid] = run;
    co_await runSearch(run, std::move(searchTerm));
    run->update = {};
    if (guard && serial == m_searchSerial[grid] && run->unanswered.isEmpty())
        m_retrySearch[grid].reset();
}

QCoro::Task<std::vector<MovieItem>> SourceHub::searchForControl(
    QString searchTerm, int limit, QString kind, QString sourceId)
{
    const QPointer<SourceHub> guard(this);
    auto run = std::make_shared<SearchRun>(m_ledger);
    if (sourceId.isEmpty()) {
        run->plan = co_await searchPlan();
        if (!guard)
            throw std::runtime_error("source_unavailable");
    } else {
        const auto accountId = accountOf(sourceId + QStringLiteral(":item"));
        auto *provider = source(accountId);
        if (!provider || !provider->ready() || !provider->search() || !provider->search()->signedIn())
            throw std::invalid_argument("search account unavailable");
        run->plan.push_back({ accountId, accountId });
    }
    run->query = folded(searchTerm);
    run->kind = std::move(kind);
    run->limit = limit;
    run->providerLimit = run->kind.isEmpty() ? limit : 100;
    run->scope = QStringLiteral("control-search-%1").arg(++m_controlSearchSerial);
    co_await runSearch(run, std::move(searchTerm));
    co_return run->merged();
}

QCoro::Task<void> SourceHub::runSearch(std::shared_ptr<SearchRun> run, QString searchTerm)
{
    const QPointer<SourceHub> guard(this);
    run->found.resize(run->plan.size() * 2);
    // Every account is asked before any answer is awaited, and each answer
    // is shown as it lands rather than when the slowest server is done.
    std::vector<QCoro::Task<void>> pending;
    for (size_t index = 0; guard && index < run->plan.size(); ++index) {
        auto *p = source(run->plan[index].accountId);
        const bool typed = p && p->capabilities().testFlag(Provider::SearchItemTypes);
        auto ask = [&](size_t slot, SearchTypes types) {
            // A server that was still opening may now accept both questions.
            if (!run->answeredSlots.contains(slot))
                pending.push_back(searchOne(run, slot, searchTerm, std::move(types)));
        };
        SearchTypes types;
        if (typed && !run->kind.isEmpty()) {
            QString type = run->kind;
            for (const auto& names : searchKinds)
                for (const auto& name : names)
                    if (name.compare(type, Qt::CaseInsensitive) == 0)
                        type = name;
            types.include = { type };
        } else if (typed && !run->rowKind.isEmpty()) {
            if (run->rowKind == "other") {
                for (auto [kind, names] : searchKinds.asKeyValueRange())
                    if (kind != "other")
                        types.exclude.append(names);
            } else
                types.include = searchKinds.value(run->rowKind);
        } else if (typed) {
            types.exclude = searchKinds.value("episodes");
            ask(index * 2 + 1, { types.exclude, {} });
        }
        ask(index * 2, types);
    }
    for (auto& task : pending)
        co_await std::move(task);
}

QCoro::Task<void> SourceHub::searchOne(
    std::shared_ptr<SearchRun> run, size_t slot, QString searchTerm, SearchTypes types)
{
    const size_t index = slot / 2;
    const QString accountId = run->plan[index].accountId;
    const QPointer<Provider> provider = source(accountId);
    const QPointer<SourceHub> guard(this);
    const ItemStateRead read(m_ledger);
    std::optional<std::vector<MovieItem>> items;
    if (provider && provider->search()) {
        try {
            const int limit = run->providerLimit;
            items = co_await provider->search()->searchItemsInScope(
                searchTerm, limit + (run->serial && limit > 0), run->scope, types);
            std::erase_if(*items, [&](const auto& item) { return !types.accepts(item.itemType); });
            const bool full = limit > 0 && int(items->size()) > limit;
            if (full)
                items->resize(size_t(limit));
            if (!run->rowKind.isEmpty())
                std::erase_if(*items, [&](const auto& item) { return searchKindOf(item.itemType) != run->rowKind; });
            if (full) {
                if (slot % 2 == 0)
                    run->atLimit.insert(accountId, int(items->size()));
                if (types.exclude.isEmpty() && run->rowKind.isEmpty())
                    run->moreEpisodes = true;
            }
        } catch (const std::exception& error) {
            if (!run->serial && run->plan.size() == 1)
                throw;
            if (!guard || (run->serial && run->serial != m_searchSerial[!run->rowKind.isEmpty()]))
                co_return;
            const auto code = QString::fromUtf8(error.what());
            if (provider && source(accountId) == provider
                && (code == QStringLiteral("action_cancelled") || code == QStringLiteral("cancelled")))
                co_return;
            qWarning().noquote() << "hub: search results unavailable from" << failureSource(guard, accountId, error);
        }
    }
    if (!guard || (run->serial && run->serial != m_searchSerial[!run->rowKind.isEmpty()]))
        co_return;
    // A stopped source can finish with either a stale reply or a cancellation.
    if (!items || !provider || source(accountId) != provider) {
        run->unansweredSlots.insert(slot);
        run->unanswered.insert(accountId);
    } else {
        run->answeredSlots.insert(slot);
        // The always-present downloads library only contributes when it has a match.
        run->answered |= run->plan[index].saved || !items->empty();
        run->found[slot] = scopedRows(std::move(*items), accountId, read);
        run->unansweredSlots.remove(slot);
        if (!run->unansweredSlots.contains(index * 2) && !run->unansweredSlots.contains(index * 2 + 1))
            run->unanswered.remove(accountId);
    }
    if (run->update) {
        QHash<QString, QStringList> alternates;
        auto merged = run->merged(&alternates);
        rememberAlternates(*run, alternates);
        QSet<QString> signIn, stopped;
        if (!run->unanswered.isEmpty()) {
            for (const auto& value : m_registry->accounts()) {
                const auto account = value.toMap();
                const auto id = account.value(QStringLiteral("id")).toString();
                if (run->unanswered.contains(id) && account.value(QStringLiteral("needsSignIn")).toBool())
                    signIn.insert(id);
            }
            for (const auto& id : std::as_const(run->unanswered))
                if (!source(id))
                    stopped.insert(id);
        }
        const bool partial = std::any_of(run->unansweredSlots.cbegin(), run->unansweredSlots.cend(),
            [&](size_t slot) { return run->answeredSlots.contains(slot ^ 1); });
        run->update({ std::move(merged), run->unanswered, std::move(signIn), run->answered, run->atLimit,
            std::move(stopped), run->moreEpisodes, partial });
    }
}

QCoro::Task<std::vector<MovieItem>> SourceHub::searchItems(QString searchTerm, int limit)
{
    std::vector<MovieItem> latest;
    co_await searchProgressively(
        std::move(searchTerm), limit, [&latest](Results results) { latest = std::move(results.value); });
    if (latest.size() > size_t(limit))
        latest.resize(size_t(limit));
    co_return latest;
}

QCoro::Task<std::vector<MovieItem>> SourceHub::fetchSearchSuggestions(int limit)
{
    return gather([limit](Provider *p) { return p->search()->fetchSearchSuggestions(limit); }, limit, true);
}

QCoro::Task<void> SourceHub::setItemFavorite(QString itemId, bool favorite)
{
    if (Provider *provider = owner(itemId); provider && provider->itemState())
        co_await provider->itemState()->setItemFavorite(rawId(itemId), favorite);
}

QCoro::Task<void> SourceHub::setItemPlayed(QString itemId, bool played, qint64 deviceAtMs)
{
    if (Provider *provider = owner(itemId); provider && provider->itemState())
        co_await provider->itemState()->setItemPlayed(rawId(itemId), played, deviceAtMs);
}

QCoro::Task<void> SourceHub::setItemPlaybackPosition(QString itemId, qint64 positionTicks)
{
    if (Provider *provider = owner(itemId); provider && provider->itemState())
        co_await provider->itemState()->setItemPlaybackPosition(rawId(itemId), positionTicks);
}

QString SourceHub::imageUrl(const ImageRequest& request) const
{
    Provider *provider = owner(request.itemId);
    if (!provider)
        return {};
    ImageRequest local = request;
    local.itemId = rawId(request.itemId);
    const QString address = provider->artwork()->imageUrl(local);
    if (address.isEmpty() || provider->artwork()->resolveImage(QUrl(address)).headers.isEmpty())
        return address;
    // Headers never reach QML; this names the account they belong to.
    return QStringLiteral("spool-artwork://account-") + prefixOf(provider->id()) + QStringLiteral("/image/")
        + pictureResource(local);
}

ArtworkSource::ImageResource SourceHub::resolveImage(const QUrl& url) const
{
    if (url.scheme() != QLatin1String("spool-artwork"))
        return ArtworkSource::resolveImage(url);
    const QString host = url.host();
    if (!host.startsWith(QLatin1String("account-")))
        return {};
    const auto entry = m_entries.constFind(host.mid(8));
    if (entry == m_entries.cend() || !entry->provider)
        return {};
    if (url.path().startsWith(QLatin1String("/image/"))) {
        const auto *artwork = entry->provider->artwork();
        const auto resource = artwork->resolveImage(QUrl(artwork->imageUrl(pictureRequest(url.path().mid(7)))));
        return resource.headers.isEmpty() ? ImageResource {} : resource;
    }
    if (url.path().startsWith(QLatin1String("/preview/"))) {
        if (!m_videoPreviewsEnabled)
            return {};
        const auto preview = entry->playbackPreviews.constFind(url.path().mid(9));
        bool ok = false;
        const int index = QUrlQuery(url).queryItemValue(QStringLiteral("index")).toInt(&ok);
        if (preview == entry->playbackPreviews.cend() || !ok || index < 0)
            return {};
        QString resolved = preview->urlTemplate;
        resolved.replace(QLatin1String("{index}"), QString::number(index));
        const QUrl resource(resolved, QUrl::StrictMode);
        const auto *playback = entry->provider->playback();
        if (!playback || !m_registry->accountOriginAllowed(entry->accountId, resource)
            || resource.adjusted(QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment)
                != playback->mediaOrigin())
            return {};
        return { resource, preview->headers };
    }
    if (url.path().startsWith(QLatin1String("/remote/"))) {
        if (!m_videoPreviewsEnabled)
            return {};
        const QString target = QString::fromUtf8(QByteArray::fromBase64(
            url.path().mid(8).toLatin1(), QByteArray::Base64UrlEncoding | QByteArray::AbortOnBase64DecodingErrors));
        const auto preview = entry->remotePreviews.constFind(target);
        bool ok = false;
        const QUrlQuery query(url);
        const int index = query.queryItemValue(QStringLiteral("index")).toInt(&ok);
        if (preview == entry->remotePreviews.cend() || !ok || index < 0
            || query.queryItemValue(QStringLiteral("revision")) != preview->revision)
            return {};
        QString resolved = preview->urlTemplate;
        resolved.replace(QLatin1String("{index}"), QString::number(index));
        const QUrl resource(resolved);
        if (!resource.isValid()
            || (resource.scheme() != QLatin1String("https") && resource.scheme() != QLatin1String("http"))
            || !m_registry->accountOriginAllowed(entry->accountId, resource))
            return {};
        return { resource, preview->headers };
    }
    return {};
}

bool SourceHub::allowsLocalArtwork(const QUrl& url) const
{
    for (const auto& entry : m_entries) {
        if (entry.provider && entry.provider->artwork() && entry.provider->artwork()->allowsLocalArtwork(url))
            return true;
    }
    return false;
}

void SourceHub::rememberAlternates(const SearchRun& run, const QHash<QString, QStringList>& alternates)
{
    QSet<QString> changed;
    // Searches add up over a session; a fresh start keeps this bounded.
    if (m_alternates.size() + alternates.size() > 4096) {
        for (auto it = m_alternates.begin(); it != m_alternates.end();) {
            if (alternates.contains(it.key())) {
                ++it;
            } else {
                changed.insert(it.key());
                it = m_alternates.erase(it);
            }
        }
        m_sourceDetails.clear();
        m_sourceDetailsFailed.clear();
        m_lookupOnlyItems.clear();
    }
    // This search's answer replaces what an earlier one said about its items.
    for (const auto& items : run.found) {
        for (const MovieItem& item : items) {
            const auto copies = alternates.value(item.id);
            if (m_alternates.value(item.id) != copies) {
                changed.insert(item.id);
                if (copies.isEmpty())
                    m_alternates.remove(item.id);
                else
                    m_alternates.insert(item.id, copies);
            }
            if (item.playable)
                m_lookupOnlyItems.remove(item.id);
            else
                m_lookupOnlyItems.insert(item.id);
        }
    }
    if (!changed.isEmpty())
        emit alternatesChanged(changed.values());
}

QStringList SourceHub::alternatesOf(const QString& scopedId) const
{
    return m_alternates.value(scopedId);
}

bool SourceHub::onDevice(const QString& accountId) const
{
    const auto& accounts = m_registry->accountList();
    return source(accountId)
        && std::none_of(accounts.begin(), accounts.end(), [&](const auto& account) { return account.id == accountId; });
}

bool SourceHub::setTransientlyUnavailable(const QString& accountId, bool unavailable)
{
    if (m_transientlyUnavailableAccounts.contains(accountId) == unavailable)
        return false;
    if (unavailable)
        m_transientlyUnavailableAccounts.insert(accountId);
    else
        m_transientlyUnavailableAccounts.remove(accountId);
    // The caller may be half way through a change of accounts.
    QMetaObject::invokeMethod(this, &SourceHub::sourceRanksChanged, Qt::QueuedConnection);
    return true;
}

bool SourceHub::accountReachable(const QString& accountId) const
{
    const Provider *provider = source(accountId);
    if (!provider || !provider->ready() || m_transientlyUnavailableAccounts.contains(accountId))
        return false;
    if (onDevice(accountId))
        return true;
    // The registry's own view: a call that could not connect marks it failed.
    for (const QVariant& value : m_registry->accounts()) {
        const QVariantMap account = value.toMap();
        if (account.value(QStringLiteral("id")).toString() == accountId)
            return account.value(QStringLiteral("connectionState")).toString() == QStringLiteral("active");
    }
    return false;
}

QVariantMap SourceHub::sourceOrigin(const QString& scopedId) const
{
    QVariantMap origin = originOf(scopedId);
    if (origin.isEmpty()) {
        if (const Provider *provider = owner(scopedId))
            origin.insert(QStringLiteral("providerName"), provider->displayName());
    }
    return origin;
}

QStringList SourceHub::choiceIds(const QString& scopedId) const
{
    const QStringList ids = alternatesOf(scopedId);
    return ids.isEmpty() ? QStringList { scopedId } : ids;
}

QVariantList SourceHub::sourceNames(const QString& scopedId) const
{
    QVariantList rows;
    for (const QString& id : choiceIds(scopedId)) {
        RankedSource unranked;
        unranked.candidate.itemId = id;
        rows.append(sourceChoiceRow(unranked, sourceOrigin(id)));
    }
    return rows;
}

QString SourceHub::sourceNameOf(const QString& scopedId) const
{
    const QString name = searchSourceName(accountOf(scopedId));
    return name.isEmpty() ? sourceOrigin(scopedId).value(QStringLiteral("providerName")).toString() : name;
}

QVariantMap SourceHub::otherPlayableSource(
    const QString& scopedId, const QStringList& refused, const QString& preferred, const QString& onlyAccount) const
{
    if (scopedId.isEmpty())
        return {};
    QString other;
    for (const RankedSource& source : rankChoices(choiceIds(scopedId))) {
        const QString& id = source.candidate.itemId;
        if (id == scopedId || refused.contains(id) || !source.problem.isEmpty()
            || (!onlyAccount.isEmpty() && accountOf(id) != onlyAccount))
            continue;
        if (other.isEmpty() || id == preferred)
            other = id;
    }
    if (other.isEmpty())
        return {};
    return { { QStringLiteral("itemId"), other }, { QStringLiteral("name"), sourceNameOf(other) } };
}

QVariantMap SourceHub::accountHealth(const QString& accountId) const
{
    for (const QVariant& value : m_registry->accounts()) {
        const QVariantMap account = value.toMap();
        if (!accountId.isEmpty() && account.value(QStringLiteral("id")).toString() == accountId)
            return { { QStringLiteral("issues"), account.value(QStringLiteral("issues")) },
                { QStringLiteral("hasSettings"), account.value(QStringLiteral("hasSettings")) } };
    }
    return {};
}

void SourceHub::returnPlaybackTo(const QString& scopedId)
{
    m_playback->point(accountOf(scopedId));
}

void SourceHub::noteHeavyBuffering(const QString& scopedId)
{
    if (!scopedId.isEmpty())
        m_bufferingItems.insert(scopedId);
}

std::optional<QCoro::Task<MovieItem>> SourceHub::sourceDetailsTask(const QString& scopedId)
{
    Provider *provider = owner(scopedId);
    if (m_sourceDetails.contains(scopedId) || !provider || !provider->catalog()
        || !accountReachable(accountOf(scopedId)))
        return std::nullopt;
    m_sourceDetailsFailed.remove(scopedId);
    return provider->catalog()->fetchItemDetails(rawId(scopedId), QStringLiteral("source-choices"));
}

void SourceHub::storeSourceDetails(const QString& scopedId, const MovieItem *details)
{
    if (!details) {
        m_sourceDetailsFailed.insert(scopedId);
        return;
    }
    SourceCandidate facts;
    SourceRanking::applyDetails(facts, *details);
    m_sourceDetails.insert(scopedId, facts);
}

std::vector<RankedSource> SourceHub::rankChoices(const QStringList& ids) const
{
    std::vector<SourceCandidate> candidates;
    for (int order = 0; order < ids.size(); ++order) {
        const QString& id = ids[order];
        const QString accountId = accountOf(id);
        SourceCandidate candidate = m_sourceDetails.value(id);
        // Either the search result or the details may say there is nothing to play.
        candidate.lookupOnly |= m_lookupOnlyItems.contains(id);
        candidate.itemId = id;
        candidate.order = order;
        candidate.reachable = !m_sourceDetailsFailed.contains(id) && accountReachable(accountId);
        candidate.onDevice = onDevice(accountId);
        candidate.linkBitrate = linkCeiling(accountId);
        candidate.decodable = SourceRanking::decodable(candidate.videoCodec, m_videoCodecs, m_restrictVideoCodecs);
        candidate.buffering = m_bufferingItems.contains(id);
        candidates.push_back(std::move(candidate));
    }
    return SourceRanking::rank(std::move(candidates));
}

QVariantList SourceHub::choiceRows(const QStringList& ids) const
{
    QVariantList rows;
    for (const RankedSource& source : rankChoices(ids))
        rows.append(sourceChoiceRow(source, sourceOrigin(source.candidate.itemId)));
    return rows;
}

QCoro::Task<std::vector<RankedSource>> SourceHub::sourceChoices(QString scopedId)
{
    const QStringList ids = choiceIds(scopedId);
    const QPointer<SourceHub> guard(this);
    // Every copy is asked before any answer is awaited.
    std::vector<std::pair<QString, QCoro::Task<MovieItem>>> pending;
    for (const QString& id : ids) {
        if (auto task = sourceDetailsTask(id))
            pending.emplace_back(id, std::move(*task));
    }
    for (auto& [id, task] : pending) {
        try {
            const MovieItem details = co_await std::move(task);
            if (!guard)
                co_return {};
            storeSourceDetails(id, &details);
        } catch (const std::exception&) {
            if (!guard)
                co_return {};
            storeSourceDetails(id, nullptr);
        }
    }
    co_return rankChoices(ids);
}

QVariantMap SourceHub::sourceChoiceRow(const RankedSource& source, const QVariantMap& origin)
{
    const QString server = origin.value(QStringLiteral("serverName")).toString();
    return { { QStringLiteral("itemId"), source.candidate.itemId },
        { QStringLiteral("name"), server.isEmpty() ? origin.value(QStringLiteral("providerName")).toString() : server },
        { QStringLiteral("providerName"), origin.value(QStringLiteral("providerName")) },
        { QStringLiteral("iconUrl"), origin.value(QStringLiteral("iconUrl")) },
        { QStringLiteral("quality"), source.quality }, { QStringLiteral("problem"), source.problem },
        { QStringLiteral("playable"), source.problem.isEmpty() } };
}

int SourceHub::requestSourceChoices(const QString& scopedId)
{
    const int request = ++m_sourceChoicesRequest;
    // Even cached answers arrive after QML has stored the request identity.
    QTimer::singleShot(0, this, [this, request, scopedId] {
        const QStringList ids = choiceIds(scopedId);
        const auto answer
            = [this, request, scopedId, ids] { emit sourceChoicesReady(request, scopedId, choiceRows(ids)); };
        for (const QString& id : ids) {
            auto task = sourceDetailsTask(id);
            if (!task)
                continue;
            Async::runScoped(
                this, std::move(*task),
                [this, id, answer](const MovieItem& details) {
                    storeSourceDetails(id, &details);
                    answer();
                },
                [this, id, answer](const std::exception_ptr&) {
                    storeSourceDetails(id, nullptr);
                    answer();
                },
                "source choice details");
        }
        answer();
    });
    return request;
}

} // namespace Spool
