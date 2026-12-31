#pragma once

#include <QElapsedTimer>
#include <QNetworkRequest>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantMap>

#include <array>
#include <functional>
#include <vector>

class QNetworkReply;

namespace Spool {

struct ScriptAccess;

// How much the line to one server carries, measured on the provider's worker.
// Four connections download until their rate has stopped rising and holds
// steady, then two more join them. If the rate stays where it was on a path
// short enough for the two to have brought more in the time, the line was the
// limit and the result says "about". How long the path is, the test takes
// from the shortest wait of a request for its answer, the server's thinking
// included. If the rate rises, if the path is long, or if the test ends
// sooner, because the line is fast enough for any film or because it ran out
// of time or data, it only says "at least": a film that really waits for data
// says so itself. Destruction aborts every transfer.
class SpeedTest final : public QObject {
public:
    using Completion = std::function<void(QString error, QVariantMap result)>;
    SpeedTest(ScriptAccess *access, Completion completion, QObject *parent);
    ~SpeedTest() override;
    void start(const QVariantMap& options);
    // Told each half second of a running test what has arrived so far.
    void setProgress(std::function<void(const QVariantMap&)> progress)
    {
        m_progress = std::move(progress);
    }
    // The longest a test runs. The operation that asked for it waits as long.
    static constexpr int kLongestMs = 20000;

private:
    struct Stream {
        QNetworkReply *reply = nullptr;
        qint64 expected = 0;
        qint64 received = 0;
        // When its request left, in seconds of the test, until its answer begins.
        double asked = 0;
        bool checked = false;
    };

    void request(int stream, bool opening = false);
    bool checkResponse(int stream);
    bool drain(int stream);
    void finished(int stream);
    void step();
    void failed(int stream, const QString& error);
    void finish(QString error);
    void abort();

    ScriptAccess *m_access;
    Completion m_completion;
    std::function<void(const QVariantMap&)> m_progress;
    QString m_template;
    QString m_nonce;
    QNetworkRequest m_request;
    // Qt opens at most six HTTP/1.1 connections to a server.
    std::array<Stream, 6> m_streams {};
    // The one byte the first connection asks for over https before its share.
    QNetworkReply *m_opening = nullptr;
    std::array<char, 64 * 1024> m_buffer;
    // Bytes of each half second since the first one arrived.
    std::vector<qint64> m_steps;
    QElapsedTimer m_elapsed;
    QTimer m_step;
    QTimer m_longest;
    qint64 m_received = 0;
    qint64 m_stepBytes = 0;
    double m_reference = 0;
    double m_best = 0;
    double m_about = 0;
    double m_firstByte = 0;
    size_t m_risenAt = 0;
    size_t m_askedAgainAt = 0;
    size_t m_joinDeadline = 0;
    size_t m_confirmingSince = 0;
    double m_settled = 0;
    // The shortest any request waited for its answer to begin.
    double m_roundTrip = 0;
    bool m_shortPath = false;
    int m_requests = 0;
    int m_http = 0;
    bool m_done = false;
    bool m_range = false;
};

} // namespace Spool
