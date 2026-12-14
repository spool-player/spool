#include "LiveSettingsSync.h"
#include "TestMain.h"

// Settings Sync between two installs through the bundled Emby provider and a
// real server. Opt-in, as live-emby.
SPOOL_TEST_MAIN("live-emby-settings-sync")
{
    QCoreApplication app(argc, argv);
    const auto server = LiveServer::emby();
    return server ? LiveServer::checkSettingsSync(*server) : 77;
}
