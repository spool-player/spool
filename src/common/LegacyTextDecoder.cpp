#include "LegacyTextDecoder.h"
#include "EncodingTables.h"

#include <QStringDecoder>
#include <QStringList>
#include <stdexcept>

namespace Spool {
namespace {
    using namespace Encoding;
    struct Pages {
        QChar::Script script;
        const char16_t *first;
        const char16_t *second = nullptr;
    };

    Pages pages(const QString& code)
    {
        if (QStringList { "pol", "cze", "slo", "hun", "slv", "hrv", "bos", "rum", "alb" }.contains(code))
            return { QChar::Script_Latin, windows_1250, iso_8859_2 };
        if (code == "rus")
            return { QChar::Script_Cyrillic, windows_1251, koi8_r };
        if (code == "ukr")
            return { QChar::Script_Cyrillic, windows_1251, koi8_u };
        if (QStringList { "bul", "bel", "mac", "srp" }.contains(code))
            return { QChar::Script_Cyrillic, windows_1251 };
        if (code == "gre")
            return { QChar::Script_Greek, windows_1253 };
        if (code == "tur" || code == "aze")
            return { QChar::Script_Latin, windows_1254 };
        if (code == "heb")
            return { QChar::Script_Hebrew, windows_1255 };
        if (code == "ara" || code == "per" || code == "urd")
            return { QChar::Script_Arabic, windows_1256 };
        if (code == "est" || code == "lav" || code == "lit")
            return { QChar::Script_Latin, windows_1257 };
        if (code == "vie")
            return { QChar::Script_Latin, windows_1258 };
        if (code == "tha")
            return { QChar::Script_Thai, windows_874 };
        if (code == "chi" || code == "jpn" || code == "kor")
            return { QChar::Script_Unknown, nullptr };
        return { QChar::Script_Latin, windows_1252 };
    }

    [[noreturn]] void unsupported()
    {
        throw std::runtime_error("subtitle_encoding_unsupported");
    }
}

QByteArray subtitleUtf8(const QByteArray& bytes, const QString& language)
{
    using C = QStringConverter;
    auto unicode = [&](C::Encoding encoding) {
        QStringDecoder decoder(encoding, C::Flag::Stateless);
        QString text = decoder(bytes);
        if (decoder.hasError())
            unsupported();
        return text.toUtf8();
    };
    if (bytes.startsWith(QByteArray::fromHex("fffe0000")) || bytes.startsWith(QByteArray::fromHex("0000feff")))
        return unicode(C::Utf32);
    if (bytes.startsWith(QByteArray::fromHex("fffe")) || bytes.startsWith(QByteArray::fromHex("feff")))
        return unicode(C::Utf16);
    if (bytes.startsWith("\xef\xbb\xbf"))
        return unicode(C::Utf8);

    // ASCII encoded as UTF-16 also passes byte-wise UTF-8 validation.
    if (bytes.contains('\0')) {
        int zeros[2] = {};
        const auto sample = bytes.left(4096);
        for (qsizetype i = 0; i < sample.size(); ++i)
            zeros[i % 2] += sample[i] == 0;
        if (qMax(zeros[0], zeros[1]) * 8 >= sample.size())
            return unicode(zeros[0] > zeros[1] ? C::Utf16BE : C::Utf16LE);
        unsupported();
    }
    if (bytes.isValidUtf8())
        return bytes;

    const auto candidates = pages(language);
    int best = -1;
    QString result;
    for (auto table : { candidates.first, candidates.second }) {
        if (!table)
            continue;
        QString decoded;
        decoded.reserve(bytes.size());
        int score = 0;
        for (unsigned char byte : bytes) {
            const QChar ch(byte < 128 ? char16_t(byte) : table[byte - 128]);
            if (ch.isNull() || (byte >= 128 && ch.category() == QChar::Other_Control)) {
                score = -1;
                break;
            }
            if (byte >= 128 && ch.isLetter() && ch.script() == candidates.script)
                ++score;
            decoded.append(ch);
        }
        if (score > best) {
            result = std::move(decoded);
            best = score;
        }
    }
    if (best < 0)
        unsupported();
    return result.toUtf8();
}
}
