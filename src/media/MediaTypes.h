#pragma once

#include "SeriesTrackPreferences.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMetaType>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariantMap>

#include <exception>
#include <optional>
#include <utility>
#include <vector>

namespace Spool {

struct LibraryItem {
    Q_GADGET
    Q_PROPERTY(QString id MEMBER id)
    Q_PROPERTY(QString name MEMBER name)
    Q_PROPERTY(QString collectionType MEMBER collectionType)
    Q_PROPERTY(QString imageTag MEMBER imageTag)
    Q_PROPERTY(bool homeOnly MEMBER homeOnly)

public:
    QString id;
    QString name;
    QString collectionType;
    QString imageTag;
    // A provider's placement "home": only a Home row, never a navigable library.
    bool homeOnly = false;

    friend bool operator==(const LibraryItem&, const LibraryItem&) = default;
};

enum class BrowseKind {
    None,
    Library,
    FolderChildren,
    Person,
    Genre,
    Studio,
    SeriesSeasons,
    SeasonEpisodes,
    Playlist,
    BoxSet,
    ArtistAlbums,
};

struct BrowseDescriptor {
    BrowseKind kind = BrowseKind::None;
    QString id;
    QString name;
    QString collectionType;
    QString seriesId;
    QString seasonId;
    // A genre or studio has no ID to say whose it is: the account it was opened for.
    QString accountId;
    // The song this album was opened from.
    QString openedFrom;

    static BrowseDescriptor library(QString libraryId, QString collectionType, QString name = {});
    static BrowseDescriptor folderChildren(QString folderId, QString name = {});
    static BrowseDescriptor person(QString personId, QString name = {});
    static BrowseDescriptor genre(QString name, QString collectionType = {}, QString accountId = {});
    static BrowseDescriptor studio(QString name, QString accountId = {});
    static BrowseDescriptor seriesSeasons(QString seriesId, QString seriesName = {});
    static BrowseDescriptor seasonEpisodes(QString seriesId, QString seasonId = {}, QString seasonName = {});
    static BrowseDescriptor playlist(QString playlistId, QString name = {});
    static BrowseDescriptor boxSet(QString boxSetId, QString name = {});
    static BrowseDescriptor artistAlbums(QString artistId, QString artistName = {});

    bool isValid() const;
    QString kindKey() const;
    QString cacheKey(const QVariantMap& query = {}) const;
};

struct PersonItem {
    Q_GADGET
    Q_PROPERTY(QString id MEMBER id)
    Q_PROPERTY(QString name MEMBER name)
    Q_PROPERTY(QString type MEMBER type)
    Q_PROPERTY(QString role MEMBER role)
    Q_PROPERTY(QString imageTag MEMBER imageTag)

public:
    QString id;
    QString name;
    QString type;
    QString role;
    QString imageTag;

    friend bool operator==(const PersonItem&, const PersonItem&) = default;
};

struct MediaStreamInfo {
    Q_GADGET
    Q_PROPERTY(int index MEMBER index)
    Q_PROPERTY(QString type MEMBER type)
    Q_PROPERTY(QString codec MEMBER codec)
    Q_PROPERTY(QString profile MEMBER profile)
    Q_PROPERTY(QString displayTitle MEMBER displayTitle)
    Q_PROPERTY(QString title MEMBER title)
    Q_PROPERTY(QString language MEMBER language)
    Q_PROPERTY(QString pixelFormat MEMBER pixelFormat)
    Q_PROPERTY(QString videoRange MEMBER videoRange)
    Q_PROPERTY(QString videoRangeType MEMBER videoRangeType)
    Q_PROPERTY(QString colorPrimaries MEMBER colorPrimaries)
    Q_PROPERTY(QString colorTransfer MEMBER colorTransfer)
    Q_PROPERTY(QString colorSpace MEMBER colorSpace)
    Q_PROPERTY(QString aspectRatio MEMBER aspectRatio)
    Q_PROPERTY(int width MEMBER width)
    Q_PROPERTY(int height MEMBER height)
    Q_PROPERTY(double frameRate MEMBER frameRate)
    Q_PROPERTY(int bitRate MEMBER bitRate)
    Q_PROPERTY(int bitDepth MEMBER bitDepth)
    Q_PROPERTY(int channels MEMBER channels)
    Q_PROPERTY(int sampleRate MEMBER sampleRate)
    Q_PROPERTY(bool isDefault MEMBER isDefault)
    Q_PROPERTY(bool isForced MEMBER isForced)
    Q_PROPERTY(bool isExternal MEMBER isExternal)
    Q_PROPERTY(bool isInterlaced MEMBER isInterlaced)

public:
    int index = -1;
    QString type;
    QString codec;
    QString profile;
    QString displayTitle;
    QString title;
    QString language;
    QString pixelFormat;
    QString videoRange;
    QString videoRangeType;
    QString colorPrimaries;
    QString colorTransfer;
    QString colorSpace;
    QString aspectRatio;
    // An external subtitle file, fetched from the stream's own origin.
    QString deliveryUrl;
    int width = 0;
    int height = 0;
    double frameRate = 0.0;
    int bitRate = 0;
    int bitDepth = 0;
    int channels = 0;
    int sampleRate = 0;
    bool isDefault = false;
    bool isForced = false;
    bool isExternal = false;
    bool isInterlaced = false;

    friend bool operator==(const MediaStreamInfo&, const MediaStreamInfo&) = default;
};

struct MediaSourceInfo {
    Q_GADGET
    Q_PROPERTY(QString id MEMBER id)
    Q_PROPERTY(QString name MEMBER name)
    Q_PROPERTY(QString path MEMBER path)
    Q_PROPERTY(QString container MEMBER container)
    Q_PROPERTY(QString protocol MEMBER protocol)
    Q_PROPERTY(QString videoType MEMBER videoType)
    Q_PROPERTY(qint64 size MEMBER size)
    Q_PROPERTY(int bitRate MEMBER bitRate)
    Q_PROPERTY(qint64 runtimeTicks MEMBER runtimeTicks)
    Q_PROPERTY(QList<Spool::MediaStreamInfo> streams MEMBER streams)

public:
    QString id;
    QString name;
    QString path;
    QString container;
    QString protocol;
    QString videoType;
    qint64 size = 0;
    int bitRate = 0;
    qint64 runtimeTicks = 0;
    QList<MediaStreamInfo> streams;

    friend bool operator==(const MediaSourceInfo&, const MediaSourceInfo&) = default;
};

struct ExternalUrlInfo {
    Q_GADGET
    Q_PROPERTY(QString name MEMBER name)
    Q_PROPERTY(QString url MEMBER url)

public:
    QString name;
    QString url;

    friend bool operator==(const ExternalUrlInfo&, const ExternalUrlInfo&) = default;
};

struct MovieItem {
    Q_GADGET
    Q_PROPERTY(QString movieId MEMBER id)
    Q_PROPERTY(QString title MEMBER title)
    Q_PROPERTY(QString sortName MEMBER sortName)
    Q_PROPERTY(QString overview MEMBER overview)
    Q_PROPERTY(QString posterTag MEMBER posterTag)
    Q_PROPERTY(QString itemType MEMBER itemType)
    Q_PROPERTY(QString imdbId MEMBER imdbId)
    Q_PROPERTY(QString tmdbId MEMBER tmdbId)
    Q_PROPERTY(QVariantMap externalIds MEMBER externalIds)
    Q_PROPERTY(QString playlistItemId MEMBER playlistItemId)
    Q_PROPERTY(QString locationType MEMBER locationType)
    Q_PROPERTY(bool isVirtualItem MEMBER isVirtualItem)
    Q_PROPERTY(QString seriesId MEMBER seriesId)
    Q_PROPERTY(QString seasonId MEMBER seasonId)
    Q_PROPERTY(QString seriesName MEMBER seriesName)
    Q_PROPERTY(QString album MEMBER album)
    Q_PROPERTY(QString albumId MEMBER albumId)
    Q_PROPERTY(QString albumArtist MEMBER albumArtist)
    Q_PROPERTY(QString albumPrimaryImageTag MEMBER albumPrimaryImageTag)
    Q_PROPERTY(QString seriesPrimaryImageTag MEMBER seriesPrimaryImageTag)
    Q_PROPERTY(QString path MEMBER path)
    Q_PROPERTY(int year MEMBER year)
    Q_PROPERTY(int seasonNumber MEMBER seasonNumber)
    Q_PROPERTY(int episodeNumber MEMBER episodeNumber)
    Q_PROPERTY(int episodeNumberEnd MEMBER episodeNumberEnd)
    Q_PROPERTY(QString episodeLabel MEMBER episodeLabel)
    Q_PROPERTY(QString mediaFileId MEMBER mediaFileId)
    Q_PROPERTY(QStringList coveredItemIds MEMBER coveredItemIds)
    Q_PROPERTY(QStringList playedCoveredItemIds MEMBER playedCoveredItemIds)
    Q_PROPERTY(qint64 resumeTicks MEMBER resumeTicks)
    Q_PROPERTY(qint64 runtimeTicks MEMBER runtimeTicks)
    Q_PROPERTY(QString dateCreated MEMBER dateCreated)
    Q_PROPERTY(QString datePlayed MEMBER datePlayed)
    Q_PROPERTY(QString dateLastContentAdded MEMBER dateLastContentAdded)
    Q_PROPERTY(int playCount MEMBER playCount)
    Q_PROPERTY(bool playable READ isPlayable)
    // A playable kind of item the source sent with `playable: false`: it only
    // lists the title.
    Q_PROPERTY(bool lookupOnly READ isLookupOnly)
    Q_PROPERTY(QString playActionLabel READ playActionLabel)
    Q_PROPERTY(QString subtitle READ subtitle)
    Q_PROPERTY(QString episodeCode READ episodeCode)
    Q_PROPERTY(bool favorite MEMBER favorite)
    Q_PROPERTY(bool played MEMBER played)
    Q_PROPERTY(QString backdropTag MEMBER backdropTag)
    Q_PROPERTY(QString logoTag MEMBER logoTag)
    Q_PROPERTY(QString bannerTag MEMBER bannerTag)
    Q_PROPERTY(QString thumbTag MEMBER thumbTag)
    Q_PROPERTY(QString backdropItemId MEMBER backdropItemId)
    Q_PROPERTY(QString thumbItemId MEMBER thumbItemId)
    Q_PROPERTY(QStringList genres MEMBER genres)
    Q_PROPERTY(QStringList tags MEMBER tags)
    Q_PROPERTY(QStringList studios MEMBER studios)
    Q_PROPERTY(QString officialRating MEMBER officialRating)
    Q_PROPERTY(double communityRating MEMBER communityRating)
    Q_PROPERTY(double criticRating MEMBER criticRating)
    Q_PROPERTY(int recursiveItemCount MEMBER recursiveItemCount)
    Q_PROPERTY(int unplayedCount MEMBER unplayedCount)
    Q_PROPERTY(QString premiereDate MEMBER premiereDate)
    Q_PROPERTY(QString endDate MEMBER endDate)
    Q_PROPERTY(QString status MEMBER status)
    Q_PROPERTY(QList<Spool::PersonItem> people MEMBER people)
    Q_PROPERTY(int versionCount MEMBER versionCount)
    Q_PROPERTY(QList<Spool::MediaSourceInfo> mediaSources MEMBER mediaSources)
    Q_PROPERTY(QList<Spool::ExternalUrlInfo> externalUrls MEMBER externalUrls)
    Q_PROPERTY(QString channelNumber MEMBER channelNumber)
    Q_PROPERTY(bool radio MEMBER radio)
    Q_PROPERTY(QString channelId MEMBER channelId)
    Q_PROPERTY(QString channelName MEMBER channelName)
    Q_PROPERTY(qint64 startMs MEMBER startMs)
    Q_PROPERTY(qint64 endMs MEMBER endMs)
    Q_PROPERTY(QString airingId MEMBER airingId)
    Q_PROPERTY(QString airingTitle MEMBER airingTitle)
    Q_PROPERTY(qint64 airingStartMs MEMBER airingStartMs)
    Q_PROPERTY(qint64 airingEndMs MEMBER airingEndMs)
    Q_PROPERTY(bool tunable MEMBER tunable)

public:
    QString id;
    QString title;
    QString sortName;
    QString overview;
    QString posterTag;
    QString itemType;
    QString imdbId;
    QString tmdbId;
    QVariantMap externalIds;
    QString playlistItemId;
    QString locationType;
    bool isVirtualItem = false;
    QString seriesId;
    QString seasonId;
    QString seriesName;
    QString seriesPrimaryImageTag;
    // Tracks carry their cover on the album rather than on themselves.
    QString album;
    QString albumId;
    QString albumArtist;
    QString albumPrimaryImageTag;
    QString path;
    int year = 0;
    int seasonNumber = -1; // Zero is an explicit season of specials.
    int episodeNumber = 0;
    int episodeNumberEnd = 0;
    QString episodeLabel;
    QString mediaFileId;
    QStringList coveredItemIds;
    QStringList playedCoveredItemIds;
    qint64 resumeTicks = 0;
    qint64 runtimeTicks = 0;
    QString dateCreated;
    QString datePlayed;
    QString dateLastContentAdded;
    int playCount = 0;
    bool favorite = false;
    bool played = false;
    QString backdropTag;
    QString logoTag;
    QString bannerTag;
    QString thumbTag;
    // Empty means the image belongs to this item; otherwise its opaque owner ID.
    QString backdropItemId;
    QString thumbItemId;
    QStringList genres;
    QStringList tags;
    QStringList studios;
    QString officialRating;
    double communityRating = 0.0;
    double criticRating = 0.0;
    int recursiveItemCount = 0;
    // Playable descendants still unwatched for a container; -1 when unknown.
    int unplayedCount = -1;
    QString premiereDate;
    QString endDate;
    QString status;
    QList<PersonItem> people;
    int versionCount = -1; // A listing can give the number of files without listing them.
    QList<MediaSourceInfo> mediaSources;
    QList<ExternalUrlInfo> externalUrls;
    // Live TV. A TvChannel carries its number and what is airing on it; a
    // TvProgram carries its channel and half-open UTC airing window.
    QString channelNumber;
    bool radio = false;
    // False when the source only describes the title and has nothing to play.
    bool playable = true;
    QString channelId;
    QString channelName;
    qint64 startMs = 0;
    qint64 endMs = 0;
    QString airingId;
    QString airingTitle;
    qint64 airingStartMs = 0;
    qint64 airingEndMs = 0;
    // A channel or programme whose own account offers Live TV, so it tunes.
    // Set as the item leaves the hub; anywhere else it plays as it always did.
    bool tunable = false;

    bool isPlayable() const;
    bool isLookupOnly() const;
    QString playActionLabel() const;
    QString subtitle() const;
    QString episodeCode() const;

    friend bool operator==(const MovieItem&, const MovieItem&) = default;
};

struct PersonCredits {
    std::vector<MovieItem> items;
    std::vector<MovieItem> relatedSeries;
};

bool isPlayableItem(const MovieItem& item);
// A programme plays its channel while it is airing at `nowMs`.
bool isAiringProgramme(const MovieItem& item, qint64 nowMs);
// The channel a programme airs on, to tune it.
MovieItem liveChannelItem(const MovieItem& programme);
int effectiveEpisodeEnd(const MovieItem& item);
bool isMultiEpisode(const MovieItem& item);
QStringList itemCoveredIds(const MovieItem& item);
bool itemCoversId(const MovieItem& item, const QString& itemId);
bool setItemPlayedState(MovieItem& item, const QString& itemId, bool played);
bool itemsShareMediaFile(const MovieItem& left, const MovieItem& right);
// "The Doorway (1) / The Doorway (2)" -> "The Doorway"; any other title is returned as is.
QString combinedEpisodeTitle(const QString& title);
MovieItem mergeMultiEpisodeItems(const MovieItem& primary, const MovieItem& other);
std::vector<MovieItem> collapseMultiEpisodeItems(std::vector<MovieItem> items);
QString itemSubtitle(const MovieItem& item);
QString itemDisplaySubtitle(const MovieItem& item);
QString itemEpisodeCode(const MovieItem& item);
bool isGenericEpisodeTitle(const MovieItem& item);
// Numbered seasons first, then missing season numbers (-1), then specials (0).
inline auto seasonOrder(int season)
{
    return std::pair(season <= 0, season);
}
int episodicPlaybackStartIndex(const std::vector<MovieItem>& episodes);

struct MediaSegment {
    Q_GADGET
    Q_PROPERTY(QString id MEMBER id)
    Q_PROPERTY(QString type MEMBER type)
    Q_PROPERTY(qint64 startTicks MEMBER startTicks)
    Q_PROPERTY(qint64 endTicks MEMBER endTicks)

public:
    enum class Kind { Intro, Outro, Recap, Preview, Commercial };

    QString id;
    QString type; // Provider wire name; "Credits" is accepted as "Outro".
    qint64 startTicks = 0;
    qint64 endTicks = 0;

    std::optional<Kind> kind() const;
    bool sameRange(const MediaSegment& other) const;
};

// Source-relative, half-open ranges. Earlier starts take priority; when
// starts match, the longest range wins. Provider IDs are optional.
std::vector<MediaSegment> sanitizeMediaSegments(std::vector<MediaSegment> segments);

// A per-playback sprite manifest or a whole-sequence BIF index.
struct TrickplayInfo {
    int width = 0;
    int height = 0;
    int tileWidth = 0; // tiles across in one image
    int tileHeight = 0; // tiles down in one image
    int thumbnailCount = 0;
    int intervalMs = 0;
    int bandwidth = 0;
    QString urlTemplate; // sprite sheet URL, with {index}
    QString format; // "bif" for a whole sequence, empty for sheets
    QString url;
    QByteArray headers; // native-only credential snapshot
};

struct SubtitlePreferences {
    QString language;
    QString audioLanguage;
    QString mode = QStringLiteral("Default");
    // Audio track auto-selection ("Default" or "Smart") rides along so both
    // track preferences reach the player through one apply path.
    QString audioMode = QStringLiteral("Default");
    QString styling = QStringLiteral("Auto");
    QString textWeight = QStringLiteral("normal");
    bool textItalic = false;
    QString font;
    QString textColor = QStringLiteral("#ffffff");
    bool overrideTextColor = false;
    QString dropShadow;
    QString outlineColor = QStringLiteral("#000000");
    int outlineSizePercent = 100;
    QString textBackground = QStringLiteral("transparent");
    QString backgroundColor = QStringLiteral("#000000");
    int backgroundOpacityPercent = 65;
    int verticalPosition = 95;
    int textMargin = 0;
    int scalePercent = 100;
    bool alwaysOverridePositionAndSize = false;
    int bitmapSharpnessPercent = 45;
    bool recolorImageSubtitles = false;
    bool releaseBitmapMemory = false;
    bool bitmapShadowEnabled = true;
    int bitmapShadowCoreSize = 1;
    int bitmapShadowCoreGrow = 1;
    int bitmapShadowCoreOpacityPercent = 70;
    bool bitmapShadowSpreadEnabled = true;
    int bitmapShadowSpreadSize = 6;
    int bitmapShadowSpreadGrow = 0;
    int bitmapShadowSpreadX = 2;
    int bitmapShadowSpreadY = 3;
    int bitmapShadowSpreadOpacityPercent = 30;
    bool bitmapShadowDither = true;
    bool allowSubtitlesInBlackBars = true;
    int hdrBrightnessPercent = 50;

    friend bool operator==(const SubtitlePreferences&, const SubtitlePreferences&) = default;
};

struct PagedMovieItems {
    std::vector<MovieItem> items;
    int totalRecordCount = 0;
    int startIndex = 0;
    int limit = 0;
    std::optional<QString> nextCursor;
    bool exhausted = true;
    // Any row can be fetched by number and totalRecordCount is exact, so a
    // browse can load only what is on screen instead of walking from the top.
    bool seekable = false;
    // An exact count from a folder already indexed on this device.
    bool localTotal = false;
};

// How a name-sorted listing divides by leading character, in listing order:
// "#" for anything before A, then the letters. Counts, not offsets.
struct BrowseIndexEntry {
    QString label;
    int count = 0;

    friend bool operator==(const BrowseIndexEntry&, const BrowseIndexEntry&) = default;
};

struct PlaybackQueueItem {
    QString itemId;
    QString playlistItemId;
};

// What a playback report says beyond where the play is. Each empty or zero
// field is left out of the report.
struct PlaybackReportDetails {
    // Why a progress report was sent: "tick", "pause", "seek", ...
    QString reason;
    // The player is waiting for data; progress reports only.
    std::optional<bool> buffering;
    qint64 runtimeTicks = 0;
    // This device's clock when the position was read, ms since the epoch.
    qint64 deviceAtMs = 0;
    // "restart" on the stop and the start of one play that resolved again,
    // "advance" on a stop the next queue item follows.
    QString transition;
};

// The audio and subtitle streams a play should have, by the numbers its
// provider gives them. An empty one is no choice yet; subtitle -1 is Off.
struct StreamChoice {
    std::optional<int> audio;
    std::optional<int> subtitle;

    bool any() const
    {
        return audio || subtitle;
    }
    std::optional<int>& of(TrackKind kind)
    {
        return kind == TrackKind::Audio ? audio : subtitle;
    }
    StreamChoice orElse(const StreamChoice& other) const
    {
        return { audio ? audio : other.audio, subtitle ? subtitle : other.subtitle };
    }
    friend bool operator==(const StreamChoice&, const StreamChoice&) = default;
};

struct Loudness {
    // Gains relative to -18 LUFS. Peaks are linear, 1.0 is full scale.
    std::optional<double> trackGainDb;
    std::optional<double> albumGainDb;
    std::optional<double> trackPeak;
    std::optional<double> albumPeak;
};

struct PlaybackSession {
    Loudness loudness;
    bool albumInOrder = false;
    SeriesTrackScope seriesTrackScope;
    SeriesTrackPreferences seriesTrackPreferences;
    QString itemId;
    QString title;
    QString itemType;
    QString url;
    QString mediaSourceId;
    QString playSessionId;
    QString playMethod = QStringLiteral("DirectPlay");
    QStringList conversionReasons;
    QString container;
    qint64 startTimeTicks = 0;
    std::optional<bool> initialMute; // Session override, restored on stop.
    qint64 timelineOriginTicks = 0; // source position represented by media time-pos zero
    qint64 sourceBitrate = 0;
    int sourceWidth = 0;
    int sourceHeight = 0;
    // Selected original edition and the representation actually delivered;
    // 0 is unknown. Delivered size/duration may differ under remux/transcode.
    qint64 sourceSizeBytes = 0;
    qint64 sourceRuntimeTicks = 0;
    qint64 deliveryBitrate = 0;
    qint64 openingBitrate = 0; // Catalogue estimate until the file supplies its own rate.
    qint64 deliverySizeBytes = 0;
    qint64 deliveryRuntimeTicks = 0;
    qint64 runtimeTicks = 0;
    QList<MediaStreamInfo> mediaStreams;
    std::vector<MediaSegment> segments;
    bool segmentsProvided = false;
    QString segmentsVariantId;
    TrickplayInfo trickplay;
    quint64 listId = 0;
    std::vector<PlaybackQueueItem> nowPlayingQueue;
    int audioStreamIndex = -1;
    int subtitleStreamIndex = -1;
    // What the source was asked to put in a converted stream, what it says it
    // put there (subtitle -1: none), and what the player selects once it loads.
    StreamChoice requestedStreams;
    StreamChoice deliveredStreams;
    StreamChoice restoreStreams;
    bool codecFallback = false;
    bool switchingSource = false;
    // Empty when the server owns group queue policy; do not report a local mode.
    QString repeatMode = QStringLiteral("RepeatNone");
    bool shuffled = false;
    // An unending live stream: no duration, resume point or watched state.
    bool live = false;
    // Spool moved on to this item by itself or by "next".
    bool autoAdvance = false;
    // Its item's mark when this play was asked for.
    bool played = false;
    QString datePlayed;
    PlaybackReportDetails report;

    // A server that converts sends what it was asked for, not the whole file.
    bool converted() const
    {
        return playMethod != QLatin1String("DirectPlay");
    }
    void restore(const StreamChoice& streams)
    {
        restoreStreams = streams;
        audioStreamIndex = streams.audio.value_or(-1);
        subtitleStreamIndex = streams.subtitle.value_or(-1);
    }
};

QString exceptionMessage(const std::exception_ptr& exception);
QString normalizedAudioOutputMode(const QString& mode);
void setDiagnosticUrlsUnredacted(bool enabled);
bool diagnosticUrlsUnredacted();
bool isDiagnosticCredentialKey(QStringView key);
// A code, reason or error field whose value is a snake_case error code
// (http_404, redirect_origin_not_allowed) names a failure, not a secret.
bool isDiagnosticErrorCode(QStringView key, QStringView value);
QString sanitizedDiagnosticUrl(QString url, qsizetype maxLength = -1);
// Provider diagnostics pass false: URL disclosure never applies to provider text.
QString sanitizedLogMessage(QString message, bool allowDiagnosticUrls = true);
QUrl serverUrlWithPath(const QString& serverUrl, const QStringList& segments);
// Sources round the positions they keep, some to whole seconds.
constexpr bool isSamePosition(qint64 a, qint64 b)
{
    return qAbs(a - b) <= 20'000'000;
}
bool isMeaningfulResumePosition(qint64 resumeTicks, qint64 runtimeTicks);
// Songs start at the beginning. Podcasts, books and mixes that a source also
// calls Audio are told by their length or, while that is unknown, by the position.
bool keepsPlace(QStringView itemType, qint64 runtimeTicks, qint64 positionTicks);
qint64 normalizedResumeTicks(qint64 resumeTicks, qint64 runtimeTicks);
// The place a title is kept at, or 0. The viewer may have watched a longer file
// than the one the row gives the length of. Whether the file that plays has this
// place is for SourceHub::startIn to say, once that file is known.
qint64 placeOf(const MovieItem& item);
qint64 playbackPositionTicks(double seconds);
QString runtimeLabel(qint64 ticks);
QVariantMap formatMediaInfo(const MovieItem& item, const QString& preferredAudioLanguage);
// "Dolby Vision", "HDR10", "HLG", ... or empty for SDR and unknown ranges.
QString hdrFormatLabel(const MediaStreamInfo& stream);

} // namespace Spool

Q_DECLARE_METATYPE(Spool::LibraryItem)
Q_DECLARE_METATYPE(Spool::PersonItem)
Q_DECLARE_METATYPE(Spool::MediaStreamInfo)
Q_DECLARE_METATYPE(Spool::MediaSourceInfo)
Q_DECLARE_METATYPE(Spool::ExternalUrlInfo)
Q_DECLARE_METATYPE(Spool::MovieItem)
Q_DECLARE_METATYPE(Spool::MediaSegment)
Q_DECLARE_METATYPE(QList<Spool::PersonItem>)
Q_DECLARE_METATYPE(QList<Spool::MediaStreamInfo>)
Q_DECLARE_METATYPE(QList<Spool::MediaSourceInfo>)
Q_DECLARE_METATYPE(QList<Spool::ExternalUrlInfo>)
