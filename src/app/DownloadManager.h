#pragma once

#include "../common/StateFile.h"
#include "../media/MediaTypes.h"
#include "../provider/ArtworkSource.h"
#include "../provider/DownloadSource.h"
#include "DownloadVolume.h"
#include <QFuture>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QVariantList>
#include <memory>
#include <optional>

class QNetworkAccessManager;
class QNetworkRequest;
class QTimer;
namespace Spool {
class SourceHub;
class AndroidDownloadStorage;
class TlsTrustController;

class DownloadManager final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList jobs READ jobs NOTIFY changed)
    Q_PROPERTY(QVariantList folderEntries READ folderEntries NOTIFY folderEntriesChanged)
    Q_PROPERTY(QString destination READ destination NOTIFY changed)
    Q_PROPERTY(bool askDestination READ askDestination NOTIFY changed)
    Q_PROPERTY(QString folderLabel READ folderLabel NOTIFY changed)
    Q_PROPERTY(bool supported READ available NOTIFY drivesChanged)
    Q_PROPERTY(bool enabled READ enabled NOTIFY enabledChanged)
    Q_PROPERTY(bool mobile READ mobile CONSTANT)
    Q_PROPERTY(bool canChooseFolder READ canChooseFolder CONSTANT)
    Q_PROPERTY(QVariantList destinationChoices READ destinationChoices CONSTANT)
    Q_PROPERTY(bool opened READ opened NOTIFY openedChanged)
    Q_PROPERTY(QString selectionItemId READ selectionItemId NOTIFY openedChanged)
    Q_PROPERTY(QStringList selectionCoveredItemIds READ selectionCoveredItemIds NOTIFY openedChanged)
    Q_PROPERTY(QVariantMap selectionAbout READ selectionAbout NOTIFY openedChanged)
    // For a season or a series being asked about: its episodes, or empty.
    // loading, failed, total, present (already here or on their way),
    // bytes (what the rest needs, 0 when the server does not say).
    Q_PROPERTY(QVariantMap selectionEpisodes READ selectionEpisodes NOTIFY selectionEpisodesChanged)
    // Moves only when a title's mark does, so every card may depend on it.
    Q_PROPERTY(int marksRevision READ marksRevision NOTIFY marksChanged)
    Q_PROPERTY(bool empty READ empty NOTIFY changed)
    Q_PROPERTY(bool elsewhere READ elsewhere NOTIFY changed)
    Q_PROPERTY(QString problem READ problem NOTIFY changed)
    // Said in place of an empty list when the saved one could not be read.
    Q_PROPERTY(QString lostNotice READ lostNotice NOTIFY changed)
    // What a download can still use in the download folder, or -1 if unknown.
    Q_PROPERTY(qint64 freeBytes READ freeBytes NOTIFY changed)
public:
    // Explicit storage models a local folder even on a television.
    enum class Storage { Platform, Selectable, Private, Purgeable };
    static Storage localStorage();
    using VolumeLookup = DownloadVolume (*)(const QString& path);
    using DocumentLookup = QHash<QString, QUrl> (*)(const QUrl& folder, const QStringList& names);
    DownloadManager(SourceHub *sources, QString dataRoot, TlsTrustController *trust = nullptr,
        QObject *parent = nullptr, Storage storage = Storage::Platform, DocumentLookup lookup = nullptr,
        VolumeLookup volume = nullptr, int lookupTimeoutMs = 30'000);
    ~DownloadManager() override;
    // Inventory rows are a snapshot of the last change: constructed once per
    // change (not per progress-driven status read) and shared implicitly.
    QVariantList jobs() const;
    struct Transfer {
        QString title;
        qint64 received;
        qint64 total;
        qsizetype waiting;
    };
    std::optional<Transfer> activeTransfer(int *waiting = nullptr) const;
    void pauseAll();
    // Steady clock, or -1 when no running transfer has written a byte.
    qint64 lastTransferProgressMs() const;
    QString destination() const
    {
        return checkingDestination() ? m_selecting : m_destination;
    }
    bool checkingDestination() const
    {
        return !m_selecting.isEmpty();
    }
    QVariantList libraryFiles() const;
    bool supported() const;
    bool available() const
    {
        return !m_television || !m_destination.isEmpty();
    }
    bool askDestination() const;
    QString folderLabel() const;
    Q_INVOKABLE void answerDestination(bool useFolder);
    bool enabled() const
    {
        return m_enabled;
    }
    void setEnabled(bool enabled);
    // Mobile data costs money, and so may a hotspot: downloads wait for another
    // network while a metered one is in use, unless the viewer allows it.
    void setMetered(bool metered);
    void setAllowMobileData(bool allowed);
    // Saves what waits for the next shared save, before the system may end Spool.
    void flush();
    // The network may be back: waiting downloads try at once.
    void retryWaiting();
    // Nothing looks for room again while a phone has Spool in the background.
    void setBackground(bool background);
    static bool mobile();
    bool canChooseFolder() const
    {
        return !m_television && m_storage != Storage::Purgeable;
    }
    QVariantList destinationChoices() const;
    bool opened() const
    {
        return m_opened;
    }
    QString selectionItemId() const
    {
        return m_selectionItemId;
    }
    QStringList selectionCoveredItemIds() const
    {
        return m_selectionAbout.value(QStringLiteral("coveredItemIds")).toStringList();
    }
    QString problem() const
    {
        const auto notice = m_problem.isEmpty() ? lockedNotice() : m_problem;
        return notice.isEmpty() ? m_removalProblem : notice;
    }
    QString lostNotice() const;
    qint64 freeBytes();
    void refreshFiles();
    int marksRevision() const
    {
        return m_marksRevision;
    }
    bool elsewhere() const
    {
        return !m_owner;
    }
    bool empty() const
    {
        return m_order.isEmpty();
    }
    // "done" for a title on this device, "busy" for one on its way, or empty.
    Q_INVOKABLE QString markFor(const QString& itemId) const;
    QVariantMap selectionAbout() const
    {
        return m_selectionAbout;
    }
    QVariantMap selectionEpisodes() const
    {
        return m_selectionEpisodes;
    }
    // `about` is what the screen already knows of the item, by the names
    // DownloadStatus.js gives it. A multi-episode row names the other items of
    // its file and the file, so a download of any of them counts as this one's.
    Q_INVOKABLE void open(const QString& itemId = {}, const QVariantMap& about = {});
    QVariantList folderEntries() const
    {
        return m_folderEntries;
    }
    Q_INVOKABLE void listFolder(const QString& path);
    Q_INVOKABLE void close();
    Q_INVOKABLE void start(const QString& itemId, const QVariantMap& option, const QVariantMap& about = {});
    // Every episode of the season or series being asked about that is not here
    // yet, in the order they are watched.
    Q_INVOKABLE void startEpisodes(const QVariantMap& option);
    // Goes ahead on a metered network, for this download alone.
    Q_INVOKABLE void downloadNow(const QString& id);
    Q_INVOKABLE void pause(const QString& id);
    Q_INVOKABLE void resume(const QString& id);
    Q_INVOKABLE void cancel(const QString& id);
    // Reads its account's saved sign-in again, once the credential store is open.
    Q_INVOKABLE void unlock(const QString& id);
    Q_INVOKABLE void retry(const QString& id);
    // Takes a whole file that is shorter than the library says.
    Q_INVOKABLE void keep(const QString& id);
    // Every failed or every paused download at once.
    Q_INVOKABLE void retryAll();
    Q_INVOKABLE void resumeAll();
    Q_INVOKABLE void remove(const QString& id, bool listOnly = false);
    Q_INVOKABLE void setDestination(const QUrl& folder);
    Q_INVOKABLE void resetDestination();
    Q_INVOKABLE void chooseFolder();
    Q_INVOKABLE QString offlineItemId(const QString& id) const;
    // No answer yet while the drive holding this download is being checked.
    std::optional<bool> fileAvailable(const QString& offlineId) const;
    QString playbackCopy(const QString& itemId) const;
    QString originalSeries(const QString& itemId) const;
    QString finishedCopy(const QString& itemId) const;
    // The items this file holds where it was downloaded from, the one chosen first.
    QStringList originItemIds(const QString& offlineItemId) const;
    Q_INVOKABLE QVariantMap statusFor(const QString& itemId, const QStringList& coveredItemIds = {}) const;
    Q_INVOKABLE void cancelAll();
    Q_INVOKABLE void clearFinished(const QStringList& listOnly = {});
signals:
    void destinationChosen();
    void drivesChanged();
    void folderEntriesChanged();
    void changed();
    void enabledChanged();
    void openedChanged();
    void libraryChanged();
    void downloadStateRead(const QString& id, bool played, qint64 resumeTicks);
    void pictureReady(const QString& id, const QString& path, bool backdrop);
    void toastRequested(const QString& message, bool isError);
    // News of downloads the viewer may want to look at.
    void announced(const QString& message);
    void selectionEpisodesChanged();
    void marksChanged();

private:
    struct Job;
    QCoro::Task<void> prepare(std::shared_ptr<Job> job, int generation);
    void startQueued(const QString& checkedFolder = {});
    struct Mount {
        QString mountPoint;
        QString resolved;
        bool connected = true;
        bool writable = true;
        QHash<QString, qint64> partSizes;
        bool undecided = false;
    };
    enum class Probe { Refresh, Choose, Restore };
    // Without the files it may end undecided.
    QFuture<Mount> inspectMount(const QString& folder, Probe probe = Probe::Refresh, bool withFiles = true) const;
    QCoro::Task<Mount> lookAtDrive(QString folder);
    QCoro::Task<void> selectFolder(QString path, Probe probe = Probe::Choose);
    bool saveDestination(const QString& path);
    QCoro::Task<void> refreshDrive(QString folder);
    void applyDrive(const QString& folder, const Mount& drive);
    bool needsProbe(const QString& folder) const;
    bool driveConnected(const QString& folder);
    void waitForDrive(const QString& folder);
    void stop(const std::shared_ptr<Job>& job);
    // Says why nothing may start, or false.
    bool refuseStart();
    std::shared_ptr<Job> addJob(const QString& itemId, const QVariantMap& option, const QVariantMap& about);
    // Announces bytes received, a few times a second.
    void notifyChanged();
    // The same when only these downloads changed their state or their items.
    void notifyChanged(const QList<std::shared_ptr<Job>>& jobs);
    void announceChange();
    void reportProgress();
    void updateMarks();
    void updateMarks(const QList<std::shared_ptr<Job>>& jobs);
    // Whether a title's account can hand over files: now, once its source has
    // started, or not at all.
    enum class Account { Ready, Starting, Gone };
    Account accountFor(const Job& job) const;
    // What a queued download waits for besides its turn.
    QString waitingFor(const Job& job) const;
    // Back into the queue at its own place, keeping what it has.
    void requeue(const std::shared_ptr<Job>& job);
    // Its source has a question. False when it cannot be put now: the download
    // then waits or is paused. `followed`: the source had an answer to go by.
    bool mayAsk(const std::shared_ptr<Job>& job, bool followed);
    // Whether this download's question has to wait for another one.
    bool otherQuestions(const Job& job) const;
    void answered(const std::shared_ptr<Job>& job, const QVariantMap& answer, bool lasting);
    // Pauses the download, or calls it off if it had not begun.
    void questionClosed(const std::shared_ptr<Job>& job);
    void startSoon();
    // Its server could not be reached, or answered that it cannot work now and
    // perhaps for how long. Every download of that account waits
    // while one at a time finds out whether it is back.
    void waitForConnection(const std::shared_ptr<Job>& job, bool answered = false, qint64 pauseMs = 0);
    // The server answered and then broke off. Goes on where it stopped, unless
    // that keeps happening without a byte of progress.
    void connectionBroke(const std::shared_ptr<Job>& job);
    void holdAccount(const std::shared_ptr<Job>& job, int milliseconds, bool answered = false);
    // For this long nothing of the account starts, unless it is told to wait longer still.
    void pauseAccount(const QString& account, qint64 milliseconds);
    void endPause(const QString& account);
    void connected(const Job& job);
    bool endHold(const Job& job);
    // False when nobody is being asked about a certificate. No `server`: any of the account's.
    bool waitForCertificate(const std::shared_ptr<Job>& job, const QUrl& server);
    void certificateDecided(const QString& authority, bool trusted);
    // Pauses a download that does not fit. Smaller ones may go on.
    // `sized`: it says how much it needs, so it can go on by itself when that is free.
    void stopForSpace(const std::shared_ptr<Job>& job, const QString& reason, bool sized = false);
    // What the other running downloads still need on a drive.
    qint64 promisedOn(const QString& drive, const Job& except) const;
    // Goes on with paused downloads that fit by now.
    void lookForRoom();
    // Whether what has arrived is of no use for going on.
    static bool startsOver(const Job& job);
    static bool converted(const Job& job);
    void writeFailed(const std::shared_ptr<Job>& job);
    std::shared_ptr<Job> nextQueued() const;
    bool waitsForWifi(const Job& job) const;
    void meteredChanged();
    void loadSelectionEpisodes();
    void countSelectionEpisodes();
    void announceBatch(const Job& ended);
    // The parts of pause, cancel and remove without the save, the signals and
    // the next start, so a bulk action does each of those once.
    bool pauseJob(const std::shared_ptr<Job>& job);
    bool cancelJob(const std::shared_ptr<Job>& job);
    void removeJobs(const QList<std::shared_ptr<Job>>& jobs, const QStringList& listOnly);
    void forgetJob(const std::shared_ptr<Job>& job);
    bool resumeJob(const std::shared_ptr<Job>& job);
    void resumeJobs(const QList<std::shared_ptr<Job>>& jobs);
    // Makes an ended download one that can be resumed.
    bool mayRetry(const std::shared_ptr<Job>& job);
    void retryJobs(const QList<std::shared_ptr<Job>>& jobs);
    QList<std::shared_ptr<Job>> jobsIn(const QString& state) const;
    using DocumentFolders = QHash<QString, QList<std::shared_ptr<Job>>>;
    void checkFiles(const DocumentFolders& folders);
    void startRemovals(const DocumentFolders& folders);
    void checkAvailability(const std::shared_ptr<Job>& job);
    // Reading a folder of thousands of files takes a while. It is read once for
    // all of its downloads, on another thread. Until that is done none of them
    // starts, and none counts as gone.
    void findDocuments(const DocumentFolders& folders);
    void documentsFound(const QList<std::shared_ptr<Job>>& jobs, const QHash<QString, QUrl>& files,
        const QHash<QString, qint64>& sizes = {});
    // Saves and announces what the calls above changed, then starts what may.
    void settle();
    bool discardPartial(const std::shared_ptr<Job>& job);
    static DownloadVolume volumeOf(const QString& folder, VolumeLookup lookup);
    // Whether what is still to come fits. If not, the download is over or waits.
    bool checkSpace(const std::shared_ptr<Job>& job);
    bool hasRoom(const std::shared_ptr<Job>& job, const DownloadVolume& volume, bool underWay = false);
    // The same while it is on its way, without waiting here for a slow drive.
    void measureRoom(const std::shared_ptr<Job>& job);
    // Releasing an acquired plan must not depend on the manager's lifetime:
    // the provider hub owns the acquisition and its normal release path.
    static QCoro::Task<void> release(SourceHub *sources, DownloadPlan plan);
    void transfer(const std::shared_ptr<Job>& job, DownloadPlan plan);
    void savePictures(const std::shared_ptr<Job>& job, const MovieItem& item, const MovieItem& show);
    void savePicture(const QString& owner, const QString& path, bool backdrop,
        const ArtworkSource::ImageResource& resource, int width);
    void requestTransfer(const std::shared_ptr<Job>& job, const QNetworkRequest& request);
    void transferEnded(const std::shared_ptr<Job>& job);
    void startOver(const std::shared_ptr<Job>& job);
    // A part of the known size: takes it as finished, or loads a damaged one again.
    void checkWhole(const std::shared_ptr<Job>& job);
    // The server named no size: finishes the download if the file is as long as it should be.
    void checkLength(const std::shared_ptr<Job>& job);
    void consume(const std::shared_ptr<Job>& job);
    void finish(const std::shared_ptr<Job>& job, const QString& error = {}, bool keepPartial = false);
    // The account may not download: the rest of a batch none of which was
    // allowed so far ends with this one.
    void refuse(const std::shared_ptr<Job>& job, const QString& error);
    // Whether another title of the batch has asked its source and has no answer yet.
    bool undecided(const QString& batch, const QString& except = {}) const;
    void publish(const std::shared_ptr<Job>& job, bool retry = false);
    void moveIntoPlace(const std::shared_ptr<Job>& job, int attempt, bool retry);
    void reportFinished(const std::shared_ptr<Job>& job);
    void resolveCanonicalPathsAsync(const QList<std::shared_ptr<Job>>& jobs);
    QJsonObject list() const;
    // Saves what this window changed since it last read or saved the list.
    // False when it failed. A busy list is saved shortly after.
    bool persist(int waitMs = 0, QJsonArray *savedRows = nullptr);
    // Writing thousands of rows takes time, so the songs of a list share a save
    // every few seconds while others go on. False: this one has to save now.
    bool gather(const Job& job, bool untilPublished = false);
    StateFile openList(int waitMs = 0);
    // Empty unless the saved list is locked.
    QString lockedNotice() const;
    // The one window with the transfers lock goes on with unfinished downloads.
    // The others leave those alone, and one takes over when it is gone.
    bool ownsTransfers();
    void stopAll();
    bool keyedByPath(const Job& job) const;
    // Only that window may change this download.
    bool elsewhere(const Job& job) const;
    void restore();
    enum class Publication { Missing, Found, Unreadable };
    Publication recoverDocument(Job& job, const QHash<QString, QUrl>& files);
    // The job already holding this file, if one is underway or complete.
    std::shared_ptr<Job> liveJobFor(
        const QStringList& itemIds, const QString& mediaFileId, const QString& except) const;
    // What such jobs hold, for a whole list of items.
    struct LiveFiles {
        QSet<QString> items;
        QSet<QString> files;
        void add(const QStringList& itemIds, const QString& mediaFileId);
        bool hold(const MovieItem& item) const;
    };
    LiveFiles liveFiles() const;
    // What downloads are looked up by, so that a song does not walk through all the others.
    enum class Key { Item, File, Path, Folder, Group, Year };
    // To be called when one of these has changed. An old entry may stay: the download itself is asked too.
    void index(const Job& job);
    template <typename Matches>
    std::shared_ptr<Job> indexed(Key kind, const QString& value, const QString& except, Matches matches) const;
    void mergeFile(Job& job, const QStringList& itemIds, const QString& mediaFileId);
    QString defaultDestination() const;
    QPointer<SourceHub> m_sources;
    QPointer<TlsTrustController> m_trust;
    QString m_dataRoot;
    const Storage m_storage;
    FileLock m_transfers;
    bool m_owner = false;
    // Runs until this window owns the transfers and its last change is saved.
    QTimer *m_tryAgain;
    QTimer *m_saveTimer;
    QTimer *m_roomTimer;
    bool m_lookingForRoom = false;
    bool m_lookForRoomAgain = false;
    // Paused downloads that go on when there is room, and the folders the viewer
    // was told are full.
    QSet<QString> m_noSpace;
    QSet<QString> m_fullFolders;
    bool m_background = false;
    QList<std::shared_ptr<Job>> m_arrived;
    // Complete parts that get their name after the next save that succeeds.
    struct FinishedPart {
        std::shared_ptr<Job> job;
        int attempt = 0;
        bool retry = false;
        int savesLeft = 20; // A minute of three-second retries before showing the error.
    };
    QList<FinishedPart> m_finishedParts;
    QJsonObject m_saved;
    QJsonObject m_mounts;
    QSet<QString> m_checkingDrives;
    QSet<QString> m_measuring;
    QString m_listedFolder;
    QVariantList m_folderEntries;
    QString m_measuredFolder;
    qint64 m_available = -1;
    qint64 m_measuredAt = 0;
    QHash<QString, quint64> m_folderRevision;
    QSet<QString> m_away;
    QString m_selecting;
    QSet<QString> m_folderChecks;
    // The last save has to wait for another window.
    bool m_busy = false;
    QString m_destination;
    bool m_television = false;
    bool m_answered = false;
    bool m_firstPicker = false;
    QString m_problem;
    // A successful background save says nothing about a refused removal.
    QString m_removalProblem;
    // Locked: the saved list stays as it is. Nothing is written and no download
    // starts, because neither could be remembered.
    StateFile::Status m_listStatus = StateFile::Status::Missing;
    QNetworkAccessManager *m_network;
    AndroidDownloadStorage *m_androidStorage;
    DocumentFolders m_pendingFolders;
    DocumentFolders m_pendingRemovals;
    QHash<QString, QStringList> m_emptyFolders;
    QMultiHash<QString, QFuture<bool>> m_cleaningFolders;
    bool m_listing = false;
    DocumentLookup m_findDocuments;
    VolumeLookup m_volume;
    int m_lookupTimeoutMs;
    QHash<QString, QTimer *> m_missingDrives;
    QSet<QString> m_fetchingPictures;
    QHash<QString, MovieItem> m_shows;
    QHash<QString, std::shared_ptr<Job>> m_jobs;
    mutable QMultiHash<std::pair<Key, QString>, QString> m_index;
    // Made anew at the next look-up when it is not.
    mutable bool m_indexed = false;
    QStringList m_order;
    QStringList m_queue;
    // Downloads with a transfer or an account at work, and those among them
    // whose question is on screen.
    QSet<QString> m_running;
    mutable std::optional<Transfer> m_lastTransfer;
    QSet<QString> m_asking;
    // The one download of a batch that may ask, and what it was told.
    QHash<QString, QString> m_askedBatches;
    // Batches one title of which was refused while another still asks.
    QSet<QString> m_refusedBatches;
    QHash<QString, QVariantMap> m_batchAnswers;
    static constexpr int maximumActiveDownloads = 2;
    static constexpr int maximumQuestions = 2;
    static constexpr int progressIntervalMs = 200;
    static constexpr int gatheredSaveMs = 5000;
    static constexpr int roomIntervalMs = 30'000;
    // Tries in a row that brought nothing although the server could be reached.
    static constexpr int maximumDrops = 3;
    static constexpr int listVersion = 2;
    bool m_startingQueued = false;
    mutable QVariantList m_jobsSnapshot;
    mutable QVariantList m_libraryFilesSnapshot;
    mutable bool m_jobsSnapshotValid = false;
    mutable bool m_libraryFilesSnapshotValid = false;
#if defined(SPOOL_WEBOS)
    bool m_enabled = false;
#else
    bool m_enabled = true;
#endif
    bool m_opened = false;
    QString m_selectionItemId;
    QVariantMap m_selectionAbout;
    QVariantMap m_selectionEpisodes;
    std::vector<MovieItem> m_episodes;
    int m_episodesRequest = 0;
    // Item id to whether it is on this device already.
    QHash<QString, bool> m_marks;
    int m_marksRevision = 0;
    QTimer *m_libraryTimer;
    QTimer *m_progressTimer;
    struct Hold {
        int misses = 0;
        // Nothing of this account starts until its next try is due.
        int delayMs = 0;
        // The server answered.
        bool answered = false;
        int round = 0;
        // What tried since, the last one at the end. Everything else gets its
        // turn first, so that the trouble of some titles keeps no other waiting.
        QStringList tried;
        void tries(const QString& id)
        {
            tried.removeAll(id);
            tried.append(id);
        }
    };
    QHash<QString, Hold> m_holds;
    // How long an account's server asked to be left alone. Only the time ends
    // it, or the viewer: the answers under way meanwhile do not.
    QHash<QString, QTimer *> m_pauses;
    int m_holdRound = 0;
    // Accounts that wait until the viewer decides about the certificate of this server.
    QHash<QString, QString> m_untrusted;
    bool m_metered = false;
    bool m_allowMobileData = false;
};
} // namespace Spool
