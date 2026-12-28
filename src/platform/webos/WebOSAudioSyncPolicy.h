#pragma once

#include <QString>

namespace Spool::AudioSyncPolicy {

// HDMI can announce no more than this, and a longer latency from a control
// means that it holds something else.
inline constexpr int MaximumLatencyMs = 500;

struct RouteLatencies {
    int displayMs;
    int outputMs;
};

QString normalizedOutputKey(const QString& output);
QString outputDisplayName(const QString& output);
QString delayStorageKey(const QString& output);
RouteLatencies resolveRouteLatencies(const QString& output, int displayMs, int outputMs, int firmwareMediaMs = -1);
int automaticBaseDelayMs(const QString& output, int displayLatencyMs, int outputLatencyMs);

}
