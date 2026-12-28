#pragma once

#include <QFile>
#include <QHash>
#include <QObject>
#include <QStringList>
#include <QUrl>

#include <memory>

class QJniObject;

namespace Spool {

class AndroidDownloadStorage final : public QObject {
    Q_OBJECT

public:
    explicit AndroidDownloadStorage(QObject *parent = nullptr);
    ~AndroidDownloadStorage() override;

    Q_INVOKABLE void chooseFolder();

    static bool isTree(const QUrl& url);
    static QUrl createFile(const QUrl& tree, const QString& name);
    static bool openFile(const QUrl& document, QFile& file, QIODevice::OpenMode mode);
    static bool canRename(const QUrl& document);
    // The returned URI can differ from the original. Close the file before renaming.
    static QUrl renameFile(const QUrl& document, const QString& name);
    // Looks up display names and document URIs in one listing. An absent
    // document has an empty URL. An inconclusive lookup has no entry.
    static QHash<QString, QUrl> findFiles(
        const QUrl& tree, const QStringList& names, const QJniObject *cancel = nullptr);
    static bool isMissing(const QUrl& tree, const QUrl& document);
    static void removeEmptyFolder(const QUrl& folder);
    static bool removeFile(const QUrl& document);

signals:
    void cancelled();
    void folderSelected(const QUrl& tree);
    void problem(const QString& message);

private:
#ifdef Q_OS_ANDROID
    class ResultReceiver;
    std::unique_ptr<ResultReceiver> m_receiver;
    bool m_pickerOpen = false;
#endif
};

} // namespace Spool
