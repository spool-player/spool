#include "SubtitleFetcher.h"

#include "common/AsyncTask.h"
#include "common/HttpRequest.h"
#include "common/LegacyTextDecoder.h"
#include "common/TlsTrust.h"
#include "platform/PlatformPaths.h"
#include "provider/ProviderRegistry.h"

#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QDir>
#include <QEventLoop>
#include <QHostAddress>
#include <QMutex>
#include <QNetworkAccessManager>
#include <QSaveFile>
#include <QScopeGuard>
#include <QTimer>
#include <zlib.h>

namespace Spool {
namespace {
    constexpr qsizetype limit = 16 * 1024 * 1024;
    using Cancellation = std::shared_ptr<std::atomic_bool>;

    // Keep the same literal-host restrictions as media origin consent.
    bool localHost(const QUrl& url)
    {
        auto host = url.host().toLower();
        if (host.endsWith('.'))
            host.chop(1);
        if (host == "localhost" || host.endsWith(".localhost") || host.endsWith(".local"))
            return true;
        QHostAddress address(host);
        if (address.isNull())
            return false;
        bool mapped = false;
        if (auto v4 = address.toIPv4Address(&mapped); mapped)
            address.setAddress(v4);
        else if (address.isInSubnet(QHostAddress("64:ff9b::"), 96)) {
            const auto bytes = address.toIPv6Address();
            address.setAddress(
                quint32(bytes[12]) << 24 | quint32(bytes[13]) << 16 | quint32(bytes[14]) << 8 | bytes[15]);
        }
        return address.isLoopback() || address.isPrivateUse() || address.isLinkLocal() || address.isSiteLocal()
            || address.isUniqueLocalUnicast() || address.isMulticast() || address.isBroadcast()
            || address.isInSubnet(QHostAddress("100.64.0.0"), 10) || address == QHostAddress::AnyIPv4
            || address == QHostAddress::AnyIPv6;
    }

    bool mayAsk(ProviderRegistry *registry, const QString& account, const QUrl& url)
    {
        for (const auto& entry : registry->accountList()) {
            if (entry.id != account)
                continue;
            bool local = false, plain = false;
            for (const auto& origin : entry.origins) {
                local |= localHost(origin);
                plain |= origin.scheme() == "http";
            }
            return (local || !localHost(url)) && (plain || url.scheme() == "https");
        }
        return false;
    }

    QByteArray inflateGzip(const QByteArray& input)
    {
        z_stream stream {};
        if (inflateInit2(&stream, MAX_WBITS + 16) != Z_OK)
            throw std::runtime_error("subtitle_invalid");
        auto cleanup = qScopeGuard([&] { inflateEnd(&stream); });
        stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(input.constData()));
        stream.avail_in = input.size();
        QByteArray data;
        for (;;) {
            const qsizetype pos = data.size();
            data.resize(pos + 65536);
            stream.next_out = reinterpret_cast<Bytef *>(data.data() + pos);
            stream.avail_out = 65536;
            const auto result = inflate(&stream, Z_NO_FLUSH);
            data.resize(stream.total_out);
            if (data.size() > limit)
                throw std::runtime_error("subtitle_too_large");
            if (result == Z_STREAM_END && !stream.avail_in)
                return data;
            if (result != Z_OK)
                throw std::runtime_error("subtitle_invalid");
        }
    }

    QByteArrayView start(const QByteArray& bytes)
    {
        QByteArrayView view(bytes);
        if (view.startsWith("\xef\xbb\xbf"))
            view = view.sliced(3);
        view = view.trimmed();
        while (view.startsWith(';')) {
            auto end = view.indexOf('\n');
            if (end < 0)
                return {};
            view = view.sliced(end + 1).trimmed();
        }
        return view;
    }

    bool prefix(QByteArrayView head, QByteArrayView magic)
    {
        return head.size() >= magic.size() && head.first(magic.size()).compare(magic, Qt::CaseInsensitive) == 0;
    }

    QString save(QByteArray data, QString format, const QString& language, const QString& path)
    {
        if (data.startsWith("\x1f\x8b"))
            data = inflateGzip(data);
        if (format == "subrip")
            format = "srt";
        if (!QStringList { "srt", "ass", "ssa", "vtt", "sub", "smi", "ttml", "sup" }.contains(format))
            format.clear();
        auto check = [](QByteArrayView head) {
            if (head.isEmpty() || prefix(head, "<!doctype") || prefix(head, "<html") || head.startsWith("\x1f\x8b"))
                throw std::runtime_error("subtitle_invalid");
            if (head.startsWith("PK\x03\x04") || head.startsWith("Rar!\x1a\x07")
                || head.startsWith(QByteArrayView("\0\0\1\xba", 4)))
                throw std::runtime_error("subtitle_format_unsupported");
        };
        check(start(data));
        if (format.isEmpty() && start(data).startsWith("PG"))
            format = "sup";
        if (format != "sup") {
            data = subtitleUtf8(data, language);
            if (data.size() > limit)
                throw std::runtime_error("subtitle_too_large");
            auto head = start(data);
            check(head);
            if (format.isEmpty())
                format = prefix(head, "WEBVTT") ? "vtt" : prefix(head, "[Script Info]") ? "ass" : "srt";
        }
        // Concurrent downloads must not evict a file while it is being published.
        static QMutex cache;
        QMutexLocker lock(&cache);
        const QString file = path + "." + format;
        auto dir = QFileInfo(file).dir();
        if (!dir.mkpath(".") || QFileInfo(dir.absolutePath()).isSymLink())
            throw std::runtime_error("subtitle_load_failed");
        QSaveFile output(file);
        if (!output.open(QIODevice::WriteOnly) || output.write(data) != data.size() || !output.commit())
            throw std::runtime_error("subtitle_load_failed");
        qint64 used = data.size();
        for (const auto& entry : dir.entryInfoList(QDir::Files | QDir::NoSymLinks, QDir::Time)) {
            if (entry.filePath() != file && (used += entry.size()) > 4 * limit)
                QFile::remove(entry.filePath());
        }
        return file;
    }

    struct Response {
        QUrl next;
        QString file;
        QString error;
    };
    Response get(QNetworkRequest request, QSslCertificate trusted, Cancellation cancelled, QDeadlineTimer deadline,
        const SubtitleFetch& fetch, const QString& path)
    {
        if (*cancelled)
            return { {}, {}, "cancelled" };
        if (deadline.hasExpired())
            return { {}, {}, "subtitle_load_failed" };
        QNetworkAccessManager manager;
        QEventLoop loop;
        auto *reply = manager.get(request);
        reply->setReadBufferSize(65536);
        QObject::connect(reply, &QNetworkReply::sslErrors, &loop, [&](const QList<QSslError>& errors) {
            if (!trusted.isNull() && TlsTrustController::peerCertificate(reply, errors) == trusted)
                reply->ignoreSslErrors(errors);
        });
        QByteArray body;
        auto drain = [&] {
            body += reply->read(limit + 1 - body.size());
            if (body.size() > limit && !reply->isFinished())
                reply->abort();
        };
        QObject::connect(reply, &QNetworkReply::readyRead, &loop, drain);
        QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        QTimer timer;
        QObject::connect(&timer, &QTimer::timeout, &loop, [&] {
            if (*cancelled || deadline.hasExpired())
                reply->abort();
        });
        timer.start(50);
        if (!reply->isFinished())
            loop.exec();
        if (*cancelled)
            return { {}, {}, "cancelled" };
        if (reply->isOpen())
            drain();
        if (body.size() > limit)
            return { {}, {}, "subtitle_too_large" };
        const int status = Http::status(reply);
        if (status == 429)
            return { {}, {}, "rate_limited" };
        if (status >= 400)
            return { {}, {}, QString("http_%1").arg(status) };
        if (reply->error() != QNetworkReply::NoError || deadline.hasExpired())
            return { {}, {}, "subtitle_load_failed" };
        if (status >= 300 && status < 400) {
            auto location = reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl();
            if (location.isEmpty() || !location.isValid())
                return { {}, {}, "subtitle_load_failed" };
            return { request.url().resolved(location), {}, {} };
        }
        if (status < 200 || status >= 300
            || reply->rawHeader("Content-Type").trimmed().toLower().startsWith("text/html"))
            return { {}, {}, "subtitle_invalid" };
        try {
            return { {}, save(std::move(body), fetch.track.subtitleFormat, fetch.track.language, path), {} };
        } catch (const std::exception& e) {
            return { {}, {}, QString::fromLatin1(e.what()) };
        }
    }
}

QCoro::Task<QString> SubtitleFetcher::fetch(ProviderRegistry *registry, TlsTrustController *trust,
    SubtitleFetch request, QString scope, QString root, int budgetMs)
{
    QPointer<ProviderRegistry> owner(registry);
    QPointer<TlsTrustController> tls(trust);
    const auto account = request.accountId;
    auto cancelled = std::make_shared<std::atomic_bool>(false);
    QObject lifetime;
    QObject::connect(registry, &ProviderRegistry::sourceScopeCancelled, &lifetime,
        [cancelled, account, scope](const QString& id, const QString& ended) {
            if (id == account && (ended.isEmpty() || ended == scope))
                *cancelled = true;
        });
    QObject::connect(registry, &QObject::destroyed, &lifetime, [cancelled] { *cancelled = true; });
    auto headers = request.track.subtitleHeaders;
    for (auto it = headers.cbegin(); it != headers.cend(); ++it) {
        auto name = it.key().toUtf8().toLower();
        if (!Http::validHeader(name, it.value().toString().toUtf8()) || name == "host" || name == "content-length"
            || name == "transfer-encoding" || name == "cookie" || name == "referer" || name == "accept-encoding")
            throw std::runtime_error("header_denied");
    }
    QUrl url(request.track.deliveryUrl, QUrl::StrictMode);
    if (!Http::validUrl(url))
        throw std::runtime_error("origin_denied");
    QCryptographicHash digest(QCryptographicHash::Sha256);
    for (const auto& value : { account, request.itemId, request.variantId,
             request.candidateId.isEmpty() ? request.track.deliveryUrl : request.candidateId }) {
        auto bytes = value.toUtf8();
        digest.addData(QByteArray::number(bytes.size()) + ":" + bytes);
    }
    if (root.isEmpty())
        root = startupCacheRoot({});
    if (root.isEmpty())
        throw std::runtime_error("subtitle_load_failed");
    const QString path = QDir(root).filePath("subtitles/" + QString::fromLatin1(digest.result().toHex()));
    QDeadlineTimer deadline(budgetMs);
    for (int hop = 0;; ++hop) {
        if (!owner || *cancelled)
            throw std::runtime_error("cancelled");
        if (!owner->accountOriginAllowed(account, url)) {
            if (!mayAsk(owner, account, url))
                throw std::runtime_error("origin_denied");
            // The viewer may take as long as they like to read the question.
            const auto left = deadline.remainingTime();
            try {
                co_await owner->requestAccountOrigin(account, url, scope);
            } catch (...) {
                throw std::runtime_error("origin_denied");
            }
            deadline.setRemainingTime(left);
        }
        if (!owner || *cancelled || !owner->accountOriginAllowed(account, url))
            throw std::runtime_error("origin_denied");
        QNetworkRequest network(url);
        Http::configure(network, 5000);
        // Setting this explicitly leaves the gzip stream intact in Qt. Check magic once.
        network.setRawHeader("Accept-Encoding", "gzip");
        for (auto it = headers.cbegin(); it != headers.cend(); ++it)
            network.setRawHeader(it.key().toUtf8(), it.value().toString().toUtf8());
        const auto cert = tls ? tls->trustedCertificate(url) : QSslCertificate {};
        auto future = Async::background([network, cert, cancelled, deadline, request, path] {
            return get(network, cert, cancelled, deadline, request, path);
        });
        auto response = co_await Async::deferred(std::move(future));
        if (*cancelled)
            throw std::runtime_error("cancelled");
        if (!response.error.isEmpty())
            throw std::runtime_error(response.error.toStdString());
        if (!response.file.isEmpty())
            co_return response.file;
        if (hop >= 3 || !Http::validRedirect(url, response.next))
            throw std::runtime_error("origin_denied");
        constexpr auto strip = QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment;
        if (url.adjusted(strip) != response.next.adjusted(strip))
            headers.clear();
        url = response.next;
    }
}
}
