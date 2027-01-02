#include "player/AndroidWindowSize.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QGuiApplication>

#include <memory>

using Spool::AndroidWindowSize;
using SpoolTests::require;

SPOOL_TEST_MAIN("android-window-size")
{
    require(AndroidWindowSize::inPixels({ 400, 800 }, 2.5) == "1000x2000", "a window is counted in panel pixels");
    require(AndroidWindowSize::inPixels({ 411, 914 }, 2.625) == "1079x2399", "and in whole ones");
    require(AndroidWindowSize::inPixels({ 800, 0 }, 2.5).isEmpty(), "a window without a size has no pixels");

    // A phone or television decides the size of a window and its scale itself.
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
    qputenv("QT_SCALE_FACTOR", "2.5");
    QGuiApplication app(argc, argv);
    QWindow window;
    window.resize(400, 800);
    window.show();

    QList<QByteArray> told;
    auto size = std::make_unique<AndroidWindowSize>(window, [&](const QByteArray& pixels) { told.append(pixels); });
    require(told == QList<QByteArray> { "1000x2000" }, "mpv starts with the window in the panel's pixels");

    const auto become = [&](int width, int height) {
        window.resize(width, height);
        QCoreApplication::processEvents();
    };
    become(800, 400);
    require(
        told == QList<QByteArray> { "1000x2000", "2000x1000" }, "a turned phone is told once, never with one old side");
    become(800, 400);
    require(told.size() == 2, "a size mpv already has is not told again");
    become(800, 0);
    require(told.size() == 2, "a window without a size is not told");
    become(400, 400);
    require(told.last() == "1000x1000", "a shared screen is told");

    size.reset();
    become(400, 800);
    require(told.size() == 3, "nothing is told once direct output has ended");
#endif
    return EXIT_SUCCESS;
}
