#include "ProviderStore.h"

#include "../cache/DatabaseManager.h"
#include "../common/AsyncTask.h"
#include "../common/HttpRequest.h"
#include "../diagnostics/Diagnostics.h"
#include "ProviderCapabilityContract.h"
#include "ProviderPackage.h"
#include "ProviderRegistry.h"

#include <QCoreApplication>
#include <QCoroFuture>
#include <QCoroNetworkReply>
#include <QCoroSignal>
#include <QCoroTimer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QTimer>
#include <QUuid>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Spool {

// Callers pass viewer-facing copy; failInspection() formats raw package errors.
void ProviderStore::reportProblem(const QString& message, bool background)
{
    emit problem(message, background);
}

namespace {
    const QString kOriginsKey = QString(ProviderOriginsKey);
    constexpr qint64 kCatalogLimit = 2 * 1024 * 1024;
    // How long choosing a provider to set up waits for a catalogue refresh.
    constexpr std::chrono::seconds kSetupCatalogWait { 4 };

    QString text(const QVariantMap& map, const char *key)
    {
        return map.value(QLatin1String(key)).toString();
    }

    // A file on this device: a path, or what another Android app shares.
    bool deviceFile(const QUrl& url)
    {
        return url.isLocalFile() || LentFile::is(url);
    }

    // Where a provider is published: its package, or the feed next to it.
    bool providerLink(const QUrl& url)
    {
        const QString name = url.fileName();
        return !deviceFile(url)
            && (name.endsWith(QLatin1String(".szo"), Qt::CaseInsensitive)
                || name == QLatin1String("spool-provider.json"));
    }

    QString displayName(const QUrl& url)
    {
        // Only a content address's provider knows what its file is called.
        return url.isLocalFile() ? url.fileName() : QFileInfo(url.toString(QUrl::FullyEncoded)).fileName();
    }

    // Called only in a worker. On Unix, nonblocking open plus fstat also
    // closes the regular-file -> FIFO substitution race.
    bool openRegularFile(QFile& file, const QUrl& url)
    {
        if (!url.isLocalFile() || !QFileInfo(url.toLocalFile()).isFile())
            return false;
        file.setFileName(url.toLocalFile());
#ifdef Q_OS_UNIX
        const int fd = ::open(QFile::encodeName(url.toLocalFile()).constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            return false;
        struct stat info {};
        if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)
            || !file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
            ::close(fd);
            return false;
        }
        return true;
#else
        return file.open(QIODevice::ReadOnly);
#endif
    }

    // Why openRegularFile() refused, in words for the viewer.
    QString whyUnreadable(const QUrl& url)
    {
        const QString name = displayName(url);
        const QFileInfo info(url.toLocalFile());
        if (url.isLocalFile() && !info.exists())
            return QCoreApplication::translate("ProviderStore", "There is no file at “%1”.")
                .arg(QDir::toNativeSeparators(url.toLocalFile()));
        if (info.isDir())
            return QCoreApplication::translate("ProviderStore", "“%1” is a folder. Choose the files inside it.")
                .arg(name);
        return name.isEmpty() ? QCoreApplication::translate("ProviderStore", "That file can’t be read.")
                              : QCoreApplication::translate("ProviderStore", "“%1” can’t be read.").arg(name);
    }

    bool packageMagic(const QByteArray& magic)
    {
        return magic == QByteArrayLiteral("\x28\xb5\x2f\xfd")
            || (magic.size() == 4 && (static_cast<unsigned char>(magic[0]) & 0xf0) == 0x50
                && magic.mid(1) == QByteArrayLiteral("\x2a\x4d\x18"));
    }

    // A catalogue or feed entry is only usable with every field an install
    // needs; anything else is skipped rather than half-shown.
    bool validEntry(const QVariantMap& entry)
    {
        static const QRegularExpression sha(QStringLiteral("^[0-9a-f]{64}$"));
        const QUrl url(text(entry, "url"));
        return !text(entry, "id").isEmpty() && !text(entry, "name").isEmpty() && !text(entry, "version").isEmpty()
            && Http::validUrl(url) && url.scheme() == QStringLiteral("https")
            && !url.authority().contains(QLatin1Char('@')) && sha.match(text(entry, "sha256")).hasMatch();
    }

    // An entry's own version is the one every host reads. A release only
    // newer hosts can run sits in its `releases`, naming the capabilities
    // it needs: hosts from before the field never look there, and a host
    // that does takes the newest release whose needs it knows.
    constexpr qsizetype kMaximumReleases = 16;

    QVariantMap newestRelease(QVariantMap entry)
    {
        const QVariantList releases = entry.take(QStringLiteral("releases")).toList();
        QVariantMap chosen = entry;
        for (const QVariant& value : releases.mid(0, kMaximumReleases)) {
            const QVariantMap release = value.toMap();
            try {
                ProviderCapabilityContract::declarations(release.value(QStringLiteral("requires")).toStringList());
            } catch (const std::exception&) {
                continue;
            }
            QVariantMap candidate = entry;
            for (const char *field : { "version", "url", "sha256" })
                candidate.insert(QLatin1String(field), release.value(QLatin1String(field)));
            // An entry's notes describe its own version, not this release.
            candidate.remove(QStringLiteral("notes"));
            if (release.contains(QStringLiteral("notes")))
                candidate.insert(QStringLiteral("notes"), release.value(QStringLiteral("notes")));
            if (validEntry(candidate)
                && ProviderPackage::compareVersions(text(candidate, "version"), text(chosen, "version")) > 0)
                chosen = std::move(candidate);
        }
        return chosen;
    }

    QVariantMap catalogEntry(const QVariantList& entries, const QString& id)
    {
        for (const QVariant& value : entries) {
            const QVariantMap entry = value.toMap();
            if (text(entry, "id") == id && validEntry(entry))
                return entry;
        }
        return {};
    }

    // Release notes are one plain sentence or two, shown verbatim: anything
    // longer, on several lines, with a link, or that reorders the text around
    // it is dropped, not trimmed to fit.
    constexpr qsizetype kMaximumNotes = 300;

    QVariantMap withSafeNotes(QVariantMap entry)
    {
        const QVariant value = entry.take(QStringLiteral("notes"));
        if (value.metaType().id() != QMetaType::QString)
            return entry;
        const QString notes = value.toString().trimmed();
        const bool unsafe = std::any_of(notes.cbegin(), notes.cend(), [](QChar c) {
            return c.category() == QChar::Other_Control || c.category() == QChar::Separator_Line
                || c.category() == QChar::Separator_Paragraph || (c >= QChar(0x202a) && c <= QChar(0x202e))
                || (c >= QChar(0x2066) && c <= QChar(0x2069));
        });
        if (!notes.isEmpty() && notes.size() <= kMaximumNotes && !unsafe && !notes.contains(QStringLiteral("://")))
            entry.insert(QStringLiteral("notes"), notes);
        return entry;
    }

    QStringList difference(const QStringList& left, const QStringList& right)
    {
        QStringList result;
        for (const QString& value : left) {
            if (!right.contains(value) && !result.contains(value))
                result.append(value);
        }
        return result;
    }

    QString capabilitySentence(const QString& capability)
    {
        if (capability == QLatin1String("userState"))
            return QCoreApplication::translate("Spool::ProviderStore", "Can now mark things watched or favourite");
        static const QHash<QString, const char *> sentences {
            { QStringLiteral("search"), QT_TRANSLATE_NOOP("ProviderStore", "Can now search your libraries") },
            { QStringLiteral("searchItemTypes"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now search by kind of title") },
            { QStringLiteral("reporting"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now tell the server what you watch") },
            { QStringLiteral("segments"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now offer to skip intros and credits") },
            { QStringLiteral("groupPlayback"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now watch together with other people") },
            { QStringLiteral("remoteControl"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now be controlled from other devices") },
            { QStringLiteral("streamQuality"), QT_TRANSLATE_NOOP("ProviderStore", "Can now change streaming quality") },
            { QStringLiteral("trickplay"), QT_TRANSLATE_NOOP("ProviderStore", "Can now show previews while you seek") },
            { QStringLiteral("speedTest"), QT_TRANSLATE_NOOP("ProviderStore", "Can now test your connection speed") },
            { QStringLiteral("downloads"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now download videos to this device") },
            { QStringLiteral("browserDownload"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now open downloads in your browser") },
            { QStringLiteral("downloadTranscode"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now download smaller copies of videos") },
            { QStringLiteral("discovery"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now look for servers on your local network") },
            { QStringLiteral("artworkOwners"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now load artwork for other accounts") },
            { QStringLiteral("suggestions"), QT_TRANSLATE_NOOP("ProviderStore", "Can now suggest what to watch") },
            { QStringLiteral("playbackPreferences"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now read and change your playback settings") },
            { QStringLiteral("settingsStorage"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now keep its own settings on this device") },
            { QStringLiteral("itemActions"), QT_TRANSLATE_NOOP("ProviderStore", "Can now add actions to item menus") },
            { QStringLiteral("collectionEditing"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now change your collections and playlists") },
            { QStringLiteral("playbackQueueReporting"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now tell the server what is queued") },
            { QStringLiteral("remoteTargets"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now control playback on other devices") },
            { QStringLiteral("httpMetadata"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now read more of what servers send back") },
            { QStringLiteral("originGrants"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now ask to connect to more addresses") },
            { QStringLiteral("lanProbe"), QT_TRANSLATE_NOOP("ProviderStore", "Can now search your local network") },
            { QStringLiteral("accountActivation"),
                QT_TRANSLATE_NOOP("ProviderStore", "Can now sign in with a code on another device") },
            { QStringLiteral("liveTv"), QT_TRANSLATE_NOOP("ProviderStore", "Can now show live TV") },
        };
        if (const char *source = sentences.value(capability, nullptr))
            return QCoreApplication::translate("ProviderStore", source);
        return QCoreApplication::translate("ProviderStore", "Can now use %1").arg(capability);
    }

    QString originSentence(const QString& origin)
    {
        if (origin == QStringLiteral("*"))
            return QCoreApplication::translate("ProviderStore", "Can now connect to any address");
        const QUrl url(origin);
        return QCoreApplication::translate("ProviderStore", "Can now connect to %1")
            .arg(url.host().isEmpty() ? origin : url.host());
    }

    // Who answers at an https address. A port other than the usual one may be
    // somebody else's server on the same host.
    QString serverName(QUrl url)
    {
        url.setUserInfo({});
        if (url.port() == 443)
            url.setPort(-1);
        return url.authority();
    }

    // The access a new manifest adds to the one installed, in plain words.
    // Both a store update and a local file being inspected describe it so.
    QStringList accessChanges(const ProviderManifest *installed, const ProviderManifest& next)
    {
        QStringList changes;
        for (const QString& capability :
            difference(next.capabilities, installed ? installed->capabilities : QStringList {}))
            changes.append(capabilitySentence(capability));
        for (const QString& origin : difference(next.origins, installed ? installed->origins : QStringList {}))
            changes.append(originSentence(origin));
        return changes;
    }

    bool reviewedChannel(const QString& channel)
    {
        return channel == QStringLiteral("community") || channel == QStringLiteral("url");
    }

    qint64 now()
    {
        return QDateTime::currentMSecsSinceEpoch();
    }

    // A failure as a snake_case log code: fetch throws only codes, and
    // anything else is never echoed.
    QString failureCode(const std::exception_ptr& error)
    {
        static const QRegularExpression code(QStringLiteral("^[a-z0-9_]{1,40}$"));
        try {
            if (error)
                std::rethrow_exception(error);
        } catch (const std::exception& thrown) {
            const QString what = QString::fromUtf8(thrown.what());
            if (code.match(what).hasMatch())
                return what;
        } catch (...) {
        }
        return QStringLiteral("error");
    }

    QString failureCode(const std::exception& error)
    {
        return failureCode(std::make_exception_ptr(std::runtime_error(error.what())));
    }
} // namespace

std::optional<ProviderSources> providerSourcesFromName(QStringView name)
{
    if (name == QLatin1String("bundled"))
        return ProviderSources::Bundled;
    if (name == QLatin1String("curated"))
        return ProviderSources::Curated;
    if (name == QLatin1String("open"))
        return ProviderSources::Open;
    return std::nullopt;
}

ProviderStore::ProviderStore(ProviderRegistry *registry, DatabaseManager *database, QNetworkAccessManager *network,
    QUrl catalogBase, ProviderSources sources, QObject *parent)
    : QObject(parent)
    , m_registry(registry)
    , m_database(database)
    , m_network(network)
    , m_catalogBase(std::move(catalogBase))
    , m_sources(sources)
{
    connect(registry, &ProviderRegistry::modulesChanged, this, [this] {
        ++m_registryRevision;
        cancelInspection();
        if (m_updates.removeIf([this](const Update& candidate) { return !canUpdate(candidate); }) > 0)
            emit updatesChanged();
        emit catalogChanged();
    });
    m_checkTimer.setSingleShot(true);
    connect(&m_checkTimer, &QTimer::timeout, this, [this] { runCheck(m_armedBy); });
    if (storeAvailable())
        Async::runScoped(this, loadOrigins(), [] { }, [](const std::exception_ptr&) { }, "provider origins");
}

QCoro::Task<void> ProviderStore::loadOrigins()
{
    if (m_originsLoaded)
        co_return;
    QPointer<ProviderStore> guard(this);
    const auto values = co_await m_database->loadValuesAsync(QStringList { kOriginsKey });
    // Two callers may race here; the first one to finish wins.
    if (!guard || m_originsLoaded)
        co_return;
    const auto stored = values.value(kOriginsKey).toByteArray();
    const auto document = QJsonDocument::fromJson(stored);
    if (values.isEmpty() || (!stored.isEmpty() && !document.isObject())) {
        // Queued: the first read starts in the constructor and can finish
        // there, before anything listens.
        if (!std::exchange(m_originsReadReported, true))
            QMetaObject::invokeMethod(
                this,
                [this] { reportProblem(tr("Spool couldn’t read your providers’ update settings. Try again later.")); },
                Qt::QueuedConnection);
        co_return;
    }
    const auto root = document.object();
    for (auto it = root.begin(); it != root.end(); ++it) {
        const QJsonObject origin = it.value().toObject();
        const QString channel = origin.value(QStringLiteral("channel")).toString();
        // A bundled provider has a record (when it was updated) but no origin.
        if (!channel.isEmpty())
            m_origins.insert(it.key(), { channel, QUrl(origin.value(QStringLiteral("feed")).toString()) });
        const Record record { qint64(origin.value(QStringLiteral("installedAt")).toDouble()),
            origin.value(QStringLiteral("previousVersion")).toString(),
            origin.value(QStringLiteral("dismissedVersion")).toString() };
        if (record.installedAt > 0 || !record.previousVersion.isEmpty() || !record.dismissedVersion.isEmpty())
            m_records.insert(it.key(), record);
    }
    m_savedOrigins.read(originList());
    m_originsLoaded = true;
    emit catalogChanged();
}

QUrl ProviderStore::feedUrlFor(const QString& input)
{
    QUrl url = QUrl::fromUserInput(input.trimmed());
    if (!Http::validUrl(url) || url.authority().contains(QLatin1Char('@')))
        return {};
    url.setScheme(QStringLiteral("https"));
    QString path = url.path();
    if (path.endsWith(QStringLiteral(".json")))
        return url;
    // A package link from a release: its feed is published next to it.
    if (path.endsWith(QStringLiteral(".szo")) || path.endsWith(QStringLiteral(".tar.zst"))) {
        url.setPath(path.left(path.lastIndexOf(QLatin1Char('/')) + 1) + QStringLiteral("spool-provider.json"));
        return url;
    }
    if (path.endsWith(QStringLiteral(".git")))
        path.chop(4);
    const QString host = url.host().toLower();
    QStringList parts = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    // A project page: releases publish spool-provider.json as an asset, and
    // both forges keep a stable link to the latest release's copy.
    if (host == QStringLiteral("github.com") && parts.size() >= 2)
        return QUrl(QStringLiteral("https://github.com/%1/%2/releases/latest/download/spool-provider.json")
                .arg(parts.at(0), parts.at(1)));
    if (host == QStringLiteral("gitlab.com") || host.startsWith(QStringLiteral("gitlab."))) {
        const qsizetype marker = parts.indexOf(QStringLiteral("-"));
        if (marker >= 0)
            parts = parts.mid(0, marker);
        if (parts.size() >= 2)
            return QUrl(QStringLiteral("https://%1/%2/-/releases/permalink/latest/downloads/spool-provider.json")
                    .arg(host, parts.join(QLatin1Char('/'))));
    }
    // Anything else is a static site (GitHub or GitLab Pages, a CDN) that
    // serves the file at its root.
    url.setPath(
        (path.endsWith(QLatin1Char('/')) ? path : path + QLatin1Char('/')) + QStringLiteral("spool-provider.json"));
    return url;
}

QCoro::Task<QByteArray> ProviderStore::fetch(QUrl url, qint64 limit, QString transferId,
    std::shared_ptr<bool> cancelled, bool conditional, bool *unchanged, QUrl *servedFrom)
{
    // Every way a download gives up says so in words and numbers, never the
    // address: the check's own line says what was being fetched.
    const auto giveUp = [](const char *why, int error, int status, int attempts, const char *code = "download_failed") {
        qWarning("providers: download failed: %s, error %d, status %d, %d attempt%s", why, error, status, attempts,
            attempts == 1 ? "" : "s");
        return std::runtime_error(code);
    };
    if (!m_network || !Http::validUrl(url))
        throw giveUp("invalid address", 0, 0, 0);
    QPointer<ProviderStore> guard(this);
    QNetworkRequest initial(url);
    initial.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Spool"));
    initial.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    // Only this process's own answers are reused: nothing is kept on disk.
    if (conditional && m_answers.contains(url))
        initial.setRawHeader("If-None-Match", m_answers.value(url).etag);
    Http::configure(initial, 21000);
    const bool trackProgress = cancelled && m_installations.value(transferId) == cancelled;
    const auto policy = url.hasQuery() ? Http::Redirects::SameOrigin : Http::Redirects::Public;
    QNetworkRequest request = initial;
    int redirects = 0;
    int attempt = 0;
    QDeadlineTimer deadline(20000, Qt::PreciseTimer);
    while (guard && m_network && (!cancelled || !*cancelled)) {
        if (deadline.hasExpired())
            throw giveUp("deadline", 0, 0, attempt);
        QNetworkReply *reply = m_network->get(request);
        m_activeReplies.insert(reply, transferId);
        const auto shutdown = connect(this, &QObject::destroyed, reply, [reply] { reply->abort(); });
        Http::abortAfter(reply, int(deadline.remainingTime()));
        reply->setReadBufferSize(64 * 1024);
        QByteArray bytes;
        const auto take = [reply, limit, &bytes] {
            if (reply->isOpen() && bytes.size() <= limit)
                bytes.append(reply->read(std::min<qint64>(limit - bytes.size() + 1, reply->bytesAvailable())));
            if (bytes.size() > limit && !reply->isFinished())
                reply->abort();
        };
        const auto read = connect(reply, &QNetworkReply::readyRead, reply, take);
        if (trackProgress) {
            connect(reply, &QNetworkReply::downloadProgress, this, [this, transferId](qint64 received, qint64 total) {
                if (m_busy.value(transferId) != QStringLiteral("downloading"))
                    return;
                auto progress = m_transferProgress.value(transferId).toMap();
                progress.insert(QStringLiteral("received"), received);
                progress.insert(QStringLiteral("total"), total);
                m_transferProgress.insert(transferId, progress);
                emit busyChanged();
            });
        }
        const QPointer<QNetworkReply> pending(reply);
        if (!reply->isFinished()) {
            QPromise<void> done;
            done.start();
            QObject completion;
            const auto finish = [&done] { done.finish(); };
            connect(reply, &QNetworkReply::finished, &completion, finish);
            connect(reply, &QObject::destroyed, &completion, finish);
            co_await qCoro(done.future()).result();
        }
        if (pending) {
            disconnect(shutdown);
            disconnect(read);
            reply->deleteLater();
        }
        if (!guard)
            break;
        m_activeReplies.remove(reply);
        if (!pending)
            throw giveUp("no reply", 0, 0, attempt + 1);
        if (cancelled && *cancelled)
            break;
        take();
        const int status = Http::status(reply);
        if (bytes.size() <= limit && reply->error() == QNetworkReply::NoError) {
            if (status == 304 && conditional && m_answers.contains(url)) {
                if (unchanged)
                    *unchanged = true;
                co_return m_answers.value(url).body;
            }
            if (status >= 200 && status < 300) {
                if (servedFrom)
                    *servedFrom = request.url();
                if (conditional) {
                    const QByteArray etag = reply->rawHeader("ETag");
                    if (etag.isEmpty() || etag.size() > 256)
                        m_answers.remove(url);
                    else
                        m_answers.insert(url, { etag, bytes });
                }
                co_return bytes;
            }
            if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                if (redirects < initial.maximumRedirectsAllowed()) {
                    if (auto next = Http::redirectedGet(request, reply->rawHeader("Location"), policy)) {
                        request = std::move(*next);
                        ++redirects;
                        continue;
                    }
                }
                throw giveUp("redirect refused", 0, status, attempt + 1);
            }
        }
        const auto delay = bytes.size() <= limit ? Http::retryDelay(reply, attempt) : std::nullopt;
        if (!delay) {
            const char *why = bytes.size() > limit                                                 ? "too large"
                : reply->error() == QNetworkReply::OperationCanceledError && deadline.hasExpired() ? "deadline"
                                                                                                   : "network";
            throw giveUp(
                why, int(reply->error()), status, attempt + 1, status == 404 ? "not_found" : "download_failed");
        }
        // Installations and feed lookups keep their cancellation token during backoff.
        co_await QCoro::sleepFor(std::chrono::milliseconds(*delay));
        request = initial;
        redirects = 0;
        ++attempt;
        deadline.setRemainingTime(20000, Qt::PreciseTimer);
    }
    throw std::runtime_error("download_cancelled");
}

QCoro::Task<ProviderStore::CatalogAnswer> ProviderStore::fetchCatalog(QString name)
{
    const QUrl base = m_catalogBase;
    bool unchanged = false;
    const QByteArray data = co_await fetch(base.resolved(QUrl(name)), kCatalogLimit, {}, {}, true, &unchanged);
    const QJsonObject root = QJsonDocument::fromJson(data).object();
    QVariantList entries;
    for (const QJsonValue& value : root.value(QStringLiteral("providers")).toArray()) {
        QVariantMap entry = value.toObject().toVariantMap();
        if (!validEntry(entry))
            continue;
        entry = withSafeNotes(newestRelease(std::move(entry)));
        if (!text(entry, "icon").isEmpty())
            entry.insert(QStringLiteral("iconUrl"), base.resolved(QUrl(text(entry, "icon"))));
        entries.append(entry);
    }
    co_return CatalogAnswer { std::move(entries), unchanged };
}

void ProviderStore::refresh(bool includeCommunity)
{
    if (!storeAvailable())
        return;
    const auto load = [this](QString name, bool official) {
        if (m_refreshing.contains(name))
            return;
        m_refreshing.insert(name);
        const auto revisions = installedRevisions();
        ++m_loading;
        emit catalogChanged();
        Async::runScoped(
            this, fetchCatalog(name),
            [this, name, official, revisions](CatalogAnswer answer) {
                m_refreshing.remove(name);
                --m_loading;
                m_error.clear();
                (official ? m_official : m_community) = Catalog { std::move(answer.entries), revisions };
                emit catalogChanged();
                offerFromCatalogue(name, answer.unchanged ? QStringLiteral("unchanged") : QStringLiteral("ok"));
            },
            [this, name](const std::exception_ptr& error) {
                m_refreshing.remove(name);
                --m_loading;
                m_error = tr("Can’t reach the provider store right now");
                emit catalogChanged();
                offerFromCatalogue(name, QStringLiteral("failed (%1)").arg(failureCode(error)));
            },
            "provider catalogue");
    };
    load(QStringLiteral("official.json"), true);
    if (includeCommunity)
        load(QStringLiteral("index.json"), false);
}

QVariantList ProviderStore::annotate(const QVariantList& entries, const QString& channel, const Catalog& catalog) const
{
    QVariantList result;
    for (const QVariant& value : entries) {
        QVariantMap entry = value.toMap();
        const QString id = text(entry, "id");
        const ProviderModule *module = m_registry ? m_registry->module(id) : nullptr;
        entry.insert(QStringLiteral("installed"), module != nullptr);
        entry.insert(QStringLiteral("installedVersion"), module ? module->manifest.version : QString());
        entry.insert(QStringLiteral("compatible"), entry.value(QStringLiteral("format")).toInt() == 3);
        entry.insert(
            QStringLiteral("updateAvailable"), canUpdate({ entry, { channel, {} }, catalog.revisions.value(id) }));
        entry.insert(QStringLiteral("busy"), m_busy.value(id).toString());
        if (module && !entry.contains(QStringLiteral("iconUrl")))
            entry.insert(QStringLiteral("iconUrl"), module->file(module->manifest.icon));
        result.append(entry);
    }
    return result;
}

QVariantList ProviderStore::official() const
{
    QVariantList entries = m_official.entries;
    QStringList listed;
    for (const QVariant& entry : std::as_const(entries))
        listed.append(entry.toMap().value(QStringLiteral("id")).toString());
    // Bundled providers are official too, and must show offline.
    if (m_registry) {
        for (const QVariant& value : m_registry->modules()) {
            const QVariantMap module = value.toMap();
            const QString id = text(module, "id");
            if (listed.contains(id) || m_origins.value(id).channel == QStringLiteral("community")
                || m_origins.value(id).channel == QStringLiteral("url"))
                continue;
            if (module.value(QStringLiteral("bundled")).toBool()
                || m_origins.value(id).channel == QStringLiteral("official")) {
                QVariantMap entry = module;
                entry.insert(QStringLiteral("format"), 3);
                entries.append(entry);
            }
        }
    }
    QVariantList result = annotate(entries, QStringLiteral("official"), m_official);
    // community() leaves out what is listed here, so an update that a provider
    // gets from that catalogue is offered in this row.
    for (QVariant& row : result) {
        const QVariantMap listed = catalogEntry(m_community.entries, text(row.toMap(), "id"));
        if (canUpdate({ listed, { QStringLiteral("community"), {} }, m_community.revisions.value(text(listed, "id")) }))
            row = annotate({ listed }, QStringLiteral("community"), m_community).constFirst();
    }
    return result;
}

QVariantList ProviderStore::community() const
{
    QVariantList entries;
    QStringList shown;
    for (const QVariant& value : official())
        shown.append(text(value.toMap(), "id"));
    for (const QVariant& value : m_community.entries) {
        const QString id = text(value.toMap(), "id");
        if (!value.toMap().value(QStringLiteral("official")).toBool() && !shown.contains(id)) {
            entries.append(value);
            shown.append(id);
        }
    }
    // Everything installed is listed, catalogue or not: added by link,
    // installed while the store was reachable, or copied in by hand.
    if (m_registry) {
        for (const QString& id : m_registry->moduleIds()) {
            const ProviderModule *module = m_registry->module(id);
            if (!module || shown.contains(id))
                continue;
            const Origin origin = m_origins.value(id);
            entries.append(
                QVariantMap { { QStringLiteral("id"), id }, { QStringLiteral("name"), module->manifest.name },
                    { QStringLiteral("summary"), module->manifest.summary },
                    { QStringLiteral("version"), module->manifest.version }, { QStringLiteral("format"), 3 },
                    { QStringLiteral("publisher"),
                        origin.channel == QStringLiteral("url") ? origin.feed.host() : module->manifest.publisher },
                    { QStringLiteral("fromUrl"), origin.channel == QStringLiteral("url") } });
        }
    }
    return annotate(entries, QStringLiteral("community"), m_community);
}

QVariantList ProviderStore::updates() const
{
    QVariantList entries;
    for (const Update& candidate : m_updates) {
        if (canUpdate(candidate))
            entries.append(describeUpdate(candidate));
    }
    return entries;
}

bool ProviderStore::awaitsReview(const Update& candidate) const
{
    const auto held = m_reviews.constFind(text(candidate.entry, "id"));
    return held != m_reviews.cend() && held->sha256 == text(candidate.entry, "sha256");
}

bool ProviderStore::dismissed(const Update& candidate) const
{
    return m_records.value(text(candidate.entry, "id")).dismissedVersion == text(candidate.entry, "version");
}

QVariantMap ProviderStore::describeUpdate(const Update& candidate) const
{
    QVariantMap entry = candidate.entry;
    const bool review = awaitsReview(candidate);
    entry.insert(QStringLiteral("notes"), text(candidate.entry, "notes"));
    entry.insert(
        QStringLiteral("changes"), review ? m_reviews.value(text(candidate.entry, "id")).changes : QStringList {});
    entry.insert(QStringLiteral("review"), review);
    entry.insert(QStringLiteral("dismissed"), dismissed(candidate));
    return entry;
}

void ProviderStore::acknowledgeChanges(const QString& id, const QString& version)
{
    auto last = m_lastInstalls.find(id);
    if (last != m_lastInstalls.end() && last->version == version && !last->changes.isEmpty()) {
        last->changes.clear();
        emit updatesChanged();
    }
}

QVariantMap ProviderStore::updateInfo() const
{
    QVariantMap result;
    if (!m_registry)
        return result;
    for (const QString& id : m_registry->moduleIds()) {
        const ProviderModule *module = m_registry->module(id);
        if (!module)
            continue;
        const Record record = m_records.value(id);
        const Installed last = m_lastInstalls.value(id);
        const bool current = last.version == module->manifest.version;
        QString notes = current ? last.notes : QString();
        if (notes.isEmpty()) {
            // The catalogue lists the release that is installed once it is
            // current, notes and all.
            const QVariantMap listed = catalogEntry(
                updateOrigin(id).channel == QStringLiteral("community") ? m_community.entries : m_official.entries, id);
            if (text(listed, "version") == module->manifest.version)
                notes = text(listed, "notes");
        }
        QVariantMap info { { QStringLiteral("state"), QStringLiteral("current") },
            { QStringLiteral("installedVersion"), module->manifest.version }, { QStringLiteral("version"), QString() },
            { QStringLiteral("notes"), notes }, { QStringLiteral("changes"), current ? last.changes : QStringList {} },
            { QStringLiteral("installedAt"), record.installedAt },
            { QStringLiteral("previousVersion"), record.previousVersion },
            { QStringLiteral("checkedAt"), m_checks.value(id).checkedAt },
            { QStringLiteral("checkError"), m_checks.value(id).error } };
        const auto candidate = std::find_if(m_updates.cbegin(), m_updates.cend(),
            [this, &id](const Update& update) { return text(update.entry, "id") == id && canUpdate(update); });
        if (candidate != m_updates.cend()) {
            const QVariantMap offered = describeUpdate(*candidate);
            info.insert(QStringLiteral("version"), text(offered, "version"));
            info.insert(QStringLiteral("notes"), text(offered, "notes"));
            info.insert(QStringLiteral("changes"), offered.value(QStringLiteral("changes")));
            info.insert(QStringLiteral("state"),
                offered.value(QStringLiteral("review")).toBool() ? QStringLiteral("review")
                    : m_waiting.contains(id)                     ? QStringLiteral("waiting")
                    : m_failed.contains(id)                      ? QStringLiteral("failed")
                                                                 : QStringLiteral("available"));
        }
        const QString busy = m_busy.value(id).toString();
        if (busy == QStringLiteral("downloading") || busy == QStringLiteral("installing"))
            info.insert(QStringLiteral("state"), QStringLiteral("installing"));
        result.insert(id, info);
    }
    return result;
}
QVariantList ProviderStore::transfers() const
{
    QVariantList result;
    for (auto it = m_transferProgress.cbegin(); it != m_transferProgress.cend(); ++it) {
        auto row = it.value().toMap();
        row.insert(QStringLiteral("id"), it.key());
        row.insert(QStringLiteral("state"), m_busy.value(it.key()));
        result.append(row);
    }
    return result;
}

void ProviderStore::setBusy(const QString& id, const QString& state)
{
    if (state.isEmpty()) {
        m_busy.remove(id);
        m_transferProgress.remove(id);
    } else
        m_busy.insert(id, state);
    emit busyChanged();
    emit catalogChanged();
    emit updatesChanged();
}

void ProviderStore::install(const QString& id)
{
    if (m_busy.contains(id))
        return;
    if (m_registry && m_registry->module(id)) {
        update(id);
        return;
    }
    QVariantMap entry = catalogEntry(m_official.entries, id);
    const bool official = !entry.isEmpty();
    if (!official)
        entry = catalogEntry(m_community.entries, id);
    if (entry.isEmpty())
        return;
    Async::runScoped(
        this, installEntry(entry, { official ? QStringLiteral("official") : QStringLiteral("community"), {} }), [] { },
        [](const std::exception_ptr&) { }, "provider install");
}

QHash<QString, quint64> ProviderStore::installedRevisions() const
{
    QHash<QString, quint64> revisions;
    if (m_registry) {
        for (const QString& id : m_registry->moduleIds())
            revisions.insert(id, m_registry->updateRevision(id));
    }
    return revisions;
}

ProviderStore::Origin ProviderStore::updateOrigin(const QString& id) const
{
    const ProviderModule *module = m_registry ? m_registry->module(id) : nullptr;
    if (!m_originsLoaded || !module || module->native)
        return {};
    // The embedded package itself establishes its provenance; a package on
    // disk without a recorded origin must not be treated as official.
    if (module->bundled && !module->overridesBundled)
        return { bundledChannel(id), {} };
    // A store release over a bundled provider follows the same rule, so it
    // can move between catalogues; anything else keeps its recorded origin.
    const Origin recorded = m_origins.value(id);
    if (module->overridesBundled
        && (recorded.channel == QStringLiteral("official") || recorded.channel == QStringLiteral("community")))
        return { bundledChannel(id), {} };
    return recorded;
}

QString ProviderStore::bundledChannel(const QString& id) const
{
    // The index lists official providers too; only its own rows count.
    if (!catalogEntry(m_official.entries, id).isEmpty())
        return QStringLiteral("official");
    const QVariantMap listed = catalogEntry(m_community.entries, id);
    if (!listed.isEmpty() && !listed.value(QStringLiteral("official")).toBool())
        return QStringLiteral("community");
    return QStringLiteral("official");
}

bool ProviderStore::canUpdate(const Update& candidate) const
{
    return refusal(candidate).isEmpty();
}

QString ProviderStore::refusal(const Update& candidate) const
{
    const QString id = text(candidate.entry, "id");
    const Origin& origin = candidate.origin;
    if ((origin.channel != QStringLiteral("official") && origin.channel != QStringLiteral("community")
            && origin.channel != QStringLiteral("url"))
        || !allows(origin) || updateOrigin(id) != origin)
        return QStringLiteral("source not permitted");
    if (!candidate.revision || !m_registry || m_registry->updateRevision(id) != candidate.revision
        || !m_registry->module(id))
        return QStringLiteral("revision changed");
    if (!validEntry(candidate.entry))
        return QStringLiteral("invalid entry");
    if (candidate.entry.value(QStringLiteral("format")).toInt() != 3)
        return QStringLiteral("incompatible format");
    if (ProviderPackage::compareVersions(text(candidate.entry, "version"), m_registry->module(id)->manifest.version)
        <= 0)
        return QStringLiteral("not newer");
    return {};
}

void ProviderStore::startUpdate(const Update& candidate, bool background)
{
    const QString id = text(candidate.entry, "id");
    if (!canUpdate(candidate) || m_busy.contains(id))
        return;
    m_failed.remove(id);
    // Installing restarts the provider's accounts, which would stop what is
    // playing from them; asked for or not, an update waits for the end.
    if (m_playbackActive) {
        holdForPlayback(id, text(candidate.entry, "name"), !background);
        return;
    }
    m_waiting.remove(id);
    m_requested.remove(id);
    Async::runScoped(
        this, installEntry(candidate.entry, candidate.origin, candidate.revision, background, true), [] { },
        [](const std::exception_ptr&) { }, "provider update");
}

void ProviderStore::holdForPlayback(const QString& id, const QString& name, bool requested)
{
    const bool announce = requested && !m_requested.contains(id);
    if (requested)
        m_requested.insert(id);
    if (!m_waiting.contains(id) || announce) {
        m_waiting.insert(id);
        emit updatesChanged();
    }
    if (announce)
        emit updateWaiting(id, name);
}

std::optional<ProviderStore::Update> ProviderStore::pendingUpdate(const QString& id) const
{
    for (const Update& candidate : m_updates) {
        if (text(candidate.entry, "id") == id && canUpdate(candidate))
            return candidate;
    }
    // A manual update can also come from a freshly refreshed catalogue, but
    // never substitute a catalogue for a linked or unknown origin.
    const Origin origin = updateOrigin(id);
    std::optional<Update> candidate;
    if (origin.channel == QStringLiteral("official"))
        candidate = Update { catalogEntry(m_official.entries, id), origin, m_official.revisions.value(id) };
    else if (origin.channel == QStringLiteral("community"))
        candidate = Update { catalogEntry(m_community.entries, id), origin, m_community.revisions.value(id) };
    if (candidate && canUpdate(*candidate))
        return candidate;
    return std::nullopt;
}

void ProviderStore::update(const QString& id)
{
    const auto candidate = pendingUpdate(id);
    if (candidate && awaitsReview(*candidate))
        emit reviewRequested(id);
    else if (candidate)
        startUpdate(*candidate);
}

void ProviderStore::approveUpdate(const QString& id)
{
    const auto candidate = pendingUpdate(id);
    if (!candidate || !awaitsReview(*candidate))
        return;
    // The approval names this exact release; a different one asks again.
    m_approved.insert(id, text(candidate->entry, "sha256"));
    startUpdate(*candidate);
}

void ProviderStore::dismissUpdate(const QString& id)
{
    const auto candidate = pendingUpdate(id);
    if (!candidate || dismissed(*candidate))
        return;
    m_records[id].dismissedVersion = text(candidate->entry, "version");
    saveOrigins();
    emit updatesChanged();
}

void ProviderStore::prepareSetup(const QString& id)
{
    // A repeat choice, from this page or a reopened one, joins the pending
    // one: its setupReady is the same signal.
    if (m_preparing.contains(id))
        return;
    m_preparing.insert(id);
    Async::runScoped(this, prepareSetupAsync(id), [] { }, [](const std::exception_ptr&) { }, "provider setup");
}

QCoro::Task<void> ProviderStore::prepareSetupAsync(QString id)
{
    QPointer<ProviderStore> guard(this);
    const auto done = qScopeGuard([guard, id] {
        if (guard)
            guard->m_preparing.remove(id);
    });
    co_await loadOrigins();
    if (!guard || !m_registry)
        co_return;
    // The add-account page refreshes the catalogue as it opens; a choice
    // made before it answers would otherwise set up the release it replaces.
    // An installed provider waits for the catalogue it updates from; one
    // still to install, for whichever catalogue may list it.
    const auto refreshing = [this, &id] {
        if (!m_registry->module(id))
            return !m_refreshing.isEmpty();
        return m_refreshing.contains(updateOrigin(id).channel == QStringLiteral("community")
                ? QStringLiteral("index.json")
                : QStringLiteral("official.json"));
    };
    const QDeadlineTimer deadline(kSetupCatalogWait);
    while (refreshing() && !deadline.hasExpired()) {
        co_await qCoro(this, &ProviderStore::catalogChanged,
            std::chrono::milliseconds(std::max<qint64>(1, deadline.remainingTime())));
        if (!guard || !m_registry)
            co_return;
    }
    // An install or update already under way, such as a background update,
    // decides which release is set up: wait for it, then look again.
    while (m_busy.contains(id)) {
        co_await qCoro(this, &ProviderStore::busyChanged);
        if (!guard || !m_registry)
            co_return;
    }
    if (!m_registry->module(id)) {
        QVariantMap entry = catalogEntry(m_official.entries, id);
        const bool official = !entry.isEmpty();
        if (!official)
            entry = catalogEntry(m_community.entries, id);
        if (entry.isEmpty()) {
            reportProblem(tr("That provider isn’t available right now"));
            co_return;
        }
        co_await installEntry(entry, { official ? QStringLiteral("official") : QStringLiteral("community"), {} });
    } else if (const auto candidate = pendingUpdate(id)) {
        co_await installEntry(candidate->entry, candidate->origin, candidate->revision);
        // A failed update has already said why; it does not fall back to
        // setting up the release the viewer was about to leave.
        const ProviderModule *module = guard && m_registry ? m_registry->module(id) : nullptr;
        if (!module || module->manifest.version != text(candidate->entry, "version"))
            co_return;
    }
    if (guard && m_registry && m_registry->module(id))
        emit setupReady(id);
}

void ProviderStore::updateAll()
{
    const auto updates = m_updates;
    for (const Update& candidate : updates) {
        if (!awaitsReview(candidate))
            startUpdate(candidate);
    }
}

void ProviderStore::uninstall(const QString& id)
{
    if (!storeAvailable())
        return;
    if (const auto installation = m_installations.value(id))
        *installation = true;
    if (const auto feed = m_feedChecks.value(id))
        *feed = true;
    const auto replies = m_activeReplies.keys(id);
    for (auto *reply : replies)
        reply->abort();
    const auto remove = [](ProviderStore *self, QString id) -> QCoro::Task<void> {
        QPointer<ProviderStore> guard(self);
        co_await self->loadOrigins();
        if (!guard || !self->m_registry)
            co_return;
        self->m_reviews.remove(id);
        self->m_approved.remove(id);
        self->m_lastInstalls.remove(id);
        self->m_waiting.remove(id);
        self->m_requested.remove(id);
        self->m_checks.remove(id);
        const bool removed = co_await self->m_registry->uninstall(id);
        if (removed && guard && self->m_originsLoaded) {
            self->m_origins.remove(id);
            self->m_records.remove(id);
            self->saveOrigins();
        }
    };
    Async::runScoped(this, remove(this, id), [] { }, [](const std::exception_ptr&) { }, "provider remove");
}

void ProviderStore::addFromUrl(const QString& input)
{
    if (!linksAllowed()) {
        reportProblem(tr("This version of Spool only installs providers from its store"));
        return;
    }
    const QUrl feed = feedUrlFor(input);
    if (feed.isEmpty()) {
        reportProblem(tr("That doesn’t look like a link"));
        return;
    }
    if (m_busy.contains(QStringLiteral("url")))
        return;
    const auto add = [](ProviderStore *self, QUrl feed) -> QCoro::Task<void> {
        const QPointer<ProviderStore> guard(self);
        self->setBusy(QStringLiteral("url"), QStringLiteral("downloading"));
        if (!guard)
            co_return;
        try {
            const QByteArray data = co_await self->fetch(feed, kCatalogLimit);
            if (!guard)
                co_return;
            const QVariantMap entry = withSafeNotes(QJsonDocument::fromJson(data).object().toVariantMap());
            if (!validEntry(entry))
                throw std::runtime_error("invalid_feed");
            self->setBusy(QStringLiteral("url"), {});
            if (guard)
                co_await self->installEntry(entry, { QStringLiteral("url"), feed });
        } catch (const std::exception& error) {
            if (!guard)
                co_return;
            Diagnostics::userError(QString::fromUtf8(error.what()), UserErrorFormatter::Context::Update);
            self->setBusy(QStringLiteral("url"), {});
            if (!guard)
                co_return;
            self->reportProblem(QByteArray(error.what()) == "not_found" ? tr("No spool-provider.json was found there")
                                                                        : tr("That link isn’t a Spool provider"));
        }
    };
    Async::runScoped(this, add(this, feed), [] { }, [](const std::exception_ptr&) { }, "provider add");
}

QString ProviderStore::provenance(const QString& id) const
{
    const ProviderModule *module = m_registry ? m_registry->module(id) : nullptr;
    if (!module)
        return {};
    if (module->native)
        return QStringLiteral("native");
    if (module->bundled && !module->overridesBundled)
        return QStringLiteral("bundled");
    const QString channel = m_origins.value(id).channel;
    if (channel == QStringLiteral("official") || channel == QStringLiteral("community")
        || channel == QStringLiteral("url") || channel == QStringLiteral("file"))
        return channel;
    return QStringLiteral("unknown");
}

QVariantList ProviderStore::installedProviders() const
{
    QVariantList result;
    if (m_registry) {
        for (const QString& id : m_registry->moduleIds())
            result.append(
                QVariantMap { { QStringLiteral("id"), id }, { QStringLiteral("provenance"), provenance(id) } });
    }
    return result;
}

bool ProviderStore::permitsFileReplacement(const QString& id) const
{
    if (!m_registry)
        return false;
    const ProviderModule *module = m_registry->module(id);
    const auto origin = m_origins.value(id);
    if (module)
        return !module->native && !module->bundled && !module->overridesBundled
            && origin.channel == QStringLiteral("file");
    return (origin.channel.isEmpty() || origin.channel == QStringLiteral("file"))
        && catalogEntry(m_official.entries, id).isEmpty() && catalogEntry(m_community.entries, id).isEmpty();
}

bool ProviderStore::isPackageCandidate(const QUrl& url) const
{
    // A cheap naming hint only. Content classification happens in a worker.
    return url.isLocalFile() && url.fileName().endsWith(QStringLiteral(".szo"), Qt::CaseInsensitive);
}

QString ProviderStore::classifyFiles(const QVariantList& urls)
{
    const QString requestId = QUuid::createUuid().toString(QUuid::Id128);
    releaseFiles();
    if (urls.isEmpty() || urls.size() > 256) {
        QTimer::singleShot(0, this,
            [this, requestId] { emit filesClassified(requestId, {}, {}, tr("Open up to 256 files at a time.")); });
        return requestId;
    }
    const auto wanted = std::make_shared<std::atomic_bool>(true);
    m_classificationWanted = wanted;
    QTimer::singleShot(0, this, [this, requestId, urls, wanted] {
        struct Result {
            QVariantList packages;
            QVariantList media;
            QList<LentFile> lent;
            QString error;
        };
        const auto work = [urls, wanted] {
            Result result;
            for (const QVariant& value : urls) {
                if (!*wanted)
                    break;
                const QUrl url = value.toUrl();
                if (!url.isValid() || url.isEmpty()) {
                    result.error = QCoreApplication::translate("ProviderStore", "That address cannot be opened here.");
                    break;
                }
                if (!deviceFile(url)) {
                    (providerLink(url) ? result.packages : result.media).append(url);
                    continue;
                }
                QFile local;
                const LentFile lent = LentFile::is(url) ? LentFile::open(url) : LentFile {};
                if (!lent && (LentFile::is(url) || !openRegularFile(local, url))) {
                    result.error = whyUnreadable(url);
                    break;
                }
                QFile& file = lent ? *lent.file : local;
                // What can be read only once is left whole for whoever plays
                // it, so such a file is a package by its name alone.
                const QByteArray magic = file.isSequential() ? QByteArray() : file.read(4);
                if (file.error() != QFileDevice::NoError || (!file.isSequential() && !file.seek(0))) {
                    result.error = whyUnreadable(url);
                    break;
                }
                if (lent)
                    result.lent.append(lent);
                const QString name = lent ? lent.name : displayName(url);
                if (name.endsWith(QStringLiteral(".szo"), Qt::CaseInsensitive) || packageMagic(magic))
                    result.packages.append(url);
                else
                    result.media.append(url);
            }
            return result;
        };
        const auto classify
            = [](decltype(work) work) -> QCoro::Task<Result> { co_return co_await Async::background(std::move(work)); };
        Async::runScoped(
            this, classify(work),
            [this, requestId, wanted](Result result) {
                if (!*wanted)
                    return;
                if (result.error.isEmpty())
                    m_lentFiles = std::move(result.lent);
                emit filesClassified(requestId, result.error.isEmpty() ? result.packages : QVariantList {},
                    result.error.isEmpty() ? result.media : QVariantList {}, result.error);
            },
            [this, requestId, wanted](const std::exception_ptr&) {
                if (*wanted)
                    emit filesClassified(requestId, {}, {}, tr("Those files can’t be read."));
            },
            "provider drop classification");
    });
    return requestId;
}

LentFile ProviderStore::takeLentFile(const QUrl& url)
{
    const auto found = std::find_if(
        m_lentFiles.begin(), m_lentFiles.end(), [&url](const LentFile& lent) { return lent.url == url; });
    if (found == m_lentFiles.end())
        return {};
    LentFile lent = std::move(*found);
    m_lentFiles.erase(found);
    return lent;
}

void ProviderStore::releaseFiles()
{
    if (const auto wanted = std::exchange(m_classificationWanted, {}))
        *wanted = false;
    m_lentFiles.clear();
}

void ProviderStore::cancelInspection(const QString& operationId)
{
    if (!operationId.isEmpty() && operationId != m_inspectionRequestId && operationId != m_installingToken
        && (!m_inspection || operationId != m_inspection->token))
        return;
    ++m_inspectionGeneration;
    m_inspection.reset();
}

void ProviderStore::failInspection(const QString& requestId, const QString& error)
{
    const QString safe = Diagnostics::userError(error);
    emit fileInspectionFinished(requestId, {}, safe);
    reportProblem(safe);
}

QString ProviderStore::inspectFile(const QUrl& url)
{
    const QString requestId = QUuid::createUuid().toString(QUuid::Id128);
    QString error;
    if (!linksAllowed())
        error = tr("This version of Spool only installs providers from its store");
    else if (m_inspecting || m_fileInstalling)
        error = tr("A provider file is already being processed. Wait a moment and try again.");
    else if (!deviceFile(url) && (!providerLink(url) || !Http::validUrl(url) || url.scheme() != QLatin1String("https")))
        error = tr("Choose a provider package file or its https link");
    if (!error.isEmpty()) {
        QTimer::singleShot(0, this, [this, requestId, error] { failInspection(requestId, error); });
        return requestId;
    }
    cancelInspection();
    m_inspectionRequestId = requestId;
    m_inspecting = true;
    const quint64 generation = m_inspectionGeneration;
    setBusy(QStringLiteral("file"), QStringLiteral("inspecting"));
    QTimer::singleShot(0, this, [this, url, generation, requestId] {
        Async::runScoped(
            this, inspectFileAsync(url, generation, requestId), [] {},
            [this, requestId](const std::exception_ptr&) {
                m_inspecting = false;
                setBusy(QStringLiteral("file"), {});
                failInspection(requestId, tr("Couldn’t inspect that provider package."));
            },
            "provider file inspection");
    });
    return requestId;
}

QCoro::Task<void> ProviderStore::inspectFileAsync(QUrl url, quint64 generation, QString requestId)
{
    QPointer<ProviderStore> guard(this);
    co_await loadOrigins();
    if (!guard)
        co_return;
    if (!m_originsLoaded || generation != m_inspectionGeneration) {
        m_inspecting = false;
        setBusy(QStringLiteral("file"), {});
        if (generation == m_inspectionGeneration)
            failInspection(requestId, tr("Can’t install this provider because its update settings couldn’t be read."));
        else
            emit fileInspectionFinished(requestId, {}, tr("Provider inspection cancelled"));
        co_return;
    }
    const quint64 revision = m_registryRevision;
    const bool link = !deviceFile(url);
    QByteArray downloaded;
    QUrl servedFrom;
    QString expected;
    if (link) {
        QString problem;
        try {
            QUrl package = url;
            if (!url.fileName().endsWith(QLatin1String(".szo"), Qt::CaseInsensitive)) {
                const QByteArray feed = co_await fetch(url, kCatalogLimit);
                const QVariantMap entry = QJsonDocument::fromJson(feed).object().toVariantMap();
                if (!validEntry(entry))
                    throw std::runtime_error("invalid_feed");
                package = QUrl(text(entry, "url"));
                expected = text(entry, "sha256");
            }
            downloaded = co_await fetch(package, ProviderPackage::maxArchiveBytes, {}, {}, false, nullptr, &servedFrom);
        } catch (const std::exception&) {
            problem = tr("Couldn’t download that provider. Check the link and your connection.");
        }
        if (!guard)
            co_return;
        if (!problem.isEmpty()) {
            m_inspecting = false;
            setBusy(QStringLiteral("file"), {});
            failInspection(requestId, problem);
            co_return;
        }
    }
    struct Result {
        std::optional<ProviderPackageContents> package;
        QString digest;
        QString error;
    };
    LentFile held = takeLentFile(url);
    auto result = co_await Async::background([url, link, downloaded, expected, held = std::move(held)] {
        Result result;
        const auto read = [&result](const QByteArray& archive) {
            result.package = ProviderPackage::read(archive, &result.error);
            if (result.package)
                result.digest
                    = QString::fromLatin1(QCryptographicHash::hash(archive, QCryptographicHash::Sha256).toHex());
        };
        if (link) {
            read(downloaded);
            if (result.package && !expected.isEmpty() && result.digest != expected) {
                result.package.reset();
                result.error
                    = QCoreApplication::translate("ProviderStore", "The download does not match its published hash");
            }
            return result;
        }
        QFile local;
        const LentFile lent = held || !LentFile::is(url) ? held : LentFile::open(url);
        if (!lent && (LentFile::is(url) || !openRegularFile(local, url))) {
            result.error = tr("Couldn’t open that provider package.");
            return result;
        }
        QFile& file = lent ? *lent.file : local;
        // A lent file may not know its size, and may arrive in pieces.
        QByteArray archive;
        while (archive.size() <= ProviderPackage::maxArchiveBytes) {
            const QByteArray more = file.read(ProviderPackage::maxArchiveBytes + 1 - archive.size());
            if (more.isEmpty())
                break;
            archive.append(more);
        }
        if (file.error() != QFileDevice::NoError) {
            result.error = tr("Couldn’t read a bounded provider package.");
            return result;
        }
        if (archive.isEmpty() || archive.size() > ProviderPackage::maxArchiveBytes) {
            result.error = QCoreApplication::translate("ProviderStore", "Provider package is empty or exceeds 16 MiB");
            return result;
        }
        read(archive);
        return result;
    });
    if (!guard)
        co_return;
    m_inspecting = false;
    setBusy(QStringLiteral("file"), {});
    if (generation != m_inspectionGeneration) {
        emit fileInspectionFinished(requestId, {}, tr("Provider inspection cancelled"));
        co_return;
    }
    if (revision != m_registryRevision) {
        failInspection(requestId, tr("Installed providers changed. Inspect the file again before approving it."));
        co_return;
    }
    if (!result.package) {
        failInspection(requestId, tr("Invalid provider package: %1").arg(result.error));
        co_return;
    }
    const auto& manifest = result.package->manifest;
    if (!permitsFileReplacement(manifest.id)) {
        failInspection(requestId,
            tr("An unverified local file cannot replace this installed provider. "
               "Use its existing store or URL update source."));
        co_return;
    }
    if (m_busy.contains(manifest.id)) {
        failInspection(
            requestId, tr("That provider is already being changed. Inspect the file again when it finishes."));
        co_return;
    }
    const ProviderModule *old = m_registry->module(manifest.id);
    if (old && ProviderPackage::compareVersions(manifest.version, old->manifest.version) <= 0) {
        failInspection(requestId, tr("A local-file update must have a newer version than the installed provider."));
        co_return;
    }
    const QStringList oldCapabilities = m_registry->grantedCapabilities(manifest.id);
    const QStringList capabilities = manifest.capabilities + manifest.knownOptionalCapabilities();
    const QStringList oldOrigins = old ? old->manifest.origins : QStringList {};
    auto inspection = std::make_unique<Inspection>();
    inspection->token = QUuid::createUuid().toString(QUuid::Id128);
    inspection->digest = std::move(result.digest);
    inspection->registryRevision = revision;
    inspection->generation = generation;
    inspection->origin = m_origins.value(manifest.id);
    inspection->preview = { { QStringLiteral("token"), inspection->token },
        { QStringLiteral("sha256"), inspection->digest }, { QStringLiteral("id"), manifest.id },
        { QStringLiteral("name"), manifest.name }, { QStringLiteral("summary"), manifest.summary },
        { QStringLiteral("publisher"), manifest.publisher.left(256) }, { QStringLiteral("publisherVerified"), false },
        { QStringLiteral("version"), manifest.version },
        { QStringLiteral("installedVersion"), old ? old->manifest.version : QString() },
        { QStringLiteral("provenance"), link ? QStringLiteral("link") : QStringLiteral("local-file") },
        // Who served the code, and who the viewer was sent by: a feed or a
        // redirect may name a package on somebody else's host.
        { QStringLiteral("host"), serverName(servedFrom) },
        { QStringLiteral("linkHost"), link ? serverName(url) : QString() },
        { QStringLiteral("installedProvenance"), provenance(manifest.id) },
        { QStringLiteral("isUpdate"), old != nullptr }, { QStringLiteral("capabilities"), capabilities },
        { QStringLiteral("unknownCapabilities"), manifest.unknownOptionalCapabilities() },
        { QStringLiteral("origins"), manifest.origins },
        { QStringLiteral("addedCapabilities"), difference(capabilities, oldCapabilities) },
        { QStringLiteral("removedCapabilities"), difference(oldCapabilities, capabilities) },
        { QStringLiteral("addedOrigins"), difference(manifest.origins, oldOrigins) },
        { QStringLiteral("removedOrigins"), difference(oldOrigins, manifest.origins) },
        { QStringLiteral("changes"), accessChanges(old ? &old->manifest : nullptr, manifest) },
        { QStringLiteral("warning"),
            old ? tr("This update is unverified and requires renewed trust. "
                     "Its code can access saved account credentials and active accounts may restart. "
                     "Your update channel and any dismissed version will stay the same. "
                     "The claimed publisher and file hash do not authenticate the publisher.")
                : tr("This file is unverified. Installing trusts its JavaScript and QML code "
                     "with credentials supplied to its accounts. The claimed publisher and file hash "
                     "do not authenticate the publisher.") } };
    inspection->package = std::move(*result.package);
    m_inspection = std::move(inspection);
    const QVariantMap preview = m_inspection->preview;
    emit fileInspectionFinished(requestId, preview, {});
}

void ProviderStore::installInspected(const QString& token)
{
    if (!linksAllowed() || !m_inspection || token.isEmpty() || token != m_inspection->token) {
        const QString error = tr("Provider approval expired. Inspect the file again.");
        emit fileInstallationFinished(token, {}, error);
        reportProblem(error);
        return;
    }
    const QString id = m_inspection->package.manifest.id;
    if (m_inspection->registryRevision != m_registryRevision || !permitsFileReplacement(id)
        || m_inspection->origin != m_origins.value(id) || m_busy.contains(id)) {
        cancelInspection();
        const QString error = tr("Installed providers changed. Inspect the file again before approving it.");
        emit fileInstallationFinished(token, id, error);
        reportProblem(error);
        return;
    }
    auto inspection = std::move(m_inspection);
    m_fileInstalling = true;
    m_installingToken = inspection->token;
    m_transferProgress.insert(id,
        QVariantMap { { QStringLiteral("name"), inspection->package.manifest.name },
            { QStringLiteral("operationToken"), inspection->token }, { QStringLiteral("received"), 0 },
            { QStringLiteral("total"), -1 } });
    setBusy(id, QStringLiteral("installing"));
    Async::runScoped(
        this, installInspectedAsync(std::move(inspection)), [] { }, [](const std::exception_ptr&) { },
        "provider file install");
}

QCoro::Task<void> ProviderStore::installInspectedAsync(std::unique_ptr<Inspection> inspection)
{
    QPointer<ProviderStore> guard(this);
    const QString id = inspection->package.manifest.id;
    const QString name = inspection->package.manifest.name;
    const QString token = inspection->token;
    const quint64 revision = inspection->registryRevision;
    const quint64 generation = inspection->generation;
    const Origin origin = inspection->origin;
    const ProviderModule *replaced = m_registry->module(id);
    const QString previousVersion = replaced ? replaced->manifest.version : QString();
    qint64 totalBytes = 0;
    for (const QByteArray& bytes : inspection->package.files)
        totalBytes += bytes.size();
    const auto admitted = [guard, revision, generation, id, origin] {
        return guard && guard->m_registry && guard->linksAllowed() && guard->m_registryRevision == revision
            && guard->m_inspectionGeneration == generation && guard->permitsFileReplacement(id)
            && guard->m_origins.value(id) == origin;
    };
    const auto progress = [guard, token, id](qint64 written, qint64 total) {
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [guard, token, id, written, total] {
                if (!guard || guard->m_installingToken != token || !guard->m_fileInstalling)
                    return;
                auto row = guard->m_transferProgress.value(id).toMap();
                if (row.value(QStringLiteral("operationToken")).toString() != token)
                    return;
                row.insert(QStringLiteral("received"), written);
                row.insert(QStringLiteral("total"), total);
                guard->m_transferProgress.insert(id, row);
                emit guard->busyChanged();
            },
            Qt::QueuedConnection);
    };
    try {
        co_await m_registry->install(std::move(inspection->package), admitted, progress, 0, ProviderApproval::Viewer);
        if (!guard)
            co_return;
        // Publish the final byte count even if the progress callback did not.
        auto row = m_transferProgress.value(id).toMap();
        if (row.value(QStringLiteral("received")).toLongLong() != totalBytes
            || row.value(QStringLiteral("total")).toLongLong() != totalBytes) {
            row.insert(QStringLiteral("received"), totalBytes);
            row.insert(QStringLiteral("total"), totalBytes);
            m_transferProgress.insert(id, row);
            emit busyChanged();
        }
        if (!m_origins.contains(id))
            m_origins.insert(id, { QStringLiteral("file"), {} });
        auto& record = m_records[id];
        record.installedAt = now();
        record.previousVersion = previousVersion;
        saveOrigins();
        m_fileInstalling = false;
        setBusy(id, {});
        m_installingToken.clear();
        m_inspectionRequestId.clear();
        emit fileInstallationFinished(token, id, {});
        emit installed(id, name);
    } catch (const std::exception& cause) {
        if (!guard)
            co_return;
        Diagnostics::userError(QString::fromUtf8(cause.what()), UserErrorFormatter::Context::Update);
        m_fileInstalling = false;
        setBusy(id, {});
        m_installingToken.clear();
        m_inspectionRequestId.clear();
        const QString error = tr("Couldn’t install that provider file. Inspect it again before trying again.");
        emit fileInstallationFinished(token, id, error);
        reportProblem(error);
    }
}

bool ProviderStore::allows(const Origin& origin) const
{
    switch (m_sources) {
    case ProviderSources::Bundled:
        return false;
    case ProviderSources::Curated:
        return origin.channel == QStringLiteral("official") || origin.channel == QStringLiteral("community");
    case ProviderSources::Open:
        return origin.channel == QStringLiteral("official") || origin.channel == QStringLiteral("community")
            || origin.channel == QStringLiteral("url");
    }
    return false;
}

bool ProviderStore::permitsSource(const QString& id, const Origin& origin) const
{
    if (!m_registry || !allows(origin))
        return false;
    const ProviderModule *module = m_registry->module(id);
    if (module && module->native)
        return false;
    if (module && (module->bundled || module->overridesBundled))
        return origin.channel == bundledChannel(id) && origin.feed.isEmpty();
    const auto installed = m_origins.constFind(id);
    if (installed != m_origins.cend())
        return *installed == origin;
    if (module)
        return false;
    if (!catalogEntry(m_official.entries, id).isEmpty())
        return origin.channel == QStringLiteral("official");
    return origin.channel != QStringLiteral("url") || catalogEntry(m_community.entries, id).isEmpty();
}

QCoro::Task<void> ProviderStore::installEntry(
    QVariantMap entry, Origin origin, quint64 revision, bool background, bool waitsForPlayback)
{
    const QString id = text(entry, "id");
    const QString name = text(entry, "name");
    QPointer<ProviderStore> guard(this);
    co_await loadOrigins();
    if (!guard)
        co_return;
    if (!m_originsLoaded) {
        reportProblem(tr("Can’t install this provider because its update settings couldn’t be read."), background);
        co_return;
    }
    const auto refused = [background, &id](const char *code) {
        if (background)
            qWarning("providers: %s: background install refused: %s", qPrintable(id), code);
    };
    if (!permitsSource(id, origin)) {
        refused("source_not_permitted");
        reportProblem(
            tr("This provider can’t be installed from that source. Use its existing update source."), background);
        co_return;
    }
    if (m_busy.contains(id)) {
        refused("busy");
        reportProblem(tr("That provider is already being changed. Wait a moment and try again."), background);
        co_return;
    }
    if (entry.value(QStringLiteral("format")).toInt() != 3) {
        refused("incompatible_format");
        reportProblem(QStringLiteral("%1 needs a different version of Spool").arg(name), background);
        co_return;
    }
    const auto cancelled = std::make_shared<bool>(false);
    m_installations.insert(id, cancelled);
    const auto admitted = [guard, id, origin, revision, cancelled] {
        return guard && !*cancelled && guard->m_registry && guard->permitsSource(id, origin)
            && (!revision || guard->updateOrigin(id) == origin);
    };
    const auto clearBusy = [guard, id] {
        if (guard) {
            guard->m_installations.remove(id);
            guard->setBusy(id, {});
        }
    };
    auto clear = qScopeGuard(clearBusy);
    m_transferProgress.insert(id,
        QVariantMap {
            { QStringLiteral("name"), name }, { QStringLiteral("received"), 0 }, { QStringLiteral("total"), -1 } });
    setBusy(id, QStringLiteral("downloading"));
    try {
        const QByteArray archive
            = co_await fetch(QUrl(text(entry, "url")), ProviderPackage::maxArchiveBytes, id, cancelled);
        if (!guard || *cancelled)
            co_return;
        if (!admitted() || (revision && m_registry->updateRevision(id) != revision))
            throw std::runtime_error("install_cancelled");
        auto progress = m_transferProgress.value(id).toMap();
        progress.insert(QStringLiteral("received"), archive.size());
        progress.insert(QStringLiteral("total"), archive.size());
        m_transferProgress.insert(id, progress);
        setBusy(id, QStringLiteral("installing"));
        const QString expected = text(entry, "sha256");
        // Hashing and unpacking stay off the GUI thread.
        const auto package
            = co_await Async::background([archive, expected]() -> std::optional<ProviderPackageContents> {
                  if (QCryptographicHash::hash(archive, QCryptographicHash::Sha256).toHex() != expected.toLatin1())
                      return std::nullopt;
                  return ProviderPackage::read(archive);
              });
        if (!guard || *cancelled || !m_registry)
            co_return;
        if (!package || package->manifest.id != id || package->manifest.version != text(entry, "version"))
            throw std::runtime_error("package_mismatch");
        if (!admitted())
            throw std::runtime_error("install_cancelled");
        const ProviderModule *module = m_registry->module(id);
        const std::optional<ProviderManifest> previous
            = module ? std::optional<ProviderManifest>(module->manifest) : std::nullopt;
        const QStringList changes = previous ? accessChanges(&*previous, package->manifest) : QStringList {};
        // A community or linked provider that asks for more access than the
        // viewer agreed to waits for their OK, whatever the policy.
        if (previous && reviewedChannel(origin.channel) && !changes.isEmpty() && m_approved.value(id) != expected) {
            m_reviews.insert(id, { expected, changes });
            clear.dismiss();
            clearBusy();
            if (guard && !background)
                emit reviewRequested(id);
            co_return;
        }
        // Playback that began during the download still comes first.
        if (waitsForPlayback && m_playbackActive) {
            qInfo("providers: %s: waiting for playback", qPrintable(id));
            clear.dismiss();
            clearBusy();
            holdForPlayback(id, name, !background);
            co_return;
        }
        // Choosing a provider agrees to what it asks for; an update from a
        // source Spool does not vouch for gets nothing new without a review.
        const ProviderApproval approval = origin.channel == QStringLiteral("official") ? ProviderApproval::Official
            : m_registry->module(id)                                                   ? ProviderApproval::None
                                                                                       : ProviderApproval::Viewer;
        co_await m_registry->install(*package, admitted, {}, revision, approval);
        if (!guard || *cancelled)
            co_return;
        co_await loadOrigins();
        if (!guard || *cancelled)
            co_return;
        m_origins.insert(id, origin);
        Record& record = m_records[id];
        record.installedAt = now();
        record.previousVersion = previous ? previous->version : QString();
        record.dismissedVersion.clear();
        saveOrigins();
        m_lastInstalls.insert(id, { text(entry, "version"), text(entry, "notes"), changes });
        m_reviews.remove(id);
        m_approved.remove(id);
        m_waiting.remove(id);
        m_requested.remove(id);
        m_failed.remove(id);
        m_updates.erase(std::remove_if(m_updates.begin(), m_updates.end(),
                            [&id](const Update& candidate) { return text(candidate.entry, "id") == id; }),
            m_updates.end());
        emit updatesChanged();
        clear.dismiss();
        clearBusy();
        if (guard)
            emit installed(id, name);
        if (guard && previous)
            emit updated(id, name, text(entry, "version"), background);
    } catch (const std::exception& error) {
        if (!guard || *cancelled)
            co_return;
        clear.dismiss();
        clearBusy();
        if (!guard)
            co_return;
        const auto stale = std::remove_if(
            m_updates.begin(), m_updates.end(), [this](const Update& candidate) { return !canUpdate(candidate); });
        if (stale != m_updates.end()) {
            m_updates.erase(stale, m_updates.end());
            emit updatesChanged();
        }
        if (!guard)
            co_return;
        if (revision) {
            m_failed.insert(id);
            emit updatesChanged();
        }
        // Codes only: a staging error can carry a path.
        qWarning("providers: installing %s failed: %s", qPrintable(id), qPrintable(failureCode(error)));
        if (QByteArray(error.what()) == "install_cancelled")
            reportProblem(revision
                    ? tr("%1 changed before the update could be installed").arg(name)
                    : tr("This provider can’t be installed from that source. Use its existing update source."),
                background);
        else
            reportProblem(QByteArray(error.what()) == "package_mismatch"
                    ? tr("%1 didn’t match what was published, so it wasn’t installed.").arg(name)
                    : tr("Couldn’t download %1.").arg(name),
                background);
    }
}

void ProviderStore::checkForUpdates(const QString& policy)
{
    if (!storeAvailable())
        return;
    m_policy = policy;
    runCheck(QStringLiteral("manual"));
}

void ProviderStore::checkNow()
{
    if (storeAvailable())
        runCheck(QStringLiteral("manual"));
}

void ProviderStore::runCheck(const QString& trigger)
{
    // A check already running answers for this one too; it arms the next
    // check when it finishes.
    if (m_checking)
        return;
    m_checkTimer.stop();
    m_checking = true;
    emit checkStateChanged();
    Async::runScoped(this, checkAsync(trigger), [] { }, [](const std::exception_ptr&) { }, "provider update check");
}

void ProviderStore::schedule(ProviderUpdateSchedule::Trigger trigger, const QString& name)
{
    if (!storeAvailable() || !m_scheduleStarted)
        return;
    const auto delay = ProviderUpdateSchedule::decide(
        trigger, now(), m_lastFinishedAt, m_policy, [] { return QRandomGenerator::global()->generateDouble(); },
        m_timings, m_failedChecks);
    if (!delay)
        return;
    if (delay->count() == 0) {
        runCheck(name);
        return;
    }
    // One timer serves every trigger: the sooner check wins.
    if (!m_checkTimer.isActive() || m_checkTimer.remainingTime() > delay->count()) {
        m_armedBy = name;
        m_checkTimer.start(*delay);
    }
}

void ProviderStore::armNextCheck()
{
    m_checkTimer.stop();
    if (!m_scheduleStarted)
        return;
    const auto delay = ProviderUpdateSchedule::decide(
        ProviderUpdateSchedule::Trigger::Periodic, now(), m_lastFinishedAt, m_policy,
        [] { return QRandomGenerator::global()->generateDouble(); }, m_timings, m_failedChecks);
    if (!delay)
        return;
    m_armedBy = m_failedChecks > 0 ? QStringLiteral("retry") : QStringLiteral("timer");
    m_checkTimer.start(*delay);
}

void ProviderStore::startUpdateSchedule()
{
    if (!storeAvailable() || m_scheduleStarted)
        return;
    m_scheduleStarted = true;
    schedule(ProviderUpdateSchedule::Trigger::Launch, QStringLiteral("launch"));
}

void ProviderStore::setUpdatePolicy(const QString& policy)
{
    if (policy == m_policy)
        return;
    const QString before = m_policy;
    m_policy = policy;
    if (!storeAvailable())
        return;
    if (!ProviderUpdateSchedule::checksInBackground(policy)) {
        m_checkTimer.stop();
    } else if (!ProviderUpdateSchedule::checksInBackground(before) && !m_checking && m_scheduleStarted) {
        // Leaving "Only when I check" is like coming back to the app.
        m_checkTimer.stop();
        schedule(ProviderUpdateSchedule::Trigger::Resume, QStringLiteral("policy"));
    }
    // Choosing automatic updates installs what was waiting for the viewer.
    if (policy == QStringLiteral("auto"))
        installAutomatically();
}

void ProviderStore::setForeground(bool foreground)
{
    if (foreground == m_foreground)
        return;
    m_foreground = foreground;
    if (foreground)
        schedule(ProviderUpdateSchedule::Trigger::Foreground, QStringLiteral("foreground"));
}

void ProviderStore::setPlaybackActive(bool active)
{
    if (active == m_playbackActive)
        return;
    m_playbackActive = active;
    if (active || !storeAvailable())
        return;
    // What the viewer asked for goes first, approved access included.
    for (const QString& id : QSet<QString>(m_requested)) {
        m_requested.remove(id);
        m_waiting.remove(id);
        const auto candidate = pendingUpdate(id);
        if (candidate && (!awaitsReview(*candidate) || m_approved.value(id) == text(candidate->entry, "sha256")))
            startUpdate(*candidate);
    }
    installAutomatically();
}

QString ProviderStore::startAutomatically(const Update& candidate)
{
    const QString id = text(candidate.entry, "id");
    if (m_busy.contains(id))
        return QStringLiteral("busy");
    if (awaitsReview(candidate))
        return QStringLiteral("waiting for review");
    if (m_playbackActive) {
        holdForPlayback(id, text(candidate.entry, "name"), false);
        return QStringLiteral("waiting for playback");
    }
    startUpdate(candidate, true);
    return QStringLiteral("installing ") + text(candidate.entry, "version");
}

void ProviderStore::installAutomatically()
{
    if (m_policy != QStringLiteral("auto"))
        return;
    for (const Update& candidate : QList<Update>(m_updates)) {
        if (canUpdate(candidate))
            startAutomatically(candidate);
    }
}

std::optional<ProviderStore::Update> ProviderStore::consider(const QString& id, const Origin& origin, quint64 revision,
    const QVariantMap& latest, const QString& failure, QString *outcome) const
{
    if (!permitsSource(id, origin)) {
        *outcome = QStringLiteral("source not permitted");
        return std::nullopt;
    }
    if (!revision || !m_registry || m_registry->updateRevision(id) != revision) {
        *outcome = QStringLiteral("revision changed");
        return std::nullopt;
    }
    if (!failure.isEmpty()) {
        *outcome = failure;
        return std::nullopt;
    }
    if (text(latest, "id") != id) {
        *outcome = latest.isEmpty() ? QStringLiteral("not listed") : QStringLiteral("id mismatch");
        return std::nullopt;
    }
    Update candidate { latest, origin, revision };
    QString refused = refusal(candidate);
    if (refused == QStringLiteral("not newer") && text(latest, "version") == m_registry->module(id)->manifest.version)
        refused = QStringLiteral("up to date");
    if (!refused.isEmpty()) {
        *outcome = refused;
        return std::nullopt;
    }
    return candidate;
}

void ProviderStore::publishOffers(
    const QStringList& ids, QList<Update> offers, QHash<QString, QString> outcomes, const QSet<QString>& unanswered)
{
    // Earlier results may have gone stale while a later source was in flight.
    offers.removeIf([this, &outcomes](const Update& candidate) {
        const QString refused = refusal(candidate);
        if (!refused.isEmpty() && !outcomes.contains(text(candidate.entry, "id")))
            outcomes.insert(text(candidate.entry, "id"), refused);
        return !refused.isEmpty();
    });
    m_updates.removeIf([this, &ids](const Update& candidate) {
        return ids.contains(text(candidate.entry, "id")) || !canUpdate(candidate);
    });
    m_updates.append(offers);
    // Holds and waits only belong to releases still on offer.
    const auto offered = [this](const QString& id) {
        return std::any_of(m_updates.cbegin(), m_updates.cend(),
            [&id](const Update& candidate) { return text(candidate.entry, "id") == id; });
    };
    m_reviews.removeIf([&offered](QHash<QString, ReviewHold>::iterator held) { return !offered(held.key()); });
    m_waiting.removeIf([&offered](const QString& id) { return !offered(id); });
    m_requested.removeIf([&offered](const QString& id) { return !offered(id); });
    emit updatesChanged();
    emit catalogChanged();
    const bool automatic = m_policy == QStringLiteral("auto");
    for (const Update& candidate : std::as_const(offers)) {
        // Installing from a source that just failed would only fail again;
        // a pass in which it answers installs it.
        const QString state = unanswered.contains(text(candidate.entry, "id"))
            ? QStringLiteral("offered %1 (source did not answer)").arg(text(candidate.entry, "version"))
            : automatic ? startAutomatically(candidate)
                        : QStringLiteral("offered ") + text(candidate.entry, "version");
        outcomes.insert(text(candidate.entry, "id"), outcomes.value(text(candidate.entry, "id"), state));
    }
    for (const QString& id : ids) {
        const ProviderModule *module = m_registry ? m_registry->module(id) : nullptr;
        qInfo("providers: %s %s: %s", qPrintable(id), module ? qPrintable(module->manifest.version) : "-",
            qPrintable(outcomes.value(id, QStringLiteral("revision changed"))));
    }
}

void ProviderStore::offerFromCatalogue(const QString& name, const QString& result)
{
    const bool official = name == QStringLiteral("official.json");
    const QString channel = official ? QStringLiteral("official") : QStringLiteral("community");
    qInfo("providers: update check (catalogue refresh), policy %s, %s %s", qPrintable(m_policy), qPrintable(channel),
        qPrintable(result));
    if (result.startsWith(QStringLiteral("failed")))
        return;
    // A catalogue can answer before the origins are read; it waits for them.
    if (!m_originsLoaded) {
        Async::runScoped(
            this, loadOrigins(), [this, channel] { offerFromChannel(channel); }, [](const std::exception_ptr&) {},
            "provider origins");
        return;
    }
    offerFromChannel(channel);
}

void ProviderStore::offerFromChannel(const QString& channel)
{
    if (!m_registry || !m_originsLoaded || m_checking)
        return;
    const Catalog& catalog = channel == QStringLiteral("official") ? m_official : m_community;
    QStringList ids;
    QList<Update> offers;
    QHash<QString, QString> outcomes;
    for (const QString& id : m_registry->moduleIds()) {
        const Origin origin = updateOrigin(id);
        if (origin.channel != channel)
            continue;
        ids.append(id);
        // The catalogue answered for this provider.
        m_checks[id] = { now(), {} };
        QString outcome;
        if (auto candidate
            = consider(id, origin, catalog.revisions.value(id), catalogEntry(catalog.entries, id), {}, &outcome))
            offers.append(std::move(*candidate));
        else
            outcomes.insert(id, outcome);
    }
    publishOffers(ids, std::move(offers), std::move(outcomes));
}

QCoro::Task<void> ProviderStore::checkAsync(QString trigger)
{
    QPointer<ProviderStore> guard(this);
    bool failed = false;
    const auto finish = qScopeGuard([guard, &failed] {
        if (!guard)
            return;
        guard->m_checking = false;
        guard->m_lastFinishedAt = now();
        guard->m_failedChecks = failed ? guard->m_failedChecks + 1 : 0;
        guard->armNextCheck();
        emit guard->checkStateChanged();
    });
    co_await loadOrigins();
    if (!guard || !m_registry)
        co_return;
    const auto revisions = installedRevisions();
    const auto ids = m_registry->moduleIds();
    // Each catalogue answers for its own providers: one that does not
    // answer leaves the other's offers alone, and its own as they were.
    QString officialResult;
    QString officialFailure;
    try {
        const CatalogAnswer answer = co_await fetchCatalog(QStringLiteral("official.json"));
        if (!guard || !m_registry)
            co_return;
        m_official = Catalog { answer.entries, revisions };
        officialResult = answer.unchanged ? QStringLiteral("unchanged") : QStringLiteral("ok");
    } catch (const std::exception& error) {
        Diagnostics::userError(QString::fromUtf8(error.what()), UserErrorFormatter::Context::Update);
        officialResult = QStringLiteral("failed (%1)").arg(failureCode(error));
        officialFailure = QStringLiteral("catalogue failed (%1)").arg(failureCode(error));
        failed = true;
    }
    if (!guard || !m_registry)
        co_return;
    // The full index only when something updates from it: a community
    // install, or a bundled provider the official catalogue does not list.
    const bool wantsCommunity = std::any_of(m_origins.cbegin(), m_origins.cend(), [](const Origin& origin) {
        return origin.channel == QStringLiteral("community");
    }) || std::any_of(ids.cbegin(), ids.cend(), [this](const QString& id) {
        const ProviderModule *module = m_registry->module(id);
        return module && !module->native && (module->bundled || module->overridesBundled)
            && updateOrigin(id).channel == QStringLiteral("official") && catalogEntry(m_official.entries, id).isEmpty();
    });
    QString communityResult = QStringLiteral("not needed");
    QString communityFailure;
    if (wantsCommunity) {
        try {
            const CatalogAnswer answer = co_await fetchCatalog(QStringLiteral("index.json"));
            if (!guard || !m_registry)
                co_return;
            m_community = Catalog { answer.entries, revisions };
            communityResult = answer.unchanged ? QStringLiteral("unchanged") : QStringLiteral("ok");
        } catch (const std::exception& error) {
            Diagnostics::userError(QString::fromUtf8(error.what()), UserErrorFormatter::Context::Update);
            communityResult = QStringLiteral("failed (%1)").arg(failureCode(error));
            communityFailure = QStringLiteral("catalogue failed (%1)").arg(failureCode(error));
            failed = true;
        }
        if (!guard || !m_registry)
            co_return;
    }
    qInfo("providers: update check (%s), policy %s, official %s, community %s", qPrintable(trigger),
        qPrintable(m_policy), qPrintable(officialResult), qPrintable(communityResult));
    QStringList considered;
    QList<Update> offers;
    QHash<QString, QString> outcomes;
    QSet<QString> unanswered;
    const auto keepOffering = [this, &offers, &unanswered](const QString& id) {
        for (const Update& known : std::as_const(m_updates)) {
            if (text(known.entry, "id") == id) {
                offers.append(known);
                unanswered.insert(id);
            }
        }
    };
    for (const QString& id : ids) {
        const Origin origin = updateOrigin(id);
        // Native providers and local files never update from here.
        if (origin.channel.isEmpty() || origin.channel == QStringLiteral("file"))
            continue;
        considered.append(id);
        const quint64 revision = revisions.value(id);
        QVariantMap latest;
        QString failure;
        // What the viewer reads on the provider's page when its source fails.
        QString unreachable = tr("Couldn’t reach the provider store");
        if (origin.channel == QStringLiteral("url") && permitsSource(id, origin) && revision
            && m_registry->updateRevision(id) == revision) {
            if (m_feedChecks.contains(id)) {
                outcomes.insert(id, QStringLiteral("busy"));
                continue;
            }
            const auto cancelled = std::make_shared<bool>(false);
            m_feedChecks.insert(id, cancelled);
            const auto clear = qScopeGuard([guard, id] {
                if (guard)
                    guard->m_feedChecks.remove(id);
            });
            try {
                const auto bytes = co_await fetch(origin.feed, kCatalogLimit, id, cancelled, true);
                latest = withSafeNotes(QJsonDocument::fromJson(bytes).object().toVariantMap());
            } catch (const std::exception& error) {
                if (!guard || !m_registry)
                    co_return;
                Diagnostics::userError(QString::fromUtf8(error.what()), UserErrorFormatter::Context::Update);
                failure = QStringLiteral("feed failed (%1)").arg(failureCode(error));
                failed = true;
            }
            if (!guard || !m_registry)
                co_return;
            if (*cancelled || m_origins.value(id).feed != origin.feed) {
                outcomes.insert(id, QStringLiteral("source not permitted"));
                continue;
            }
            unreachable = tr("Couldn’t reach where %1 is published")
                              .arg(m_registry->module(id) ? m_registry->module(id)->manifest.name : id);
        } else if (origin.channel == QStringLiteral("official")) {
            failure = officialFailure;
            latest = catalogEntry(m_official.entries, id);
        } else if (origin.channel == QStringLiteral("community")) {
            failure = communityFailure;
            latest = catalogEntry(m_community.entries, id);
        }
        QString outcome;
        auto candidate = consider(id, origin, revision, latest, failure, &outcome);
        if (!failure.isEmpty() && outcome == failure) {
            // What a source that did not answer offered before stays on
            // offer; it says why, unless it is still on offer.
            m_checks[id].error = unreachable;
            keepOffering(id);
        } else if (candidate
            || (outcome != QStringLiteral("source not permitted") && outcome != QStringLiteral("revision changed"))) {
            m_checks[id] = { now(), {} };
        }
        if (candidate)
            offers.append(std::move(*candidate));
        else if (!unanswered.contains(id))
            outcomes.insert(id, outcome);
    }
    publishOffers(considered, std::move(offers), std::move(outcomes), unanswered);
}

void ProviderStore::saveOrigins()
{
    if (m_originsLoaded)
        m_database->updateSetting(kOriginsKey, m_savedOrigins.save(originList()));
}

QJsonObject ProviderStore::originList() const
{
    QJsonObject root;
    for (auto it = m_origins.cbegin(); it != m_origins.cend(); ++it)
        root.insert(it.key(),
            QJsonObject {
                { QStringLiteral("channel"), it->channel }, { QStringLiteral("feed"), it->feed.toString() } });
    for (auto it = m_records.cbegin(); it != m_records.cend(); ++it) {
        QJsonObject record = root.value(it.key()).toObject();
        if (it->installedAt > 0)
            record.insert(QStringLiteral("installedAt"), double(it->installedAt));
        if (!it->previousVersion.isEmpty())
            record.insert(QStringLiteral("previousVersion"), it->previousVersion);
        if (!it->dismissedVersion.isEmpty())
            record.insert(QStringLiteral("dismissedVersion"), it->dismissedVersion);
        root.insert(it.key(), record);
    }
    return root;
}

} // namespace Spool
