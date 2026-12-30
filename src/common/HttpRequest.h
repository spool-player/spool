#pragma once

#include <QNetworkRequest>
#include <QObject>

#include <functional>
#include <optional>

class QNetworkReply;
class QNetworkAccessManager;

namespace Spool::Http {

class ConnectionCaches final : public QObject {
    Q_OBJECT
public:
    static ConnectionCaches& instance()
    {
        static ConnectionCaches caches;
        return caches;
    }
    void watch(QNetworkAccessManager *manager);

signals:
    void reset();
};

// Public redirects may cross origins without forwarding private headers or a source query.
enum class Redirects { SameOrigin, Public };

bool validUrl(const QUrl& url);
bool validRedirect(const QUrl& from, const QUrl& to);
// For manually replayed GET/HEAD requests. Do not follow redirects on mutations.
std::optional<QNetworkRequest> redirectedGet(const QNetworkRequest& request, QByteArrayView location, Redirects policy);
bool validHeader(QByteArrayView name, QByteArrayView value);
void configure(QNetworkRequest& request, int stallMs,
    QNetworkRequest::RedirectPolicy redirects = QNetworkRequest::ManualRedirectPolicy);
// None of them leads from the internet into the home network over plain HTTP.
void verifyRedirects(QNetworkReply *reply, Redirects policy, std::function<bool(const QUrl&)> allowed = {});
void abortAfter(QNetworkReply *reply, int milliseconds);
void watchDownloadStall(QNetworkReply *reply, int milliseconds);
// Drain small error documents so transient statuses can be retried, but never a large response.
void discardErrorBody(QNetworkReply *reply, qint64& discarded);
int status(const QNetworkReply *reply);
bool httpErrorResponse(const QNetworkReply *reply);
bool timedOut(const QNetworkReply *reply);
QString failure(const QNetworkReply *reply);
// The pause a server asked for with a refusal, in milliseconds.
std::optional<qint64> retryAfter(const QNetworkReply *reply);
// Use only for replayable requests. attempt is the zero-based failed attempt.
std::optional<int> retryDelay(const QNetworkReply *reply, int attempt);

} // namespace Spool::Http
