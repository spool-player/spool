#pragma once

#include "../common/StateFile.h"
#include "../provider/DownloadSource.h"
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QVariantList>
#include <memory>

class QNetworkAccessManager;
class QNetworkRequest;
namespace Spool {
class SourceHub;
class AndroidDownloadStorage;
class TlsTrustController;

class DownloadManager final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList jobs READ jobs NOTIFY changed)
    Q_PROPERTY(QString destination READ destination NOTIFY changed)
    Q_PROPERTY(bool supported READ supported CONSTANT)
    Q_PROPERTY(bool enabled READ enabled NOTIFY enabledChanged)
    Q_PROPERTY(bool mobile READ mobile CONSTANT)
    Q_PROPERTY(bool canChooseFolder READ canChooseFolder CONSTANT)
    Q_PROPERTY(QVariantList destinationChoices READ destinationChoices CONSTANT)
    Q_PROPERTY(bool opened READ opened NOTIFY openedChanged)
    Q_PROPERTY(QString selectionItemId READ selectionItemId NOTIFY openedChanged)
    Q_PROPERTY(QStringList selectionCoveredItemIds READ selectionCoveredItemIds NOTIFY openedChanged)
    Q_PROPERTY(QString problem READ problem NOTIFY changed)
public:
    DownloadManager(
        SourceHub *sources, QString dataRoot, TlsTrustController *trust = nullptr, QObject *parent = nullptr);
    ~DownloadManager() override;
    // Inventory rows are a snapshot of the last change: constructed once per
    // change (not per progress-driven status read) and shared implicitly.
    QVariantList jobs() const;
    QString destination() const
    {
        return m_destination;
    }
    QVariantList libraryFiles() const;
    static bool supported();
    bool enabled() const
    {
        return m_enabled;
    }
    void setEnabled(bool enabled);
    static bool mobile();
    static bool canChooseFolder();
    static QVariantList destinationChoices();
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
        return m_selectionCoveredIds;
    }
    QString problem() const
    {
        return m_problem.isEmpty() ? lockedNotice() : m_problem;
    }
    // A multi-episode row names the other items of its file and the file, so
    // a download of any of them counts as this item's download.
    Q_INVOKABLE void open(
        const QString& itemId = {}, const QStringList& coveredItemIds = {}, const QString& mediaFileId = {});
    Q_INVOKABLE QVariantList folderEntries(const QString& path) const;
    Q_INVOKABLE void close();
    Q_INVOKABLE void start(const QString& itemId, const QVariantMap& option);
    Q_INVOKABLE void pause(const QString& id);
    Q_INVOKABLE void resume(const QString& id);
    Q_INVOKABLE void cancel(const QString& id);
    Q_INVOKABLE void retry(const QString& id);
    Q_INVOKABLE void remove(const QString& id);
    Q_INVOKABLE void setDestination(const QUrl& folder);
    Q_INVOKABLE void resetDestination();
    Q_INVOKABLE void chooseFolder();
    Q_INVOKABLE QString offlineItemId(const QString& id) const;
    // The items this file holds where it was downloaded from, the one chosen first.
    QStringList originItemIds(const QString& offlineItemId) const;
    Q_INVOKABLE QVariantMap statusFor(const QString& itemId, const QStringList& coveredItemIds = {}) const;
    Q_INVOKABLE void cancelAll();
    Q_INVOKABLE void clearFinished();
signals:
    void changed();
    void enabledChanged();
    void openedChanged();
    void libraryChanged();
    void toastRequested(const QString& message, bool isError);

private:
    struct Job;
    QCoro::Task<void> prepare(std::shared_ptr<Job> job, int generation);
    void startQueued();
    void stop(const std::shared_ptr<Job>& job);
    static void discardPartial(const std::shared_ptr<Job>& job);
    bool checkSpace(const std::shared_ptr<Job>& job);
    // Releasing an acquired plan must not depend on the manager's lifetime:
    // the provider hub owns the acquisition and its normal release path.
    static QCoro::Task<void> release(SourceHub *sources, DownloadPlan plan);
    void transfer(const std::shared_ptr<Job>& job, DownloadPlan plan);
    void requestTransfer(const std::shared_ptr<Job>& job, const QNetworkRequest& request);
    void consume(const std::shared_ptr<Job>& job);
    void finish(const std::shared_ptr<Job>& job, const QString& error = {}, bool keepPartial = false);
    void resolveCanonicalPathsAsync(const QList<std::shared_ptr<Job>>& jobs);
    bool persist();
    StateFile openList();
    // Empty unless the saved list is locked.
    QString lockedNotice() const;
    void restore();
    // The job already holding this file, if one is underway or complete.
    std::shared_ptr<Job> liveJobFor(
        const QStringList& itemIds, const QString& mediaFileId, const QString& except) const;
    static void mergeFile(Job& job, const QStringList& itemIds, const QString& mediaFileId);
    static QString defaultDestination();
    QPointer<SourceHub> m_sources;
    QString m_dataRoot;
    QString m_destination;
    QString m_problem;
    // Locked: the saved list stays as it is. Nothing is written and no download
    // starts, because neither could be remembered.
    StateFile::Status m_listStatus = StateFile::Status::Missing;
    QNetworkAccessManager *m_network;
    AndroidDownloadStorage *m_androidStorage;
    QHash<QString, std::shared_ptr<Job>> m_jobs;
    QStringList m_order;
    QStringList m_queue;
    static constexpr int maximumActiveDownloads = 2;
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
    QStringList m_selectionCoveredIds;
    QString m_selectionMediaFileId;
};
} // namespace Spool
