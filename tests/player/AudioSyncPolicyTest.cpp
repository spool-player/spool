#include "platform/webos/WebOSAudioSyncPolicy.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QDebug>

#include <cstdlib>

using namespace Spool;

namespace {

using SpoolTests::require;

}

SPOOL_TEST_MAIN("audio-sync-policy")
{
    QCoreApplication app(argc, argv);

    require(AudioSyncPolicy::normalizedOutputKey(QStringLiteral(" External ARC! ")) == QStringLiteral("external_arc"),
        "output key normalization failed");
    require(AudioSyncPolicy::delayStorageKey(QStringLiteral("bt_soundbar"))
            == QStringLiteral("settings/webosAudioDelayMs/bt_soundbar"),
        "per-output storage key was incorrect");
    require(AudioSyncPolicy::outputDisplayName(QStringLiteral("external_arc")) == QStringLiteral("ARC / eARC"),
        "ARC display name was incorrect");
    require(AudioSyncPolicy::automaticBaseDelayMs(QStringLiteral("external_arc"), 150, 53) == 97,
        "ARC automatic delay was incorrect");
    require(AudioSyncPolicy::automaticBaseDelayMs(QStringLiteral("tv_speaker"), 150, 74) == 76,
        "TV speaker automatic delay was incorrect");
    require(AudioSyncPolicy::automaticBaseDelayMs(QStringLiteral("bt_soundbar"), 150, 42) == 20,
        "Bluetooth must use the calibrated end-to-end delay");
    require(AudioSyncPolicy::automaticBaseDelayMs(QStringLiteral("external_arc"), -1, -1) == 97,
        "ARC fallback delay was incorrect");
    const auto inactiveArc = AudioSyncPolicy::resolveRouteLatencies(QStringLiteral("external_arc"), 0, 0);
    require(inactiveArc.displayMs == 150 && inactiveArc.outputMs == 53,
        "Zero-filled ARC readings need the calibrated fallback");
    const auto headphones = AudioSyncPolicy::resolveRouteLatencies(QStringLiteral("headphone"), 0, 0, 60);
    require(headphones.displayMs == 150 && headphones.outputMs == 60,
        "Firmware output latency should be used when available");
    for (const QString& route : { QStringLiteral("external_arc"), QStringLiteral("tv_speaker") }) {
        require(AudioSyncPolicy::resolveRouteLatencies(route, 150, 0, 100).outputMs == 100,
            "device firmware takes precedence over route calibration");
        require(AudioSyncPolicy::resolveRouteLatencies(route, 150, 80, 100).outputMs == 80,
            "measured route output takes precedence over firmware");
        require(AudioSyncPolicy::resolveRouteLatencies(route, 150, 0, 3000).outputMs
                == AudioSyncPolicy::resolveRouteLatencies(route, 150, 0, -1).outputMs,
            "out-of-range firmware falls back to route calibration");
    }
    require(AudioSyncPolicy::automaticBaseDelayMs(QStringLiteral("tv_speaker"), 48000, 74) == 76,
        "an implausible display latency must not delay the audio");
    require(AudioSyncPolicy::automaticBaseDelayMs(QStringLiteral("external_arc"), 150, 48000) == 97,
        "an implausible output latency falls back to route calibration");
    require(AudioSyncPolicy::resolveRouteLatencies(QStringLiteral("headphone"), 150, 501, 60).outputMs == 60,
        "firmware takes the place of an implausible output latency");
    require(AudioSyncPolicy::automaticBaseDelayMs(QStringLiteral("headphone"), 150, 48000) == 0,
        "an unknown output latency leaves the audio alone");
    require(AudioSyncPolicy::automaticBaseDelayMs(QStringLiteral("external_arc"), 150, 500) == -350,
        "the longest latency HDMI can announce is still believed");
    require(AudioSyncPolicy::resolveRouteLatencies(QStringLiteral("unknown"), 150, 0, 3000).outputMs == 0,
        "invalid firmware cannot invent a measured latency for unknown routes");

    return EXIT_SUCCESS;
}
