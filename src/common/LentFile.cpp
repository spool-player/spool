#include "LentFile.h"

#include <QFileInfo>

#ifdef Q_OS_ANDROID
#include <QCoreApplication>
#include <QJniArray>
#include <QJniObject>
#endif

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
    // Unbuffered: a file that can be read only once must lose nothing here.
    constexpr auto mode = QIODevice::ReadOnly | QIODevice::Unbuffered;
#ifdef Q_OS_ANDROID
    const QJniObject answer = QJniObject::callStaticObjectMethod("com/sachk/spool/SpoolActivity", "openLent",
        "(Landroid/content/Context;Ljava/lang/String;)[Ljava/lang/String;",
        QNativeInterface::QAndroidApplication::context().object(), QJniObject::fromString(path).object<jstring>());
    if (!answer.isValid())
        return { url, {}, {} };
    const QJniArray<QString> opened(answer.object<jobjectArray>());
    if (opened.size() != 2)
        return { url, {}, {} };
    LentFile lent { url, opened.at(1), {} };
    auto file = std::make_shared<QFile>();
    const bool open = file->open(opened.at(0).toInt(), mode, QFileDevice::AutoCloseHandle);
#else
    const QFileInfo info(path);
    LentFile lent { url, info.fileName(), {} };
    if (url.isLocalFile() && !info.isFile())
        return lent;
    auto file = std::make_shared<QFile>(path);
    const bool open = file->open(mode);
#endif
    if (open && file->handle() >= 0) {
        file->moveToThread(nullptr);
        lent.file = std::move(file);
    }
    return lent;
}

} // namespace Spool
