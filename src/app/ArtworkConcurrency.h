#pragma once

namespace Spool {

// Start with six downloads per origin and add one per ten milliseconds of
// round trip, measured when the first request leaves. Ignore new connections
// when estimating load because setup and TCP slow start cost extra trips.
// On reused connections the fastest recent fetch divided by the actual time
// estimates the fraction of open requests the server is serving concurrently.
// Aim just above that number, growing only if requests filled the limit.
// Back off when scrolling cancels work that has already taken two trips.
// When the server refuses, or pictures take over ten seconds, halve it for good.
class ArtworkConcurrency final {
public:
    static constexpr int kMinimum = 2;
    static constexpr int kMaximum = 32;
    // What a fixed setting and an unmeasured server start from.
    static constexpr int kDefault = 6;

    // A positive value pins the limit; zero adapts.
    void setFixed(int limit);
    bool automatic() const
    {
        return m_fixed <= 0;
    }
    int limit() const;

    // A round trip estimated from the first fetches: where to start. Only
    // the opening fetches can move it; after that the samples decide.
    void seed(double roundTripMs);
    // A fetch that went to the network finished after `durationMs`, with as
    // many as `inFlight` fetches (itself included) open to this server while
    // it ran. Setup and first byte are both offsets from the start.
    void record(double durationMs, int inFlight, double setupMs = 0, double firstByteMs = -1);

    void cancelled(double elapsedMs);
    // A fetch was one too many with `inFlight` open. Half of that is the most
    // at once from now on.
    void refused(int inFlight);

    double roundTripMs() const
    {
        return m_roundTripMs;
    }
    double fastestMs() const;
    double recentMs() const
    {
        return m_recentMs;
    }
    // Requests the server is estimated to work on at once.
    double serverParallelism() const
    {
        return m_parallelism;
    }

private:
    int m_fixed = 0;
    int m_ceiling = kMaximum;
    double m_limit = kDefault;
    double m_roundTripMs = -1;
    double m_recentMs = -1;
    double m_parallelism = -1;
    // Windowed minimum: the fastest of this bucket and the one before.
    double m_fastestCurrent = -1;
    double m_fastestPrevious = -1;
    int m_bucketSamples = 0;
    int m_samples = 0;
};

} // namespace Spool
