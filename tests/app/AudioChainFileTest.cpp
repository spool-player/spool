#include "app/AudioChainFile.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>

using namespace Spool;
using SpoolTests::require;

namespace {
QByteArray json(QJsonObject object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

QJsonObject sample()
{
    return { { QStringLiteral("format"), 1 }, { QStringLiteral("slug"), QStringLiteral("living-room-eq") },
        { QStringLiteral("use"), QStringLiteral("speaker-eq") },
        { QStringLiteral("licence"), QStringLiteral("CC0-1.0") },
        { QStringLiteral("name"), QStringLiteral("Living-room EQ") },
        { QStringLiteral("chain"), QStringLiteral("highpass=f=50:p=2:t=q:w=0.7071,equalizer=f=98:t=q:w=6:g=-9") } };
}

// What the submission page does: base64url, then inflate the zlib stream.
QByteArray fragmentFile(const QUrl& url)
{
    const auto encoded = url.fragment(QUrl::FullyEncoded).sliced(2).toLatin1();
    const auto stream = QByteArray::fromBase64(encoded, QByteArray::Base64UrlEncoding);
    return qUncompress(QByteArray::fromHex("00004000") + stream);
}
} // namespace

SPOOL_TEST_MAIN("audio-chain-file")
{
    QCoreApplication app(argc, argv);
    QString error;

    const auto parsed = AudioChainFile::parse(json(sample()), error);
    require(parsed && error.isEmpty() && parsed->slug == QStringLiteral("living-room-eq")
            && parsed->use == QStringLiteral("speaker-eq") && parsed->filter.finalizer.isEmpty(),
        "a minimal chain file parses with optional fields absent");
    const auto canonical = AudioChainFile::canonical(*parsed);
    const auto reparsed = AudioChainFile::parse(canonical, error);
    require(reparsed && AudioChainFile::canonical(*reparsed) == canonical && canonical.endsWith("}\n"),
        "canonical form is a fixed point");
    require(!canonical.contains("\"author\"") && !canonical.contains("\"tags\""),
        "empty optional fields are omitted from the canonical file");
    require(AudioChainFile::requiredFilters(parsed->filter)
                == QStringList({ QStringLiteral("equalizer"), QStringLiteral("highpass") })
            && AudioChainFile::stepCount(parsed->filter) == 2,
        "required filters and step count come from the chain");

    // Nothing private can ride along in an extra field.
    for (const auto *field : { "id", "starred", "enabled", "deviceId", "outputs" }) {
        auto object = sample();
        object.insert(QLatin1String(field), QStringLiteral("x"));
        require(!AudioChainFile::parse(json(object), error) && error.contains(QLatin1String(field)),
            "unknown fields are rejected by name");
    }
    const QList<std::pair<const char *, QJsonValue>> invalid {
        { "format", 2 },
        { "slug", QStringLiteral("ab") },
        { "slug", QStringLiteral("two--hyphens") },
        { "slug", QStringLiteral("-leading") },
        { "use", QStringLiteral("party") },
        { "licence", QStringLiteral("MIT") },
        { "name", QStringLiteral("  ") },
        { "chain", QString() },
        { "chain", QStringLiteral("amovie=/etc/passwd") },
    };
    for (const auto& [field, value] : invalid) {
        auto object = sample();
        object.insert(QLatin1String(field), value);
        require(!AudioChainFile::parse(json(object), error) && !error.isEmpty(), "invalid chain files are rejected");
    }
    require(!AudioChainFile::parse(QByteArray(AudioChainFile::MaximumBytes + 1, ' '), error),
        "oversized chain files are rejected before parsing");

    require(AudioChainFile::slugFor(QStringLiteral("Night mode · Strong")) == QStringLiteral("night-mode-strong")
            && AudioChainFile::slugFor(QStringLiteral("Café EQ")) == QStringLiteral("cafe-eq")
            && AudioChainFile::slugFor(QStringLiteral("  G2 — speakers!  ")) == QStringLiteral("g2-speakers")
            && AudioChainFile::slugFor(QStringLiteral("漢字")).isEmpty()
            && AudioChainFile::validSlug(AudioChainFile::slugFor(QString(80, u'a'))),
        "slugs derive from names as lowercase ASCII words");

    // The submission link carries the canonical file in the fragment only.
    const auto url = AudioChainFile::submitUrl(*parsed);
    require(url.scheme() == QStringLiteral("https") && url.host() == QStringLiteral("spool-player.github.io")
            && url.path() == QStringLiteral("/spool-audio-chains/submit/") && !url.hasQuery()
            && url.fragment().startsWith(QStringLiteral("c=")),
        "the submission link points at the catalog page with a fragment");
    require(fragmentFile(url) == canonical, "the submission fragment decodes to the canonical file");

    // Real chains stay far below the QR and URL limits.
    auto large = sample();
    QStringList bands;
    for (int i = 0; i != 20; ++i)
        bands.append(QStringLiteral("equalizer=f=%1:t=q:w=1.4:g=-%2").arg(40 + i * 37).arg(i % 12));
    large.insert(QStringLiteral("chain"), bands.join(u','));
    const auto largeFile = AudioChainFile::parse(json(large), error);
    require(largeFile.has_value(), qPrintable(error));
    require(
        AudioChainFile::submitUrl(*largeFile).toEncoded().size() < 1200, "a 20-band EQ fits a phone-scannable QR code");
    return 0;
}
