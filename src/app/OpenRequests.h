#pragma once

#include <QList>
#include <QObject>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QVariantList>

namespace Spool {

struct OpenArguments {
    // Everything on the command line that is not an option, in order. A path
    // that does not exist is kept: the shell says why it could not open it.
    QList<QUrl> urls;
    bool help = false;
};

// Reads what a desktop launch was asked to open. Options, the values of
// options and JSON launch parameters are never media; "--" ends the options.
OpenArguments parseOpenArguments(const QStringList& arguments, const QString& workingDirectory);

// The first web link in shared text, which often has a title around it.
QUrl linkInText(const QString& text);

// What another Android app asked this one to open, and what the system says
// about it. Any app can send any of it, whatever the manifest asks for.
struct OpenIntent {
    bool shared = false; // Text from a share sheet rather than an address.
    QString data;
    QString type;
    bool lent = false; // Its sender may read this exact address, and lends it.
};

// The address to open, or an empty one. Shared text is only ever searched for a
// web link. An address has to be a web address or a file its sender lends, said
// to be video or audio: never a path, and never one of `package`'s own files,
// which only this app can read.
QUrl openableAddress(const OpenIntent& intent, const QString& package);

// Files and links the system asks this process to open: launch arguments, a
// second launch, "Open with", a share sheet. They wait here until the shell
// can take them, whatever start-up was doing when they arrived.
class OpenRequests final : public QObject {
    Q_OBJECT

public:
    explicit OpenRequests(QObject *parent = nullptr);

    // Far more than the shell opens at once, which is what tells the viewer.
    static constexpr qsizetype MaxWaiting = 4096;
    // Items that arrive together open as one request. Takes all or none.
    bool add(const QList<QUrl>& urls);
    // Hands over everything waiting, once.
    Q_INVOKABLE QVariantList take();
    void discard();

signals:
    void arrived();
    void taken();

protected:
    // QFileOpenEvent: Finder, the Dock, and iOS "Open in", one file per event.
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    QList<QUrl> m_waiting;
    QTimer m_settle;
};

} // namespace Spool
