#include "app/FilterCatalog.h"

#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>

#include <iostream>
#include <optional>
#include <stdexcept>
#include <utility>

namespace {

using Spool::FilterCatalog;
using SpoolTests::require;
using SpoolTests::waitUntil;

// One response per connection; records each request's If-None-Match.
class CatalogServer final : public QTcpServer {
public:
    CatalogServer()
    {
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *socket = nextPendingConnection()) {
                connect(socket, &QTcpSocket::readyRead, socket, [this, socket] { respond(socket); });
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });
        require(listen(QHostAddress::LocalHost), "catalog server listens");
    }

    int status = 200;
    QByteArray body;
    QByteArray etag;
    QList<QByteArray> conditions;

    QUrl url() const
    {
        return QUrl(QStringLiteral("http://127.0.0.1:%1/index.json").arg(serverPort()));
    }

private:
    void respond(QTcpSocket *socket)
    {
        QByteArray& request = m_pending[socket];
        request += socket->readAll();
        if (!request.contains("\r\n\r\n"))
            return;
        QByteArray condition;
        for (const QByteArray& line : request.split('\n')) {
            if (line.toLower().startsWith("if-none-match:"))
                condition = line.mid(14).trimmed();
        }
        conditions.append(condition);
        m_pending.remove(socket);
        const QByteArray payload = status == 304 ? QByteArray() : body;
        QByteArray head = "HTTP/1.1 " + QByteArray::number(status) + (status == 304 ? " Not Modified" : " OK")
            + "\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: "
            + QByteArray::number(payload.size()) + "\r\n";
        if (!etag.isEmpty())
            head += "ETag: " + etag + "\r\n";
        socket->write(head + "\r\n" + payload);
        socket->disconnectFromHost();
    }

    QHash<QTcpSocket *, QByteArray> m_pending;
};

QByteArray golden()
{
    QFile file(QStringLiteral(TEST_SOURCE_DIR "/tests/fixtures/audio-chain-catalog-index.json"));
    require(file.open(QIODevice::ReadOnly), "open the golden catalog index");
    return file.readAll();
}

struct Result {
    QVariantList chains;
    QString error;
};

Result browse(FilterCatalog& catalog)
{
    std::optional<Result> result;
    const auto connection = QObject::connect(&catalog, &FilterCatalog::finished,
        [&result](const QVariantList& chains, const QString& error) { result = Result { chains, error }; });
    catalog.browse();
    waitUntil([&] { return result.has_value(); }, "the catalog finishes");
    QObject::disconnect(connection);
    return *result;
}

// The fetch time lives in index.meta; tests move it to simulate a stale copy
// or a clock that went backwards.
void setFetchedAt(const QString& cache, qint64 fetchedAt)
{
    const QString path = QDir(cache).filePath(QStringLiteral("index.meta"));
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), "read index.meta");
    auto meta = QJsonDocument::fromJson(file.readAll()).object();
    file.close();
    meta.insert(QStringLiteral("fetchedAt"), static_cast<double>(fetchedAt));
    require(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(QJsonDocument(meta).toJson()) > 0,
        "write index.meta");
}

// Chains in the published index that this build's validator accepts.
qsizetype usable()
{
    QString error;
    return FilterCatalog::decode(golden(), error).size();
}

// What decoding the published index reports about chains this build skips.
QString skippedNote()
{
    QString error;
    FilterCatalog::decode(golden(), error);
    return error;
}

void goldenIndexAndDuplicateSlugs()
{
    // Built by spool-audio-chains' tools/catalog.py from chains#1's six files.
    // The catalog pins a later validator; every chain this build accepts must
    // decode with its published hash.
    QString error;
    const auto chains = FilterCatalog::decode(golden(), error);
    require(!chains.isEmpty(), "the published index decodes");
    const QString kept = chains.first().toMap().value(QStringLiteral("slug")).toString();

    auto root = QJsonDocument::fromJson(golden()).object();
    auto entries = root.value(QStringLiteral("chains")).toArray();
    qsizetype other = 0;
    while (entries.at(other).toObject().value(QStringLiteral("slug")).toString() == kept)
        ++other;
    auto impostor = entries.at(other).toObject();
    impostor.insert(QStringLiteral("slug"), kept);
    entries.append(impostor);
    root.insert(QStringLiteral("chains"), entries);
    const auto deduped = FilterCatalog::decode(QJsonDocument(root).toJson(), error);
    QStringList slugs;
    for (const auto& entry : deduped)
        slugs.append(entry.toMap().value(QStringLiteral("slug")).toString());
    require(deduped.size() == chains.size() - 1 && !slugs.contains(kept) && !error.isEmpty(),
        "a slug published twice is dropped, so a preview and an add cannot name different chains");
}

void revalidatesAndFallsBack()
{
    QTemporaryDir cache;
    require(cache.isValid(), "cache directory");
    CatalogServer server;
    server.body = golden();
    server.etag = "\"v1\"";
    FilterCatalog catalog(cache.path(), server.url());

    const qsizetype expected = usable();
    auto result = browse(catalog);
    require(result.chains.size() == expected && result.error == skippedNote()
            && server.conditions == QList<QByteArray> { {} },
        "the first visit fetches the index unconditionally");
    result = browse(catalog);
    require(
        result.chains.size() == expected && server.conditions.size() == 1, "a fresh copy is used without a request");

    setFetchedAt(cache.path(), QDateTime::currentMSecsSinceEpoch() + 24 * 60 * 60 * 1000);
    server.status = 304;
    result = browse(catalog);
    require(server.conditions.size() == 2 && server.conditions.last() == "\"v1\"",
        "a copy fetched in the future (the clock went back) is revalidated with its ETag");
    require(result.chains.size() == expected && result.error == skippedNote(), "304 keeps the cached chains");
    browse(catalog);
    require(server.conditions.size() == 2, "304 renews the copy's freshness");

    const qint64 stale = QDateTime::currentMSecsSinceEpoch() - 7 * 60 * 60 * 1000;
    setFetchedAt(cache.path(), stale);
    server.status = 200;
    auto broken = QJsonDocument::fromJson(golden()).object();
    QJsonArray tampered;
    for (const auto& entry : broken.value(QStringLiteral("chains")).toArray()) {
        auto object = entry.toObject();
        object.insert(QStringLiteral("sha256"), QString(64, u'0'));
        tampered.append(object);
    }
    broken.insert(QStringLiteral("chains"), tampered);
    server.body = QJsonDocument(broken).toJson();
    result = browse(catalog);
    require(result.chains.size() == expected && result.error.contains(QStringLiteral("no chains")),
        "an update with nothing usable keeps the good cached copy");

    server.close();
    result = browse(catalog);
    require(result.chains.size() == expected && result.error.contains(QStringLiteral("Could not refresh")),
        "offline, the cached copy is shown with a note");
}

void abortsOversizedIndex()
{
    QTemporaryDir cache;
    require(cache.isValid(), "cache directory");
    CatalogServer server;
    server.body = QByteArray(2 * 1024 * 1024, ' ');
    FilterCatalog catalog(cache.path(), server.url());
    const auto result = browse(catalog);
    require(result.chains.isEmpty() && result.error.contains(QStringLiteral("Could not load")),
        "an index past the size limit is aborted while it downloads");
    require(!QFile::exists(QDir(cache.path()).filePath(QStringLiteral("index.json"))), "nothing is cached");
}

} // namespace

SPOOL_TEST_MAIN("filter-catalog")
try {
    QCoreApplication app(argc, argv);
    goldenIndexAndDuplicateSlugs();
    revalidatesAndFallsBack();
    abortsOversizedIndex();
    return 0;
} catch (const std::runtime_error& error) {
    std::cerr << "spool-test-require: " << error.what() << '\n';
    return 1;
}
