#include "player/AudioFilters.h"
#include "app/AudioChainFile.h"
#include "app/AudioFilterSharing.h"
#include "app/FilterCatalog.h"
#include "player/MpvOptionProfile.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QUrl>
#include <QUuid>

using namespace Spool;
using namespace Spool::AudioFilters;
using SpoolTests::require;

SPOOL_TEST_MAIN("audio-filters")
{
    QCoreApplication app(argc, argv);
    const auto initial = defaults();
    require(validateProfile(initial).isEmpty() && initial.size() == 2 && initial.first().starred
            && activeChain(initial).isEmpty(),
        "defaults must validate and start off, with Night mode starred");
    auto migrated = defaults(true);
    const QByteArray legacy = "@spool-night-mode:lavfi=["
                              "pan=stereo|FL<0.5*FL+1.0*FC+0.25*BL|FR<0.5*FR+1.0*FC+0.25*BR,"
                              "dialoguenhance=original=0.25:enhance=2.0,"
                              "pan=stereo|FL=FL+0.6*FC|FR=FR+0.6*FC,"
                              "acompressor=threshold=0.1:ratio=2.5:attack=20:release=500:makeup=1.26,"
                              "highpass=f=50:p=2:t=q:w=0.7071,"
                              "equalizer=f=60:t=q:w=1.4:g=-4,"
                              "equalizer=f=98:t=q:w=6.0:g=-9,"
                              "equalizer=f=131:t=q:w=2.5:g=-11,"
                              "equalizer=f=850:t=q:w=3.0:g=-1,"
                              "equalizer=f=2000:t=q:w=2.0:g=5,"
                              "equalizer=f=3200:t=q:w=2.5:g=4.5,"
                              "equalizer=f=4200:t=q:w=2.0:g=3.5,"
                              "treble=f=7500:t=q:w=0.6667:g=3,"
                              "speechnorm=e=12.5:r=0.0001:l=1,"
                              "alimiter=limit=0.95:attack=3:release=50]";
    require(MpvOptionProfile::audioFilter(activeChain(migrated).toLatin1(), false) == legacy,
        "Night mode alone must reconstruct the old mpv filter byte for byte");
    require(migrated.first().enabled && !migrated.last().enabled, "migration only enables Night mode");
    QString error;
    const auto decoded = decodeProfile(encodeProfile(migrated), error);
    require(decoded && encodeProfile(*decoded) == encodeProfile(migrated), "the profile must round-trip exactly");
    migrated[1].chain = QStringLiteral("volume=1");
    migrated[1].enabled = true;
    migrated.swapItemsAt(0, 1);
    require(
        activeChain(migrated).startsWith(migrated[0].chain) && activeChain(migrated).endsWith(migrated[1].finalizer),
        "moving a main chain keeps finalizers last");
    migrated[1].enabled = false;
    require(activeChain(migrated) == migrated.first().chain, "disabling a filter removes its main and finalizer");

    for (const auto *chain :
        { "volume=0.5,lowpass=f=1000:p=1", "bass=f=100:g=-6,volume=volume=1", "pan=mono|FC=0.5*c0+0.5*c1",
            "alimiter=limit=0.9:level=0", "equalizer=f=1000:t=q:w=1:g=2", "equalizer=f=1000:t=s:w=1:g=2",
            "volume=16,volume=1.5", "speechnorm,speechnorm,speechnorm,dialoguenhance" })
        require(validateChain(QLatin1String(chain)).isEmpty(), chain);
    for (const auto *chain :
        { "", "volume=1,", ",volume=1", "volume=1,,volume=1", "volume=1,amovie=secret", "volume=1;volume=1",
            "[in]volume=1", "volume=1[out]", "volume='1'", "volume=\"1\"", "volume=\\1", "volume=1\\,amovie=secret",
            "volume=1\n", "volume=1:eval=frame", "volume=1e2", "volume=100", "volume=1?", "volume=1=2",
            "volume=volume=1:volume=2", "volume=1:", "equalizer=f=0", "equalizer=t=invalid", "equalizer=g=nan",
            "equalizer=f=/file", "acompressor=ratio=0", "pan", "pan=stereo|FC=FL", "pan=stereo|FL=FL+c1",
            "pan=stereo|FL=FL|c0=FR", "pan=stereo|FL=9*FL", "pan=stereo|FL=FL+FL", "amovie=secret", "movie=secret",
            "afir", "asendcmd=f=secret", "sendcmd=f=secret", "ladspa=file=plugin", "lv2=plugin", "aevalsrc=0", "lavfi",
            "ebur128=metadata=1", "volume=16,volume=16", "volume=16,volume=0.001,volume=16",
            "equalizer=f=1000:t=s:w=100:g=30", "equalizer=f=1000:t=o:w=100", "highpass=t=q:w=100",
            "acompressor=level_in=8:makeup=8", "alimiter=level_out=8:limit=0.1", "pan=mono|FC=8*c0+8*c1+8*c2+8*c3" })
        require(!validateChain(QLatin1String(chain)).isEmpty(), chain);
    for (const auto count : { 8, 128 }) {
        require(!validateChain(QStringList(count, QStringLiteral("volume=16")).join(u',')).isEmpty(),
            "stacked volume must not overflow");
    }
    const QString speech = QStringLiteral("speechnorm=e=50:c=50:p=1");
    require(!validateChain(QStringList(8, QStringLiteral("dialoguenhance")).join(u',')).isEmpty()
            && !validateChain(QStringList(32, speech).join(u',')).isEmpty(),
        "stacked dialogue enhancement and speech normalization must be bounded");
    const QStringList excessive(33, QStringLiteral("volume=1"));
    require(!validateChain(excessive.join(u',')).isEmpty(), "per-filter step limit must hold");
    require(!validateChain(QString(2049, u'a')).isEmpty(), "chain length limit must hold");
    auto filter = initial.first();
    filter.finalizer = QStringLiteral("amovie=secret");
    require(!decodeProfile(encodeProfile({ filter }), error), "profile must reject injection in a disabled finalizer");
    require(!decodeProfile(encodeProfile({ initial.first(), initial.first() }), error), "duplicate ID must be invalid");
    Profile tooManySteps;
    filter.chain = excessive.sliced(16).join(u',');
    filter.finalizer.clear();
    filter.enabled = true;
    for (int i = 0; i < 2; ++i) {
        filter.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        tooManySteps.append(filter);
    }
    require(!validateProfile(tooManySteps).isEmpty(), "active chain step limit must hold");

    auto first = tooManySteps.first();
    auto second = tooManySteps.last();
    first.chain = QStringLiteral("volume=16");
    second.chain = QStringLiteral("volume=16");
    require(validateProfile({ first }).isEmpty() && validateProfile({ second }).isEmpty()
            && !decodeProfile(encodeProfile({ first, second }), error),
        "individually valid filters share the active gain budget");
    first.finalizer = second.chain;
    first.enabled = false;
    require(
        !decodeProfile(encodeProfile({ first }), error), "disabled definitions share the main and finalizer budget");
    first.finalizer.clear();
    first.enabled = true;
    first.chain = QStringList(4, speech).join(u',');
    second.chain = QStringLiteral("volume=1");
    second.finalizer = speech;
    require(validateProfile({ first }).isEmpty() && validateProfile({ second }).isEmpty()
            && !validateProfile({ first, second }).isEmpty(),
        "the active speech budget includes finalizers from other filters");
    Profile hostileSpeech;
    for (int i = 0; i < 4; ++i) {
        second.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        second.chain = QStringList(32, speech).join(u',');
        second.finalizer.clear();
        hostileSpeech.append(second);
    }
    require(!decodeProfile(encodeProfile(hostileSpeech), error), "reject the 128-step hostile profile");
    first.name = QStringLiteral("Room\u202E audio");
    require(!Filter::fromDefinition(first.definition(), error), "reject names containing bidi overrides");

    const auto original = defaults(true).first();
    const auto code = AudioFilterSharing::shareCode(original);
    for (const QString& text : { code, QStringLiteral("spool://audio-filter/") + code }) {
        const auto shared = AudioFilterSharing::fromShareCode(text, error);
        require(shared && shared->definition() == original.definition() && shared->id.isEmpty() && !shared->enabled
                && !shared->starred,
            "share codes preserve the definition and exclude profile state");
    }
    require(!AudioFilterSharing::fromShareCode(code + u'=', error)
            && !AudioFilterSharing::fromShareCode(code + QStringLiteral("/extra"), error),
        "share codes must use canonical URL-safe encoding");
    require(!AudioFilterSharing::decode(QByteArray(8193, 'X'), error), "oversized shared files must be rejected");

    QTemporaryDir directory;
    require(directory.isValid(), "temporary share files directory");
    const auto url = QUrl::fromLocalFile(directory.filePath(QStringLiteral("test.spoolfilter")));
    require(AudioFilterSharing::writeFile(url, original).isEmpty(), "filter export writes a local file");
    const auto file = AudioFilterSharing::readFile(url, error);
    require(file && file->definition() == original.definition(), "exported filter files round-trip");
    require(!AudioFilterSharing::readFile(QUrl(QStringLiteral("https://example.com/filter.json")), error),
        "the file importer cannot fetch remote files");

    auto forbidden = original;
    forbidden.chain = QStringLiteral("volume=1[output];amovie=secret");
    require(!AudioFilterSharing::decode(AudioFilterSharing::encode(forbidden), error)
            && !AudioFilterSharing::fromShareCode(AudioFilterSharing::shareCode(forbidden), error),
        "both file content and codes must reject unsafe filter graphs");
    auto excessiveBoost = original;
    excessiveBoost.chain = QStringLiteral("volume=16,volume=16");
    require(!AudioFilterSharing::decode(AudioFilterSharing::encode(excessiveBoost), error)
            && !AudioFilterSharing::fromShareCode(AudioFilterSharing::shareCode(excessiveBoost), error),
        "file and share code imports enforce the gain budget");
    // The public catalog: entries are revalidated and checked against their published hash.
    const auto catalogEntry = [](const Filter& filter, const QString& slug, bool tamper = false) {
        const AudioChainFile::ChainFile file { slug, QStringLiteral("night"), filter };
        auto object = QJsonDocument::fromJson(AudioChainFile::canonical(file)).object();
        object.insert(QStringLiteral("sha256"),
            QString::fromLatin1(
                QCryptographicHash::hash(AudioChainFile::canonical(file), QCryptographicHash::Sha256).toHex()));
        object.insert(QStringLiteral("requires"), QJsonArray { QStringLiteral("ignored") });
        if (tamper)
            object.insert(QStringLiteral("chain"), QStringLiteral("volume=volume=2"));
        return object;
    };
    auto unsafe = QJsonObject { { QStringLiteral("format"), 1 }, { QStringLiteral("slug"), QStringLiteral("unsafe") },
        { QStringLiteral("use"), QStringLiteral("other") }, { QStringLiteral("licence"), QStringLiteral("CC0-1.0") },
        { QStringLiteral("name"), QStringLiteral("Unsafe") }, { QStringLiteral("chain"), forbidden.chain },
        { QStringLiteral("sha256"), QString(64, u'0') } };
    const auto catalog
        = QJsonDocument(QJsonObject { { QStringLiteral("format"), 1 },
                            { QStringLiteral("chains"),
                                QJsonArray { catalogEntry(original, QStringLiteral("shared-one")),
                                    catalogEntry(original, QStringLiteral("tampered"), true), unsafe } } })
              .toJson();
    const auto entries = FilterCatalog::decode(catalog, error);
    require(entries.size() == 1 && entries.first().toMap().value(QStringLiteral("slug")) == QStringLiteral("shared-one")
            && entries.first().toMap().value(QStringLiteral("chain")) == original.chain && error.contains(u'2'),
        "the catalog keeps only entries that validate and match their published hash");
    require(entries.first().toMap().value(QStringLiteral("libraryId"))
                == FilterCatalog::libraryId(QStringLiteral("shared-one"))
            && FilterCatalog::libraryId(QStringLiteral("shared-one")) != FilterCatalog::libraryId(QStringLiteral("x-y"))
            && !QUuid::fromString(FilterCatalog::libraryId(QStringLiteral("shared-one"))).isNull(),
        "catalog chains get a stable library id per slug");
    require(FilterCatalog::decode(QByteArray(1024 * 1024 + 1, 'X'), error).isEmpty() && !error.isEmpty(),
        "oversized catalog payloads must be rejected");
    require(FilterCatalog::indexUrl()
            == QUrl(QStringLiteral("https://spool-player.github.io/spool-audio-chains/index.json")),
        "the catalog URL is fixed");
    return 0;
}
