#include "AudioFilterSharing.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QUrl>
#include <algorithm>
#include <cmath>

namespace Spool::AudioFilterSharing {
namespace {
    constexpr qsizetype MaximumBytes = 8192;
    constexpr qsizetype MaximumPresetBytes = 128 * 1024;
    const QString Prefix = QStringLiteral("spool-af1-");
    const QString Link = QStringLiteral("spool://audio-filter/");

    QString message(const char *source)
    {
        return QCoreApplication::translate("AudioFilterSharing", source);
    }

    QString filePath(const QUrl& url)
    {
#if defined(Q_OS_ANDROID)
        if (url.scheme() == QLatin1String("content"))
            return url.toString(QUrl::FullyEncoded);
#endif
        return url.isLocalFile() && url.userInfo().isEmpty() && url.port() == -1 ? url.toLocalFile() : QString();
    }

    QString number(double value)
    {
        QString result = QString::number(value, 'f', 6);
        while (result.endsWith(u'0'))
            result.chop(1);
        if (result.endsWith(u'.'))
            result.chop(1);
        return result;
    }

    double gain(double db)
    {
        return std::pow(10., db / 20.);
    }

    void addGain(QStringList& chain, const QJsonObject& plugin, const char *key)
    {
        const double db = plugin.value(QLatin1String(key)).toDouble();
        if (db != 0)
            chain.append(QStringLiteral("volume=") + number(gain(db)));
    }

    QStringList equalizer(const QJsonObject& plugin, QStringList& notes)
    {
        QStringList steps;
        const auto mode = plugin.value(QStringLiteral("mode")).toString(QStringLiteral("IIR"));
        if (mode != QLatin1String("IIR"))
            notes.append(message("Equalizer mode %1 is approximated by IIR biquads.").arg(mode));
        if (plugin.value(QStringLiteral("balance")).toDouble() != 0
            || plugin.value(QStringLiteral("pitch-left")).toDouble() != 0
            || plugin.value(QStringLiteral("pitch-right")).toDouble() != 0)
            notes.append(message("Equalizer balance and frequency pitch offsets were skipped."));

        const bool split = plugin.value(QStringLiteral("split-channels")).toBool();
        const int bands = std::clamp(plugin.value(QStringLiteral("num-bands")).toInt(), 0, 32);
        if (bands == 0 || plugin.value(QStringLiteral("num-bands")).toInt() > bands)
            notes.append(message("Equalizer band count is missing, invalid or greater than 32."));
        const QHash<QString, QString> types {
            { QStringLiteral("bell"), QStringLiteral("equalizer") },
            { QStringLiteral("hishelf"), QStringLiteral("highshelf") },
            { QStringLiteral("highshelf"), QStringLiteral("highshelf") },
            { QStringLiteral("loshelf"), QStringLiteral("lowshelf") },
            { QStringLiteral("lowshelf"), QStringLiteral("lowshelf") },
            { QStringLiteral("hipass"), QStringLiteral("highpass") },
            { QStringLiteral("highpass"), QStringLiteral("highpass") },
            { QStringLiteral("lopass"), QStringLiteral("lowpass") },
            { QStringLiteral("lowpass"), QStringLiteral("lowpass") },
            { QStringLiteral("bandpass"), QStringLiteral("bandpass") },
            { QStringLiteral("notch"), QStringLiteral("bandreject") },
            { QStringLiteral("allpass"), QStringLiteral("allpass") },
        };
        const auto addBands = [&](const QString& side, const QString& channel) {
            const auto entries = plugin.value(side).toObject();
            const bool solo = std::any_of(entries.constBegin(), entries.constEnd(),
                [](const auto& entry) { return entry.toObject().value(QStringLiteral("solo")).toBool(); });
            for (int i = 0; i < bands; ++i) {
                const QString key = QStringLiteral("band%1").arg(i);
                const auto band = entries.value(key).toObject();
                const auto label = message("Equalizer %1 %2").arg(side, key);
                const auto type = band.value(QStringLiteral("type")).toString().toLower().remove(u'-').remove(u' ');
                if (type == QLatin1String("off") || band.value(QStringLiteral("mute")).toBool()
                    || (solo && !band.value(QStringLiteral("solo")).toBool()))
                    continue;
                const auto filter = types.value(type);
                if (filter.isEmpty()) {
                    notes.append(message("%1 has an unsupported or missing type.").arg(label));
                    continue;
                }
                if (band.value(QStringLiteral("mode")).toString() != QLatin1String("APO (DR)")
                    || band.value(QStringLiteral("slope")).toString(QStringLiteral("x1")) != QLatin1String("x1"))
                    notes.append(message("%1 mode or slope is approximated by one APO-style biquad.").arg(label));
                const double frequency = band.value(QStringLiteral("frequency")).toDouble();
                const double db = band.value(QStringLiteral("gain")).toDouble();
                const double width = band.value(QStringLiteral("width")).toDouble();
                const double q = band.value(QStringLiteral("q")).toDouble();
                if (frequency < 1 || frequency > 24000 || (q <= 0 && width <= 0)) {
                    notes.append(message("%1 has an invalid frequency or bandwidth and was skipped.").arg(label));
                    continue;
                }
                // APO DR uses Q and clamps it at 0.1. For width-only presets,
                // convert octave bandwidth to the equivalent analog Q.
                const double effectiveQ = q > 0 ? std::max(0.1, q) : 1 / (2 * std::sinh(std::log(2.) * width / 2));
                if (q <= 0)
                    notes.append(message("%1 octave bandwidth was converted to analog Q.").arg(label));
                QString step = filter + QStringLiteral("=f=%1:t=q:w=%2").arg(number(frequency), number(effectiveQ));
                if (type == QLatin1String("bell") || filter.endsWith(QLatin1String("shelf")))
                    step += QStringLiteral(":g=") + number(db);
                else if (db != 0)
                    notes.append(message("%1 gain on a pass or notch filter was skipped.").arg(label));
                if (!channel.isEmpty())
                    step += QStringLiteral(":c=") + channel;
                steps.append(std::move(step));
            }
        };
        addBands(QStringLiteral("left"), split ? QStringLiteral("FL") : QString());
        if (split)
            addBands(QStringLiteral("right"), QStringLiteral("FR"));
        return steps;
    }
}

QByteArray encode(const AudioFilters::Filter& filter)
{
    return QJsonDocument(
        QJsonObject { { QStringLiteral("format"), 1 }, { QStringLiteral("filter"), filter.definition() } })
        .toJson(QJsonDocument::Compact);
}

std::optional<AudioFilters::Filter> decode(const QByteArray& json, QString& error)
{
    if (json.size() > MaximumBytes) {
        error = message("This audio filter exceeds the share size limit.");
        return std::nullopt;
    }
    const auto root = QJsonDocument::fromJson(json).object();
    if (root.value(QStringLiteral("format")) != QJsonValue(1) || !root.value(QStringLiteral("filter")).isObject()) {
        error = message("Invalid or unsupported audio filter file.");
        return std::nullopt;
    }
    return AudioFilters::Filter::fromDefinition(root.value(QStringLiteral("filter")).toObject(), error);
}

QString shareCode(const AudioFilters::Filter& filter)
{
    return Prefix
        + QString::fromLatin1(encode(filter).toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}

std::optional<AudioFilters::Filter> fromShareCode(QString text, QString& error)
{
    text = text.trimmed();
    if (text.startsWith(Link))
        text.remove(0, Link.size());
    if (!text.startsWith(Prefix) || text.size() > Prefix.size() + (MaximumBytes * 4 + 2) / 3) {
        error = message("Invalid or unsupported audio filter share code.");
        return std::nullopt;
    }
    const QByteArray bytes = text.sliced(Prefix.size()).toLatin1();
    const auto decoded = QByteArray::fromBase64Encoding(
        bytes, QByteArray::Base64UrlEncoding | QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded || decoded.decoded.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals) != bytes) {
        error = message("Invalid audio filter share code encoding.");
        return std::nullopt;
    }
    return decode(decoded.decoded, error);
}

std::optional<AudioFilters::Filter> importEasyEffects(
    const QJsonObject& output, const QString& name, QStringList& notes, QString& error)
{
    QStringList chain;
    QStringList finalizers;
    const auto plugins = output.value(QStringLiteral("plugins_order")).toArray();
    if (plugins.isEmpty() || plugins.size() > 32) {
        error = message("The EasyEffects output preset must list between 1 and 32 plug-ins.");
        return std::nullopt;
    }
    for (const auto& entry : plugins) {
        const auto key = entry.toString();
        const auto type = key.section(u'#', 0, 0);
        const auto plugin = output.value(key).toObject();
        if (plugin.isEmpty()) {
            notes.append(message("Missing settings for EasyEffects plug-in %1.").arg(key));
            continue;
        }
        if (plugin.value(QStringLiteral("bypass")).toBool())
            continue;
        if (type == QLatin1String("equalizer")) {
            addGain(chain, plugin, "input-gain");
            chain.append(equalizer(plugin, notes));
            addGain(chain, plugin, "output-gain");
        } else if (type == QLatin1String("bass_enhancer")) {
            notes.append(message(
                "Bass enhancer becomes a low shelf and optional high-pass. Harmonic synthesis and blend are skipped."));
            addGain(chain, plugin, "input-gain");
            if (plugin.value(QStringLiteral("floor-active")).toBool())
                chain.append(QStringLiteral("highpass=f=%1:t=q:w=0.707107")
                        .arg(number(plugin.value(QStringLiteral("floor")).toDouble(38))));
            chain.append(QStringLiteral("bass=f=%1:t=q:w=0.707107:g=%2")
                    .arg(number(plugin.value(QStringLiteral("scope")).toDouble(70)),
                        number(std::clamp(plugin.value(QStringLiteral("amount")).toDouble() / 4., -6., 6.))));
            addGain(chain, plugin, "output-gain");
        } else if (type == QLatin1String("exciter")) {
            notes.append(
                message("Exciter uses FFmpeg aexciter. Its harmonic transfer does not exactly match EasyEffects."));
            addGain(chain, plugin, "input-gain");
            chain.append(QStringLiteral("aexciter=amount=%1:drive=%2:blend=%3:freq=%4:ceil=%5")
                    .arg(number(std::clamp(gain(plugin.value(QStringLiteral("amount")).toDouble()), 0., 2.)),
                        number(std::clamp(plugin.value(QStringLiteral("harmonics")).toDouble(8.5), 0.1, 10.)),
                        number(std::clamp(plugin.value(QStringLiteral("blend")).toDouble(), -10., 10.)),
                        number(std::clamp(plugin.value(QStringLiteral("scope")).toDouble(7500), 2000., 12000.)),
                        number(plugin.value(QStringLiteral("ceil-active")).toBool()
                                ? std::clamp(plugin.value(QStringLiteral("ceil")).toDouble(16000), 9999., 20000.)
                                : 9999.)));
            addGain(chain, plugin, "output-gain");
        } else if (type == QLatin1String("limiter")) {
            notes.append(message("Limiter moves after the EQ and uses alimiter with linked channels. EasyEffects "
                                 "timing curve, boost, ALR, sidechain, dithering and oversampling are skipped."));
            addGain(finalizers, plugin, "input-gain");
            finalizers.append(QStringLiteral("alimiter=limit=%1:attack=%2:release=%3:level=0:latency=1")
                    .arg(number(std::clamp(gain(plugin.value(QStringLiteral("threshold")).toDouble(-1)), 0.0625, 1.)),
                        number(std::clamp(plugin.value(QStringLiteral("lookahead")).toDouble(5), 0.1, 80.)),
                        number(std::clamp(plugin.value(QStringLiteral("release")).toDouble(20), 1., 1000.))));
            addGain(finalizers, plugin, "output-gain");
        } else {
            notes.append(message("Unsupported EasyEffects plug-in %1 was skipped.").arg(key));
        }
    }
    if (chain.isEmpty() && finalizers.isEmpty()) {
        error = message("The EasyEffects output preset contains no importable filters.");
        if (!notes.isEmpty())
            error += u' ' + notes.join(u' ');
        return std::nullopt;
    }
    AudioFilters::Filter filter { {}, name.left(80), message("Imported from an EasyEffects output preset."), {},
        QStringLiteral("1"), { QStringLiteral("EasyEffects") },
        chain.isEmpty() ? QStringLiteral("volume=1") : chain.join(u','), finalizers.join(u',') };
    return AudioFilters::Filter::fromDefinition(filter.definition(), error);
}

std::optional<AudioFilters::Filter> readFile(const QUrl& url, QString& error, QStringList *notes)
{
    const QString path = filePath(url);
    QFile file(path);
    if (path.isEmpty() || (url.isLocalFile() && !QFileInfo(path).isFile()) || !file.open(QIODevice::ReadOnly)) {
        error = message("Could not open the audio filter file.");
        return std::nullopt;
    }
    const auto bytes = file.read(MaximumPresetBytes + 1);
    if (bytes.size() > MaximumPresetBytes) {
        error = message("This audio preset exceeds the file size limit.");
        return std::nullopt;
    }
    const auto root = QJsonDocument::fromJson(bytes).object();
    if (root.value(QStringLiteral("output")).isObject()) {
        QStringList importNotes;
        auto filter = importEasyEffects(
            root.value(QStringLiteral("output")).toObject(), QFileInfo(path).completeBaseName(), importNotes, error);
        if (notes)
            *notes = importNotes;
        if (!filter && !importNotes.isEmpty() && !error.contains(importNotes.first()))
            error += u' ' + importNotes.join(u' ');
        return filter;
    }
    return decode(bytes, error);
}

QString writeFile(const QUrl& url, const AudioFilters::Filter& filter)
{
    const auto bytes = encode(filter);
    const QString path = filePath(url);
    if (path.isEmpty() || bytes.size() > MaximumBytes)
        return message("Could not save the audio filter file.");
#if defined(Q_OS_ANDROID)
    if (url.scheme() == QLatin1String("content")) {
        QFile file(path);
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size() && file.flush())
            return {};
        return message("Could not save the audio filter file.");
    }
#endif
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
        return message("Could not save the audio filter file.");
    return {};
}

} // namespace Spool::AudioFilterSharing
