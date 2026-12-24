#pragma once

#include "MediaBrowserFixture.h"

namespace AppJourney {
// The real GUI journey: the app signs in through the bundled provider for the
// fixture's flavour, then browses, plays, downloads and goes offline.
int run(int argc, char **argv, MediaBrowserFixture::Flavour flavour);
// Proves on Linux that an app which crashes while it quits fails its journey
// with that crash. The journey and its app are both this binary once more.
int quitCrash(int argc, char **argv);
}
