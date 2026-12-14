#include "LiveServerChecks.h"
#include "TestMain.h"

// The bundled Emby provider against a real server, as live-jellyfin. Opt-in:
// set SPOOL_LIVE_EMBY to a server that has user SPOOL_LIVE_USER /
// SPOOL_LIVE_PASSWORD and a movies library.
SPOOL_TEST_MAIN("live-emby")
{
    QCoreApplication app(argc, argv);
    const auto server = LiveServer::emby();
    return server ? LiveServer::checkProvider(*server) : 77;
}
