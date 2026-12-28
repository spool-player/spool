#include "OpenRequests.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QFileOpenEvent>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>

#include <chrono>
#include <utility>

namespace Spool {

using namespace std::chrono_literals;

namespace {

    // Options written as `--name value`, Spool's own and the ones Qt removes
    // from the command line itself. Their value is not something to open.
    bool takesValue(const QString& option)
    {
        static const QSet<QString> names { QStringLiteral("play"), QStringLiteral("launch-test-nonce"),
            QStringLiteral("automation-port"), QStringLiteral("data-dir"), QStringLiteral("provider-store"),
            QStringLiteral("instance"), QStringLiteral("platform"), QStringLiteral("platformpluginpath"),
            QStringLiteral("platformtheme"), QStringLiteral("plugin"), QStringLiteral("qwindowgeometry"),
            QStringLiteral("qwindowtitle"), QStringLiteral("qwindowicon"), QStringLiteral("session"),
            QStringLiteral("display") };
        return names.contains(option.mid(option.startsWith(QLatin1String("--")) ? 2 : 1));
    }

    QUrl openUrl(const QString& argument, const QString& workingDirectory)
    {
        const QString path = QDir(workingDirectory).absoluteFilePath(argument);
        // A name on disk wins, so "C:\film.mkv" and "a:b.mkv" stay files.
        static const QRegularExpression scheme(QStringLiteral("^[A-Za-z][A-Za-z0-9+.-]+:/"));
        if (!QFileInfo::exists(path) && scheme.match(argument).hasMatch())
            return QUrl(argument);
        return QUrl::fromLocalFile(QDir::cleanPath(path));
    }

} // namespace

OpenArguments parseOpenArguments(const QStringList& arguments, const QString& workingDirectory)
{
    OpenArguments result;
    bool options = true;
    for (qsizetype index = 1; index < arguments.size(); ++index) {
        const QString& argument = arguments.at(index);
        if (argument.isEmpty())
            continue;
        if (options && argument == QLatin1String("--")) {
            options = false;
        } else if (options && argument.startsWith(QLatin1Char('-'))) {
            result.help |= argument == QLatin1String("--help") || argument == QLatin1String("-h");
            index += takesValue(argument) ? 1 : 0;
        } else if (!options || !QJsonDocument::fromJson(argument.toUtf8()).isObject()) {
            result.urls.append(openUrl(argument, workingDirectory));
        }
    }
    return result;
}

QUrl linkInText(const QString& text)
{
    // Without the punctuation of the sentence around it.
    static const QRegularExpression link(
        QStringLiteral("\\bhttps?://[^\\s<>\"]*[^\\s<>\".,;:!?']"), QRegularExpression::CaseInsensitiveOption);
    const QUrl url(link.match(text).captured());
    return url.host().isEmpty() ? QUrl() : url;
}

QUrl openableAddress(const OpenIntent& intent, const QString& package)
{
    if (intent.shared)
        return linkInText(intent.data);
    static const QRegularExpression playable(
        QRegularExpression::anchoredPattern(QStringLiteral("(video|audio)/(\\*|[a-z0-9][a-z0-9!#$&^_.+-]*)( *;.*)?")),
        QRegularExpression::CaseInsensitiveOption);
    const QUrl url(intent.data, QUrl::StrictMode);
    if (!url.isValid() || url.host().isEmpty() || !playable.match(intent.type).hasMatch())
        return {};
    if (url.scheme() == QLatin1String("http") || url.scheme() == QLatin1String("https"))
        return url;
    // Android tells addresses apart letter by letter, so one that QUrl spells
    // differently is not the one that was lent.
    if (!intent.lent || !intent.data.startsWith(QLatin1String("content://"))
        || url.toString(QUrl::FullyEncoded) != intent.data)
        return {};
    // An authority may name the Android user it belongs to first: "10@authority".
    const bool own = url.host().compare(package, Qt::CaseInsensitive) == 0
        || url.host().startsWith(package + QLatin1Char('.'), Qt::CaseInsensitive);
    return own ? QUrl() : url;
}

OpenRequests::OpenRequests(QObject *parent)
    : QObject(parent)
{
    m_settle.setSingleShot(true);
    connect(&m_settle, &QTimer::timeout, this, &OpenRequests::arrived);
    if (auto *application = QCoreApplication::instance())
        application->installEventFilter(this);
}

bool OpenRequests::add(const QList<QUrl>& urls)
{
    if (urls.isEmpty() || urls.size() > MaxWaiting - m_waiting.size())
        return false;
    m_waiting.append(urls);
    // Explorer starts one process for each selected file; they are one request.
    m_settle.start(200ms);
    return true;
}

QVariantList OpenRequests::take()
{
    // Not before the whole request is here.
    if (m_settle.isActive())
        return {};
    QVariantList urls;
    for (const QUrl& url : std::exchange(m_waiting, {}))
        urls.append(url);
    if (!urls.isEmpty())
        emit taken();
    return urls;
}

void OpenRequests::discard()
{
    m_settle.stop();
    m_waiting.clear();
}

bool OpenRequests::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() != QEvent::FileOpen)
        return QObject::eventFilter(watched, event);
    add({ static_cast<QFileOpenEvent *>(event)->url() });
    return true;
}

} // namespace Spool
