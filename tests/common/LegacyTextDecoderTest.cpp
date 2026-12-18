#include "common/LegacyTextDecoder.h"
#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>

SPOOL_TEST_MAIN("legacy-text-decoder")
{
    QCoreApplication app(argc, argv);
    using Spool::subtitleUtf8;
    using SpoolTests::require;
    for (auto hex : { "efbbbf4142", "fffe41004200", "feff00410042", "fffe00004100000042000000",
             "0000feff0000004100000042", "41004200", "00410042" })
        require(subtitleUtf8(QByteArray::fromHex(hex), "eng") == "AB", "BOM and UTF-16 byte order");
    const QByteArray text = "你好 Привет";
    require(subtitleUtf8(text, "eng") == text, "UTF-8 is preserved");
    require(subtitleUtf8(QByteArray::fromHex("a3f3649f"), "pol") == "Łódź", "1250");
    require(subtitleUtf8(QByteArray::fromHex("cff0e8e2e5f2"), "rus") == "Привет", "1251");
    require(subtitleUtf8(QByteArray::fromHex("98a3d6"), "rus") == "≤ёж", "koi8-r");
    require(subtitleUtf8(QByteArray::fromHex("e3e5e9dc"), "gre") == "γειά", "1253");
    require(subtitleUtf8(QByteArray::fromHex("f0"), "tur") == "ğ", "1254");
    require(subtitleUtf8(QByteArray::fromHex("f9ece5ed"), "heb") == "שלום", "1255");
    require(subtitleUtf8(QByteArray::fromHex("d3e1c7e3"), "ara") == "سلام", "1256");
    require(subtitleUtf8(QByteArray::fromHex("eb"), "lit") == "ė", "1257");
    require(subtitleUtf8(QByteArray::fromHex("f5"), "vie") == "ơ", "1258");
    require(subtitleUtf8(QByteArray::fromHex("e4b7c2"), "tha") == "ไทย", "874");
    require(subtitleUtf8(QByteArray::fromHex("80"), "eng") == "€", "1252");
    for (auto lang : { "chi", "kor", "jpn", "gre" }) {
        bool failed = false;
        try {
            subtitleUtf8(QByteArray::fromHex("ff"), lang);
        } catch (const std::exception& e) {
            failed = QByteArray(e.what()) == "subtitle_encoding_unsupported";
        }
        require(failed, "unsupported input fails explicitly");
    }
    return 0;
}
