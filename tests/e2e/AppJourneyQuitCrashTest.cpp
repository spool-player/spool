#include "AppJourney.h"
#include "TestMain.h"

#include <QtGlobal>

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
SPOOL_TEST_MAIN("app-journey-quit-crash")
{
    return AppJourney::quitCrash(argc, argv);
}
#endif
