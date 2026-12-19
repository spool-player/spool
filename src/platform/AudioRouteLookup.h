#pragma once

#include <QStringList>
#include <QThread>

#include <functional>
#include <memory>
#include <utility>

namespace Spool {

class AudioRouteLookup final : public QObject {
public:
    AudioRouteLookup(std::function<QStringList()> lookup, std::function<void(const QStringList&)> apply)
        : m_lookup(std::move(lookup))
        , m_apply(std::move(apply))
    {
    }

    void request()
    {
        if (m_running) {
            m_pending = true;
            return;
        }
        m_running = true;
        // A binder call can outlive the app. Neither parent the thread to us
        // nor use the global pool, which waits for its jobs at shutdown.
        // If it never returns, later requests wait behind it and the last
        // route stays in use.
        auto result = std::make_shared<QStringList>();
        auto *thread = QThread::create([lookup = m_lookup, result] { *result = lookup(); });
        connect(thread, &QThread::finished, thread, &QObject::deleteLater);
        connect(thread, &QThread::finished, this, [this, result] {
            m_running = false;
            if (std::exchange(m_pending, false))
                request();
            m_apply(*result);
        });
        thread->start();
    }

private:
    std::function<QStringList()> m_lookup;
    std::function<void(const QStringList&)> m_apply;
    bool m_running = false;
    bool m_pending = false;
};

} // namespace Spool
