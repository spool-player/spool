#pragma once

#include <QObject>
#include <QPointF>
#include <QPointer>
#include <QQuickWindow>

#include <optional>
#include <vector>

namespace Spool {

// The last moments of one finger, by the times its moves were made.
class TouchTrack {
public:
    void press(quint64 at, QPointF position);
    void move(quint64 at, QPointF position);
    void lift(quint64 at);

    // Pixels per second as the finger lifted, worked out as Android does for its
    // own lists: a curve through the last tenth of a second, and nothing for a
    // finger that had come to rest. Empty when there are too few moves to tell.
    std::optional<QPointF> velocity() const;

private:
    struct Sample {
        quint64 at;
        QPointF position;
    };
    std::vector<Sample> m_samples;
    quint64 m_lifted = 0;
};

// How fast the finger that last touched a window was moving when it left.
// QML hears of a move once a frame, whenever the frame gets to it, and a throw
// timed from there goes a different distance each time. This listens to the
// window, where every move still carries its own time.
class TouchSpeed : public QObject {
    Q_OBJECT
    Q_PROPERTY(QQuickWindow *window READ window WRITE setWindow NOTIFY windowChanged)

public:
    using QObject::QObject;
    QQuickWindow *window() const
    {
        return m_window;
    }
    void setWindow(QQuickWindow *window);

    // NaN in both directions when it cannot be told.
    Q_INVOKABLE QPointF lifted() const;

signals:
    void windowChanged();

private:
    QPointer<QQuickWindow> m_window;
};

} // namespace Spool
