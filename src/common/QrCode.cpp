#include "QrCode.h"

#include "qrcodegen/qrcodegen.hpp"

#include <QByteArray>

namespace Spool::QrCode {

QString svgDataUrl(const QByteArray& text)
{
    try {
        const std::vector<std::uint8_t> bytes(text.cbegin(), text.cend());
        const auto code = qrcodegen::QrCode::encodeBinary(bytes, qrcodegen::QrCode::Ecc::LOW);
        constexpr int border = 4;
        const int size = code.getSize() + border * 2;
        QByteArray path;
        for (int y = 0; y < code.getSize(); ++y) {
            for (int x = 0; x < code.getSize(); ++x) {
                if (code.getModule(x, y))
                    path += 'M' + QByteArray::number(x + border) + ',' + QByteArray::number(y + border) + "h1v1h-1z";
            }
        }
        const QByteArray svg = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 " + QByteArray::number(size)
            + ' ' + QByteArray::number(size) + "\" shape-rendering=\"crispEdges\"><rect width=\"100%\" height=\"100%\" "
            + "fill=\"#fff\"/><path fill=\"#000\" d=\"" + path + "\"/></svg>";
        return QStringLiteral("data:image/svg+xml;base64,") + QString::fromLatin1(svg.toBase64());
    } catch (const qrcodegen::data_too_long&) {
        return {};
    }
}

} // namespace Spool::QrCode
