#include "LiveServerChecks.h"
#include "TestMain.h"

// The bundled Jellyfin provider against a real server. Opt-in: set
// SPOOL_LIVE_JELLYFIN to a server that has user SPOOL_LIVE_USER /
// SPOOL_LIVE_PASSWORD and a movies library.
SPOOL_TEST_MAIN("live-jellyfin")
{
    QCoreApplication app(argc, argv);
    const auto server = LiveServer::jellyfin();
    return server ? LiveServer::checkProvider(*server) : 77;
}
