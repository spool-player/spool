#pragma once

#include <QCoroTask>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>

#include "ProviderPackage.h"
#include "ProviderUpdateSchedule.h"
#include "common/LentFile.h"
#include "common/SavedChanges.h"

#include <atomic>
#include <memory>
#include <optional>

class QNetworkAccessManager;
class QNetworkReply;

namespace Spool {

class DatabaseManager;
class ProviderRegistry;

// Where a build may take provider code from, chosen at compile time with
// SPOOL_PROVIDER_SOURCES (docs/providers.md). App store review decides what
// downloaded code may add, so a build submitted to a store narrows this.
enum class ProviderSources {
    // Only the providers inside the app: no store and no downloads.
    Bundled,
    // The store's reviewed catalogues only; nothing by link.
    Curated,
    // The catalogues and any provider by link. Every release build.
    Open,
};

std::optional<ProviderSources> providerSourcesFromName(QStringView name);

// Where providers come from and how they stay current.
//
// Two small JSON files on the store's GitHub Pages site describe everything:
// official.json lists first-party providers, index.json every provider in
// the store. Each entry names one release: its version, the archive URL and
// that archive's SHA-256, so a download is only installed when it is exactly
// what the store reviewed. A provider added by URL instead publishes the same
// entry itself, as a spool-provider.json release asset or any static file,
// and is kept current from there.
class ProviderStore final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList official READ official NOTIFY catalogChanged)
    Q_PROPERTY(QVariantList community READ community NOTIFY catalogChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY catalogChanged)
    Q_PROPERTY(QString error READ error NOTIFY catalogChanged)
    // Releases on offer, one per provider: { id, name, version, notes,
    // changes, review, dismissed, ... }. An update the viewer said "Not now"
    // to (dismissed) stays in this list, so the provider's own card still
    // offers it; only the Home prompt and the navigation dot leave it alone.
    Q_PROPERTY(QVariantList updates READ updates NOTIFY updatesChanged)
    Q_PROPERTY(QVariantMap busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QVariantList transfers READ transfers NOTIFY busyChanged)
    Q_PROPERTY(bool storeAvailable READ storeAvailable CONSTANT)
    Q_PROPERTY(bool linksAllowed READ linksAllowed CONSTANT)
    Q_PROPERTY(QVariantList installedProviders READ installedProviders NOTIFY catalogChanged)
    // Installed provider id to { state, installedVersion, version, notes,
    // changes, installedAt, previousVersion, checkedAt, checkError }. state is
    // one of current, available, review, waiting, installing, failed; version
    // is the offered release, empty when current; changes are plain
    // sentences; installedAt is when this device last installed it and
    // checkedAt when where it comes from last answered (ms since the epoch,
    // 0 unknown); checkError says, for the viewer, why the latest check of
    // this provider failed, or is empty. A check fails only the providers
    // that update from what did not answer.
    Q_PROPERTY(QVariantMap updateInfo READ updateInfo NOTIFY updatesChanged)
    Q_PROPERTY(bool checking READ checking NOTIFY checkStateChanged)

public:
    ProviderStore(ProviderRegistry *registry, DatabaseManager *database, QNetworkAccessManager *network,
        QUrl catalogBase, ProviderSources sources = ProviderSources::Open, QObject *parent = nullptr);

    QVariantList official() const;
    QVariantList community() const;
    bool loading() const
    {
        return m_loading > 0;
    }
    QString error() const
    {
        return m_error;
    }
    QVariantList updates() const;
    bool storeAvailable() const
    {
        return m_sources != ProviderSources::Bundled;
    }
    bool linksAllowed() const
    {
        return m_sources == ProviderSources::Open;
    }
    // Provider id to what is happening to it: "downloading", "installing".
    QVariantMap busy() const
    {
        return m_busy;
    }

    QVariantList transfers() const;
    QVariantList installedProviders() const;
    QVariantMap updateInfo() const;
    Q_INVOKABLE void acknowledgeChanges(const QString& id, const QString& version);
    bool checking() const
    {
        return m_checking;
    }
    Q_INVOKABLE bool isPackageCandidate(const QUrl& url) const;
    // Answers with filesClassified(), unless the next request or releaseFiles()
    // comes first: then nobody wants the answer, nor the files that go with it.
    Q_INVOKABLE QString classifyFiles(const QVariantList& urls);
    // The file classifyFiles() opened for an address another app lent. Handed
    // over once; what nobody takes stays open until it is released.
    LentFile takeLentFile(const QUrl& url);
    Q_INVOKABLE void releaseFiles();
    Q_INVOKABLE QString inspectFile(const QUrl& url);
    Q_INVOKABLE void installInspected(const QString& token);
    Q_INVOKABLE void cancelInspection(const QString& operationId = {});

    // official.json always; index.json too when asked for or when something
    // from it is installed.
    Q_INVOKABLE void refresh(bool includeCommunity = true);
    Q_INVOKABLE void install(const QString& id);
    // A GitHub or GitLab project URL, or a direct link to a provider's
    // spool-provider.json anywhere else.
    Q_INVOKABLE void addFromUrl(const QString& url);
    // An update that waits for review asks for it (reviewRequested) instead.
    Q_INVOKABLE void update(const QString& id);
    // Every waiting update except those that wait for review.
    Q_INVOKABLE void updateAll();
    // The viewer pressed "Check for updates": check now, or join the check
    // already running.
    Q_INVOKABLE void checkNow();
    // The viewer accepted an update that waits for review.
    Q_INVOKABLE void approveUpdate(const QString& id);
    // "Not now" for the offered version; a newer one is offered again.
    Q_INVOKABLE void dismissUpdate(const QString& id);
    // The viewer chose a provider to add an account with: install it, or
    // bring it up to the catalogue's release first, then emit setupReady.
    // A catalogue refresh in flight is waited for, briefly; offline or on a
    // slow store, the installed version is set up.
    Q_INVOKABLE void prepareSetup(const QString& id);
    Q_INVOKABLE void uninstall(const QString& id);
    // Check every installed provider against where it came from now, then
    // install, prompt or wait according to the policy.
    void checkForUpdates(const QString& policy);

    // The composition root's inputs to the update schedule
    // (ProviderUpdateSchedule): the launch, the updates preference as it
    // changes, the app's foreground state, and whether anything is playing.
    // Installs wait while something plays. Every check, and every catalogue
    // a page refreshes, logs one "providers:" line for itself and one per
    // installed provider considered.
    void startUpdateSchedule();
    void setUpdatePolicy(const QString& policy);
    void setForeground(bool foreground);
    void setPlaybackActive(bool active);
    void setUpdateTimings(const ProviderUpdateSchedule::Timings& timings)
    {
        m_timings = timings;
    }

    static QUrl feedUrlFor(const QString& input);

signals:
    void catalogChanged();
    void updatesChanged();
    void busyChanged();
    void installed(const QString& id, const QString& name);
    // An installed provider was replaced by a newer release, by the viewer
    // or (background) on its own.
    void updated(const QString& id, const QString& name, const QString& version, bool background);
    // update() met a release that waits for the viewer's review.
    void reviewRequested(const QString& id);
    // An update the viewer asked for waits until nothing is playing, since
    // installing restarts the provider's accounts. Said once per request.
    void updateWaiting(const QString& id, const QString& name);
    void checkStateChanged();
    void setupReady(const QString& id);
    void problem(const QString& message, bool background = false);
    void filesClassified(
        const QString& requestId, const QVariantList& packages, const QVariantList& media, const QString& error);
    void fileInspectionFinished(const QString& requestId, const QVariantMap& preview, const QString& error);
    void fileInstallationFinished(const QString& token, const QString& moduleId, const QString& error);

private:
    void reportProblem(const QString& message, bool background = false);
    void update(const QString& id, bool background);
    struct Origin {
        QString channel; // official, community, url or file
        QUrl feed;
        bool operator==(const Origin&) const = default;
    };

    struct Update {
        QVariantMap entry;
        Origin origin;
        quint64 revision;
    };

    struct Catalog {
        QVariantList entries;
        QHash<QString, quint64> revisions;
    };

    struct Inspection {
        ProviderPackageContents package;
        QString token;
        QString digest;
        quint64 registryRevision = 0;
        quint64 generation = 0;
        Origin origin;
        QVariantMap preview;
    };

    QCoro::Task<void> inspectFileAsync(QUrl url, quint64 generation, QString requestId);
    void failInspection(const QString& requestId, const QString& error);
    QCoro::Task<void> installInspectedAsync(std::unique_ptr<Inspection> inspection);
    QString provenance(const QString& id) const;
    bool permitsFileReplacement(const QString& id) const;
    // Where each installed provider came from; every write waits for it.
    QCoro::Task<void> loadOrigins();
    // conditional: send If-None-Match with this process's last answer; a 304
    // returns that answer and sets *unchanged.
    QCoro::Task<QByteArray> fetch(QUrl url, qint64 limit, QString transferId = {}, std::shared_ptr<bool> cancelled = {},
        bool conditional = false, bool *unchanged = nullptr, QUrl *servedFrom = nullptr);
    struct CatalogAnswer {
        QVariantList entries;
        bool unchanged = false;
    };
    QCoro::Task<CatalogAnswer> fetchCatalog(QString name);
    // waitsForPlayback: an update that, when something is playing, waits
    // for it to end instead of installing (see holdForPlayback).
    QCoro::Task<void> installEntry(QVariantMap entry, Origin origin, quint64 updateRevision = 0,
        bool background = false, bool waitsForPlayback = false);
    QHash<QString, quint64> installedRevisions() const;
    Origin updateOrigin(const QString& id) const;
    // Where a bundled (or bundled-overriding) provider updates from: the
    // official catalogue when it lists the id, else the community catalogue
    // when that does; never a link or a file.
    QString bundledChannel(const QString& id) const;
    bool canUpdate(const Update& candidate) const;
    // Why a candidate cannot be installed, as a log code, or empty.
    QString refusal(const Update& candidate) const;
    std::optional<Update> pendingUpdate(const QString& id) const;
    QCoro::Task<void> prepareSetupAsync(QString id);
    void startUpdate(const Update& candidate, bool background = false);
    bool allows(const Origin& origin) const;
    bool permitsSource(const QString& id, const Origin& origin) const;
    QCoro::Task<void> checkAsync(QString trigger);
    void runCheck(const QString& trigger);
    void schedule(ProviderUpdateSchedule::Trigger trigger, const QString& name);
    void armNextCheck();
    // What one installed provider's source offers: a candidate, or why not.
    // `latest` is what the source lists for it; `failure` names a source that
    // did not answer.
    std::optional<Update> consider(const QString& id, const Origin& origin, quint64 revision, const QVariantMap& latest,
        const QString& failure, QString *outcome) const;
    // Publishes the offers for `ids`, starts automatic installs and logs one
    // line per provider; outcomes holds those already decided (refusals), and
    // `unanswered` the offers kept from a source that did not answer, which
    // stay on the list without installing.
    void publishOffers(const QStringList& ids, QList<Update> offers, QHash<QString, QString> outcomes,
        const QSet<QString>& unanswered = {});
    // A catalogue a page fetched rebuilds the offers that come from it.
    void offerFromCatalogue(const QString& name, const QString& result);
    void offerFromChannel(const QString& channel);
    // Starts automatic installs, or marks them waiting while playing.
    void installAutomatically();
    QString startAutomatically(const Update& candidate);
    // Marks an update waiting for playback to end; requested is the viewer's
    // own, which installs then whatever the policy and is announced once.
    void holdForPlayback(const QString& id, const QString& name, bool requested);
    bool awaitsReview(const Update& candidate) const;
    bool dismissed(const Update& candidate) const;
    QVariantMap describeUpdate(const Update& candidate) const;
    QVariantList annotate(const QVariantList& entries, const QString& channel, const Catalog& catalog) const;
    void setBusy(const QString& id, const QString& state);
    void saveOrigins();
    QJsonObject originList() const;

    // Per provider, kept beside its origin: when this device last installed
    // it, what it replaced, and the version the viewer said "Not now" to.
    struct Record {
        qint64 installedAt = 0;
        QString previousVersion;
        QString dismissedVersion;
    };
    // What downloading an offered release showed (by its SHA-256): the
    // access it adds, and whether that waits for review.
    struct ReviewHold {
        QString sha256;
        QStringList changes;
    };
    struct Installed {
        QString version;
        QString notes;
        QStringList changes;
    };
    struct CheckOutcome {
        qint64 checkedAt = 0;
        QString error;
    };
    struct CachedAnswer {
        QByteArray etag;
        QByteArray body;
    };

    QPointer<ProviderRegistry> m_registry;
    QPointer<DatabaseManager> m_database;
    QPointer<QNetworkAccessManager> m_network;
    QUrl m_catalogBase;
    ProviderSources m_sources;
    Catalog m_official;
    Catalog m_community;
    QList<Update> m_updates;
    // Opened by the last classification, until taken or released.
    QList<LentFile> m_lentFiles;
    QVariantMap m_busy;
    QVariantMap m_transferProgress;
    QHash<QNetworkReply *, QString> m_activeReplies;
    QHash<QString, std::shared_ptr<bool>> m_installations;
    QHash<QString, std::shared_ptr<bool>> m_feedChecks;
    QSet<QString> m_refreshing;
    QSet<QString> m_preparing;
    QHash<QString, Origin> m_origins;
    SavedChanges::Object m_savedOrigins;
    QHash<QString, Record> m_records;
    QHash<QString, ReviewHold> m_reviews;
    QHash<QString, QString> m_approved;
    // This process's installs, so the page can say what changed.
    QHash<QString, Installed> m_lastInstalls;
    QSet<QString> m_waiting;
    // The part of m_waiting the viewer asked for; installed whatever the
    // policy once playback ends.
    QSet<QString> m_requested;
    QSet<QString> m_failed;
    QHash<QUrl, CachedAnswer> m_answers;
    // The composition root sets the preference before anything is checked;
    // until then nothing installs on its own.
    QString m_policy = QStringLiteral("ask");
    ProviderUpdateSchedule::Timings m_timings;
    QTimer m_checkTimer;
    // What armed m_checkTimer, for the log.
    QString m_armedBy;
    bool m_scheduleStarted = false;
    bool m_foreground = true;
    bool m_playbackActive = false;
    bool m_checking = false;
    // When the last check finished, answered or not: the schedule's clock.
    qint64 m_lastFinishedAt = 0;
    // Checks in a row in which a catalogue or feed did not answer.
    int m_failedChecks = 0;
    QHash<QString, CheckOutcome> m_checks;
    QString m_error;
    int m_loading = 0;
    bool m_originsLoaded = false;
    bool m_originsReadReported = false;
    std::unique_ptr<Inspection> m_inspection;
    quint64 m_inspectionGeneration = 0;
    quint64 m_registryRevision = 0;
    bool m_inspecting = false;
    bool m_fileInstalling = false;
    // Cleared, for its worker too, once nobody waits for a classification.
    std::shared_ptr<std::atomic_bool> m_classificationWanted;
    QString m_inspectionRequestId;
    QString m_installingToken;
};

} // namespace Spool
