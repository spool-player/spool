#include "player/AudioFilters.h"
#include "app/AudioChainFile.h"
#include "app/AudioFilterSharing.h"
#include "app/FilterCatalog.h"
#include "player/MpvOptionProfile.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <QTemporaryDir>
#include <QUrl>
#include <QUuid>

using namespace Spool;
using namespace Spool::AudioFilters;
using SpoolTests::require;

static Profile profileWith(QList<Filter> filters, bool enabled = true)
{
    Profile profile;
    for (const auto& filter : filters)
        profile.defaultStack.entries.append({ filter.id, enabled });
    profile.filters = std::move(filters);
    return profile;
}

SPOOL_TEST_MAIN("audio-filters")
{
    QCoreApplication app(argc, argv);
    const auto initial = defaults();
    const auto standardId = QString::fromLatin1(NightModeId);
    const auto speakerId = QString::fromLatin1(SpeakerEqId);
    require(validateProfile(initial).isEmpty() && initial.filters.size() == 6 && initial.find(standardId)->starred
            && activeChain(initial).isEmpty() && composeStack(initial).graph(QStringLiteral("stereo")).isEmpty(),
        "defaults must validate and bypass audio");

    QString error;
    const auto legacy = QJsonDocument(
        QJsonObject { { QStringLiteral("format"), 1 },
            { QStringLiteral("filters"),
                QJsonArray { QJsonObject { { QStringLiteral("id"), standardId },
                    { QStringLiteral("name"), QStringLiteral("Night mode") },
                    { QStringLiteral("description"), QString() }, { QStringLiteral("author"), QString() },
                    { QStringLiteral("version"), QStringLiteral("1") }, { QStringLiteral("tags"), QJsonArray {} },
                    { QStringLiteral("starred"), true }, { QStringLiteral("enabled"), true },
                    { QStringLiteral("chain"), QStringLiteral("volume=0.5") },
                    { QStringLiteral("finalizer"), QStringLiteral("alimiter=level=0") } } } } })
                            .toJson(QJsonDocument::Compact);
    const auto migrated = decodeProfile(QString::fromUtf8(legacy), error);
    require(migrated && migrated->defaultStack.entries.size() == 1 && migrated->defaultStack.entries.first().enabled
            && activeChain(*migrated).contains(QStringLiteral(",volume=0.5,alimiter=level=0,")),
        "v1 migration must keep the user's enabled definition and order");
    const auto decoded = decodeProfile(encodeProfile(*migrated), error);
    require(decoded && encodeProfile(*decoded) == encodeProfile(*migrated), "the store must round-trip exactly");

    auto previousPresets = defaults();
    previousPresets.filters[1].version = QStringLiteral("2");
    previousPresets.filters[1].chain = QStringLiteral(
        "acompressor=threshold=0.08:ratio=2.7:attack=7:release=420:makeup=1.35:detection=peak:link=maximum");
    const auto updatedPresets = decodeProfile(encodeProfile(previousPresets), error);
    require(updatedPresets && updatedPresets->find(standardId)->chain == initial.find(standardId)->chain,
        "stock night presets are retuned even when already saved");
    const auto standardSteps = chainSteps(initial.find(standardId)->chain);
    previousPresets.filters[1].chain = standardSteps.first();
    const auto previousTuning = decodeProfile(encodeProfile(previousPresets), error);
    require(previousTuning && previousTuning->find(standardId)->chain == initial.find(standardId)->chain,
        "makeup gain is added to the recently saved stock processing");
    previousPresets.filters[1].chain += QStringLiteral(",volume=0.5");
    const auto customPresets = decodeProfile(encodeProfile(previousPresets), error);
    require(customPresets && customPresets->find(standardId)->chain == previousPresets.find(standardId)->chain,
        "updating a stock preset does not replace customized processing");

    auto devices = defaults(true);
    devices.outputs.insert(
        QStringLiteral("pulse/headphones"), { QStringLiteral("Headphones"), { { speakerId, true } } });
    devices.outputs.insert(QStringLiteral("pulse/usb"), { QStringLiteral("USB audio"), {} });
    require(activeChain(devices, QStringLiteral("pulse/headphones")).contains(devices.find(speakerId)->chain)
            && activeChain(devices, QStringLiteral("pulse/usb")).isEmpty()
            && activeChain(devices, QStringLiteral("unrecognized")) == activeChain(devices)
            && activeChain(devices).contains(devices.find(standardId)->chain),
        "live route lookups must distinguish an override, explicit bypass, and default fallback");
    devices.outputs.insert(QStringLiteral("pipewire/dock"), { QStringLiteral("Dock"), { { speakerId, true } } });
    devices.outputs.insert(QStringLiteral("pipewire/usb"), { QStringLiteral("USB audio"), { { speakerId, true } } });
    const auto migratedDevices = decodeProfile(encodeProfile(devices), error);
    require(migratedDevices && !migratedDevices->outputs.contains(QStringLiteral("pipewire/dock"))
            && activeChain(*migratedDevices, QStringLiteral("pulse/dock")).contains(devices.find(speakerId)->chain),
        "a saved PipeWire override must work both before and during playback");
    require(!migratedDevices->outputs.contains(QStringLiteral("pipewire/usb"))
            && activeChain(*migratedDevices, QStringLiteral("pipewire/usb")).isEmpty(),
        "alias conflicts retain the existing Pulse override, including explicit bypass");
    const auto graph = composeStack(devices, QStringLiteral("pulse/headphones"));
    require(graph.graph(QStringLiteral("fl-fr-bc")).contains(QStringLiteral(",aresample=ochl=FL+FR+BC:"))
            && graph.graph(QStringLiteral("6.1(top)"))
                .contains(QStringLiteral(",aresample=ochl=FL+FR+FC+LFE+BL+BR+TC:"))
            && graph.graph(QStringLiteral("unknown2")) == graph.graph(),
        "convert known mpv speaker maps and leave positional audio to the AO");
    devices.defaultStack.entries.swapItemsAt(0, 1);
    require(chainSteps(activeChain(devices)).at(1) == chainSteps(devices.find(speakerId)->chain).first(),
        "moving chains changes execution order");
    devices.defaultStack.entries[1].enabled = false;
    require(
        !activeChain(devices).contains(devices.find(standardId)->chain), "disabling an entry removes all of its steps");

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
    auto filter = initial.filters.first();
    filter.finalizer = QStringLiteral("amovie=secret");
    require(!decodeProfile(encodeProfile(profileWith({ filter }, false)), error),
        "profile must reject injection in a disabled finalizer");
    require(!decodeProfile(encodeProfile(profileWith({ filter, filter })), error), "duplicate ID must be invalid");
    QList<Filter> tooManySteps;
    filter.chain = excessive.sliced(16).join(u',');
    filter.finalizer.clear();
    for (int i = 0; i < 2; ++i) {
        filter.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        tooManySteps.append(filter);
    }
    require(!validateProfile(profileWith(tooManySteps)).isEmpty(), "active chain step limit must hold");

    auto first = tooManySteps.first();
    auto second = tooManySteps.last();
    first.chain = QStringLiteral("volume=16");
    second.chain = QStringLiteral("volume=16");
    require(validateProfile(profileWith({ first })).isEmpty() && validateProfile(profileWith({ second })).isEmpty()
            && !decodeProfile(encodeProfile(profileWith({ first, second })), error),
        "individually valid filters share the active gain budget");
    first.finalizer = second.chain;
    require(!decodeProfile(encodeProfile(profileWith({ first }, false)), error),
        "disabled definitions share the main and finalizer budget");
    first.finalizer.clear();
    first.chain = QStringList(4, speech).join(u',');
    second.chain = QStringLiteral("volume=1");
    second.finalizer = speech;
    require(validateProfile(profileWith({ first })).isEmpty() && validateProfile(profileWith({ second })).isEmpty()
            && !validateProfile(profileWith({ first, second })).isEmpty(),
        "the active speech budget includes finalizers from other filters");
    QList<Filter> hostileSpeech;
    for (int i = 0; i < 4; ++i) {
        second.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        second.chain = QStringList(32, speech).join(u',');
        second.finalizer.clear();
        hostileSpeech.append(second);
    }
    require(!decodeProfile(encodeProfile(profileWith(hostileSpeech)), error), "reject the 128-step hostile profile");
    first.name = QStringLiteral("Room\u202E audio");
    require(!Filter::fromDefinition(first.definition(), error), "reject names containing bidi overrides");

    const auto original = *initial.find(standardId);
    const auto code = AudioFilterSharing::shareCode(original);
    for (const QString& text : { code, QStringLiteral("spool://audio-filter/") + code }) {
        const auto shared = AudioFilterSharing::fromShareCode(text, error);
        require(shared && shared->definition() == original.definition() && shared->id.isEmpty() && !shared->starred,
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
#ifndef Q_OS_WIN
    {
        const QUrl uncUrl
            = QUrl::fromLocalFile(QStringLiteral("/") + directory.filePath(QStringLiteral("unc.spoolfilter")));
        require(!uncUrl.host().isEmpty(), "UNC test URL carries a host");
        require(
            AudioFilterSharing::writeFile(uncUrl, original).isEmpty(), "filter export writes a user-selected UNC file");
        const auto uncFile = AudioFilterSharing::readFile(uncUrl, error);
        require(uncFile && uncFile->definition() == original.definition(), "user-selected UNC filter files round-trip");
    }
#endif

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
#ifdef TEST_SOURCE_DIR
    {
        QFile manifestFile(QStringLiteral(TEST_SOURCE_DIR "/tools/manifests/ffmpeg-capabilities.json"));
        require(manifestFile.open(QIODevice::ReadOnly), "open FFmpeg capability manifest");
        const auto manifest = QJsonDocument::fromJson(manifestFile.readAll()).object();
        QSet<QString> webosFilters;
        for (const auto& entry : manifest.value(QStringLiteral("filters")).toArray())
            webosFilters.insert(entry.toString());
        const auto webosPlatform
            = manifest.value(QStringLiteral("platforms")).toObject().value(QStringLiteral("webos")).toObject();
        for (const auto& entry : webosPlatform.value(QStringLiteral("filters")).toArray())
            webosFilters.insert(entry.toString());

        const auto checkGraphFilters = [&](const QString& graphText, const char *context) {
            for (const QString& step : chainSteps(graphText)) {
                const qsizetype eq = step.indexOf(u'=');
                const QString name = eq < 0 ? step : step.left(eq);
                require(webosFilters.contains(name),
                    QStringLiteral("%1 uses filter '%2' missing from webOS FFmpeg capability manifest")
                        .arg(QLatin1String(context), name)
                        .toUtf8()
                        .constData());
            }
        };

        for (const auto& builtIn : initial.filters) {
            auto single = initial;
            single.defaultStack.entries = { { builtIn.id, true } };
            checkGraphFilters(composeStack(single).graph(QStringLiteral("stereo")), "built-in webOS preset");
        }
        checkGraphFilters(composeStack(defaults(true)).graph(QStringLiteral("stereo")), "migrated legacy night stack");
        // Verify every user-editable filter accepted by validateChain() is in the webOS manifest.
        for (const auto *sample : { "dialoguenhance", "acompressor", "highpass", "lowpass", "bandpass", "bandreject",
                 "allpass", "equalizer", "bass", "treble", "lowshelf", "highshelf", "aexciter", "speechnorm",
                 "alimiter", "volume=1", "pan=stereo|FL=FL|FR=FR",
                 "mcompand=args='0.018,0.55 5 -80/-80,0/-10 320|0.024,0.5 5 -80/-80,0/-12 0'" }) {
            const QString chain = QLatin1String(sample);
            require(validateChain(chain).isEmpty(), sample);
            checkGraphFilters(ActiveChain { chain, {} }.graph(QStringLiteral("stereo")), "accepted audio filter");
        }
    }
#endif
    require(FilterCatalog::indexUrl()
            == QUrl(QStringLiteral("https://spool-player.github.io/spool-audio-chains/index.json")),
        "the catalog URL is fixed");
    return 0;
}
