#include "AndroidDownloadStorage.h"

#ifdef Q_OS_ANDROID
#include <QJniArray>
#include <QJniEnvironment>
#include <QJniObject>
#include <QMetaObject>
#include <QMimeDatabase>
#include <QPointer>
#include <QtCore/private/qjnihelpers_p.h>
#include <QtCore/qnativeinterface.h>
#include <unistd.h>
#endif

namespace Spool {

#ifdef Q_OS_ANDROID
namespace {
    constexpr jint folderRequestCode = 0x5350;
    constexpr jint readWriteGrant = 0x00000003;
    constexpr jint persistableGrant = 0x00000040;
    constexpr jint prefixGrant = 0x00000080;
    constexpr auto documentsClass = "android/provider/DocumentsContract";

    QJniObject androidUri(const QUrl& url)
    {
        if (!url.isValid() || url.scheme() != QLatin1String("content"))
            return {};
        const QJniObject text = QJniObject::fromString(url.toString(QUrl::FullyEncoded));
        return QJniObject::callStaticObjectMethod(
            "android/net/Uri", "parse", "(Ljava/lang/String;)Landroid/net/Uri;", text.object<jstring>());
    }

    QUrl documentUrl(const QJniObject& uri)
    {
        return uri.isValid() ? QUrl(uri.toString()) : QUrl {};
    }

    QJniObject contentResolver()
    {
        const QJniObject context = QNativeInterface::QAndroidApplication::context();
        return context.isValid() ? context.callObjectMethod("getContentResolver", "()Landroid/content/ContentResolver;")
                                 : QJniObject {};
    }

    // QJniObject's void calls clear Java exceptions. Use JNI here so a refused
    // persisted grant or failed launch is reported instead of treated as success.
    bool persistGrant(const QJniObject& resolver, const QJniObject& uri, jint flags)
    {
        QJniEnvironment env;
        const jmethodID method
            = env->GetMethodID(resolver.objectClass(), "takePersistableUriPermission", "(Landroid/net/Uri;I)V");
        if (env.checkAndClearExceptions() || !method)
            return false;
        env->CallVoidMethod(resolver.object<jobject>(), method, uri.object<jobject>(), flags);
        return !env.checkAndClearExceptions();
    }
}

class AndroidDownloadStorage::ResultReceiver final : public QtAndroidPrivate::ActivityResultListener {
public:
    explicit ResultReceiver(AndroidDownloadStorage *owner)
        : m_owner(owner)
    {
        QtAndroidPrivate::registerActivityResultListener(this);
    }

    ~ResultReceiver() override
    {
        QtAndroidPrivate::unregisterActivityResultListener(this);
    }

    bool handleActivityResult(jint requestCode, jint resultCode, jobject data) override
    {
        if (requestCode != folderRequestCode)
            return false;
        const QJniObject intent(data);
        QMetaObject::invokeMethod(
            m_owner,
            [owner = m_owner, resultCode, intent]() {
                owner->m_pickerOpen = false;
                if (resultCode == 0) { // Activity.RESULT_CANCELED
                    emit owner->cancelled();
                    return;
                }
                if (resultCode != -1 || !intent.isValid()) { // Activity.RESULT_OK
                    emit owner->problem(tr("The download folder could not be selected."));
                    return;
                }
                const QJniObject uri = intent.callObjectMethod("getData", "()Landroid/net/Uri;");
                const QUrl tree = documentUrl(uri);
                const jint grants = intent.callMethod<jint>("getFlags", "()I") & readWriteGrant;
                const QJniObject resolver = contentResolver();
                if (!AndroidDownloadStorage::isTree(tree) || grants != readWriteGrant || !resolver.isValid()
                    || !persistGrant(resolver, uri, grants)) {
                    emit owner->problem(tr("The selected folder did not provide persistent read and write access."));
                    return;
                }
                emit owner->folderSelected(tree);
            },
            Qt::QueuedConnection);
        return true;
    }

private:
    AndroidDownloadStorage *m_owner;
};
#endif

AndroidDownloadStorage::AndroidDownloadStorage(QObject *parent)
    : QObject(parent)
{
#ifdef Q_OS_ANDROID
    m_receiver = std::make_unique<ResultReceiver>(this);
#endif
}

AndroidDownloadStorage::~AndroidDownloadStorage() = default;

void AndroidDownloadStorage::chooseFolder()
{
#ifdef Q_OS_ANDROID
    if (m_pickerOpen)
        return;
    m_pickerOpen = true;
    QPointer<AndroidDownloadStorage> owner(this);
    QNativeInterface::QAndroidApplication::runOnAndroidMainThread([owner]() {
        if (!owner)
            return;
        const QJniObject activity = QtAndroidPrivate::activity();
        const QJniObject action = QJniObject::fromString(QStringLiteral("android.intent.action.OPEN_DOCUMENT_TREE"));
        const QJniObject intent("android/content/Intent", "(Ljava/lang/String;)V", action.object<jstring>());
        if (intent.isValid())
            intent.callObjectMethod(
                "addFlags", "(I)Landroid/content/Intent;", readWriteGrant | persistableGrant | prefixGrant);
        bool launched = false;
        if (activity.isValid() && intent.isValid()) {
            QJniEnvironment env;
            const jmethodID method
                = env->GetMethodID(activity.objectClass(), "startActivityForResult", "(Landroid/content/Intent;I)V");
            if (!env.checkAndClearExceptions() && method) {
                env->CallVoidMethod(activity.object<jobject>(), method, intent.object<jobject>(), folderRequestCode);
                launched = !env.checkAndClearExceptions();
            }
        }
        if (!launched && owner) {
            QMetaObject::invokeMethod(
                owner.data(),
                [owner]() {
                    if (!owner)
                        return;
                    owner->m_pickerOpen = false;
                    emit owner->problem(tr("The system download folder picker is unavailable."));
                },
                Qt::QueuedConnection);
        }
    });
#else
    emit problem(tr("The Android download folder picker is not supported on this platform."));
#endif
}

bool AndroidDownloadStorage::isTree(const QUrl& url)
{
#ifdef Q_OS_ANDROID
    const QJniObject uri = androidUri(url);
    return uri.isValid()
        && QJniObject::callStaticMethod<jboolean>(
            documentsClass, "isTreeUri", "(Landroid/net/Uri;)Z", uri.object<jobject>());
#else
    Q_UNUSED(url)
    return false;
#endif
}

QUrl AndroidDownloadStorage::createFile(const QUrl& tree, const QString& name)
{
#ifdef Q_OS_ANDROID
    if (!isTree(tree) || name.isEmpty())
        return {};
    const QJniObject resolver = contentResolver();
    if (!resolver.isValid())
        return {};
    const QJniObject uri = androidUri(tree);
    if (!uri.isValid())
        return {};
    const QJniObject mime
        = QJniObject::fromString(QMimeDatabase().mimeTypeForFile(name, QMimeDatabase::MatchExtension).name());
    const QJniObject displayName = QJniObject::fromString(name);
    return documentUrl(QJniObject::callStaticObjectMethod("com/sachk/spool/SpoolActivity", "createDownload",
        "(Landroid/content/ContentResolver;Landroid/net/Uri;Ljava/lang/String;Ljava/lang/String;)Landroid/net/Uri;",
        resolver.object<jobject>(), uri.object<jobject>(), mime.object<jstring>(), displayName.object<jstring>()));
#else
    Q_UNUSED(tree)
    Q_UNUSED(name)
    return {};
#endif
}

bool AndroidDownloadStorage::openFile(const QUrl& document, QFile& file, QIODevice::OpenMode mode)
{
#ifdef Q_OS_ANDROID
    const auto uri = androidUri(document);
    const auto resolver = contentResolver();
    if (!uri.isValid() || !resolver.isValid())
        return false;
    const int fd = QJniObject::callStaticMethod<jint>("com/sachk/spool/SpoolActivity", "openDownload",
        "(Landroid/content/ContentResolver;Landroid/net/Uri;Z)I", resolver.object<jobject>(), uri.object<jobject>(),
        jboolean(mode == QIODevice::ReadOnly));
    if (fd < 0)
        return false;
    if (file.open(fd, mode | QIODevice::Unbuffered, QFileDevice::AutoCloseHandle))
        return true;
    ::close(fd);
#else
    Q_UNUSED(document)
    Q_UNUSED(file)
    Q_UNUSED(mode)
#endif
    return false;
}

bool AndroidDownloadStorage::canRename(const QUrl& document)
{
#ifdef Q_OS_ANDROID
    const auto uri = androidUri(document);
    const auto resolver = contentResolver();
    return uri.isValid() && resolver.isValid()
        && QJniObject::callStaticMethod<jboolean>("com/sachk/spool/SpoolActivity", "canRenameDownload",
            "(Landroid/content/ContentResolver;Landroid/net/Uri;)Z", resolver.object<jobject>(), uri.object<jobject>());
#else
    Q_UNUSED(document)
    return false;
#endif
}

QUrl AndroidDownloadStorage::renameFile(const QUrl& document, const QString& name)
{
#ifdef Q_OS_ANDROID
    const QJniObject uri = androidUri(document);
    const QJniObject resolver = contentResolver();
    if (!uri.isValid() || !resolver.isValid() || name.isEmpty())
        return {};
    const QJniObject displayName = QJniObject::fromString(name);
    return documentUrl(QJniObject::callStaticObjectMethod("com/sachk/spool/SpoolActivity", "renameDownload",
        "(Landroid/content/ContentResolver;Landroid/net/Uri;Ljava/lang/String;)Landroid/net/Uri;",
        resolver.object<jobject>(), uri.object<jobject>(), displayName.object<jstring>()));
#else
    Q_UNUSED(document)
    Q_UNUSED(name)
    return {};
#endif
}

QHash<QString, QUrl> AndroidDownloadStorage::findFiles(
    const QUrl& tree, const QStringList& names, const QJniObject *cancel)
{
    QHash<QString, QUrl> files;
#ifdef Q_OS_ANDROID
    const auto resolver = contentResolver();
    const auto uri = androidUri(tree);
    if (!resolver.isValid() || !uri.isValid())
        return files;
    const QJniArray<QString> wanted(names);
    const auto answer = QJniObject::callStaticObjectMethod("com/sachk/spool/SpoolActivity", "findDownloads",
        "(Landroid/content/ContentResolver;Landroid/net/Uri;[Ljava/lang/String;Landroid/os/CancellationSignal;)[Ljava/"
        "lang/String;",
        resolver.object<jobject>(), uri.object<jobject>(), wanted.object<jobjectArray>(),
        cancel ? cancel->object<jobject>() : nullptr);
    if (!answer.isValid())
        return files;
    QJniEnvironment env;
    for (qsizetype i = 0; i < names.size(); ++i) {
        const auto found
            = QJniObject::fromLocalRef(env->GetObjectArrayElement(answer.object<jobjectArray>(), jsize(i)));
        if (found.isValid())
            files.insert(names.at(i), QUrl(found.toString()));
    }
#else
    Q_UNUSED(tree)
    Q_UNUSED(names)
    Q_UNUSED(cancel)
#endif
    return files;
}

bool AndroidDownloadStorage::isMissing(const QUrl& tree, const QUrl& document)
{
    const auto key = document.toString(QUrl::FullyEncoded);
    const auto files = findFiles(tree, { key });
    return files.contains(key) && files.value(key).isEmpty();
}

void AndroidDownloadStorage::removeEmptyFolder(const QUrl& folder)
{
#ifdef Q_OS_ANDROID
    const auto resolver = contentResolver();
    const auto uri = androidUri(folder);
    if (resolver.isValid() && uri.isValid())
        QJniObject::callStaticMethod<void>("com/sachk/spool/SpoolActivity", "removeEmptyDownloadFolder",
            "(Landroid/content/ContentResolver;Landroid/net/Uri;)V", resolver.object<jobject>(), uri.object<jobject>());
#else
    Q_UNUSED(folder)
#endif
}

bool AndroidDownloadStorage::removeFile(const QUrl& document)
{
#ifdef Q_OS_ANDROID
    const QJniObject uri = androidUri(document);
    const QJniObject resolver = contentResolver();
    return uri.isValid() && resolver.isValid()
        && QJniObject::callStaticMethod<jboolean>("com/sachk/spool/SpoolActivity", "deleteDownload",
            "(Landroid/content/ContentResolver;Landroid/net/Uri;)Z", resolver.object<jobject>(), uri.object<jobject>());
#else
    Q_UNUSED(document)
    return false;
#endif
}

} // namespace Spool
