#include "common/FontFallbackWarmup.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QDir>
#include <QEventLoop>
#include <QFont>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QLocale>
#include <QRawFont>
#include <QTime>
#include <QTimer>
#include <QtGui/private/qfontdatabase_p.h>

#include <cstdlib>
#include <iostream>

namespace {

using SpoolTests::require;

int unpopulatedFamilies()
{
    QFontDatabasePrivate *database = QFontDatabasePrivate::ensureFontDatabase();
    int count = 0;
    for (int index = 0; index < database->count; ++index)
        count += database->families[index]->populated ? 0 : 1;
    return count;
}

// What the first fallback lookup does on the calling thread: populate every
// family that is not yet. Returns how many it populated. A family the
// platform cannot populate stays unpopulated and costs no font face.
int populateRemainingFamilies()
{
    QFontDatabasePrivate *database = QFontDatabasePrivate::ensureFontDatabase();
    int populated = 0;
    for (int index = 0; index < database->count; ++index) {
        QtFontFamily *family = database->families[index];
        if (!family->populated && family->ensurePopulated())
            ++populated;
    }
    return populated;
}

} // namespace

SPOOL_TEST_MAIN("font-fallback-warmup")
{
    // The native Windows platform uses the DirectWrite font database, whose
    // lazily populated families are what the warm-up exists for; offscreen
    // would substitute FreeType there. Fontconfig populates every family at
    // startup, so elsewhere the population checks hold trivially.
#if defined(Q_OS_WIN)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("windows"));
#elif !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
#endif
    QGuiApplication app(argc, argv);

    const QDir fonts(SpoolTests::fixturePath("qml/fonts"));
    for (const QString& file : fonts.entryList({ QStringLiteral("*.ttf"), QStringLiteral("*.otf") }, QDir::Files))
        require(QFontDatabase::addApplicationFont(fonts.filePath(file)) >= 0, "bundled font did not register");

    // PlayerSeekBar's duration label, in the en_US CLDR short time format the
    // app formats with. The warm-up's sample must carry every character of it
    // the bundled UI font lacks, or the GUI thread still meets the first
    // fallback itself.
    const QString seekBarText = QStringLiteral("1:30  ·  Ends at ")
        + QLocale(QStringLiteral("en_US")).toString(QTime(14, 30), QLocale::ShortFormat);
    QFont seekBarFont(QStringLiteral("PT Root UI VF"));
    seekBarFont.setPixelSize(22);
    seekBarFont.setWeight(QFont::Medium);
    const QRawFont primary = QRawFont::fromFont(seekBarFont);
    require(primary.familyName() == QStringLiteral("PT Root UI VF"), "seek bar font did not resolve to PT Root UI VF");
    const QString sample = Spool::FontFallbackWarmup::fallbackSample();
    for (const QChar character : seekBarText) {
        if (!primary.supportsCharacter(character))
            require(sample.contains(character), "warm-up sample misses a seek bar character the UI font lacks");
    }

    std::cout << "font-fallback-warmup: " << unpopulatedFamilies() << " families unpopulated before the warm-up\n";
    Spool::FontFallbackWarmup warmup;
    bool finished = false;
    bool interrupted = true;
    int visited = 0;
    QEventLoop loop;
    QObject::connect(&warmup, &Spool::FontFallbackWarmup::finished, &loop,
        [&](int populated, qint64 elapsedMs, bool wasInterrupted) {
            finished = true;
            interrupted = wasInterrupted;
            visited = populated;
            std::cout << "font-fallback-warmup: visited " << populated << " families in " << elapsedMs << " ms\n";
            loop.quit();
        });
    QTimer::singleShot(120000, &loop, &QEventLoop::quit);
    warmup.start({ QStringLiteral("PT Root UI VF"), QStringLiteral("Atkinson Hyperlegible") });
    loop.exec();
    require(finished, "font fallback warm-up did not finish within 120 s");
    require(!interrupted && visited > 0, "font fallback warm-up stopped before visiting every family");
    // The regression: any family still to populate is one the seek bar's first
    // fallback lookup would populate on the GUI thread.
    require(populateRemainingFamilies() == 0, "font fallback warm-up left families for the GUI thread to populate");
    return EXIT_SUCCESS;
}
