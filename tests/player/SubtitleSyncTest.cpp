#include "player/SubtitleSync.h"
#include "app/SettingsController.h"
#include "app/SettingsSchema.h"
#include "cache/DatabaseManager.h"
#include "common/AsyncTask.h"
#include "player/PlayerController.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QCoroTask>
#include <QTemporaryDir>
#include <QThread>

#include <atomic>
#include <cstdlib>
#include <memory>

using namespace Spool;

namespace {

using SpoolTests::require;

class FakeSubtitleSynchronizer final : public SubtitleSynchronizer {
public:
    FakeSubtitleSynchronizer(bool available, SubtitleSyncResult result, QThread *guiThread)
        : m_available(available)
        , m_result(std::move(result))
        , m_guiThread(guiThread)
    {
    }

    bool isAvailable() const override
    {
        return m_available;
    }

    QString backendName() const override
    {
        return QStringLiteral("fake");
    }

    QCoro::Task<SubtitleSyncResult> synchronize(
        SubtitleSyncRequest request, SubtitleSyncCancelToken cancelToken) override
    {
        lastRequest = std::move(request);
        const auto guiThread = m_guiThread;
        const auto result = m_result;
        auto *ranOffGuiThread = &this->ranOffGuiThread;
        co_return co_await Async::deferred(
            Async::background([guiThread, result, cancelToken, ranOffGuiThread]() -> SubtitleSyncResult {
                *ranOffGuiThread = (QThread::currentThread() != guiThread);
                if (cancelToken.isCancelled()) {
                    return {
                        .status = SubtitleSyncStatus::Cancelled,
                        .offsetMs = 0,
                        .confidence = 0.0,
                        .segments = {},
                        .message = QStringLiteral("Cancelled"),
                    };
                }
                return result;
            }));
    }

    SubtitleSyncRequest lastRequest;
    bool ranOffGuiThread = false;

private:
    bool m_available = true;
    SubtitleSyncResult m_result;
    QThread *m_guiThread = nullptr;
};

void testStubBehavior()
{
    StubSubtitleSynchronizer stub;
    require(!stub.isAvailable(), "stub must report unavailable");
    require(stub.backendName() == QLatin1String("stub"), "stub backend name");

    SubtitleSyncRequest request;
    request.audio.uri = QStringLiteral("https://example.invalid/video.mkv");
    request.subtitle.streamIndex = 2;
    request.subtitle.language = QStringLiteral("eng");

    const SubtitleSyncResult result = QCoro::waitFor(stub.synchronize(request));
    require(result.status == SubtitleSyncStatus::NotAvailable, "stub must return NotAvailable");
    require(!result.isSuccess(), "stub must never succeed");
    require(result.offsetMs == 0, "stub must not invent an offset");
    require(result.confidence == 0.0, "stub must not invent a confidence");
    require(result.message.contains(QLatin1String("not available yet"), Qt::CaseInsensitive),
        "stub must explain that sync is not available yet");
}

void testPiecewiseOffsetsAndCancellation()
{
    SubtitleSyncResult piecewise;
    piecewise.status = SubtitleSyncStatus::Succeeded;
    piecewise.offsetMs = 150;
    piecewise.confidence = 0.88;
    piecewise.segments = {
        { .startMs = 0, .endMs = 60000, .offsetMs = 120, .confidence = 0.90 },
        { .startMs = 60000, .endMs = 180000, .offsetMs = -400, .confidence = 0.85 },
    };
    require(piecewise.offsetAtMs(10000) == 120, "first segment offset");
    require(piecewise.offsetAtMs(90000) == -400, "second segment offset");
    require(piecewise.offsetAtMs(240000) == 150, "fallback to global offset outside segments");

    FakeSubtitleSynchronizer fake(true, piecewise, QThread::currentThread());
    require(fake.isAvailable(), "fake synchronizer reports available");

    SubtitleSyncCancelToken token;
    token.cancel();
    const SubtitleSyncResult cancelled = QCoro::waitFor(fake.synchronize({}, token));
    require(fake.ranOffGuiThread, "synchronizer work must run off the GUI thread");
    require(cancelled.status == SubtitleSyncStatus::Cancelled, "cancelled token returns Cancelled");
}

void testPlayerAndSettingsAvailabilityWiring()
{
    QTemporaryDir tempDir;
    require(tempDir.isValid(), "temporary directory");

    DatabaseManager database;
    require(database.initialize(tempDir.filePath(QStringLiteral("settings.db"))), "initialize settings database");

    PlayerController player(nullptr, nullptr, nullptr, QString());
    SettingsController settings(&database, &player, nullptr);

    require(!player.autoSubtitleSyncAvailable(), "player defaults to unavailable stub");
    require(!settings.autoSubtitleSyncAvailable(), "settings defaults to unavailable stub");
    require(findSettingSpec(QStringLiteral("subtitles/autoSync")) != nullptr,
        "subtitles/autoSync must exist in settings schema");

    // Calling runAutoSubtitleSync on the stub must never change subtitleDelayMs.
    player.setSubtitleDelayMs(250);
    player.runAutoSubtitleSync();
    require(player.subtitleDelayMs() == 250, "stub must not alter manual subtitle delay");
    require(player.autoSubtitleSyncStatus().contains(QLatin1String("not available yet"), Qt::CaseInsensitive),
        "player status reports not available yet on stub");

    int playerAvailSignals = 0;
    int settingsAvailSignals = 0;
    QObject::connect(&player, &PlayerController::autoSubtitleSyncAvailableChanged, &player,
        [&playerAvailSignals] { ++playerAvailSignals; });
    QObject::connect(&settings, &SettingsController::autoSubtitleSyncAvailableChanged, &settings,
        [&settingsAvailSignals] { ++settingsAvailSignals; });

    SubtitleSyncResult fakeResult;
    fakeResult.status = SubtitleSyncStatus::Succeeded;
    fakeResult.offsetMs = -350;
    fakeResult.confidence = 0.94;
    player.setSubtitleSynchronizer(
        std::make_unique<FakeSubtitleSynchronizer>(true, fakeResult, QThread::currentThread()));

    require(player.autoSubtitleSyncAvailable(), "player reflects available fake synchronizer");
    require(settings.autoSubtitleSyncAvailable(), "settings reflects available fake synchronizer");
    require(playerAvailSignals == 1, "player emitted autoSubtitleSyncAvailableChanged");
    require(settingsAvailSignals == 1, "settings emitted autoSubtitleSyncAvailableChanged");

    // Resetting back to nullptr restores the stub and hides the option again.
    player.setSubtitleSynchronizer(nullptr);
    require(!player.autoSubtitleSyncAvailable(), "null synchronizer falls back to unavailable stub");
    require(!settings.autoSubtitleSyncAvailable(), "settings hides option again after reset");
    require(playerAvailSignals == 2, "player emitted autoSubtitleSyncAvailableChanged on reset");
    require(settingsAvailSignals == 2, "settings emitted autoSubtitleSyncAvailableChanged on reset");
}

} // namespace

SPOOL_TEST_MAIN("subtitle-sync")
{
    QCoreApplication app(argc, argv);

    testStubBehavior();
    testPiecewiseOffsetsAndCancellation();
    testPlayerAndSettingsAvailabilityWiring();

    return EXIT_SUCCESS;
}
