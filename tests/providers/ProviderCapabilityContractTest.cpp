#include "provider/ProviderCapabilityContract.h"
#include "TestMain.h"
#include "TestRequire.h"

#include <QVariantList>

#include <functional>
#include <stdexcept>

using namespace Spool;
namespace Contract = ProviderCapabilityContract;

namespace {

using SpoolTests::require;

bool refused(const std::function<void()>& call)
{
    try {
        call();
    } catch (const std::runtime_error& error) {
        return QByteArray(error.what()) == "invalid_capabilities";
    }
    return false;
}

QVariantMap unknownOffers(int count)
{
    QVariantMap offers;
    for (int i = 0; i < count; ++i)
        offers.insert(QStringLiteral("future%1").arg(i), true);
    return offers;
}

} // namespace

SPOOL_TEST_MAIN("provider-capability-contract")
{
    (void)argc;
    (void)argv;
    // A provider may offer what only a newer host knows; the rest still counts.
    const QVariantMap offers { { "search", true }, { "liveTv", false }, { "fromANewerHost", true } };
    require(Contract::decodeOffers(offers) == QVariantMap { { "search", true }, { "liveTv", false } },
        "an unknown offer is ignored and the known ones are kept");
    require(
        Contract::intersect({ { "search", true }, { "liveTv", true } }, offers) == QVariantMap { { "search", true } },
        "only a declared capability offered as true is available");
    require(Contract::decodeOffers(QVariantMap { { "search", true }, { "fromANewerHost", 1 } })
            == QVariantMap { { "search", true } },
        "the value of an unknown offer is not this host's to judge");
    require(refused([] { Contract::decodeOffers(QVariantMap { { "search", 1 } }); }) && refused([] {
        Contract::decodeOffers(QVariantMap { { "search", "true" } });
    }) && refused([] { Contract::decodeOffers(QVariantList { "search" }); }),
        "a known offer that is not a boolean, or a malformed map, is still refused");
    require(Contract::decodeOffers(unknownOffers(64)).isEmpty()
            && refused([] { Contract::decodeOffers(unknownOffers(65)); }),
        "an offer map holds at most 64 keys");

    require(refused([] { Contract::declarations({ "search", "fromANewerHost" }); }),
        "a required capability this host does not know is refused");
    Contract::validateOptional({ "liveTv", "fromANewerHost", "x2", QString(48, 'x') }, { "search" });
    Contract::validateOptional({}, {});
    const QList<QStringList> malformed { { "liveTv", "liveTv" }, { "search" }, { "" }, { "LiveTv" }, { "2d" },
        { "live-tv" }, { "live tv" }, { "liveTv\n" }, { QString(49, 'x') } };
    for (const QStringList& optional : malformed)
        require(refused([&] { Contract::validateOptional(optional, { "search" }); }),
            "optional names are unique, well formed and not also required");
    require(refused([] { Contract::validateOptional(unknownOffers(65).keys(), {}); }),
        "at most 64 optional names are declared");

    require(Contract::known("subtitleSearch") && Contract::operationCapability("subtitleSearch") == "subtitleSearch"
            && Contract::operationCapability("subtitleDownload") == "subtitleSearch",
        "both subtitle operations need the account offer");
    // Frozen: what counts as approved for an install without a record.
    require(Contract::knownBeforeApprovalRecords("search") && Contract::knownBeforeApprovalRecords("liveTv")
            && !Contract::knownBeforeApprovalRecords("subtitleSearch"),
        "a capability added after approvals were recorded is never approved without one");
    return 0;
}
