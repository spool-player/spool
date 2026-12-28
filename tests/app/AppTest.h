#pragma once

#include "../player/AudioSession.h"
#include "TestMain.h"

#include <QGuiApplication>
#include <QTemporaryDir>

#include <clocale>

namespace SpoolTests {

template <void (*cases)(QGuiApplication&)> int runAppTest(int argc, char **argv)
{
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
#endif
    QGuiApplication application(argc, argv);
    std::setlocale(LC_NUMERIC, "C"); // mpv refuses any other.
    cases(application);
    return 0;
}

// The session is copied before a case sets its own item and start position.
template <int seconds> const Spool::PlaybackSession& silentAudio()
{
    static const QTemporaryDir directory;
    require(directory.isValid(), "silent audio directory");
    static const auto session = audioSession(directory.path(), QStringLiteral("silent"), seconds);
    return session;
}

} // namespace SpoolTests
