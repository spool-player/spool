#include "LiveSettingsSync.h"
#include "TestMain.h"

// Settings Sync between two installs through the bundled Jellyfin provider and
// a real server. Opt-in, as live-jellyfin.
SPOOL_TEST_MAIN("live-jellyfin-settings-sync")
{
    QCoreApplication app(argc, argv);
    const auto server = LiveServer::jellyfin();
    return server ? LiveServer::checkSettingsSync(*server) : 77;
}
