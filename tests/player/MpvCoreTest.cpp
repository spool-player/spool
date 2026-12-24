#include "player/MpvCore.h"
#include "AudioSession.h"
#include "TestMain.h"
#include "TestRequire.h"

#include <mpv/client.h>

#include <QCoreApplication>
#include <QTemporaryDir>
#include <QUrl>

#include <chrono>
#include <clocale>
#include <memory>

using namespace Spool;
using namespace std::chrono_literals;
using SpoolTests::require;

namespace {

bool has(const MpvCore& core, const char *name)
{
    char *value = mpv_get_property_string(core.handle(), name);
    mpv_free(value);
    return value != nullptr;
}

uint64_t awaitEvent(const MpvCore& core, mpv_event_id wanted)
{
    const auto deadline = std::chrono::steady_clock::now() + 60s;
    while (std::chrono::steady_clock::now() < deadline) {
        const mpv_event *event = mpv_wait_event(core.handle(), 1);
        if (event->event_id == wanted)
            return wanted == MPV_EVENT_HOOK ? static_cast<mpv_event_hook *>(event->data)->id : 0;
    }
    require(false, "mpv sends the event the test waits for");
    return 0;
}

// A file of a gapless playlist, with the hook that holds mpv before the next.
std::shared_ptr<MpvCore> playing(const QByteArray& file)
{
    auto core = MpvCore::own(mpv_create());
    auto *handle = core->handle();
    require(mpv_set_option_string(handle, "ao", "null") >= 0 && mpv_set_option_string(handle, "idle", "yes") >= 0
            && mpv_set_option_string(handle, "gapless-audio", "yes") >= 0 && mpv_initialize(handle) >= 0
            && mpv_hook_add(handle, 0, "on_after_end_file", 0) >= 0,
        "the core starts");
    const char *load[] = { "loadfile", file.constData(), nullptr };
    require(mpv_command(handle, load) >= 0, "the file loads");
    awaitEvent(*core, MPV_EVENT_PLAYBACK_RESTART);
    require(has(*core, "path") && has(*core, "current-ao"), "the file plays with an audio output");
    return core;
}

// The renderer of a window that shows nothing keeps the core. The player then
// has to know that the film is unloaded all the same before the next one starts.
void unloadsWhileItsRendererKeepsIt(std::shared_ptr<MpvCore> core)
{
    const auto renderer = core;
    const auto unloaded = MpvCore::retire(std::move(core));
    require(unloaded.wait_for(60s) == std::future_status::ready, "a core its renderer keeps unloads");
    require(!has(*renderer, "path") && !has(*renderer, "current-ao"), "neither file nor sound is left over");
}

} // namespace

SPOOL_TEST_MAIN("mpv-core")
{
    std::weak_ptr<int> ended;
    {
        QCoreApplication app(argc, argv);
        std::setlocale(LC_NUMERIC, "C");
        QTemporaryDir directory;
        const QByteArray file = QFile::encodeName(
            QUrl(SpoolTests::audioSession(directory.path(), QStringLiteral("core"), 60).url).toLocalFile());

        // Nobody read the events, so mpv takes no further command from here.
        auto congested = playing(file);
        while (mpv_get_property_async(congested->handle(), 0, "pause", MPV_FORMAT_FLAG) >= 0) {
        }
        unloadsWhileItsRendererKeepsIt(std::move(congested));

        // The player had already read about the hook, but went before it answered.
        auto hooked = playing(file);
        const char *stop[] = { "stop", nullptr };
        require(mpv_command(hooked->handle(), stop) >= 0, "the film ends");
        hooked->holdHook(awaitEvent(*hooked, MPV_EVENT_HOOK));
        require(has(*hooked, "current-ao"), "mpv keeps the audio output while it waits in the hook");
        unloadsWhileItsRendererKeepsIt(std::move(hooked));

        const auto last = std::make_shared<int>();
        ended = last;
        playing(file)->keep(last);
    }
    require(ended.expired(), "the application waits for the end of every core");
    return EXIT_SUCCESS;
}
