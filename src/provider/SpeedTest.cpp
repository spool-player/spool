#include "SpeedTest.h"

#include "ScriptBridge.h"
#include "common/HttpRequest.h"

#include <QDebug>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <numeric>
#include <utility>

namespace Spool {

namespace {

    // All a test may fetch.
    constexpr qint64 kBudgetBytes = 256 * 1024 * 1024;
    // A generated answer has its largest size, and it is a power of two: a
    // server may answer from a pooled buffer of the next size class.
    constexpr qint64 kGeneratedBytes = 32 * 1024 * 1024;
    // A media file need only hold 4 MiB, so each connection starts inside them.
    constexpr qint64 kStreamOffset = 512 * 1024;
    // The test starts with this many connections. The others only check
    // whether a settled rate was the line's.
    constexpr int kConnections = 4;
    constexpr int kStepMs = 500;
    // No rise for this many steps: the line, not the start of a connection,
    // sets the rate.
    constexpr size_t kSettledSteps = 6;
    // More than any film needs. Nothing would change by knowing how much more.
    constexpr double kEnough = 200e6;
    // One full packet of a download.
    constexpr double kSegmentBits = 1448 * 8;

} // namespace

SpeedTest::SpeedTest(ScriptAccess *access, Completion completion, QObject *parent)
    : QObject(parent)
    , m_access(access)
    , m_completion(std::move(completion))
{
    m_step.setInterval(kStepMs);
    connect(&m_step, &QTimer::timeout, this, &SpeedTest::step);
    m_longest.setSingleShot(true);
    connect(&m_longest, &QTimer::timeout, this, [this] { finish({}); });
}

SpeedTest::~SpeedTest()
{
    abort();
}

void SpeedTest::abort()
{
    m_step.stop();
    m_longest.stop();
    if (QNetworkReply *reply = std::exchange(m_opening, nullptr)) {
        disconnect(reply, nullptr, this, nullptr);
        reply->abort();
        reply->deleteLater();
    }
    for (Stream& stream : m_streams) {
        if (!stream.reply)
            continue;
        QNetworkReply *reply = std::exchange(stream.reply, nullptr);
        disconnect(reply, nullptr, this, nullptr);
        reply->abort();
        reply->deleteLater();
    }
}

void SpeedTest::finish(QString error)
{
    if (m_done)
        return;
    m_done = true;
    const double seconds = m_elapsed.nsecsElapsed() / 1e9;
    abort();
    if (error.isEmpty() && m_received == 0)
        error = QStringLiteral("network_error");
    auto completion = std::move(m_completion);
    QVariantMap result;
    if (error.isEmpty()) {
        // Without one whole step there is only what came, over the time it took.
        if (m_steps.empty())
            m_best = m_received * 8.0 / std::max(0.05, seconds - m_firstByte);
        const double atLeast = std::max(m_best, m_about);
        QByteArray steps;
        for (const qint64 bytes : m_steps)
            steps += QByteArray::number(bytes * 8.0 / (kStepMs * 1000.0), 'f', 1) + ' ';
        qInfo("streaming probe about_bps=%.0f at_least_bps=%.0f seconds=%.3f first_byte=%.3f received_bytes=%lld "
              "requests=%d round_trip=%.3f step_mbps=%s",
            m_about, atLeast, seconds, m_firstByte, static_cast<long long>(m_received), m_requests, m_roundTrip,
            steps.trimmed().constData());
        QUrl endpoint;
        endpoint.setScheme(m_request.url().scheme());
        endpoint.setHost(m_request.url().host());
        endpoint.setPort(m_request.url().port());
        // `bitrate` is what a film may be held to, and nothing when the line
        // was not seen at its limit.
        const qint64 about = std::llround(m_about);
        result = { { QStringLiteral("about-bitrate"), about },
            { QStringLiteral("at-least-bitrate"), std::llround(atLeast) }, { QStringLiteral("bitrate"), about * 3 / 4 },
            { QStringLiteral("parallelRequests"), 1 }, { QStringLiteral("elapsed-seconds"), seconds },
            { QStringLiteral("first-byte-seconds"), m_firstByte }, { QStringLiteral("received-bytes"), m_received },
            { QStringLiteral("connections"), m_joinDeadline ? static_cast<int>(m_streams.size()) : kConnections },
            { QStringLiteral("http-version"), m_http }, { QStringLiteral("origin"), endpoint.toString() } };
    }
    completion(std::move(error), std::move(result));
}

void SpeedTest::start(const QVariantMap& options)
{
    const QVariant address = options.value(QStringLiteral("url"));
    if (address.metaType().id() != QMetaType::QString)
        return finish(QStringLiteral("request_denied"));
    m_template = address.toString();
    const QVariant range = options.value(QStringLiteral("range"));
    if (range.isValid() && range.metaType().id() != QMetaType::Bool)
        return finish(QStringLiteral("request_denied"));
    m_range = range.toBool();
    if (m_template.size() > 8192
        || (!m_range
            && (!m_template.contains(QStringLiteral("{bytes}")) || !m_template.contains(QStringLiteral("{nonce}")))))
        return finish(QStringLiteral("request_denied"));
    m_nonce = QUuid::createUuid().toString(QUuid::Id128);
    QString probe = m_template;
    probe.replace(QStringLiteral("{bytes}"), QStringLiteral("524288"));
    probe.replace(QStringLiteral("{nonce}"), m_nonce);
    const QUrl url(probe, QUrl::StrictMode);
    const qsizetype authorityStart = m_template.indexOf(QStringLiteral("://")) + 3;
    qsizetype authorityEnd = m_template.size();
    for (const QChar delimiter : { QLatin1Char('/'), QLatin1Char('?'), QLatin1Char('#') }) {
        const qsizetype position = m_template.indexOf(delimiter, authorityStart);
        if (position >= 0)
            authorityEnd = std::min(authorityEnd, position);
    }
    const QString authority = m_template.mid(authorityStart, authorityEnd - authorityStart);
    if ((url.scheme() != QStringLiteral("http") && url.scheme() != QStringLiteral("https")) || !m_access->allows(url)
        || authority.contains(QLatin1Char('{')) || url.hasFragment())
        return finish(QStringLiteral("request_denied"));
    m_request = QNetworkRequest(url);
    // No shorter wait for a connection that stands still: on a long line one of
    // four can wait many seconds for its turn while the others fill the line.
    Http::configure(m_request, kLongestMs);
    m_request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    m_request.setAttribute(QNetworkRequest::CacheSaveControlAttribute, false);
    const QVariant rawHeaders = options.value(QStringLiteral("headers"));
    if (rawHeaders.isValid() && rawHeaders.metaType().id() != QMetaType::QVariantMap)
        return finish(QStringLiteral("header_denied"));
    const QVariantMap headers = rawHeaders.toMap();
    qsizetype headerBytes = 0;
    for (auto it = headers.cbegin(); it != headers.cend(); ++it) {
        const QByteArray name = it.key().toLatin1();
        if (it.value().metaType().id() != QMetaType::QString)
            return finish(QStringLiteral("header_denied"));
        const QByteArray value = it.value().toString().toUtf8();
        headerBytes += name.size() + value.size();
        if (!Http::validHeader(name, value) || headerBytes > 64 * 1024 || name.compare("host", Qt::CaseInsensitive) == 0
            || name.compare("content-length", Qt::CaseInsensitive) == 0
            || name.compare("transfer-encoding", Qt::CaseInsensitive) == 0
            || name.compare("accept-encoding", Qt::CaseInsensitive) == 0
            || name.compare("range", Qt::CaseInsensitive) == 0)
            return finish(QStringLiteral("header_denied"));
        m_request.setRawHeader(name, value);
    }
    // Compression measures generated/compressed bytes rather than link bandwidth.
    m_request.setRawHeader("Accept-Encoding", "identity");
    m_request.setRawHeader("Cache-Control", "no-cache, no-store");
    m_elapsed.start();
    m_longest.start(kLongestMs);
    // A request that follows the handshake of an encrypted connection waits
    // in the sender until the handshake's end is acknowledged, a round trip
    // more than the path is long. So over https the first connection asks for
    // one byte before, and its own request finds the connection open and idle.
    for (int stream = 0; stream < kConnections && !m_done; ++stream)
        request(stream, stream == 0 && url.scheme() == QStringLiteral("https"));
}

void SpeedTest::request(int index, bool opening)
{
    QString address = m_template;
    address.replace(QStringLiteral("{bytes}"), QString::number(opening ? 1 : kGeneratedBytes));
    address.replace(QStringLiteral("{nonce}"), m_nonce + QLatin1Char('-') + QString::number(++m_requests));
    const QUrl url(address, QUrl::StrictMode);
    if ((url.scheme() != QStringLiteral("http") && url.scheme() != QStringLiteral("https")) || !m_access->allows(url))
        return finish(QStringLiteral("request_denied"));
    QNetworkRequest request = m_request;
    request.setUrl(url);
    // Four requests over one HTTP/2 connection start as slowly as one, and
    // on a long line a film opens separate connections as well.
    request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
    // One request for the whole test where the file allows it: waiting for
    // an answer in the middle would hold the rate down as a slow line does.
    const qint64 bytes = opening ? 1 : m_range ? kBudgetBytes : kGeneratedBytes;
    if (m_range) {
        // The first four a megabyte apart, the others between them.
        const qint64 first = (index % kConnections * 2 + index / kConnections) * kStreamOffset;
        request.setRawHeader(
            "Range", "bytes=" + QByteArray::number(first) + '-' + QByteArray::number(first + bytes - 1));
    }
    QNetworkReply *reply = m_access->network->get(request);
    reply->setReadBufferSize(m_buffer.size());
    if (opening) {
        m_opening = reply;
        // An answer of another size is not waited for, and whatever comes of
        // this, the connection's own request follows.
        connect(reply, &QNetworkReply::metaDataChanged, this, [reply] {
            if (reply->header(QNetworkRequest::ContentLengthHeader).toLongLong() != 1)
                reply->abort();
        });
        connect(reply, &QNetworkReply::finished, this, [this, index] {
            std::exchange(m_opening, nullptr)->deleteLater();
            this->request(index);
        });
        return;
    }
    m_streams[index] = { reply, bytes, 0, 0, false };
    connect(reply, &QNetworkReply::requestSent, this,
        [this, index] { m_streams[index].asked = m_elapsed.nsecsElapsed() / 1e9; });
    connect(reply, &QNetworkReply::metaDataChanged, this, [this, index] {
        m_streams[index].checked = false;
        checkResponse(index);
    });
    connect(reply, &QIODevice::readyRead, this, [this, index] { drain(index); });
    connect(reply, &QNetworkReply::finished, this, [this, index] { finished(index); });
}

void SpeedTest::failed(int index, const QString& error)
{
    const QNetworkReply *reply = m_streams[index].reply;
    qInfo("streaming probe request failed stream=%d error=%s network=%d after_bytes=%lld", index, qPrintable(error),
        reply ? int(reply->error()) : 0, static_cast<long long>(m_streams[index].received));
    // A connection that only came to check proves nothing by failing, and
    // one that breaks off later takes nothing back: what arrived, arrived.
    finish(index < kConnections && m_steps.empty() ? error : QString());
}

bool SpeedTest::checkResponse(int index)
{
    Stream& stream = m_streams[index];
    if (m_done || !stream.reply)
        return false;
    if (stream.checked)
        return true;
    QNetworkReply *reply = stream.reply;
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status != 0 && status != (m_range ? 206 : 200)) {
        failed(index, QStringLiteral("http_%1").arg(status));
        return false;
    }
    if (m_range && status == 206) {
        // The answer starts where it was asked to and ends there too, or
        // sooner at the end of a shorter file.
        const QByteArray requested = reply->request().rawHeader("Range").mid(6);
        const QByteArray answered = reply->rawHeader("Content-Range");
        const qsizetype dash = answered.indexOf('-');
        const qsizetype slash = answered.indexOf('/');
        bool numbers = false;
        bool validTotal = false;
        const qint64 first = requested.left(requested.indexOf('-')).toLongLong();
        const qint64 last = answered.mid(dash + 1, slash - dash - 1).toLongLong(&numbers);
        const qint64 total = answered.mid(slash + 1).toLongLong(&validTotal);
        if (!answered.startsWith("bytes " + QByteArray::number(first) + '-') || !numbers || !validTotal || last < first
            || last > first + kBudgetBytes - 1 || total <= last
            || (last < first + kBudgetBytes - 1 && last != total - 1)) {
            failed(index, QStringLiteral("invalid_sample"));
            return false;
        }
        stream.expected = last - first + 1;
    }
    const QByteArray encoding = reply->rawHeader("Content-Encoding");
    if ((!encoding.isEmpty() && encoding.compare("identity", Qt::CaseInsensitive) != 0)
        || (reply->hasRawHeader("Content-Length")
            && reply->rawHeader("Content-Length").toLongLong() != stream.expected)) {
        failed(index, QStringLiteral("invalid_sample"));
        return false;
    }
    stream.checked = status != 0;
    // An answer begins no sooner than one round trip after its request left,
    // whether the connection was new, kept open or encrypted.
    if (stream.checked && stream.asked > 0) {
        const double took = m_elapsed.nsecsElapsed() / 1e9 - std::exchange(stream.asked, 0);
        m_roundTrip = m_roundTrip > 0 ? std::min(m_roundTrip, took) : took;
    }
    return true;
}

bool SpeedTest::drain(int index)
{
    Stream& stream = m_streams[index];
    if (!checkResponse(index))
        return false;
    while (stream.reply->bytesAvailable() > 0) {
        const qint64 bytes = stream.reply->read(m_buffer.data(), m_buffer.size());
        if (bytes <= 0)
            break;
        // The clock runs from the first byte: connecting and the server's
        // thinking are no part of what the line carries.
        if (!m_step.isActive()) {
            m_firstByte = m_elapsed.nsecsElapsed() / 1e9;
            m_http = stream.reply->attribute(QNetworkRequest::Http2WasUsedAttribute).toBool() ? 20 : 11;
            m_step.start();
        }
        stream.received += bytes;
        m_received += bytes;
        m_stepBytes += bytes;
        if (stream.received > stream.expected) {
            failed(index, QStringLiteral("response_limit"));
            return false;
        }
    }
    return true;
}

void SpeedTest::finished(int index)
{
    if (!drain(index))
        return;
    Stream& stream = m_streams[index];
    QNetworkReply *reply = stream.reply;
    if (reply->error() != QNetworkReply::NoError
        || reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != (m_range ? 206 : 200))
        return failed(index, QStringLiteral("network_error"));
    if (stream.received != stream.expected)
        return failed(index, QStringLiteral("invalid_sample"));
    disconnect(reply, nullptr, this, nullptr);
    reply->deleteLater();
    stream.reply = nullptr;
    if (m_received >= kBudgetBytes)
        return finish({});
    m_askedAgainAt = m_steps.size() + 1;
    request(index);
}

void SpeedTest::step()
{
    m_steps.push_back(std::exchange(m_stepBytes, 0));
    const size_t count = m_steps.size();
    // Bits per second over the last second, or over the first half of one.
    const double rate = (m_steps[count - 1] + m_steps[count > 1 ? count - 2 : 0]) * 8.0;
    // What the line carries at least is the lower half of that second, twice:
    // after a lost packet nothing is handed on until it has come again, and
    // then a whole second's worth arrives in half of one.
    m_best = std::max(m_best, std::min(m_steps[count - 1], m_steps[count > 1 ? count - 2 : 0]) * 16.0);
    if (m_progress)
        m_progress({ { QStringLiteral("elapsed-seconds"), m_elapsed.nsecsElapsed() / 1e9 },
            { QStringLiteral("received-bytes"), m_received }, { QStringLiteral("bitrate"), std::llround(rate) } });
    if (rate >= kEnough) {
        m_best = std::max(m_best, rate);
        return finish({});
    }
    if (m_received >= kBudgetBytes)
        return finish({});
    const auto lately = [this] {
        return std::accumulate(m_steps.end() - kSettledSteps, m_steps.end(), 0.0) * 8.0
            / (kSettledSteps * kStepMs / 1000.0);
    };
    if (m_joinDeadline && !m_confirmingSince) {
        // Qt may still have a request queued. Count whole steps only after
        // both new connections have delivered part of their answers.
        if (std::all_of(m_streams.begin() + kConnections, m_streams.end(),
                [](const Stream& stream) { return stream.received > 0; }))
            m_confirmingSince = count;
        else if (count >= m_joinDeadline)
            finish({});
        return;
    }
    if (m_confirmingSince) {
        const size_t watched = count - m_confirmingSince;
        if (watched < kSettledSteps)
            return;
        // All six since the two joined. A packet lost as they join holds
        // data back for a moment and then hands on twice as much: over the
        // whole look that evens out.
        const double whole
            = std::accumulate(m_steps.end() - watched, m_steps.end(), 0.0) * 8.0 / (watched * kStepMs / 1000.0);
        // More with two more connections: each connection had its own limit,
        // or losses held each one back.
        if (whole > m_settled * 1.1)
            return finish({});
        // The same as before, and no second of it still rising. That is an
        // answer only on a short path, where the two would have brought a
        // tenth more by now had there been room. On a long one a connection
        // takes many seconds to come up, and four that lost packets early lie
        // as flat for as long, far below what the line carries: there nobody
        // knows, and a film that really waits for data says so itself.
        const bool level = lately() >= m_settled * 0.9 && rate <= m_settled * 1.1;
        if (m_shortPath && level) {
            m_about = m_settled;
            return finish({});
        }
        if (!m_shortPath || watched >= 2 * kSettledSteps)
            finish({});
        return;
    }
    if (rate > m_reference * 1.1) {
        m_reference = rate;
        m_risenAt = count;
    }
    if (count - m_risenAt < kSettledSteps)
        return;
    // Waiting for another answer in between holds the rate down as a slow line does.
    if (m_askedAgainAt > m_risenAt)
        return finish({});
    m_settled = lately();
    // A rate that jumps about is held down by something other than a full
    // line, lost packets for one: no half second may be a quarter off.
    const double usual = m_settled * kStepMs / 8000.0;
    const auto [least, most] = std::minmax_element(m_steps.end() - kSettledSteps, m_steps.end());
    if (*least < usual * 0.75 || *most > usual * 1.25)
        return finish({});
    // Allow at least one settling period to join, longer on a slow start.
    const auto openingSteps = static_cast<size_t>(std::ceil(2 * m_firstByte * 1000 / kStepMs));
    m_joinDeadline = count + std::max(kSettledSteps, openingSteps);
    // The slowest a connection grows with room before it is a segment every
    // other round trip, and a round trip is no longer than the shortest wait
    // of a request for its answer. What two connections gain in the look at
    // that pace is a tenth of the rate only if the path is short or the line
    // slow. A server that thinks before it answers looks as far away as it
    // is slow to answer: then the test says "at least".
    const double roundTrip = std::max(m_roundTrip, 0.001);
    const double rounds = kSettledSteps * kStepMs / 1000.0 / roundTrip;
    m_shortPath = m_roundTrip > 0 && rounds * kSegmentBits / roundTrip >= m_settled / 10;
    for (int stream = kConnections; stream < static_cast<int>(m_streams.size()) && !m_done; ++stream)
        request(stream);
}

} // namespace Spool
