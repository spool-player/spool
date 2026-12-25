#include "TouchSpeed.h"

#include <QTouchEvent>
#ifdef Q_OS_ANDROID
#include <QJniArray>
#include <QJniObject>
#endif

#include <limits>

namespace Spool {
namespace {

    // Both are Android's (VelocityTracker).
    constexpr quint64 kHorizonMs = 100;
    constexpr quint64 kRestMs = 40;

    // The slope at x = 0 of the parabola that fits best, or of the line when
    // there are only two places to go by.
    std::optional<double> slopeAtEnd(const std::vector<double>& x, const std::vector<double>& y)
    {
        const double n = static_cast<double>(x.size());
        double sx = 0, sy = 0, sxx = 0, sxy = 0, sx3 = 0, sx4 = 0, sx2y = 0;
        for (size_t i = 0; i < x.size(); ++i) {
            const double square = x[i] * x[i];
            sx += x[i];
            sy += y[i];
            sxx += square;
            sxy += x[i] * y[i];
            sx3 += square * x[i];
            sx4 += square * square;
            sx2y += square * y[i];
        }
        const double a = sxx - sx * sx / n;
        const double b = sxy - sx * sy / n;
        const double c = sx3 - sx * sxx / n;
        const double d = sx2y - sxx * sy / n;
        const double e = sx4 - sxx * sxx / n;
        const double curved = a * e - c * c;
        if (x.size() > 2 && curved > 1)
            return (b * e - d * c) / curved;
        if (a > 0)
            return b / a;
        return std::nullopt;
    }

    // One per window, shared by every view in it.
    class WindowTouch final : public QObject {
    public:
        explicit WindowTouch(QQuickWindow *window)
            : QObject(window)
        {
            setObjectName(QStringLiteral("spoolWindowTouch"));
            window->installEventFilter(this);
        }

        static WindowTouch *of(QQuickWindow *window)
        {
            QObject *found
                = window->findChild<QObject *>(QStringLiteral("spoolWindowTouch"), Qt::FindDirectChildrenOnly);
            return found ? static_cast<WindowTouch *>(found) : new WindowTouch(window);
        }

        const TouchTrack& track() const
        {
            return m_track;
        }

    protected:
        bool eventFilter(QObject *, QEvent *event) override
        {
            // A mouse that takes over is not to be thrown at the finger's speed.
            if (event->type() == QEvent::MouseButtonPress)
                m_track = {};
            if (event->type() != QEvent::TouchBegin && event->type() != QEvent::TouchUpdate
                && event->type() != QEvent::TouchEnd)
                return false;
            const auto *touch = static_cast<QTouchEvent *>(event);
            if (touch->points().isEmpty())
                return false;
            if (event->type() == QEvent::TouchBegin) {
                m_id = touch->points().constFirst().id();
                m_track.press(touch->timestamp(), touch->points().constFirst().position());
                return false;
            }
            for (const QEventPoint& point : touch->points()) {
                if (point.id() != m_id)
                    continue;
                if (point.state() == QEventPoint::Updated)
                    m_track.move(touch->timestamp(), point.position());
                else if (point.state() == QEventPoint::Released)
                    m_track.lift(touch->timestamp());
                return false;
            }
            return false;
        }

    private:
        int m_id = -1;
        TouchTrack m_track;
    };

} // namespace

void TouchTrack::press(quint64 at, QPointF position)
{
    m_lifted = 0;
    m_samples.assign(1, { at, position });
}

void TouchTrack::move(quint64 at, QPointF position)
{
    // A pause ends the movement before it.
    if (!m_samples.empty() && at > m_samples.back().at + kRestMs)
        m_samples.clear();
    m_samples.push_back({ at, position });
    std::erase_if(m_samples, [at](const Sample& sample) { return sample.at + kHorizonMs < at; });
}

void TouchTrack::lift(quint64 at)
{
    m_lifted = at;
}

std::optional<QPointF> TouchTrack::velocity() const
{
    if (m_samples.empty())
        return std::nullopt;
    const quint64 last = m_samples.back().at;
    if (m_lifted > last + kRestMs)
        return QPointF();
    std::vector<double> at, x, y;
    for (const Sample& sample : m_samples) {
        at.push_back(-static_cast<double>(last - sample.at));
        x.push_back(sample.position.x());
        y.push_back(sample.position.y());
    }
    const std::optional<double> across = slopeAtEnd(at, x);
    const std::optional<double> down = slopeAtEnd(at, y);
    if (!across || !down)
        return std::nullopt;
    return QPointF(*across, *down) * 1000;
}

void TouchSpeed::setWindow(QQuickWindow *window)
{
    if (m_window == window)
        return;
    m_window = window;
    if (window)
        WindowTouch::of(window);
    emit windowChanged();
}

QPointF TouchSpeed::lifted() const
{
    const std::optional<QPointF> velocity
        = m_window ? WindowTouch::of(m_window)->track().velocity() : std::optional<QPointF>();
    constexpr qreal unknown = std::numeric_limits<qreal>::quiet_NaN();
#ifdef Q_OS_ANDROID
    // The system's own reading. Qt stamps a move when it is handed over, and the
    // last one is handed over early, along with the lift.
    if (velocity) {
        const auto lifted
            = QJniObject::callStaticMethod<QJniArray<jfloat>>("com/sachk/spool/SpoolActivity", "liftedTouchVelocity");
        if (lifted.isValid() && lifted.size() == 2)
            return QPointF(lifted.at(0), lifted.at(1)) / m_window->devicePixelRatio();
    }
#endif
    return velocity.value_or(QPointF(unknown, unknown));
}

} // namespace Spool
