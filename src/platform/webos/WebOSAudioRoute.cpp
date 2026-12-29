#include "platform/webos/WebOSAudioRoute.h"
#include "platform/webos/WebOSAudioSyncPolicy.h"

#include <QDebug>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <QXmlStreamReader>

extern "C" {
#include <alsa/asoundlib.h>
}

namespace Spool {

namespace {
    struct LatencySnapshot {
        int displayLatencyMs = -1;
        int outputLatencyMs = -1;
    };

    // Finds a control by its name alone: its number, and possibly its
    // interface, depend on the model and the firmware.
    bool findControl(snd_ctl_t *control, const char *name, snd_ctl_elem_id_t *id)
    {
        snd_ctl_elem_list_t *list = nullptr;
        snd_ctl_elem_list_alloca(&list);
        if (snd_ctl_elem_list(control, list) < 0)
            return false;
        if (snd_ctl_elem_list_alloc_space(list, snd_ctl_elem_list_get_count(list)) < 0)
            return false;
        bool found = false;
        if (snd_ctl_elem_list(control, list) >= 0) {
            const unsigned int used = snd_ctl_elem_list_get_used(list);
            for (unsigned int i = 0; i < used && !found; ++i) {
                found = qstrcmp(snd_ctl_elem_list_get_name(list, i), name) == 0;
                if (found)
                    snd_ctl_elem_list_get_id(list, i, id);
            }
        }
        snd_ctl_elem_list_free_space(list);
        return found;
    }

    int readLastInteger(snd_ctl_t *control, const char *name)
    {
        snd_ctl_elem_id_t *id = nullptr;
        snd_ctl_elem_info_t *info = nullptr;
        snd_ctl_elem_value_t *value = nullptr;
        snd_ctl_elem_id_alloca(&id);
        snd_ctl_elem_info_alloca(&info);
        snd_ctl_elem_value_alloca(&value);
        if (!findControl(control, name, id))
            return -1;
        snd_ctl_elem_info_set_id(info, id);
        if (snd_ctl_elem_info(control, info) < 0)
            return -1;
        snd_ctl_elem_value_set_id(value, id);
        if (snd_ctl_elem_read(control, value) < 0)
            return -1;
        const unsigned int count = snd_ctl_elem_info_get_count(info);
        return count == 0 ? -1 : static_cast<int>(snd_ctl_elem_value_get_integer(value, count - 1));
    }

    int firmwareMediaLatency(const QString& output)
    {
        static constexpr const char *paths[] = {
            "/etc/palm/audiooutputd-hwdata/delay/inOutDelayExt.xml",
            "/etc/palm/audiooutputd-hwdata/delay/inOutDelayExt_OLED.xml",
        };
        for (const char *path : paths) {
            QFile file(QString::fromLatin1(path));
            if (!file.open(QIODevice::ReadOnly))
                continue;
            QXmlStreamReader xml(&file);
            bool matchedOutput = false;
            while (!xml.atEnd()) {
                if (xml.readNext() != QXmlStreamReader::StartElement)
                    continue;
                const auto tag = xml.name();
                if (tag.startsWith(QLatin1String("soundOutput"))) {
                    matchedOutput = xml.readElementText().trimmed() == output;
                } else if (matchedOutput && tag.startsWith(QLatin1String("MEDIA_24P")) && tag.size() == 10) {
                    bool ok = false;
                    const int value = xml.readElementText().toInt(&ok);
                    if (ok && value >= 0 && value <= 2000)
                        return value;
                }
            }
        }
        return -1;
    }

    LatencySnapshot readLatency(const QString& output)
    {
        LatencySnapshot snapshot;
        snd_ctl_t *control = nullptr;
        const int result = snd_ctl_open(&control, "hw:0", 0);
        if (result < 0) {
            qWarning() << "webOS audio route: snd_ctl_open failed" << snd_strerror(result);
        } else {
            snapshot.displayLatencyMs = readLastInteger(control, "Adec Lipsync Offset");
            snapshot.outputLatencyMs = readLastInteger(control, "Audio Latency Time");
            snd_ctl_close(control);
        }
        const bool measured
            = snapshot.outputLatencyMs > 0 && snapshot.outputLatencyMs <= AudioSyncPolicy::MaximumLatencyMs;
        const int firmwareMs = measured ? -1 : firmwareMediaLatency(output);
        const auto resolved = AudioSyncPolicy::resolveRouteLatencies(
            output, snapshot.displayLatencyMs, snapshot.outputLatencyMs, firmwareMs);
        qInfo() << "webOS audio latency" << output << "controls" << snapshot.displayLatencyMs
                << snapshot.outputLatencyMs << "firmware media" << firmwareMs << "resolved" << resolved.displayMs
                << resolved.outputMs;
        return { resolved.displayMs, resolved.outputMs };
    }
} // namespace

WebOSAudioRoute::WebOSAudioRoute(QObject *parent)
    : QObject(parent)
{
}

WebOSAudioRoute::~WebOSAudioRoute() = default;

// Luna delivers this on its own thread. The route is handed to the owner's
// thread as a queued call, so nothing has to poll for it.
void WebOSAudioRoute::acceptServicePayload(const QByteArray& payload)
{
    const QJsonDocument document = QJsonDocument::fromJson(payload);
    const QString output
        = document.isObject() ? document.object().value(QStringLiteral("soundOutput")).toString() : QString();
    if (output.isEmpty()) {
        qWarning() << "webOS audio route: invalid service payload";
        return;
    }
    const LatencySnapshot latency = readLatency(output);
    const std::uint64_t generation = ++m_generation;
    QMetaObject::invokeMethod(
        this,
        [this, output, latency, generation] {
            // A newer route has queued its own delivery behind this one.
            if (m_generation.load() != generation)
                return;
            emit routeChanged(output, latency.displayLatencyMs, latency.outputLatencyMs);
            QTimer::singleShot(250, this, [this, output, generation] {
                if (m_generation.load() != generation)
                    return;
                const LatencySnapshot settled = readLatency(output);
                qInfo() << "webOS audio route settled" << output << settled.displayLatencyMs << settled.outputLatencyMs;
                emit routeChanged(output, settled.displayLatencyMs, settled.outputLatencyMs);
            });
        },
        Qt::QueuedConnection);
}

} // namespace Spool
