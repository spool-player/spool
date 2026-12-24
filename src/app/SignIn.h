#pragma once

#include "common/QrCode.h"
#include "common/UserErrorFormatter.h"

#include <QObject>

namespace Spool {

// Presentation shared by provider sign-in forms. Only the provider knows
// which link (if any) is safe to open on the viewer's other device.
class SignIn final : public QObject {
    Q_OBJECT
public:
    Q_INVOKABLE QString qrCode(const QString& link) const
    {
        return QrCode::svgDataUrl(link.toUtf8());
    }

    Q_INVOKABLE QString errorMessage(const QString& code) const
    {
        if (code == QStringLiteral("http_401") || code == QStringLiteral("invalid_credentials"))
            return tr("Wrong user name or password.");
        if (code == QStringLiteral("invalid_server"))
            return tr("Enter a valid server address.");
        if (code == QStringLiteral("host_not_found") || code == QStringLiteral("http_404"))
            return tr("Server not found. Check the server address and try again.");
        return UserErrorFormatter::format(code);
    }
};
} // namespace Spool
