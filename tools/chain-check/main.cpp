// spool-chain-check: validate audio chain files exactly as Spool does.
//
//   spool-chain-check FILE...              one JSON object per file on stdout
//   spool-chain-check --canonical FILE     print the canonical spelling
//
// Exits 1 when any file is invalid or not canonical.
#include "../../src/app/AudioChainFile.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <cstdio>

using namespace Spool;

namespace {
void print(const QByteArray& bytes, FILE *stream = stdout)
{
    std::fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), stream);
}

QJsonObject check(const QString& path, std::optional<AudioChainFile::ChainFile>& parsed)
{
    QJsonObject result { { QStringLiteral("file"), path }, { QStringLiteral("ok"), false } };
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        result.insert(QStringLiteral("error"), QStringLiteral("cannot read the file"));
        return result;
    }
    const auto bytes = file.read(AudioChainFile::MaximumBytes + 1);
    QString error;
    parsed = AudioChainFile::parse(bytes, error);
    if (!parsed) {
        result.insert(QStringLiteral("error"), error);
        return result;
    }
    const auto& chain = *parsed;
    result.insert(QStringLiteral("slug"), chain.slug);
    result.insert(QStringLiteral("name"), chain.filter.name);
    result.insert(
        QStringLiteral("requires"), QJsonArray::fromStringList(AudioChainFile::requiredFilters(chain.filter)));
    result.insert(QStringLiteral("steps"), chain.filter.chain.isEmpty() ? 0 : AudioChainFile::stepCount(chain.filter));
    result.insert(QStringLiteral("graphs"),
        QJsonObject { { QStringLiteral("stereo"), AudioChainFile::graph(chain.filter, QStringLiteral("stereo")) },
            { QStringLiteral("5.1"), AudioChainFile::graph(chain.filter, QStringLiteral("5.1")) } });
    if (QFileInfo(path).completeBaseName() != chain.slug)
        result.insert(QStringLiteral("error"), QStringLiteral("the file name must be <slug>.json"));
    else if (bytes != AudioChainFile::canonical(chain))
        result.insert(QStringLiteral("error"),
            QStringLiteral("the file is not in canonical form; run spool-chain-check --canonical"));
    else
        result.insert(QStringLiteral("ok"), true);
    return result;
}
} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    auto arguments = app.arguments().sliced(1);
    const bool canonical = !arguments.isEmpty() && arguments.first() == QStringLiteral("--canonical");
    if (canonical)
        arguments.removeFirst();
    if (arguments.isEmpty() || (canonical && arguments.size() != 1)) {
        print("usage: spool-chain-check FILE... | --canonical FILE\n", stderr);
        return 2;
    }
    bool ok = true;
    for (const auto& path : arguments) {
        std::optional<AudioChainFile::ChainFile> parsed;
        const auto result = check(path, parsed);
        if (canonical) {
            if (!parsed) {
                print(result.value(QStringLiteral("error")).toString().toUtf8() + '\n', stderr);
                return 1;
            }
            print(AudioChainFile::canonical(*parsed));
            return 0;
        }
        ok = ok && result.value(QStringLiteral("ok")).toBool();
        print(QJsonDocument(result).toJson(QJsonDocument::Compact) + '\n');
    }
    return ok ? 0 : 1;
}
