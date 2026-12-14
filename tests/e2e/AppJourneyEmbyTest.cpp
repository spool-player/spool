#include "AppJourney.h"
#include "TestMain.h"

// app-journey through the bundled Emby provider, against the Emby flavour of
// the protocol fixture.
SPOOL_TEST_MAIN("app-journey-emby")
{
    return AppJourney::run(argc, argv, AppJourney::MediaBrowserFixture::Flavour::Emby);
}
