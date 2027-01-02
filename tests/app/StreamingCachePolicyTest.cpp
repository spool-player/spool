#include "app/StreamingCachePolicy.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QElapsedTimer>

#include <clocale>
#include <utility>

extern "C" {
#include <mpv/client.h>
}

using namespace Spool;
using SpoolTests::require;

namespace {

constexpr qint64 kMiB = 1024LL * 1024;
constexpr qint64 kGiB = 1024LL * kMiB;

} // namespace

SPOOL_TEST_MAIN("streaming-cache-policy")
{
    QCoreApplication app(argc, argv);
    setlocale(LC_NUMERIC, "C");

    require(seekTimelineByKeyframe(false, 2, 60e6, 8e6),
        "an uncached click avoids almost a second of transfer before the picture");
    require(!seekTimelineByKeyframe(true, 2, 60e6, 8e6) && !seekTimelineByKeyframe(false, 2, 60e6, 15e6)
            && !seekTimelineByKeyframe(false, 0, 60e6, 8e6) && !seekTimelineByKeyframe(false, 2, 60e6, 0),
        "cached, fast and unknown clicks stay exact");

    // Preserve the shared budget, including room to decode from an earlier keyframe.
    {
        const StreamingCacheTarget budget { 512 * kMiB, 256 * kMiB };
        const auto slow = cacheForJump(budget, 3e6, 10);
        const auto film = cacheForJump(budget, 23e6, 10);
        const auto fast = cacheForJump(budget, 80e6, 10);
        require(slow == budget && film == budget && fast.backBytes < film.backBytes,
            "films that fit three taps keep the full half-share");
        require(film.backBytes >= 31 * 2875000 && fast.backBytes >= 23 * 10000000,
            "ordinary films retain repeated taps and high rates include decoder preroll");
        require(cacheForJump(budget, 80e6, 30) == budget && cacheForJump(budget, 0, 10) == budget,
            "long remapped jumps and unknown rates use all available history");
        for (const auto target : { slow, film, fast })
            require(target.forwardBytes + target.backBytes == 768 * kMiB && target.backBytes <= target.forwardBytes / 2,
                "jump sizing stays inside the joint budget and half of forward");
    }

    // 1. Unknown available memory falls back cleanly to configured/platform floor.
    {
        const auto unknownDesktop = computeStreamingCacheTarget({
            .totalMemoryBytes = 16 * kGiB,
            .availableMemoryBytes = 0,
            .availableMemoryKnown = false,
            .constrainedDevice = false,
            .autoScaleEnabled = true,
            .configuredForwardBytes = 32 * kMiB,
        });
        require(unknownDesktop.forwardBytes == 32 * kMiB && unknownDesktop.backBytes == 16 * kMiB,
            "unknown free RAM must stay at configured floor with 1:2 back ratio");

        const auto disabledScale = computeStreamingCacheTarget({
            .totalMemoryBytes = 32 * kGiB,
            .availableMemoryBytes = 24 * kGiB,
            .availableMemoryKnown = true,
            .constrainedDevice = false,
            .autoScaleEnabled = false,
            .configuredForwardBytes = 64 * kMiB,
        });
        require(disabledScale.forwardBytes == 64 * kMiB && disabledScale.backBytes == 32 * kMiB,
            "disabling extra streaming memory must keep base floor");
    }

    // 2. Constrained device (e.g. 1 GiB webOS TV) stays safely at floor under low headroom.
    {
        const auto lowTv = computeStreamingCacheTarget({
            .totalMemoryBytes = 1 * kGiB,
            .availableMemoryBytes = 250 * kMiB,
            .availableMemoryKnown = true,
            .constrainedDevice = true,
            .autoScaleEnabled = true,
            .configuredForwardBytes = 32 * kMiB,
        });
        require(lowTv.forwardBytes == 32 * kMiB && lowTv.backBytes == 16 * kMiB,
            "constrained device under reserve must not grow past base floor");
    }

    // A running film on a 2 GiB television can still afford one ordinary jump.
    {
        StreamingCacheInput tv { 2 * kGiB, 427 * kMiB, true, true, true, 32 * kMiB };
        const auto film = computeStreamingCacheTarget(tv);
        require(film == StreamingCacheTarget { 96 * kMiB, 48 * kMiB },
            "427 MiB available must leave space for the preceding keyframe at 23 Mbit/s");
        tv.availableMemoryBytes -= 96 * kMiB;
        tv.residentExtraBytes = 96 * kMiB;
        require(computeStreamingCacheTarget(tv) == film, "the cache filling does not look like external pressure");
        tv.availableMemoryBytes = 255 * kMiB;
        require(computeStreamingCacheTarget(tv) == StreamingCacheTarget { 32 * kMiB, 16 * kMiB },
            "the reserve wins even with a full cache");
        tv.residentExtraBytes = 0;
        tv.availableMemoryBytes = 427 * kMiB;
        tv.totalMemoryBytes = kGiB;
        require(computeStreamingCacheTarget(tv) == StreamingCacheTarget { 64 * kMiB, 32 * kMiB },
            "a one GiB television has a smaller ceiling");
        tv.totalMemoryBytes = 4 * kGiB;
        tv.availableMemoryBytes = 1536 * kMiB;
        require(computeStreamingCacheTarget(tv) == StreamingCacheTarget { 320 * kMiB, 160 * kMiB },
            "a larger television can retain a high bitrate jump");
    }

    // Growth stays monotonic, bounded and proportional until the device ceiling.
    {
        StreamingCacheTarget previous { 32 * kMiB, 16 * kMiB };
        bool intermediate = false;
        for (qint64 availMiB = 512; availMiB <= 16384; availMiB += 128) {
            const auto target
                = computeStreamingCacheTarget({ 16 * kGiB, availMiB * kMiB, true, false, true, 32 * kMiB });
            require(target.forwardBytes >= previous.forwardBytes && target.backBytes >= previous.backBytes,
                "cache scaling must be monotonically non-decreasing with available memory");
            require(target.backBytes <= 512 * kMiB && target.forwardBytes <= 1024 * kMiB,
                "automatic cache stays within the desktop ceiling");
            require(target.backBytes * 2 == target.forwardBytes, "reserve half of read-ahead for history");
            intermediate |= target.backBytes > 16 * kMiB && target.backBytes < 512 * kMiB;
            previous = target;
        }
        require(intermediate && previous == StreamingCacheTarget { 1024 * kMiB, 512 * kMiB },
            "abundant free memory reaches the ceiling through intermediate steps");
        const auto hugeRam = computeStreamingCacheTarget({ 128 * kGiB, 96 * kGiB, true, false, true, 32 * kMiB });
        require(hugeRam == previous, "128 GiB machine still respects the ceiling");

        const auto manualOverride = computeStreamingCacheTarget({
            .totalMemoryBytes = 16 * kGiB,
            .availableMemoryBytes = 12 * kGiB,
            .availableMemoryKnown = true,
            .constrainedDevice = false,
            .autoScaleEnabled = true,
            .configuredForwardBytes = 1024 * kMiB,
        });
        require(manualOverride.forwardBytes == 1024 * kMiB && manualOverride.backBytes == 128 * kMiB,
            "explicit manual forward floor above 512 MiB must be preserved while capping back at 128 MiB");
    }

    // 5. Hysteresis: growth requires two independent samples, pressure shrinks immediately.
    {
        StreamingCacheScaler scaler;
        const StreamingCacheTarget low { 32 * kMiB, 16 * kMiB };
        const StreamingCacheTarget mid { 256 * kMiB, 128 * kMiB };
        const StreamingCacheTarget high { 512 * kMiB, 128 * kMiB };

        require(scaler.update(low) == low, "initial sample commits immediately");
        require(scaler.update(high) == low, "single high-RAM spike must not grow cache immediately");
        require(scaler.update(mid) == mid, "second consecutive sample grows to min(previous, current)");
        require(scaler.update(high) == mid, "stepping further up requires another consecutive sample");
        require(scaler.update(high) == high, "sustained abundant RAM reaches 512/128 MiB");
        require(scaler.update(low) == low, "memory pressure must shrink immediately on a single sample");
    }

    // An explicit allowance covers demuxer growth and curl together, while
    // allocations still draining under pressure block further borrowing.
    {
        const StreamingCacheTarget baseline { 32 * kMiB, 16 * kMiB };
        const StreamingCacheTarget desired { 512 * kMiB, 128 * kMiB };
        for (qint64 limit : { 8 * kMiB, 32 * kMiB, 128 * kMiB }) {
            for (qint64 committedCurl : { qint64(0), 4 * kMiB, 64 * kMiB }) {
                const auto result
                    = allocateStreamingMemory(baseline, desired, limit, 0, committedCurl, committedCurl, 64 * kMiB);
                const qint64 cacheExtra = result.cache.forwardBytes + result.cache.backBytes - 48 * kMiB;
                require(cacheExtra + result.curlGrantBytes <= limit,
                    "new cache and curl admissions stay within one explicit allowance");
                require(cacheExtra + committedCurl <= limit || cacheExtra == 0,
                    "existing curl commitments cannot be loaned to the cache again");
            }
        }
        const auto pressure
            = allocateStreamingMemory(baseline, desired, 8 * kMiB, 80 * kMiB, 20 * kMiB, 20 * kMiB, 64 * kMiB);
        require(
            pressure.cache == baseline && pressure.curlGrantBytes == 0 && pressure.committedExcessBytes == 92 * kMiB,
            "pressure reports draining commitments and admits no new extras");
        const auto dip
            = allocateStreamingMemory(baseline, { 96 * kMiB, 48 * kMiB }, 90 * kMiB, 96 * kMiB, 0, 0, 32 * kMiB);
        require(dip.cache == StreamingCacheTarget { 92 * kMiB, 46 * kMiB } && dip.curlGrantBytes == 0,
            "a few MiB less shrink the cache by as much, not to the floor");
        const auto unknown = allocateStreamingMemory(baseline, desired, 0, 0, 0, 0, 64 * kMiB);
        require(unknown.cache == baseline && unknown.curlGrantBytes == 0,
            "unknown headroom admits only the configured floor");
        const StreamingCacheTarget manual { 1024 * kMiB, 128 * kMiB };
        const auto floor = allocateStreamingMemory(manual, manual, 12 * kMiB, 0, 0, 0, 64 * kMiB);
        require(floor.cache == manual && floor.curlGrantBytes == 8 * kMiB,
            "a manual floor is separate from the automatic extra allowance");

        // Ten minutes of a film with a full cache, on a device whose free memory
        // never stands still. The cache takes up what the grant would otherwise
        // follow.
        StreamingCacheTarget cache = baseline;
        qint64 grant = 0;
        int changes = 0;
        quint32 noise = 1;
        for (int sample = 0; sample < 120; ++sample) {
            noise = noise * 1103515245 + 12345;
            const qint64 allowance = 110 * kMiB + qint64(noise >> 8) % (16 * kMiB);
            const qint64 held = cache.forwardBytes + cache.backBytes - 48 * kMiB;
            const auto next
                = allocateStreamingMemory(baseline, { 96 * kMiB, 48 * kMiB }, allowance, held, grant, grant, 64 * kMiB);
            cache = next.cache;
            require(cache.forwardBytes + cache.backBytes - 48 * kMiB + next.curlGrantBytes <= allowance
                    && next.curlGrantBytes % (4 * kMiB) == 0,
                "the cache and whole steps of the grant stay within the allowance");
            changes += std::exchange(grant, next.curlGrantBytes) != next.curlGrantBytes;
        }
        require(grant > 0 && changes <= 5, "small movements of free memory leave the network's share alone");
        const auto shortage = allocateStreamingMemory(baseline, { 96 * kMiB, 48 * kMiB }, 20 * kMiB,
            cache.forwardBytes + cache.backBytes - 48 * kMiB, grant, grant, 64 * kMiB);
        require(shortage.curlGrantBytes == 0, "a real shortage takes it back at once");
    }

    // On a small TV a 4 MiB ring needs another 28 MiB for two
    // batches of eight 2 MiB pieces. All of it comes from the same 48 MiB.
    {
        const StreamingCacheTarget floor { 32 * kMiB, 16 * kMiB };
        const StreamingCacheTarget full { 64 * kMiB, 32 * kMiB };
        const auto share = [&](qint64 limit, qint64 packets, qint64 curl, qint64 request, qint64 previous = 0) {
            return allocateStreamingMemory(floor, full, limit * kMiB, packets * kMiB, curl * kMiB, curl * kMiB,
                32 * kMiB, request * kMiB, previous * kMiB);
        };
        const auto thin = share(48, 0, 0, 28);
        require(thin.cache == StreamingCacheTarget { 52 * kMiB, 16 * kMiB } && thin.curlGrantBytes == 28 * kMiB,
            "a long path borrows its two batches from automatic packet growth");
        const auto history = share(48, 0, 0, 12);
        require(history.cache == StreamingCacheTarget { 64 * kMiB, 20 * kMiB },
            "the first twelve MiB come entirely from history");
        const auto draining = share(48, 44, 0, 28);
        require(draining.cache == thin.cache && draining.curlGrantBytes == 4 * kMiB,
            "the new limit cannot release live packets on its own");
        const auto smaller = share(12, 0, 0, 28);
        require(smaller.cache == floor && smaller.curlGrantBytes == 12 * kMiB,
            "a small manual allowance and the packet floor still bind");
        const auto pressure = share(0, 20, 28, 28);
        require(pressure.cache == floor && pressure.curlGrantBytes == 0, "pressure stops lending immediately");
        const auto returning = share(48, 20, 28, 0, 28);
        require(returning.curlGrantBytes == 0 && returning.cache.forwardBytes + returning.cache.backBytes == 68 * kMiB,
            "a full player returns the loan before the packet cache grows");
        require(allocateStreamingMemory(floor, full, 48 * kMiB, 20 * kMiB, 24 * kMiB, 0, 32 * kMiB).curlGrantBytes == 0,
            "draining requests cannot turn into a new grant");
        require(share(48, 20, 0, 0).cache == full, "drained requests leave the whole cache available");
        require(share(144, 0, 0, 96).curlGrantBytes == 32 * kMiB, "a smaller caller cap still applies");

        StreamingCacheInput tv { 2 * kGiB, 846 * kMiB, true, true, true, 32 * kMiB };
        require(streamingMemoryAllowance(tv) == 144 * kMiB, "nearby films keep the existing TV ceiling");
        auto nearby = tv;
        nearby.tvAllowanceBytes = 530 * kMiB;
        require(streamingMemoryAllowance(nearby) == 144 * kMiB,
            "ample usable TV memory does not lift the nearby film ceiling");
        nearby.availableMemoryBytes = 336 * kMiB;
        nearby.residentExtraBytes = 20 * kMiB;
        require(streamingMemoryAllowance(nearby) == 60 * kMiB,
            "a nearby film gets three fifths of the surplus including resident packets");
        nearby.tvAllowanceBytes = 32 * kMiB;
        require(streamingMemoryAllowance(nearby) == 32 * kMiB, "TV pressure can cut the nearby allowance further");
        nearby.availableMemoryBytes = 256 * kMiB;
        require(!streamingMemoryAllowance(nearby), "the normal reserve still applies to nearby films");
        nearby.distantFilm = true;
        require(streamingMemoryAllowance(nearby) == 32 * kMiB, "a distant film follows usable TV memory alone");
        TvMemoryPolicy policy;
        require(policy.update(0, 800 * kMiB, 0, 0, 0, 0) == 530 * kMiB, "leave 270 MiB usable on the TV");
        require(policy.update(100, 800 * kMiB, 0, 0, 144 * kMiB, 0, 0, 0, true) == 530 * kMiB,
            "a first range request can lift the nearby ceiling between polls");
        const auto decoder = TvMemoryPolicy::decoderReserve(0, 0);
        require(decoder == 200 * kMiB && TvMemoryPolicy::decoderReserve(3840, 2160) == decoder
                && TvMemoryPolicy::decoderReserve(1920, 1080) == 50 * kMiB,
            "reserve the decoder by picture area, assuming UHD until known");

        // 400 ms TV plays, nearest levels and player samples, rounded to MiB.
        // Each starts with an empty cache. Later samples exclude the packet and ring floors.
        policy = {};
        auto film = policy.update(0, 859 * kMiB, 0, 0, 0, 0, 0, decoder);
        require(film == 389 * kMiB, "film150 leaves room for the decoder before the first picture");
        film = policy.update(3100, 834 * kMiB, 0, 0, film, 0, 0, decoder);
        require(film == 384 * kMiB, "the opening allowance follows falling usable memory");
        film = policy.update(3500, 810 * kMiB, 0, 0, film, 0, 32 * kMiB, decoder);
        require(film == 384 * kMiB, "already allocated ranges count once");
        film = policy.update(11800, 630 * kMiB, 0, 0, film, 32 * kMiB, 122 * kMiB);
        require(film == 392 * kMiB, "the first picture releases the decoder reserve for normal growth");
        policy = {};
        auto peak = policy.update(0, 847 * kMiB, 0, 0, 0, 0, 0, decoder);
        require(peak == 377 * kMiB, "filmpeak reserves the decoder at open");
        peak = policy.update(30120, 257 * kMiB, 0, 0, 577 * kMiB, 375 * kMiB, 124 * kMiB);
        require(peak == 506 * kMiB, "filmpeak covers unused space even below the growth threshold");
        require(policy.update(30200, 252 * kMiB, 0, 0, peak, 343 * kMiB, 181 * kMiB) == peak,
            "a probe cannot grow the allowance");
        require(policy.update(30300, 252 * kMiB, 0, 0, peak, 366 * kMiB, 5 * kMiB) == 373 * kMiB,
            "a probe trims unbacked space immediately as ranges drain");
        require(policy.update(30400, 196 * kMiB, 0, 0, peak, 375 * kMiB) == 0,
            "a real emergency still overrides the allowance");
        // M1 film150, proc samples around the first swap and the helper's release.
        // Usable KiB = MemAvailable + SwapFree / 2 - 54 MiB.
        policy = {};
        qint64 loan = 501600256;
        const auto sample = [&](int ms, int usableKiB, int swapKiB, int fullUs, qint64 used = -1) {
            loan = policy.update(ms, usableKiB * 1024LL, swapKiB, fullUs, loan, used < 0 ? loan : used);
            return loan;
        };
        sample(0, 462532, 1984, 4615418, 290 * kMiB);
        sample(960, 449218, 1984, 4616117, 290 * kMiB);
        require(sample(1960, 615958, 2620, 4616872, 140 * kMiB) == 501600256,
            "636 KiB of cold pages cannot evict the film");
        const auto first = 501600256 - (274 * kMiB - 244188 * 1024LL);
        require(sample(549940, 244188, 38448, 5060154) == first, "return the shortfall plus a step");
        require(
            sample(550040, 244188, 38448, 5060154, 501600256) == first, "extra transport probes cannot repeat a cut");
        require(sample(550940, 244640, 38448, 5060154) == first - (274 * kMiB - 244640 * 1024LL),
            "each low poll covers the new deficit");
        require(sample(552310, 195430, 38512, 5103885) == 0, "return all extras before webOS kills an app");
        sample(552990, 195354, 47316, 5142394);
        sample(553950, 778294, 44972, 5142538);
        require(sample(554940, 776730, 40768, 5142538) == 0, "wait for sustained recovery");
        sample(555920, 779854, 40536, 5142538);
        require(sample(556940, 781534, 40468, 5142538) == 781534 * 1024LL - 270 * kMiB,
            "the loan returns within seconds even without a range request");

        policy = {};
        loan = 256 * kMiB;
        sample(0, 270 * 1024, 0, 0);
        sample(1000, 255 * 1024, 6000, 60000);
        require(sample(2000, 250 * 1024, 12000, 120000) == 256 * kMiB, "hold down to 250 MiB even under PSI");
        sample(3000, 234 * 1024, 12000, 180000);
        require(sample(4000, 234 * 1024, 17000, 240000) == 176 * kMiB, "PSI alone cannot accelerate cuts");
        require(sample(5000, 234 * 1024, 22000, 300000) == 88 * kMiB, "sustained own paging speeds relief");
        sample(6000, 300 * 1024, 22000, 300000);
        require(sample(6500, 180 * 1024, 22000, 300000) == 0, "an emergency bypasses the poll interval");
        require(policy.update(6600, 800 * kMiB, 22000, 300000, 0, 0, 0, 0, true) == 0,
            "a first range request cannot bypass recovery after an emergency");
        require(sample(7000, 150 * 1024, 22000, 300000) == 0, "stay at the floor during the drop");
        sample(8000, 300 * 1024, 22000, 300000);
        sample(9000, 300 * 1024, 22000, 300000);
        require(sample(10000, 300 * 1024, 22000, 300000) == 30 * kMiB, "grow again after emergency relief");
        auto measured = tv;
        measured.tvAllowanceBytes = loan;
        measured.availableMemoryKnown = false;
        require(!streamingMemoryAllowance(measured), "player pressure overrides the previous allowance");
        tv.distantFilm = true;
        const auto room = streamingMemoryAllowance(tv);
        const auto remux
            = allocateStreamingMemory(floor, computeStreamingCacheTarget(tv), room, 0, 0, 0, 124 * kMiB, 124 * kMiB);
        require(room == 240 * kMiB && remux.curlGrantBytes == 124 * kMiB
                && remux.cache == StreamingCacheTarget { 148 * kMiB, 16 * kMiB },
            "two 64 MiB batches, packets and history fit in 292 MiB with the TV ring");

        const auto shared = [&](qint64 limit, qint64 packets, qint64 raw, qint64 sockets) {
            return allocateStreamingMemory(floor, computeStreamingCacheTarget(tv), limit * kMiB, packets * kMiB,
                124 * kMiB, 124 * kMiB, 124 * kMiB, 124 * kMiB, 124 * kMiB,
                SharedRangeUsage { raw * kMiB, sockets * kMiB });
        };
        const auto empty = shared(240, 0, 0, 0);
        require(empty.cache == StreamingCacheTarget { 192 * kMiB, 96 * kMiB } && empty.curlGrantBytes == 124 * kMiB,
            "unused packet space can carry ranges on the main stream");
        const auto sockets = shared(240, 208, 24, 8);
        require(sockets.cache == StreamingCacheTarget { 192 * kMiB, 88 * kMiB } && sockets.committedExcessBytes == 0,
            "sockets stay separate and unused range grants do not count as resident");
        const auto overlap = shared(240, 208, 32, 8);
        require(overlap.committedExcessBytes == 8 * kMiB, "live ranges still count while they drain");
        require(shared(100, 20, 32, 0).curlGrantBytes == 100 * kMiB,
            "trimming unused shared capacity keeps the covered ranges running");
        const auto trim = [&](qint64 packets, std::optional<SharedRangeUsage> usage, qint64 request = 448) {
            return allocateStreamingMemory(floor, { 288 * kMiB, 144 * kMiB }, 389 * kMiB, packets * kMiB, 404 * kMiB,
                404 * kMiB, 512 * kMiB, request * kMiB, request * kMiB, usage);
        };
        require(trim(380, SharedRangeUsage { 5 * kMiB, 0 }, 384).curlGrantBytes == 384 * kMiB,
            "played packets in a full shared cache leave the request reserve available");
        require(trim(0, SharedRangeUsage { 21 * kMiB, 0 }, 384).curlGrantBytes == 388 * kMiB,
            "decoder startup trims the loan to whole steps beside live packets");
        const auto drainingLoan = trim(4, SharedRangeUsage { 388 * kMiB, 0 });
        require(drainingLoan.curlGrantBytes == 384 * kMiB && drainingLoan.committedExcessBytes == 3 * kMiB,
            "a few MiB of draining ranges do not revoke the entire loan");
        require(trim(4, std::nullopt).curlGrantBytes == 384 * kMiB,
            "an overlapping index read keeps the covered part of the loan");
        require(trim(390, SharedRangeUsage { 21 * kMiB, 0 }).curlGrantBytes == 0,
            "packets consuming the allowance leave no loan");
        const auto squeezed = shared(0, 208, 24, 8);
        require(squeezed.cache == floor && squeezed.curlGrantBytes == 0 && squeezed.committedExcessBytes == 240 * kMiB,
            "memory pressure applies to the whole shared pool");
        require(remux.cache.forwardBytes < empty.cache.forwardBytes,
            "parallel streams must still pay for separate packet and raw space");

        struct Device {
            qint64 total, available, grant, forward;
        };
        // 32, 48 and 64 MiB left above the system reserve.
        for (const auto device :
            { Device { 1024, 288, 16, 32 }, Device { 1536, 304, 28, 32 }, Device { 3072, 448, 28, 42 } }) {
            const StreamingCacheInput memory { .totalMemoryBytes = device.total * kMiB,
                .availableMemoryBytes = device.available * kMiB,
                .availableMemoryKnown = true,
                .constrainedDevice = true };
            const auto allowance = streamingMemoryAllowance(memory);
            const auto result = allocateStreamingMemory(
                floor, computeStreamingCacheTarget(memory), allowance, 0, 0, 0, 32 * kMiB, 28 * kMiB);
            require(result.curlGrantBytes == device.grant * kMiB && result.cache.forwardBytes / kMiB == device.forward,
                "the free memory above the reserve bounds a distant film");
            require(result.cache.forwardBytes + result.cache.backBytes - 48 * kMiB + result.curlGrantBytes <= allowance,
                "the packet queues and ranges never spend the same free bytes");
        }
    }

    // 6. Live libmpv runtime property test: demuxer-max-bytes and demuxer-max-back-bytes
    //    must accept dynamic int64 updates on an initialized headless handle.
    {
        mpv_handle *handle = mpv_create();
        require(handle, "live demuxer scaling test needs a real mpv handle");
        require(mpv_set_option_string(handle, "config", "no") >= 0
                && mpv_set_option_string(handle, "terminal", "no") >= 0
                && mpv_set_option_string(handle, "vo", "null") >= 0 && mpv_set_option_string(handle, "ao", "null") >= 0
                && mpv_set_option_string(handle, "demuxer-max-bytes", "32M") >= 0
                && mpv_set_option_string(handle, "demuxer-max-back-bytes", "16M") >= 0 && mpv_initialize(handle) >= 0,
            "headless mpv initializes with baseline demuxer budgets");

        const auto apply = [&](int64_t forward, int64_t backward) {
            require(mpv_set_property_async(handle, 1, "demuxer-max-bytes", MPV_FORMAT_INT64, &forward) >= 0
                    && mpv_set_property_async(handle, 2, "demuxer-max-back-bytes", MPV_FORMAT_INT64, &backward) >= 0,
                "mpv queues both live demuxer budget updates");
            bool forwardApplied = false;
            bool backwardApplied = false;
            QElapsedTimer timeout;
            timeout.start();
            while (!(forwardApplied && backwardApplied) && timeout.elapsed() < 15000) {
                const auto *event = mpv_wait_event(handle, 0.1);
                if (event->event_id != MPV_EVENT_SET_PROPERTY_REPLY)
                    continue;
                require(event->error >= 0, "mpv acknowledges the live demuxer budget update");
                forwardApplied |= event->reply_userdata == 1;
                backwardApplied |= event->reply_userdata == 2;
            }
            require(forwardApplied && backwardApplied, "mpv acknowledges both live demuxer budget updates");
            int64_t readForward = 0;
            int64_t readBackward = 0;
            require(mpv_get_property(handle, "demuxer-max-bytes", MPV_FORMAT_INT64, &readForward) >= 0
                    && mpv_get_property(handle, "demuxer-max-back-bytes", MPV_FORMAT_INT64, &readBackward) >= 0
                    && readForward == forward && readBackward == backward,
                "mpv reports both acknowledged budgets");
        };
        apply(512 * kMiB, 128 * kMiB);
        apply(64 * kMiB, 32 * kMiB);

        mpv_terminate_destroy(handle);
    }

    return 0;
}
