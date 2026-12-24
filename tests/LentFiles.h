#pragma once

#include "TestRequire.h"

#include <private/qabstractfileengine_p.h>
#include <private/qfsfileengine_p.h>

#include <QCoreApplication>
#include <QSemaphore>
#include <QThread>

#include <atomic>
#include <csignal>
#include <fcntl.h>
#include <map>
#include <memory>
#include <thread>
#include <unistd.h>
#include <utility>

namespace SpoolTests {

// Another app lending files, the way an Android content address reaches Qt: the
// owner knows the name, the bytes come through a descriptor, and some of them
// come only once.
class Lender final : public QAbstractFileEngineHandler {
public:
    struct Document {
        QString name;
        QByteArray bytes;
        QString path; // On disk, unless it can be read only once.
        QSemaphore *answers = nullptr; // Holds up whoever opens it until released.
    };
    std::map<QString, Document> documents;
    mutable std::atomic<int> opened { 0 };
    mutable std::atomic<int> closed { 0 };
    mutable std::atomic<const Document *> lastClosed { nullptr };
    // Opened or asked for its name on the GUI thread.
    mutable std::atomic<int> askedOnGuiThread { 0 };

    std::unique_ptr<QAbstractFileEngine> create(const QString& fileName) const override
    {
        if (!fileName.startsWith(QLatin1String("content:")))
            return {};
        const auto document = documents.find(fileName);
        return std::make_unique<Engine>(*this, document == documents.end() ? nullptr : &document->second, fileName);
    }

private:
    class Engine final : public QFSFileEngine {
    public:
        Engine(const Lender& lender, const Document *document, const QString& address)
            : m_lender(lender)
            , m_document(document)
            , m_address(address)
        {
        }
        ~Engine() override
        {
            Engine::close();
        }
        bool open(QIODevice::OpenMode mode, std::optional<QFile::Permissions>) override
        {
            noteThread();
            if (!m_document)
                return false;
            ++m_lender.opened;
            if (m_document->answers)
                m_document->answers->acquire();
            int descriptor = -1;
            if (!m_document->path.isEmpty()) {
                descriptor = ::open(QFile::encodeName(m_document->path).constData(), O_RDONLY | O_CLOEXEC);
            } else {
                int ends[2];
                require(::pipe(ends) == 0, "a lent pipe opens");
                descriptor = ends[0];
                std::thread([bytes = m_document->bytes, to = ends[1]] {
                    // A reader that has seen enough is no reason to end the test.
                    sigset_t broken;
                    sigemptyset(&broken);
                    sigaddset(&broken, SIGPIPE);
                    pthread_sigmask(SIG_BLOCK, &broken, nullptr);
                    for (qsizetype sent = 0; sent < bytes.size();) {
                        const auto count = ::write(to, bytes.constData() + sent, size_t(bytes.size() - sent));
                        if (count <= 0)
                            break;
                        sent += count;
                    }
                    ::close(to);
                }).detach();
            }
            m_open = descriptor >= 0 && QFSFileEngine::open(mode, descriptor, QFile::AutoCloseHandle);
            return m_open;
        }
        bool close() override
        {
            if (!std::exchange(m_open, false))
                return false;
            m_lender.lastClosed = m_document;
            ++m_lender.closed;
            return QFSFileEngine::close();
        }
        QString fileName(FileName part) const override
        {
            if (part != BaseName)
                return m_address;
            noteThread();
            return m_document ? m_document->name : QString();
        }
        FileFlags fileFlags(FileFlags) const override
        {
            return m_document ? FileFlags(ExistsFlag | FileType | ReadUserPerm) : FileFlags();
        }

    private:
        void noteThread() const
        {
            if (QThread::currentThread() == QCoreApplication::instance()->thread())
                ++m_lender.askedOnGuiThread;
        }
        const Lender& m_lender;
        const Document *m_document;
        QString m_address;
        bool m_open = false;
    };
};

} // namespace SpoolTests
