#include "LentFile.h"

#include <QFileInfo>

namespace Spool {

QByteArray LentFile::location() const
{
    if (url.isLocalFile())
        return url.toLocalFile().toUtf8();
    return file ? QByteArrayLiteral("fd://") + QByteArray::number(file->handle()) : QByteArray();
}

bool LentFile::is(const QUrl& url)
{
#ifdef Q_OS_IOS
    if (url.isLocalFile())
        return true;
#endif
    return url.scheme() == QLatin1String("content");
}

LentFile LentFile::open(const QUrl& url)
{
    const QString path = url.isLocalFile() ? url.toLocalFile() : url.toString(QUrl::FullyEncoded);
    const QFileInfo info(path);
    LentFile lent { url, info.fileName(), {} };
    if (url.isLocalFile() && !info.isFile())
        return lent;
    auto file = std::make_shared<QFile>(path);
    // Unbuffered: a file that can be read only once must lose nothing here.
    if (file->open(QIODevice::ReadOnly | QIODevice::Unbuffered) && file->handle() >= 0) {
        file->moveToThread(nullptr);
        lent.file = std::move(file);
    }
    return lent;
}

} // namespace Spool
