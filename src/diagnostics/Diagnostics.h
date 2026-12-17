#pragma once

#include "../common/UserErrorFormatter.h"

#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QObject>
#include <QString>
#include <QVariantList>

#include <functional>
#include <memory>

namespace Spool::Diagnostics {

void initialize(const QString& appId, const QString& rootPath);
void shutdown();
void logEvent(const QString& category, const QString& event, QJsonObject data = {});
// Retain the redacted cause before returning copy suitable for a UI boundary.
QString userError(const QString& detail, UserErrorFormatter::Context context = UserErrorFormatter::Context::General);
void setInstanceState(const QString& state, QJsonObject extra = {});
void dumpDiagnostics(const QString& reason);
QString supportReportPreview();
QString saveSupportReport();

// The support report. Everything it holds is a count, a version or a code
// from a bounded vocabulary, tallied in memory from process start whatever
// the SPOOL_DIAGNOSTICS opt-in, and written only when the viewer exports.
// Recording is cheap, thread-safe and fixed-size, and sanitises on the way in.
namespace Report {
    constexpr int kSchemaVersion = 2;
    constexpr int kMaxErrorCategories = 16;
    constexpr int kMaxProviderErrors = 24;
    constexpr int kMaxIssuesPerAccount = 4;

    // A provider operation or activation failure. A code outside
    // ^[a-z][a-z0-9_]{1,31}$, or with a run of more than three digits, is
    // counted as provider_error; the provider id is the installed package's.
    void recordProviderError(const QString& providerId, const QString& code);

    // Sections the composition root supplies when the report is built, on the
    // GUI thread. Only "providers", "updates" and "accountIssues" are taken;
    // a missing section reports as empty.
    void setSection(const QString& key, std::function<QJsonValue()> build);
    void clearSections();

    // Section builders over the rows ProviderRegistry::modules()/accounts()
    // and ProviderStore::installedProviders() produce. They copy only the
    // allow-listed fields, so identifying keys in a row never reach the file.
    QJsonValue providers(const QVariantList& modules, const QVariantList& accounts, const QVariantList& installed);
    QJsonValue updates(const QString& policy, int pending);
    QJsonValue accountIssues(const QVariantList& accounts);

    QJsonObject build();

    // A fixed-capacity tally of (key, subkey) pairs. When it is full a new
    // pair replaces the least recently recorded one (by order of recording,
    // not by clock, so pairs recorded in the same millisecond still age).
    // Not thread-safe.
    class Tally final {
    public:
        struct Entry {
            QString key;
            QString subkey;
            qint64 count = 0;
            qint64 lastMs = 0;
            quint64 sequence = 0;
        };
        explicit Tally(int capacity);
        void record(const QString& key, const QString& subkey, qint64 nowMs);
        const QList<Entry>& entries() const
        {
            return m_entries;
        }

    private:
        int m_capacity;
        quint64 m_sequence = 0;
        QList<Entry> m_entries;
    };
} // namespace Report

class EventLoopWatchdog final : public QObject {
    Q_OBJECT

public:
    explicit EventLoopWatchdog(QObject *parent = nullptr);
    ~EventLoopWatchdog() override;
};

class Phase final {
public:
    Phase(QString category, QString name, QJsonObject data = {});
    ~Phase();

private:
    QString m_category;
    QString m_name;
    qint64 m_startedMs = 0;
    bool m_active = false;
};

class Task final {
public:
    Task(QString name, QJsonObject data = {});
    ~Task();

private:
    QString m_name;
    QString m_id;
    qint64 m_startedMs = 0;
    bool m_active = false;
};

} // namespace Spool::Diagnostics
