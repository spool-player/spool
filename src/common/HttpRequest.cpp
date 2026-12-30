#include "HttpRequest.h"
#include "HomeNetwork.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTimer>

#include <algorithm>
#include <memory>
#include <utility>

namespace Spool::Http {

void ConnectionCaches::watch(QNetworkAccessManager *manager)
{
    // Qt clears live connections too. Wait for the last reply on this
    // manager, including requests started while a transfer was finishing.
    auto pending = std::make_shared<bool>(false);
    const auto clearWhenIdle = [manager, pending] {
        if (!*pending)
            return;
        for (auto *reply : manager->findChildren<QNetworkReply *>(Qt::FindDirectChildrenOnly)) {
            if (!reply->isFinished())
                return;
        }
        *pending = false;
        manager->clearConnectionCache();
    };
    connect(this, &ConnectionCaches::reset, manager, [pending, clearWhenIdle] {
        *pending = true;
        clearWhenIdle();
    });
    connect(manager, &QNetworkAccessManager::finished, manager, clearWhenIdle);
}

namespace {
    constexpr auto kTimedOut = "spoolTransferTimedOut";

    bool sameOrigin(const QUrl& first, const QUrl& second)
    {
        const int port = first.scheme() == QStringLiteral("https") ? 443 : 80;
        return first.scheme() == second.scheme() && first.host() == second.host()
            && first.port(port) == second.port(port);
    }

    bool publicHeader(QByteArrayView header)
    {
        return header == "accept" || header == "accept-encoding" || header == "user-agent" || header == "range";
    }

    bool publicHeaders(const QNetworkRequest& request)
    {
        for (const QByteArray& header : request.rawHeaderList()) {
            if (!publicHeader(header.toLower()))
                return false;
        }
        return true;
    }

    QTimer *timeout(QNetworkReply *reply, int milliseconds)
    {
        auto *timer = new QTimer(reply);
        timer->setSingleShot(true);
        timer->setTimerType(Qt::PreciseTimer);
        timer->setInterval(milliseconds);
        QObject::connect(reply, &QNetworkReply::finished, timer, &QTimer::stop);
        QObject::connect(timer, &QTimer::timeout, reply, [reply] {
            if (!reply->isFinished()) {
                reply->setProperty(kTimedOut, true);
                reply->abort();
            }
        });
        if (!reply->isFinished())
            timer->start();
        return timer;
    }
} // namespace

bool validUrl(const QUrl& url)
{
    return url.isValid() && !url.host().isEmpty() && url.userInfo().isEmpty()
        && (url.scheme() == QStringLiteral("http") || url.scheme() == QStringLiteral("https"));
}

bool validRedirect(const QUrl& from, const QUrl& to)
{
    return validUrl(to) && (from.scheme() != QStringLiteral("https") || to.scheme() == from.scheme());
}

std::optional<QNetworkRequest> redirectedGet(const QNetworkRequest& request, QByteArrayView location, Redirects policy)
{
    const QUrl reference = QUrl::fromEncoded(location, QUrl::StrictMode);
    if (reference.isEmpty() || !reference.isValid())
        return std::nullopt;
    const QUrl from = request.url();
    const QUrl to = from.resolved(reference);
    if (!validRedirect(from, to))
        return std::nullopt;
    const bool foreign = !sameOrigin(from, to);
    if (foreign && (policy != Redirects::Public || from.hasQuery()))
        return std::nullopt;
    QNetworkRequest next(request);
    next.setUrl(to);
    if (foreign) {
        for (const auto& header : request.rawHeaderList()) {
            if (!publicHeader(header.toLower()))
                next.setRawHeader(header, {});
        }
    }
    return next;
}

bool validHeader(QByteArrayView name, QByteArrayView value)
{
    const auto token = [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
            || QByteArrayView("!#$%&'*+-.^_`|~").contains(c);
    };
    return !name.empty() && name.size() <= 256 && std::all_of(name.begin(), name.end(), token)
        && std::none_of(value.begin(), value.end(), [](unsigned char c) { return (c < ' ' && c != '\t') || c == 127; });
}

void configure(QNetworkRequest& request, int stallMs, QNetworkRequest::RedirectPolicy redirects)
{
    request.setTransferTimeout(stallMs);
    request.setMaximumRedirectsAllowed(5);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, redirects);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
}

void verifyRedirects(QNetworkReply *reply, Redirects policy, std::function<bool(const QUrl&)> allowed)
{
    const bool crossOrigin = policy == Redirects::Public && publicHeaders(reply->request());
    QObject::connect(reply, &QNetworkReply::redirected, reply,
        [reply, from = reply->request().url(), crossOrigin, allowed = std::move(allowed)](
            const QUrl& location) mutable {
            const QUrl to = from.resolved(location);
            if (!validRedirect(from, to) || ((!crossOrigin || from.hasQuery()) && !sameOrigin(from, to))
                || (allowed && !allowed(to))) {
                reply->abort();
                return;
            }
            HomeNetwork::mayFetch(
                to, reply,
                [reply](bool may) {
                    if (reply->isFinished())
                        return;
                    if (may)
                        reply->redirectAllowed();
                    else
                        reply->abort();
                },
                std::exchange(from, to));
        });
}

void abortAfter(QNetworkReply *reply, int milliseconds)
{
    timeout(reply, milliseconds);
}

void watchDownloadStall(QNetworkReply *reply, int milliseconds)
{
    // Qt reports its transfer timer as OperationCanceledError. Track the
    // stall separately so a safe GET can retry without replaying an abort.
    auto *timer = timeout(reply, milliseconds);
    const auto restart = [timer] { timer->start(); };
    QObject::connect(reply, &QNetworkReply::readyRead, timer, restart);
    QObject::connect(reply, &QNetworkReply::metaDataChanged, timer, restart);
    QObject::connect(reply, &QNetworkReply::redirected, timer, restart);
}

void discardErrorBody(QNetworkReply *reply, qint64& discarded)
{
    constexpr qint64 kLimit = 64 * 1024;
    if (reply->bytesAvailable() > kLimit - discarded) {
        if (!reply->isFinished())
            reply->abort();
        return;
    }
    discarded += reply->readAll().size();
}

int status(const QNetworkReply *reply)
{
    return reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
}

bool httpErrorResponse(const QNetworkReply *reply)
{
    const auto error = reply->error();
    // Qt files a complete "400 Bad Request" under protocol failures.
    if (error == QNetworkReply::ProtocolInvalidOperationError)
        return status(reply) == 400;
    return status(reply) >= 400 && ((error >= 200 && error < 300) || (error >= 400 && error < 500));
}

bool timedOut(const QNetworkReply *reply)
{
    return reply->property(kTimedOut).toBool() || reply->error() == QNetworkReply::TimeoutError;
}

QString failure(const QNetworkReply *reply)
{
    if (timedOut(reply))
        return QCoreApplication::translate("HttpRequest", "The network request timed out.");
    const int code = status(reply);
    if (code >= 300)
        return QCoreApplication::translate("HttpRequest", "HTTP %1").arg(code);
    return QCoreApplication::translate("HttpRequest", "Network request failed (%1).").arg(int(reply->error()));
}

namespace {

    // Transport failures another attempt will not change.
    bool permanentTransportError(QNetworkReply::NetworkError error)
    {
        switch (error) {
        case QNetworkReply::SslHandshakeFailedError: // never retry a trust failure
        case QNetworkReply::HostNotFoundError:
        case QNetworkReply::ProxyConnectionRefusedError:
        case QNetworkReply::ProxyConnectionClosedError:
        case QNetworkReply::ProxyNotFoundError:
        case QNetworkReply::ProxyTimeoutError:
        case QNetworkReply::ProxyAuthenticationRequiredError:
        case QNetworkReply::UnknownProxyError:
        case QNetworkReply::BackgroundRequestNotAllowedError:
        case QNetworkReply::InsecureRedirectError:
        case QNetworkReply::TooManyRedirectsError:
        case QNetworkReply::ProtocolUnknownError:
            return true;
        default:
            return false;
        }
    }

} // namespace

std::optional<qint64> retryAfter(const QNetworkReply *reply)
{
    const QByteArray value = reply->rawHeader("Retry-After").trimmed();
    bool number = false;
    const qint64 seconds = value.toLongLong(&number);
    if (number && seconds >= 0)
        return std::min<qint64>(seconds, 7 * 24 * 3600) * 1000;
    if (const auto date = QDateTime::fromString(QString::fromLatin1(value), Qt::RFC2822Date); date.isValid())
        return std::max<qint64>(0, QDateTime::currentDateTimeUtc().msecsTo(date));
    return std::nullopt;
}

std::optional<int> retryDelay(const QNetworkReply *reply, int attempt)
{
    if (attempt >= 2)
        return std::nullopt;
    const int code = status(reply);
    const auto error = reply->error();
    const bool timedOut = reply->property(kTimedOut).toBool();
    if (error == QNetworkReply::OperationCanceledError && !timedOut)
        return std::nullopt;
    const bool transientStatus = code == 408 || code == 429 || code == 502 || code == 503 || code == 504;
    if (code != 0) {
        const bool transientError = error == QNetworkReply::TimeoutError
            || error == QNetworkReply::RemoteHostClosedError || error == QNetworkReply::TemporaryNetworkFailureError
            || error == QNetworkReply::ConnectionRefusedError || timedOut;
        if (!transientStatus && (code < 200 || code >= 300 || !transientError))
            return std::nullopt;
    } else if (error == QNetworkReply::NoError || permanentTransportError(error)) {
        return std::nullopt;
    }
    // A reply that died in transport, with no status, is worth a fresh try:
    // a keep-alive connection the system closed underneath us fails at once.

    // Respect a server's requested pause if it fits an interactive retry.
    // Longer pauses are left to the next user or periodic refresh.
    const qint64 waitMs = retryAfter(reply).value_or(0);
    if (waitMs > 5000)
        return std::nullopt;
    return std::max(250 << attempt, int(waitMs));
}

} // namespace Spool::Http
