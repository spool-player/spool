#pragma once

#include <QCoroTask>

#include <QObject>
#include <QTimer>

#include <exception>
#include <functional>
#include <memory>
#include <vector>

namespace Spool::Async {

// How long a slow source may hold up the others, and one already known to be slow.
inline constexpr int kLateMs = 1500;
inline constexpr int kKnownLateMs = 250;

// Answers to one question put to several sources at once. Whoever asked waits
// for them all, but after a while is also told what there is so far, and again
// with each later answer: one slow source holds nobody else up.
template <typename T> class Gathering {
public:
    struct Answer {
        bool arrived = false;
        T value;
        std::exception_ptr error;
    };

    explicit Gathering(size_t count)
        : m_answers(count)
    {
    }

    const std::vector<Answer>& answers() const
    {
        return m_answers;
    }
    bool complete() const
    {
        for (const Answer& answer : m_answers) {
            if (!answer.arrived)
                return false;
        }
        return true;
    }

    static QCoro::Task<void> receive(std::shared_ptr<Gathering> all, size_t index, QCoro::Task<T> task)
    {
        Answer answer;
        answer.arrived = true;
        try {
            answer.value = co_await std::move(task);
        } catch (...) {
            answer.error = std::current_exception();
        }
        all->m_answers[index] = std::move(answer);
        if (all->m_late)
            all->tell();
    }

    // `partial` runs in the life of `context`, until stop().
    static void tellLate(
        const std::shared_ptr<Gathering>& all, QObject *context, int lateMs, std::function<void()> partial)
    {
        all->m_partial = std::move(partial);
        QTimer::singleShot(lateMs, context, [all] {
            all->m_late = true;
            all->tell();
        });
    }
    void stop()
    {
        m_partial = {};
    }

private:
    void tell()
    {
        if (const auto partial = m_partial)
            partial();
    }

    std::vector<Answer> m_answers;
    std::function<void()> m_partial;
    bool m_late = false;
};

} // namespace Spool::Async
