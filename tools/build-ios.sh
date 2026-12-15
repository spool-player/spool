#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$ROOT/tools/lib/manifest-sources.sh"
[[ "$(uname -s)" == Darwin ]] || { echo 'iOS builds require macOS and Xcode.' >&2; exit 1; }
: "${QT_TARGET_PREFIX:?Set QT_TARGET_PREFIX to the iOS Qt kit}"
: "${QT_HOST_PATH:?Set QT_HOST_PATH to the matching macOS Qt kit}"
export APPLE_SYSTEM=iOS
export APPLE_SDK="${APPLE_SDK:-iphoneos}"
if [[ "$APPLE_SDK" == iphonesimulator ]]; then
  export APPLE_ARCH="${APPLE_ARCH:-$(uname -m)}"
else
  export APPLE_ARCH="${APPLE_ARCH:-arm64}"
fi
export APPLE_DEPLOYMENT_TARGET="${APPLE_DEPLOYMENT_TARGET:-$(toolchain_field "$ROOT" apple.iosDeploymentTarget)}"
# The Qt kit is built for a minimum of its own; building Spool below it links
# with a warning and runs on a system Qt does not support.
qt_minimum="$(sed -n 's/^ *set(QT_SUPPORTED_MIN_IOS_VERSION "\(.*\)")$/\1/p' "$QT_TARGET_PREFIX/lib/cmake/Qt6/Qt6ConfigExtras.cmake" 2>/dev/null | head -1 || true)"
if [[ -n "$qt_minimum" && "${APPLE_DEPLOYMENT_TARGET%%.*}" -lt "${qt_minimum%%.*}" ]]; then
  echo "warning: building for iOS $APPLE_DEPLOYMENT_TARGET, below the Qt kit's minimum of iOS $qt_minimum" >&2
fi
case "$APPLE_SDK:$APPLE_ARCH" in
  iphoneos:arm64|iphonesimulator:arm64|iphonesimulator:x86_64) ;;
  *) echo "error: unsupported iOS SDK/architecture: $APPLE_SDK/$APPLE_ARCH" >&2; exit 1 ;;
esac
# SPOOL_APPLE_APP_STORE=OFF builds the unsigned sideload flavour: every
# bundled provider and provider downloads, as on Android. Store submissions
# keep the default.
case "${SPOOL_APPLE_APP_STORE:-ON}" in
  ON|OFF) ;;
  *) echo "error: SPOOL_APPLE_APP_STORE must be ON or OFF" >&2; exit 1 ;;
esac
if [[ "${APPLE_ARCHIVE:-0}" == 1 ]]; then
  [[ "$APPLE_SDK" == iphoneos ]] || { echo 'Signed archives require APPLE_SDK=iphoneos.' >&2; exit 1; }
  [[ "${SPOOL_APPLE_APP_STORE:-ON}" == ON ]] || { echo 'Store archives require SPOOL_APPLE_APP_STORE=ON.' >&2; exit 1; }
  : "${APPLE_DEVELOPMENT_TEAM:?Archiving requires a signing team}"
  : "${APPLE_EXPORT_OPTIONS:?Set APPLE_EXPORT_OPTIONS to your ExportOptions.plist}"
fi
build_testing=OFF
if [[ "$APPLE_SDK" == iphonesimulator ]]; then build_testing=ON; fi
xcrun --sdk "$APPLE_SDK" --show-sdk-path >/dev/null
bash "$ROOT/tools/apple/build-ios-scanner.sh"
BASE="$ROOT/build/apple/$APPLE_SDK-$APPLE_ARCH"
export APPLE_DEPS_PREFIX="${APPLE_DEPS_PREFIX:-$BASE/prefix}"
case "${BUILD_DEPENDENCIES:-1}" in
  1) bash "$ROOT/tools/apple/build-dependencies.sh" ;;
  mpv) bash "$ROOT/tools/apple/build-dependencies.sh" mpv ;;
  0) ;;
  *) echo 'error: BUILD_DEPENDENCIES must be 0, 1, or mpv' >&2; exit 2 ;;
esac
export PKG_CONFIG_LIBDIR="${APPLE_MPV_PREFIX:+$APPLE_MPV_PREFIX/lib/pkgconfig:}$APPLE_DEPS_PREFIX/lib/pkgconfig"
export PKG_CONFIG_PATH="$PKG_CONFIG_LIBDIR"
ASSETS="$BASE/Spool.xcassets"
mkdir -p "$ASSETS/AppIcon.appiconset"
magick "$ROOT/app/icons/png/spool/1024.png" -background black -alpha remove -alpha off "$ASSETS/AppIcon.appiconset/icon.png"
printf '%s\n' '{"images":[{"filename":"icon.png","idiom":"universal","platform":"ios","size":"1024x1024"}],"info":{"author":"xcode","version":1}}' >"$ASSETS/AppIcon.appiconset/Contents.json"
cmake -S "$ROOT" -B "$BASE/app" -GXcode \
  -DCMAKE_TOOLCHAIN_FILE="$QT_TARGET_PREFIX/lib/cmake/Qt6/qt.toolchain.cmake" \
  -DQT_HOST_PATH="$QT_HOST_PATH" -DCMAKE_PREFIX_PATH="${APPLE_MPV_PREFIX:+$APPLE_MPV_PREFIX;}$APPLE_DEPS_PREFIX;$QT_TARGET_PREFIX" \
  -DQT_ADDITIONAL_PACKAGES_PREFIX_PATH="$APPLE_DEPS_PREFIX" \
  -DCMAKE_FIND_ROOT_PATH="${APPLE_MPV_PREFIX:+$APPLE_MPV_PREFIX;}$APPLE_DEPS_PREFIX;$QT_TARGET_PREFIX" \
  -DQCoro6_DIR="$APPLE_DEPS_PREFIX/lib/cmake/QCoro6" \
  -DCMAKE_OSX_SYSROOT="$APPLE_SDK" -DCMAKE_OSX_ARCHITECTURES="$APPLE_ARCH" \
  -DCMAKE_OSX_DEPLOYMENT_TARGET="$APPLE_DEPLOYMENT_TARGET" \
  -DSPOOL_WEBOS=OFF -DSPOOL_APPLE_APP_STORE="${SPOOL_APPLE_APP_STORE:-ON}" -DBUILD_TESTING="$build_testing" \
  -DSPOOL_APPLE_QML_IMPORT_SCANNER="$ROOT/build/apple/qmlimportscanner/spool-qmlimportscanner" \
  -DSPOOL_IOS_ASSETS="$ASSETS" \
  -DCMAKE_XCODE_ATTRIBUTE_DEVELOPMENT_TEAM="${APPLE_DEVELOPMENT_TEAM:-}" \
  -DCMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED="${APPLE_CODE_SIGNING_ALLOWED:-NO}" \
  -DCMAKE_XCODE_ATTRIBUTE_COMPILER_INDEX_STORE_ENABLE=NO
cmake --build "$BASE/app" --config Release --parallel "${BUILD_JOBS:-$(sysctl -n hw.ncpu)}"
if [[ "$build_testing" == ON ]]; then
  cmake --install "$BASE/app" --config Release --prefix "$BASE/install"
fi
if [[ "${APPLE_ARCHIVE:-0}" == 1 ]]; then
  : "${APPLE_DEVELOPMENT_TEAM:?Archiving requires a signing team}"
  : "${APPLE_EXPORT_OPTIONS:?Set APPLE_EXPORT_OPTIONS to your ExportOptions.plist}"
  xcodebuild -project "$BASE/app/SpoolWebOS.xcodeproj" -scheme spool -configuration Release \
    -destination 'generic/platform=iOS' -archivePath "$BASE/Spool.xcarchive" \
    DEVELOPMENT_TEAM="$APPLE_DEVELOPMENT_TEAM" CODE_SIGNING_ALLOWED=YES archive
  xcodebuild -exportArchive -archivePath "$BASE/Spool.xcarchive" -exportPath "$ROOT/dist/ios" \
    -exportOptionsPlist "$APPLE_EXPORT_OPTIONS"
fi
