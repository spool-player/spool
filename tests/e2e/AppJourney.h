#pragma once

#include "MediaBrowserFixture.h"

namespace AppJourney {
// The real GUI journey: the app signs in through the bundled provider for the
// fixture's flavour, then browses, plays, downloads and goes offline.
int run(int argc, char **argv, MediaBrowserFixture::Flavour flavour);
}
