#pragma once

#include <QByteArray>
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
    std::shared_ptr<StateCopyStore> store;
    QByteArray immediateDigest;
    bool playing = false;
    bool warned = false;

    QVariantMap read(QString& notice);
    bool save(const QSqlDatabase& database, bool immediateOnly);
};

} // namespace Spool
