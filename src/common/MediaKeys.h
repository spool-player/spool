#pragma once

#include <QDeadlineTimer>
#include <Qt>

namespace Spool {

// A desktop may deliver one button through both Qt and the media session.
// Pair only opposite routes, so consecutive presses on either still work.
class MediaKeys {
public:
    bool accept(int key, bool system, qint64 now)
    {
        if (key == Qt::Key_Play)
            key = Qt::Key_MediaPlay;
        if (key == Qt::Key_Pause)
            key = Qt::Key_MediaPause;
        const auto playPause = [](int k) {
            return k == Qt::Key_MediaPlay || k == Qt::Key_MediaPause || k == Qt::Key_MediaTogglePlayPause;
        };
        const bool toggle = key == Qt::Key_MediaTogglePlayPause || m_key == Qt::Key_MediaTogglePlayPause;
        if (system != m_system && now - m_when <= 250
            && (key == m_key || (toggle && playPause(key) && playPause(m_key)))) {
            m_key = 0;
            return false;
        }
        m_key = key;
        m_when = now;
        m_system = system;
        return true;
    }

private:
    int m_key = 0;
    bool m_system = false;
    qint64 m_when = 0;
};

inline bool acceptMediaKey(int key, bool system = true)
{
    static MediaKeys keys;
    return keys.accept(key, system, QDeadlineTimer::current().deadline());
}

} // namespace Spool
