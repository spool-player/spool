#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
# shellcheck source=tools/lib/manifest-sources.sh
source "$ROOT/tools/lib/manifest-sources.sh"
# shellcheck source=tools/lib/prereq-cache.sh
source "$ROOT/tools/lib/prereq-cache.sh"
# shellcheck source=tools/android/gradle-mirror.sh
source "$ROOT/tools/android/gradle-mirror.sh"
# shellcheck source=tools/android/gradle-retry.sh
source "$ROOT/tools/android/gradle-retry.sh"
ABI="${ANDROID_ABI:-x86_64}"
QT_VERSION="${QT_VERSION:-$(toolchain_field "$ROOT" qt.version)}"
MINIMUM_SDK="$(toolchain_field "$ROOT" android.minimumSdk)"
DEPS_PREFIX="${ANDROID_DEPS_PREFIX:-$ROOT/build/android/deps/$ABI}"
if [[ -z "${ANDROID_DEPS_PREFIX:-}" && "${MPV_SRC:-$ROOT/mpv}" -ef "$ROOT/mpv" ]] \
    && prereq_cache_published "android-deps-$ABI"; then
  DEPS_PREFIX="$PREREQ_DIR"
fi
JOBS="${ANDROID_BUILD_JOBS:-$(nproc)}"
# Emulator CI opts in to actual native test APKs; release packaging stays app-only.
ANDROID_BUILD_TESTS="${SPOOL_ANDROID_BUILD_TESTS:-OFF}"
case "${ANDROID_BUILD_TESTS^^}" in
  ON|TRUE|1) ANDROID_BUILD_TESTS=ON ;;
  OFF|FALSE|0) ANDROID_BUILD_TESTS=OFF ;;
  *) echo "error: SPOOL_ANDROID_BUILD_TESTS must be ON or OFF" >&2; exit 1 ;;
esac
# RCC embeds source mtimes, including generated files and cached Qt resources.
# Give every ABI the same timestamp without weakening the universal input check.
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-$(git -C "$ROOT" log -1 --format=%ct)}"
# The Nix setup hooks export every host build input through these variables, and
# Qt's Android toolchain folds QT_ADDITIONAL_PACKAGES_PREFIX_PATH into
# CMAKE_FIND_ROOT_PATH, which androiddeployqt then scans for libraries to bundle.
# Left alone, host GL/X11 libraries end up in the APK. Keep Android prefixes only.
unset CMAKE_PREFIX_PATH CMAKE_INCLUDE_PATH CMAKE_LIBRARY_PATH CMAKE_FRAMEWORK_PATH \
  Qt6_DIR QT_ADDITIONAL_PACKAGES_PREFIX_PATH QT_ADDITIONAL_HOST_PACKAGES_PREFIX_PATH \
  QMAKEPATH QML2_IMPORT_PATH QT_PLUGIN_PATH PKG_CONFIG_PATH
# nixpkgs patches CMake's Unix platform module to drop /usr from the default
# search prefixes, which also stops find_path from looking in the NDK sysroot's
# /usr/include. Put it back so EGL/GLESv2 resolve against the NDK.
NDK_PREFIX_PATH=/usr

case "$ABI" in
  arm64-v8a) QT_ABI_DIR=android_arm64_v8a ;;
  armeabi-v7a) QT_ABI_DIR=android_armv7 ;;
  x86_64) QT_ABI_DIR=android_x86_64 ;;
  *)
    echo "error: unsupported Android ABI: $ABI" >&2
    exit 1
    ;;
esac
QT_PREFIX="${QT_ANDROID_PREFIX:-$ROOT/build/android/qt/$QT_VERSION/$QT_ABI_DIR}"
QCORO_PREFIX="${ANDROID_QCORO_PREFIX:-$ROOT/build/android/qcoro/$ABI}"
QCORO_FROM_STORE=0
if [[ -z "${QT_ANDROID_PREFIX:-}" ]] && prereq_cache_published "android-qt-$ABI"; then
  QT_PREFIX="$PREREQ_DIR/$QT_ABI_DIR"
  # QCoro's key names the store's Qt, so QCoro comes from the store only when
  # the Qt it is built against does.
  if [[ -z "${ANDROID_QCORO_PREFIX:-}" ]] && prereq_cache_locate "android-qcoro-$ABI"; then
    QCORO_PREFIX="$PREREQ_DIR"
    QCORO_FROM_STORE=1
  fi
fi
# Qt's Android toolchain folds this into both CMAKE_PREFIX_PATH and
# CMAKE_FIND_ROOT_PATH, so cross-compiled packages resolve despite the ONLY find
# root mode. It is also what androiddeployqt scans, so it must list Android
# prefixes and nothing else.
export QT_ADDITIONAL_PACKAGES_PREFIX_PATH="$QCORO_PREFIX:$DEPS_PREFIX"

: "${ANDROID_HOME:?run through nix develop .#android}"
: "${ANDROID_NDK_ROOT:?run through nix develop .#android}"
AAPT="$ANDROID_HOME/build-tools/$(toolchain_field "$ROOT" android.buildTools)/aapt"
[[ -x "$AAPT" ]] || {
  echo "error: Android build tools are missing at $(dirname "$AAPT")" >&2
  exit 1
}
[[ -x "$QT_PREFIX/bin/qt-cmake" ]] || {
  echo "error: Android Qt is not built at $QT_PREFIX" >&2
  exit 1
}
[[ -f "$DEPS_PREFIX/lib/libmpv.so" ]] || {
  echo "error: Android dependencies are not built at $DEPS_PREFIX" >&2
  exit 1
}

# shellcheck source=tools/android/signing.sh
source "$ROOT/tools/android/signing.sh"

build_qcoro() {
  local build="$ROOT/build/android/qcoro-build/$ABI"
  local prefix="$QCORO_PREFIX"
  local source="$ROOT/build/android/sources/third-party/qcoro"
  if [[ -f "$prefix/lib/cmake/QCoro6/QCoro6Config.cmake" ]]; then
    printf 'Android QCoro for %s is current\n' "$ABI"
    return
  fi
  # A restored media prefix does not include the QCoro source tree.
  prepare_manifest_source "$ROOT" "$ROOT/tools/manifests/android-third-party.json" qcoro "$source"
  rm -rf "$build" "$prefix"
  "$QT_PREFIX/bin/qt-cmake" -S "$source" -B "$build" -GNinja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_SYSTEM_PREFIX_PATH="$NDK_PREFIX_PATH" \
    -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DQt6_DIR="$QT_PREFIX/lib/cmake/Qt6" \
    -DQt6Core_DIR="$QT_PREFIX/lib/cmake/Qt6Core" \
    -DQt6CorePrivate_DIR="$QT_PREFIX/lib/cmake/Qt6CorePrivate" \
    -DQt6Network_DIR="$QT_PREFIX/lib/cmake/Qt6Network" \
    -DQT_HOST_PATH="${SPOOL_ANDROID_QT_HOST:-}" \
    -DQT_HOST_PATH_CMAKE_DIR="${SPOOL_ANDROID_QT_HOST:-}/lib/cmake" \
    -DQCORO_BUILD_EXAMPLES=OFF \
    -DQCORO_WITH_QTDBUS=OFF \
    -DQCORO_WITH_QML=OFF \
    -DQCORO_WITH_QTQUICK=OFF \
    -DQCORO_WITH_QTWEBSOCKETS=OFF \
    -DQCORO_BUILD_TESTING=OFF \
    -DBUILD_TESTING=OFF
  cmake --build "$build" --parallel "$JOBS"
  cmake --install "$build"
}

verify_apk_minimum_sdk() {
  local apk="$1" badging sdk
  [[ -f "$apk" ]] || {
    echo "error: APK was not generated at $apk" >&2
    exit 1
  }
  badging="$("$AAPT" dump badging "$apk")"
  sdk="$(awk -F "'" '$1 == "sdkVersion:" {print $2}' <<<"$badging")"
  if [[ "$sdk" != "$MINIMUM_SDK" ]]; then
    echo "error: $apk advertises minimum SDK ${sdk:-missing}, expected $MINIMUM_SDK" >&2
    exit 1
  fi
}

build_app() {
  local developer="${1:-OFF}"
  local deployment=Release
  local build="$ROOT/build/android/app-$ABI"
  if [[ "$developer" == ON ]]; then
    deployment=Debug
  elif [[ "$ANDROID_BUILD_TESTS" == ON ]]; then
    build="$ROOT/build/android/app-$ABI-release"
  fi
  rm -rf "$build"
  # Qt Core hashes through the OpenSSL that build-qt6.sh linked from DEPS_PREFIX;
  # the app's provider pin must take the same shared libcrypto, which
  # androiddeployqt bundles from there.
  "$QT_PREFIX/bin/qt-cmake" -S "$ROOT" -B "$build" -GNinja \
    -DQt6_DIR="$QT_PREFIX/lib/cmake/Qt6" \
    -DQt6Core_DIR="$QT_PREFIX/lib/cmake/Qt6Core" \
    -DQt6Gui_DIR="$QT_PREFIX/lib/cmake/Qt6Gui" \
    -DQt6Network_DIR="$QT_PREFIX/lib/cmake/Qt6Network" \
    -DQt6OpenGL_DIR="$QT_PREFIX/lib/cmake/Qt6OpenGL" \
    -DQt6Qml_DIR="$QT_PREFIX/lib/cmake/Qt6Qml" \
    -DQt6Quick_DIR="$QT_PREFIX/lib/cmake/Qt6Quick" \
    -DQt6Sql_DIR="$QT_PREFIX/lib/cmake/Qt6Sql" \
    -DQt6Svg_DIR="$QT_PREFIX/lib/cmake/Qt6Svg" \
    -DQt6WebSockets_DIR="$QT_PREFIX/lib/cmake/Qt6WebSockets" \
    -DQt6LinguistTools_DIR="${SPOOL_ANDROID_QT_HOST:-}/lib/cmake/Qt6LinguistTools" \
    -DQT_HOST_PATH="${SPOOL_ANDROID_QT_HOST:-}" \
    -DQT_HOST_PATH_CMAKE_DIR="${SPOOL_ANDROID_QT_HOST:-}/lib/cmake" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_SYSTEM_PREFIX_PATH="$NDK_PREFIX_PATH" \
    -DBUILD_TESTING="$developer" \
    -DSPOOL_DEV_BUILD="$developer" \
    -DQT_ANDROID_DEPLOYMENT_TYPE="$deployment" \
    -DSPOOL_WEBOS=OFF \
    -DANDROID_ABI="$ABI" \
    -DANDROID_PLATFORM="android-$MINIMUM_SDK" \
    -DANDROID_DEPS_PREFIX="$DEPS_PREFIX" \
    -DOPENSSL_ROOT_DIR="$DEPS_PREFIX" \
    -DOPENSSL_INCLUDE_DIR="$DEPS_PREFIX/include" \
    -DOPENSSL_CRYPTO_LIBRARY="$DEPS_PREFIX/lib/libcrypto.so" \
    -DOPENSSL_USE_STATIC_LIBS=OFF \
    -DQT_ANDROID_SIGN_APK=ON
  # androiddeployqt scans SOURCE_DIR recursively and does not forward
  # QT_QML_IMPORT_SCANNER_EXTRA_ARGS. A cache miss leaves Qt's sources under
  # build/, so scanning the repository deploys imports from Qt's own tests.
  # Restrict its scan to application QML; generated resources remain in qrcFiles.
  local targets=(spool)
  if [[ "$developer" == ON ]]; then
    targets+=(spool-tests spool-e2e-tests)
  fi
  local target
  for target in "${targets[@]}"; do
    python3 - "$build/android-${target}-deployment-settings.json" "$ROOT/qml" <<'PY'
import json
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
settings = json.loads(path.read_text())
settings["qml-root-path"] = [sys.argv[2]]
path.write_text(json.dumps(settings, indent=2) + "\n")
PY
  done
  configure_android_gradle_mirror
  build_apk_target() {
    GRADLE_RETRY_STOP="$build/android-build*/gradlew" \
      gradle_retry cmake --build "$build" --target "$1" --parallel "$JOBS"
  }

  build_apk_target spool_make_apk

  local app_package="$build/android-build"
  if [[ "$developer" == ON ]]; then
    app_package="$build/android-build-spool"
  fi
  local apk="$app_package/spool.apk"
  verify_apk_minimum_sdk "$apk"
  mkdir -p "$ROOT/dist/android"
  if [[ "$developer" == ON ]]; then
    # Same production app and ID, packaged by Qt's standard developer mode and
    # signed with a throwaway key.
    # Never replace the signed non-debuggable release/universal inputs.
    cp -f "$apk" "$ROOT/dist/android/spool-e2e-app-${ABI}.apk"
    for target in spool-tests spool-e2e-tests; do
      build_apk_target "${target}_make_apk"
      apk="$build/android-build-${target}/${target}.apk"
      verify_apk_minimum_sdk "$apk"
      cp -f "$apk" "$ROOT/dist/android/${target}-${ABI}.apk"
    done
  else
    cp -f "$apk" "$ROOT/dist/android/spool-${ABI}.apk"
  fi
}

# The universal APK is built from these, not spliced out of the per-ABI APKs:
# res/values/libs.xml names every bundled library with its ABI in front of it,
# and that file is compiled into resources.arsc, which is not something to edit
# afterwards. Staging the Gradle project each ABI was packaged from lets one
# job put the union of those arrays back and package it properly.
#
# The native libraries are left out. They are the largest thing here by two
# orders of magnitude, and the universal build takes the stripped ones straight
# out of this ABI's APK instead.
stage_universal_inputs() {
  local build="$ROOT/build/android/app-$ABI/android-build"
  if [[ "$ANDROID_BUILD_TESTS" == ON ]]; then
    build="$ROOT/build/android/app-$ABI-release/android-build"
  fi
  local staged="$ROOT/dist/android/universal-inputs/$ABI"
  rm -rf "$staged"
  mkdir -p "$staged/libs"
  cp -a "$build/AndroidManifest.xml" "$build/build.gradle" "$build/gradle.properties" \
    "$build/gradlew" "$build/gradle" "$build/res" "$build/src" "$build/assets" "$staged/"
  cp -a "$build"/libs/*.jar "$staged/libs/"
  # gradle.properties points Gradle at the Qt installation for the Java and
  # resource sources every Qt app shares. Carry a copy so the universal build
  # needs no Qt tree of its own, and name it by a path relative to the project.
  cp -a "$QT_PREFIX/src/android/java" "$staged/qt-android"
  sed -i -e 's#^qtAndroidDir=.*#qtAndroidDir=qt-android#' \
    -e 's#^qt5AndroidDir=.*#qt5AndroidDir=qt-android#' "$staged/gradle.properties"
}

# build_qcoro_into DEST: QCoro for the prerequisite store.
build_qcoro_into() {
  QCORO_PREFIX="$1"
  build_qcoro
}

prepare_keystore
if (( QCORO_FROM_STORE )) && prereq_cache_locate "android-qcoro-$ABI"; then
  prereq_cache_ensure --in-place build_qcoro_into
else
  build_qcoro
fi
# One package serves televisions and handsets. What used to be two builds per
# ABI differing only in a manifest is now one; the form factor is asked of the
# system at runtime and the launch screen comes from a resource qualifier.
build_app OFF
stage_universal_inputs
if [[ "$ANDROID_BUILD_TESTS" == ON ]]; then
  # These are debuggable: the release key must not touch them.
  use_debug_key
  build_app ON
fi
printf 'Android APK:\n  %s\n' "$ROOT/dist/android/spool-${ABI}.apk"
