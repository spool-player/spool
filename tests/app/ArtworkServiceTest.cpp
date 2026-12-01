#include "app/ArtworkService.h"
#include "TestMain.h"
#include "app/ArtworkScheduling.h"

#include <QCoreApplication>
#include <QHttp1Configuration>

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <random>
#include <vector>

using namespace Spool;

namespace {

void require(bool condition, const char *message)
{
    if (!condition) {
        std::cerr << "spool-test-require: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

ArtworkRenderRequest poster(int id, int origin)
{
    return { id, QUrl(QStringLiteral("https://origin%1.invalid/%2.png").arg(origin).arg(id)), id * 1000,
        QString::number(id), QByteArrayLiteral("X-Fixture: value") };
}

void renderCancellation()
{
    ArtworkRenderQueue queue;
    for (int id = 1; id <= 10000; ++id)
        queue.enqueue(poster(id, 0));
    queue.enqueue(poster(10001, 1));
    require(queue.cancel(1) && queue.cancel(5000) && queue.cancel(10000), "cancel head, middle and tail by ID");
    require(!queue.cancel(5000) && !queue.cancel(-1), "repeated and unknown cancellations are harmless");
    int inspected = 0;
    const auto next = queue.takeNext([&](const QString& origin) {
        ++inspected;
        return origin == QStringLiteral("https://origin1.invalid");
    });
    require(next && next->requestId == 10001 && inspected == 2,
        "inspect only two origin heads, bypassing thousands of blocked posters");
    require(next->key == QStringLiteral("10001") && next->queuedNs == 10001000
            && next->headers == QByteArrayLiteral("X-Fixture: value"),
        "scheduling preserves request payload and queue timing");
    require(!queue.cancel(next->requestId), "dispatched request is removed from the cancellation index");
    require(!queue.takeNext([](const QString&) { return false; }), "blocked queues stay queued");
    const auto oldest = queue.takeNext([](const QString&) { return true; });
    require(oldest && oldest->requestId == 2 && queue.size() == 9996, "cancellation preserves FIFO and size");
    queue.clear();
    require(queue.empty() && !queue.cancel(2), "clear drops queues and every cancellation handle");
    queue.enqueue(poster(2, 2));
    require(queue.cancel(2) && queue.empty(), "cleared IDs can be reused and the last origin removed");
}

void renderFairness()
{
    // Compare against the previous global FIFO scan while capacities change,
    // completions arrive out of order and queued/active requests get cancelled.
    ArtworkRenderQueue queue;
    std::vector<ArtworkRenderRequest> reference;
    std::vector<ArtworkRenderRequest> active;
    int limits[] = { 2, 3, 1, 4 };
    int inFlight[] = { 0, 0, 0, 0 };
    const auto originIndex = [](const ArtworkRenderRequest& request) { return request.url.host().mid(6, 1).toInt(); };
    std::mt19937 random(1357);
    int nextId = 1;
    for (int step = 0; step < 8000; ++step) {
        const unsigned operation = random() % 5;
        if (operation <= 1) {
            const auto request = poster(nextId++, random() % 4);
            queue.enqueue(request);
            reference.push_back(request);
        } else if (operation == 2) {
            const int id = 1 + random() % nextId;
            const auto pending = std::find_if(
                reference.begin(), reference.end(), [id](const auto& request) { return request.requestId == id; });
            require(queue.cancel(id) == (pending != reference.end()), "cancellation matches the reference FIFO");
            if (pending != reference.end())
                reference.erase(pending);
        } else if (operation == 3 && !active.empty()) {
            const size_t index = random() % active.size();
            --inFlight[originIndex(active[index])];
            active.erase(active.begin() + index);
        } else {
            limits[random() % 4] = 1 + random() % 4;
        }
        for (;;) {
            const auto expected = std::find_if(reference.begin(), reference.end(), [&](const auto& request) {
                const int origin = originIndex(request);
                return inFlight[origin] < limits[origin];
            });
            const auto actual = queue.takeNext([&](const QString& key) {
                const int origin = QUrl(key).host().mid(6, 1).toInt();
                return inFlight[origin] < limits[origin];
            });
            require(bool(actual) == (expected != reference.end()), "only origins with capacity dispatch");
            if (!actual)
                break;
            require(actual->requestId == expected->requestId,
                "global FIFO fairness is exact across blocked and unblocked origins");
            ++inFlight[originIndex(*actual)];
            active.push_back(*actual);
            reference.erase(expected);
        }
        require(queue.size() == static_cast<qsizetype>(reference.size()), "every pending request remains indexed");
    }
}

void prefetchWindow()
{
    ArtworkPrefetchQueue queue;
    const auto url = [](int id) { return QUrl(QStringLiteral("https://prefetch.invalid/%1").arg(id)); };
    queue.enqueue(url(0));
    const QUrl active = queue.takeNext();
    // A slow active fetch survives both cap eviction and repeated retargets.
    for (int id = 1; id <= 10000; ++id) {
        queue.enqueue(url(id));
        queue.enqueue(active);
        require(queue.seenCount() <= ArtworkPrefetchQueue::kCapacity, "continuous browsing has bounded memory");
    }
    require(queue.seenCount() == ArtworkPrefetchQueue::kCapacity, "window includes active and pending identities");
    require(queue.head() == url(9874), "oldest waiting prefetches are evicted in favor of the current window");
    queue.retarget();
    queue.enqueue(active);
    require(queue.empty() && queue.seenCount() == 1, "retarget discards waiting work and deduplicates active work");
    queue.enqueue(url(7));
    queue.enqueue(url(7));
    queue.enqueue(url(8));
    require(queue.takeNext() == url(7) && queue.takeNext() == url(8) && queue.empty(),
        "prefetches are deduplicated and dispatch FIFO");
    queue.retarget();
    require(queue.seenCount() == 3, "retarget retains all in-flight identities");
    queue.complete(active);
    queue.complete(url(7));
    queue.complete(url(8));
    require(queue.seenCount() == 0, "completion or abort releases every retained identity");
    queue.enqueue(active);
    require(!queue.empty(), "completed URLs can be prefetched again after memory eviction");
    queue.retarget();
    require(queue.empty() && queue.seenCount() == 0, "cancel with no active work clears the whole window");
}

void deliveryTicks()
{
    ArtworkDeliveryQueue queue;
    std::vector<int> delivered;
    const auto enqueue = [&](int id) { queue.enqueue([&, id] { delivered.push_back(id); }); };
    for (int id = 0; id < 20; ++id) {
        enqueue(id);
        queue.drain();
    }
    require(delivered.size() == 6 && queue.size() == 14, "separate arrivals share the six-delivery tick budget");
    queue.drain();
    require(delivered.size() == 6, "repeated drains cannot reset the budget");
    queue.beginTick();
    queue.drain();
    require(delivered.size() == 12 && queue.size() == 8, "each tick releases at most six more textures");
    queue.beginTick();
    queue.drain();
    queue.beginTick();
    queue.drain();
    require(delivered.size() == 20 && queue.empty(), "partial final tick drains the queue");
    for (int id = 0; id < 20; ++id)
        require(delivered[id] == id, "deliveries preserve FIFO order across ticks");
    // Callbacks may enqueue and drain synchronously (finished signals).
    queue.beginTick();
    int reentrant = 0;
    std::function<void()> callback = [&] {
        if (++reentrant < 9)
            queue.enqueue(callback);
        queue.drain();
    };
    queue.enqueue(callback);
    queue.drain();
    require(reentrant == 6 && queue.size() == 1, "reentrant completions cannot exceed the tick budget");
    queue.beginTick();
    queue.drain();
    require(reentrant == 9 && queue.empty(), "reentrant tail completes on the next tick");

    struct Owner final : QObject {
        ArtworkDeliveryQueue deliveries;
    };
    auto owner = std::make_unique<Owner>();
    owner->deliveries.enqueue([&] { owner.reset(); });
    owner->deliveries.enqueue([] { require(false, "destroying the owner prevents further delivery"); });
    owner->deliveries.drain(owner.get());
    require(!owner, "a delivery callback can destroy the queue owner");
}

void credentialPolicy()
{
    const QUrl url(QStringLiteral("https://media.invalid/poster.png?size=200"));
    const QUrl alice(QStringLiteral("spool-artwork://alice/poster"));
    const QUrl bob(QStringLiteral("spool-artwork://bob/poster"));
    const QByteArray headers("Authorization: Bearer fixture-a\nX-Fixture: one:two\ninvalid\n:ignored");
    const QString key = artworkCacheKey(alice, url, headers);
    require(key == artworkCacheKey(alice, url, headers), "identical resources have stable memory keys");
    require(key != artworkCacheKey(bob, url, headers) && key != artworkCacheKey(alice, url, "Authorization: other")
            && key != artworkCacheKey(alice, QUrl("https://media.invalid/other.png"), headers)
            && key != artworkCacheKey(alice, url, {}),
        "account, resolved URL and credential changes partition memory cache entries");
    require(!key.contains(QStringLiteral("fixture-a")), "credentials never appear verbatim in memory keys");
    require(artworkCacheKey(url, url, {}) == url.toString(QUrl::FullyEncoded), "public URLs retain cache identity");
    ArtworkByteCache cache(1024);
    cache.insert(key, "alice-image");
    require(cache.get(key) == "alice-image" && cache.get(artworkCacheKey(bob, url, headers)).isEmpty(),
        "same-URL protected bytes cannot cross account partitions");
    cache.clear();
    require(cache.get(key).isEmpty(), "memory release removes protected bytes");
    const auto publicRequest = artworkNetworkRequest(url);
    require(publicRequest.attribute(QNetworkRequest::CacheLoadControlAttribute).toInt() == QNetworkRequest::PreferCache
            && publicRequest.rawHeaderList().empty(),
        "public artwork may reuse URL-only disk cache without credential headers");
    const auto protectedRequest = artworkNetworkRequest(url, headers);
    require(protectedRequest.rawHeader("Authorization") == "Bearer fixture-a"
            && protectedRequest.rawHeader("X-Fixture") == "one:two" && protectedRequest.rawHeaderList().size() == 2,
        "protected requests preserve headers, colon-containing values and ignore malformed lines");
    require(
        protectedRequest.attribute(QNetworkRequest::CacheLoadControlAttribute).toInt() == QNetworkRequest::AlwaysNetwork
            && !protectedRequest.attribute(QNetworkRequest::CacheSaveControlAttribute).toBool(),
        "protected requests bypass both reading and writing the URL-only disk cache");
    require(protectedRequest.attribute(QNetworkRequest::RedirectPolicyAttribute).toInt()
                == QNetworkRequest::UserVerifiedRedirectPolicy
            && protectedRequest.attribute(QNetworkRequest::CookieLoadControlAttribute).toInt()
                == QNetworkRequest::Manual
            && protectedRequest.attribute(QNetworkRequest::CookieSaveControlAttribute).toInt()
                == QNetworkRequest::Manual
            && protectedRequest.attribute(QNetworkRequest::AuthenticationReuseAttribute).toInt()
                == QNetworkRequest::Manual,
        "protected requests require redirect approval and disable shared credentials");
    require(publicRequest.http1Configuration().numberOfConnectionsPerHost() == 32
            && protectedRequest.http1Configuration().numberOfConnectionsPerHost() == 32,
        "HTTP/1 connection ceiling permits adaptive concurrency");
    require(artworkOrigin(QUrl("https://user:password@media.invalid:8443/path?q=1#fragment"))
            == QStringLiteral("https://media.invalid:8443"),
        "origin scheduling ignores path, query, fragment and credentials but keeps port");
}

} // namespace

SPOOL_TEST_MAIN("artwork-service")
{
    QCoreApplication app(argc, argv);
    renderCancellation();
    renderFairness();
    prefetchWindow();
    deliveryTicks();
    credentialPolicy();
    std::cout << "artwork-service: cancellation, FIFO fairness, bounded prefetch, delivery ticks and credential policy "
                 "passed\n";
    return 0;
}
