#!/usr/bin/env bash
set -euo pipefail

# A concurrent job can save objects after this job checked out a different
# revision. Give Ninja and Xcode fresh inputs, including mpv, without touching
# any cached outputs or following symlinks outside the checkout.
git ls-files -z --recurse-submodules | xargs -0 touch -ch --
