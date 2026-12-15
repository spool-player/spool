#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>

#include <atomic>
#include <cstdint>

namespace Spool {

class WebOSAudioRoute final : public QObject {
    Q_OBJECT

public:
    explicit WebOSAudioRoute(QObject *parent = nullptr);
    ~WebOSAudioRoute() override;

    void acceptServicePayload(const QByteArray& payload);

signals:
    void routeChanged(const QString& output, int displayLatencyMs, int outputLatencyMs);

private:
    // Counts routes as Luna reports them, so a superseded one is not applied.
    std::atomic_uint64_t m_generation { 0 };
};

} // namespace Spool
