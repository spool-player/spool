#pragma once

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QVariantMap>

#include <memory>

class QSqlDatabase;

namespace Spool {

// One value outside the purgeable data folder. An empty write removes it.
struct StateCopyStore {
    virtual ~StateCopyStore() = default;
    virtual QByteArray read() = 0;
    virtual bool write(const QByteArray& data) = 0;
};

#ifdef Q_OS_TVOS
std::shared_ptr<StateCopyStore> tvStateCopy(const QString& key);
#endif

struct StateCopy {
    enum class Save { All, Immediate, Removal };

    std::shared_ptr<StateCopyStore> store;
    QByteArray immediateDigest;
    QString historyPath;
    QJsonObject history;
    QJsonArray tracks;
    bool playing = false;
    bool warned = false;

    QByteArray readHeader(QString& notice);
    QVariantMap read(QString& notice, const QString& expected = {});
    bool restoreTracks(const QSqlDatabase& database) const;
    bool save(const QSqlDatabase& database, Save mode);
};

} // namespace Spool
