#pragma once

#include <QByteArray>
#include <QEvent>
#include <QObject>
#include <QWindow>

#include <functional>
#include <utility>

namespace Spool {

// Tells the size of a window in the panel's pixels, now and whenever it
// changes: the phone is turned or unfolded, or two apps share its screen.
class AndroidWindowSize final : public QObject {
public:
    AndroidWindowSize(QWindow& window, std::function<void(const QByteArray&)> tell)
        : m_window(window)
        , m_tell(std::move(tell))
    {
        window.installEventFilter(this);
        update();
    }

    bool eventFilter(QObject *, QEvent *event) override
    {
        // The window has its new size by the time it hears of it.
        if (event->type() == QEvent::Resize || event->type() == QEvent::DevicePixelRatioChange)
            update();
        return false;
    }

    // As mpv reads it, and empty for a window without a size.
    static QByteArray inPixels(const QSize& window, qreal ratio)
    {
        const QSize size = (QSizeF(window) * ratio).toSize();
        return size.isEmpty() ? QByteArray()
                              : QByteArray::number(size.width()) + 'x' + QByteArray::number(size.height());
    }

private:
    void update()
    {
        const QByteArray size = inPixels(m_window.size(), m_window.devicePixelRatio());
        if (!size.isEmpty() && size != std::exchange(m_told, size))
            m_tell(size);
    }

    QWindow& m_window;
    std::function<void(const QByteArray&)> m_tell;
    QByteArray m_told;
};

} // namespace Spool
