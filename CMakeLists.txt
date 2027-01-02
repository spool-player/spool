cmake_minimum_required(VERSION 3.22)

file(READ "${CMAKE_CURRENT_LIST_DIR}/VERSION" SPOOL_VERSION)
string(STRIP "${SPOOL_VERSION}" SPOOL_VERSION)
if(NOT SPOOL_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "VERSION must contain a semantic version such as 0.2.1")
endif()

project(SpoolWebOS VERSION "${SPOOL_VERSION}" LANGUAGES C CXX)

set(SPOOL_APPLE_MOBILE OFF)
if(IOS OR CMAKE_SYSTEM_NAME STREQUAL "tvOS")
    set(SPOOL_APPLE_MOBILE ON)
endif()

if(WIN32)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

set(SPOOL_WEBOS_DEFAULT OFF)
if(CMAKE_CROSSCOMPILING AND NOT ANDROID AND NOT SPOOL_APPLE_MOBILE)
    set(SPOOL_WEBOS_DEFAULT ON)
endif()
option(SPOOL_WEBOS "Build the webOS Starfish/native-surface client" ${SPOOL_WEBOS_DEFAULT})
option(TOUCHSCREEN "Enable mobile touchscreen interactions (runtime-disabled on TVs)" ${ANDROID})
if(IOS)
    set(TOUCHSCREEN ON)
endif()
option(SPOOL_DEV_BUILD "Favor faster local development builds over smallest release artifacts" OFF)
option(SPOOL_DIAGNOSTICS "Build debug lifecycle/process/watchdog diagnostics" OFF)
option(SPOOL_DIAGNOSTICS_STACKDUMP "Allow diagnostics to request gdb stack dumps" OFF)
option(SPOOL_DIAGNOSTICS_ABORT_ON_HANG "Abort after watchdog hang diagnostics are written" OFF)
option(SPOOL_ARTWORK_ASPECT_DIAGNOSTICS "Log artwork decode requests whose target aspect would stretch the source" OFF)
option(SPOOL_IMAGE_SUBTITLE_DIAGNOSTICS
    "Log image subtitle crop, segmentation, geometry, and recoloring per subtitle event" OFF)
option(SPOOL_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
set(SPOOL_MACOS_CREDENTIAL_SERVICE "com.sachk.spool.dev" CACHE STRING
    "macOS Keychain service used for persisted session tokens")
option(SPOOL_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
# Where the app may take provider code from. Release builds are open; a build
# submitted to Google Play or the App Store is curated (store catalogues only)
# or bundled (no downloads). See docs/providers.md.
set(SPOOL_PROVIDER_SOURCES "open" CACHE STRING "Provider sources: open, curated or bundled")
set_property(CACHE SPOOL_PROVIDER_SOURCES PROPERTY STRINGS open curated bundled)
option(SPOOL_APPLE_APP_STORE "Bundle only providers approved for Apple App Store builds" OFF)
if(SPOOL_APPLE_APP_STORE)
    set(SPOOL_PROVIDER_SOURCES "bundled" CACHE STRING "Provider sources: open, curated or bundled" FORCE)
endif()
if(NOT SPOOL_PROVIDER_SOURCES MATCHES "^(open|curated|bundled)$")
    message(FATAL_ERROR "SPOOL_PROVIDER_SOURCES must be open, curated or bundled, not '${SPOOL_PROVIDER_SOURCES}'")
endif()
include(CTest)

set(MPV_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/mpv" CACHE PATH "mpv source tree")
set(MPV_ACTIVE_SOURCE_DIR "${MPV_SOURCE_DIR}")
set(MPV_WEBOS_BUILD_DIR "${MPV_SOURCE_DIR}/build/webos-libmpv" CACHE PATH "webOS libmpv build directory")

if(SPOOL_DEV_BUILD)
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION OFF)
endif()

if(NOT MSVC)
    find_program(CCACHE_PROGRAM ccache)
    if(CCACHE_PROGRAM)
        foreach(language IN ITEMS C CXX)
            if(NOT DEFINED CMAKE_${language}_COMPILER_LAUNCHER)
                set(CMAKE_${language}_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
            endif()
        endforeach()
    endif()
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    find_package(PkgConfig REQUIRED)
endif()

set(SPOOL_QT_COMPONENTS
    Core
    Gui
    Network
    Qml
    Quick
    Sql
    OpenGL
    LinguistTools
    ShaderTools
    WebSockets
    Svg
)
if(SPOOL_WEBOS)
    set(OPENSSL_USE_STATIC_LIBS FALSE)
    set(SPOOL_QT_MIN_VERSION 6.11)
    list(APPEND SPOOL_QT_COMPONENTS
        GuiPrivate
        QuickLayouts
        WaylandClient
    )
else()
    set(SPOOL_QT_MIN_VERSION 6.11)
    # rhi/qrhi.h is how the video item reaches the graphics device it shares
    # with libplacebo, and how the swapchain is asked what the display can show.
    if(NOT ANDROID)
        list(APPEND SPOOL_QT_COMPONENTS GuiPrivate)
    endif()
    if(UNIX AND NOT APPLE AND NOT ANDROID)
        list(APPEND SPOOL_QT_COMPONENTS DBus)
    endif()
endif()
find_package(Qt6 ${SPOOL_QT_MIN_VERSION} REQUIRED COMPONENTS ${SPOOL_QT_COMPONENTS})
if(SPOOL_APPLE_MOBILE)
    set(SPOOL_APPLE_QML_IMPORT_SCANNER "" CACHE FILEPATH "Patched pinned macOS QML import scanner")
    if(NOT EXISTS "${SPOOL_APPLE_QML_IMPORT_SCANNER}")
        message(FATAL_ERROR "Build tvOS with tools/build-tvos.sh to supply the patched host QML import scanner")
    endif()
    set_target_properties(Qt6::qmlimportscanner PROPERTIES
        IMPORTED_LOCATION "${SPOOL_APPLE_QML_IMPORT_SCANNER}"
        IMPORTED_LOCATION_RELEASE "${SPOOL_APPLE_QML_IMPORT_SCANNER}"
        IMPORTED_LOCATION_DEBUG "${SPOOL_APPLE_QML_IMPORT_SCANNER}"
        IMPORTED_LOCATION_RELWITHDEBINFO "${SPOOL_APPLE_QML_IMPORT_SCANNER}"
        IMPORTED_LOCATION_MINSIZEREL "${SPOOL_APPLE_QML_IMPORT_SCANNER}")
endif()
find_package(QCoro6 0.13 REQUIRED COMPONENTS Core Network)

qt_standard_project_setup(
    REQUIRES ${SPOOL_QT_MIN_VERSION}
    I18N_TRANSLATED_LANGUAGES en_US en_GB en_AU
)
include(cmake/platform/Common.cmake)
include(cmake/Zstd.cmake)

# The launch screen carries the version, so it is rendered per build rather
# than kept in the tree. tools/generate-splash.sh is the whole of the drawing;
# configuring is enough to get it, so no platform needs a second command.
if(ANDROID)
    set(spool_splash_platform "android")
elseif(SPOOL_WEBOS)
    set(spool_splash_platform "webos")
else()
    set(spool_splash_platform "desktop")
endif()
set(SPOOL_SPLASH_DIR "${CMAKE_CURRENT_BINARY_DIR}/splash/${spool_splash_platform}" CACHE PATH
    "Directory the generated launch screen is written to")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/VERSION"
    "${CMAKE_CURRENT_SOURCE_DIR}/app/icons/spool.svg"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate-splash.sh"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/manifests/splash.json"
)
execute_process(
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate-splash.sh"
        --platform "${spool_splash_platform}"
        --out "${SPOOL_SPLASH_DIR}"
        --version "${PROJECT_VERSION}"
    RESULT_VARIABLE spool_splash_result
    OUTPUT_VARIABLE spool_splash_output
    ERROR_VARIABLE spool_splash_output
)
if(NOT spool_splash_result EQUAL 0)
    message(FATAL_ERROR "Rendering the launch screen failed:\n${spool_splash_output}")
endif()
message(STATUS "${spool_splash_output}")


# FindPkgConfig otherwise retains a previous worktree's libmpv even
# after the native shell has populated the current checkout's prefix.
if(NOT CMAKE_CROSSCOMPILING AND NOT WIN32 AND NOT SPOOL_WEBOS AND NOT ANDROID AND NOT SPOOL_APPLE_MOBILE)
    unset(__pkg_config_checked_MPV CACHE)
    unset(pkgcfg_lib_MPV_mpv CACHE)
    unset(SPOOL_CURL_TEST_MPV CACHE)
endif()
spool_resolve_platform_dependencies()

# Immutable Nix sources have no Git metadata. Only native checkouts
# can compare the embedded git describe revision with the submodule.
if(TARGET PkgConfig::MPV AND NOT CMAKE_CROSSCOMPILING AND EXISTS "${MPV_ACTIVE_SOURCE_DIR}/.git")
    find_package(Git REQUIRED)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${MPV_ACTIVE_SOURCE_DIR}"
        rev-parse --absolute-git-dir OUTPUT_VARIABLE mpv_git_dir
        OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${mpv_git_dir}/HEAD")
    set(mpv_check "${CMAKE_CURRENT_BINARY_DIR}/CheckMpvRevision.cmake")
    configure_file(cmake/CheckMpvRevision.cmake.in "${mpv_check}" @ONLY)
    include("${mpv_check}")
    add_custom_target(check-mpv-revision COMMAND "${CMAKE_COMMAND}" -P "${mpv_check}" VERBATIM)
    set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${mpv_check}")
endif()

if(SPOOL_WEBOS OR TARGET check-mpv-revision)
    # webOS must know this before the player thread loads libmpv.
    set(mpv_options "${MPV_ACTIVE_SOURCE_DIR}/options/options.c")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${mpv_options}")
    file(STRINGS "${mpv_options}" mpv_sub_sdf_release LIMIT_COUNT 1 REGEX "\"sub-sdf-release\"")
    list(LENGTH mpv_sub_sdf_release has_sub_sdf_release)
    set_property(SOURCE src/player/MpvOptionProfile.cpp tests/player/MpvOptionProfileTest.cpp
        APPEND PROPERTY COMPILE_DEFINITIONS SPOOL_MPV_SUB_SDF_RELEASE=${has_sub_sdf_release})
endif()

# Core never includes src/providers/ (native providers); every media source
# is reached through src/provider/. tools/check-module-seam.sh enforces it
# as the module-seam test.

# Per-OS abstractions. No backend and no UI knowledge.
set(SPOOL_PLATFORM_SOURCES
    src/platform/LocalPlaybackMediaSession.h
    src/platform/MpvConfigPolicy.h
    src/platform/PlatformDisplayOutput.h
    src/platform/NativeAppWindow.h
    src/platform/PlatformApplicationServices.h
    src/platform/PlatformCapabilities.h
    src/platform/PlatformLocalMediaSession.h
    src/platform/PlatformRemoteMediaSession.h
    src/platform/PlatformPaths.h
    src/platform/common/PlatformPaths.cpp
    src/platform/PlatformPerformanceSampler.h
    src/platform/PlatformPlaybackRuntime.h
    src/platform/PlatformPlaybackSurface.h
    src/platform/PlatformProcess.h
    src/platform/PlatformSettingsPolicy.h
    src/platform/PlatformStartup.h
    src/platform/DeviceIdentity.cpp
    src/platform/DeviceIdentity.h
    src/platform/PlatformSystemProbes.h
    src/platform/PlatformStreamingMemory.cpp
    src/platform/ScreenSaverInhibitor.h
    src/platform/common/LocalPlaybackMediaSession.cpp
    src/platform/common/NativeAppWindowCommon.cpp
    src/platform/common/PlatformDisplayOutput.cpp
    src/platform/common/PlatformLocalMediaSession.cpp
    src/platform/common/ScreenSaverInhibitor.cpp
    src/platform/common/PlatformRemoteMediaSession.cpp
    src/platform/CoreDumps.h
    src/platform/common/CoreDumps.cpp
)

# libmpv facade and playback state.
set(SPOOL_PLAYER_SOURCES
    src/player/AndroidZeroCopyPolicy.cpp
    src/player/AndroidZeroCopyPolicy.h
    src/player/MpvCore.cpp
    src/player/LinkMeter.h
    src/player/MpvCore.h
    src/player/MpvLifecycle.cpp
    src/player/MpvLifecycle.h
    src/player/MpvOptionProfile.cpp
    src/player/MpvOptionProfile.h
    src/player/MpvVideoItem.cpp
    src/player/MpvVideoItem.h
    src/player/PlayQueueController.cpp
    src/player/PlayQueueController.h
    src/player/PlayQueueOutlineModel.cpp
    src/player/PlayQueueOutlineModel.h
    src/player/PlaybackFailurePolicy.cpp
    src/player/PlaybackFailurePolicy.h
    src/player/PlaybackPositionTracker.cpp
    src/player/PlaybackPositionTracker.h
    src/player/PlaybackReporter.cpp
    src/player/PlaybackReporter.h
    src/player/MediaSegmentTracker.cpp
    src/player/MediaSegmentTracker.h
    src/player/PlaybackTimeline.cpp
    src/player/PlaybackTimeline.h
    src/player/PlaybackTrackParser.cpp
    src/player/PlaybackTrackParser.h
    src/player/PlaybackTrackState.cpp
    src/player/PlaybackTrackState.h
    src/player/PlayerController.cpp
    src/player/PlayerController.h
    src/player/QueueStall.h
    src/player/RenderTargetProfile.cpp
    src/player/RenderTargetProfile.h
    src/player/UpNextPolicy.cpp
    src/player/UpNextPolicy.h
)

# Application plumbing that does not name a media backend.
set(SPOOL_SHELL_SOURCES
    src/app/ArtworkImageProvider.cpp
    src/app/ArtworkImageProvider.h
    src/app/ArtworkPrefetcher.h
    src/app/ArtworkConcurrency.cpp
    src/app/ArtworkConcurrency.h
    src/app/ArtworkService.cpp
    src/app/ArtworkService.h
    src/app/ArtworkScheduling.cpp
    src/app/ArtworkScheduling.h
    src/app/TrickplayDecoder.cpp
    src/app/TrickplayDecoder.h
    src/app/TrickplayService.cpp
    src/app/TrickplayService.h
    src/app/PendingRowGuard.cpp
    src/app/PendingRowGuard.h
    src/app/ReaderView.cpp
    src/app/ReaderView.h
    src/app/TouchSpeed.cpp
    src/app/TouchSpeed.h
    src/app/TrickplayPreviewItem.cpp
    src/app/TrickplayPreviewItem.h
    src/app/BrowseIndex.cpp
    src/app/BrowseIndex.h
    src/app/BrowseSessionController.cpp
    src/app/BrowseSessionController.h
    src/app/ContentModelController.cpp
    src/app/ContentModelController.h
    src/app/CollectionEditingController.cpp
    src/app/CollectionEditingController.h
    src/app/DownloadManager.cpp
    src/app/DownloadManager.h
    src/platform/AndroidDownloadStorage.cpp
    src/platform/AndroidDownloadStorage.h
    src/platform/NetworkInUse.cpp
    src/platform/NetworkInUse.h
    src/app/RemoteTargetsController.cpp
    src/app/RemoteTargetsController.h
    src/app/HomeModelController.cpp
    src/app/HomeModelController.h
    src/app/LiveSessionOpener.cpp
    src/app/LiveSessionOpener.h
    src/app/LiveTvController.cpp
    src/app/LiveTvController.h
    src/app/LiveTvGuideModel.cpp
    src/app/LiveTvGuideModel.h
    src/app/LocalThumbnail.cpp
    src/app/LocalThumbnail.h
    src/app/LibraryPrefetchController.cpp
    src/app/LibraryPrefetchController.h
    src/app/SearchController.cpp
    src/app/SearchController.h
    src/models/WatchHistoryModel.cpp
    src/models/WatchHistoryModel.h
    src/app/UserItemStateController.cpp
    src/app/UserItemStateController.h
    src/app/CpuTopology.cpp
    src/app/CpuTopology.h
    src/app/LocalizationManager.cpp
    src/app/LocalizationManager.h
    src/app/LibraryQuery.cpp
    src/app/LibraryQuery.h
    src/app/MemoryBudget.cpp
    src/app/MemoryBudget.h
    src/app/StreamingCachePolicy.cpp
    src/app/StreamingCachePolicy.h
    src/app/PlaybackStopPolicy.h
    src/app/RouterController.cpp
    src/app/RouterController.h
    src/app/SettingsController.cpp
    src/app/SettingsController.h
    src/player/AudioFilters.cpp
    src/player/AudioFilters.h
    src/app/SettingsSchema.cpp
    src/app/SettingsSchema.h
    src/app/SettingsSyncController.cpp
    src/app/SettingsSyncController.h
    src/app/AudioLibrarySync.cpp
    src/app/AudioLibrarySync.h
    src/app/SettingsSyncDocument.cpp
    src/app/SettingsSyncDocument.h
    src/app/SettingsStorage.cpp
    src/app/SettingsStorage.h
    src/app/AudioChainFile.cpp
    src/app/AudioChainFile.h
    src/app/AudioFilterSharing.cpp
    src/app/AudioFilterSharing.h
    src/app/FilterCatalog.cpp
    src/app/FilterCatalog.h
    src/app/DisplayFormat.h
    src/app/ShortcutRegistry.cpp
    src/app/ShortcutRegistry.h
    src/app/SignIn.h
    src/app/LaunchParameters.cpp
    src/app/LaunchParameters.h
    src/app/OpenRequests.cpp
    src/app/OpenRequests.h
    src/app/UpdateManifest.cpp
    src/app/UpdateManifest.h
    src/app/AppController.cpp
    src/app/AppController.h
    src/app/AppControllerRemote.cpp
    src/app/AppControllerSources.cpp
    src/app/AppControllerPlayProblem.cpp
    src/app/PlayAttempt.h
    src/app/PlayOutbox.cpp
    src/app/PlayOutbox.h
    src/app/PlayProblem.cpp
    src/app/PlayProblem.h
    src/app/RebufferMonitor.cpp
    src/app/RebufferMonitor.h
    src/app/GroupClock.cpp
    src/app/GroupClock.h
    src/app/GroupPlaybackController.cpp
    src/app/GroupPlaybackController.h
    src/cache/DatabaseManager.cpp
    src/cache/DatabaseManager.h
    src/cache/StateCopy.cpp
    src/cache/StateCopy.h
    src/common/AsyncTask.h
    src/common/Gathering.h
    src/common/ByteSize.cpp
    src/common/ByteSize.h
    src/common/LogRotation.h
    src/common/MetaJson.h
    src/common/HomeNetwork.cpp
    src/common/HomeNetwork.h
    src/common/HttpRequest.cpp
    src/common/LentFile.cpp
    src/common/LentFile.h
    src/common/QrCode.cpp
    src/common/QrCode.h
    src/common/qrcodegen/qrcodegen.cpp
    src/common/qrcodegen/qrcodegen.hpp
    src/common/HttpRequest.h
    src/common/RangedDownload.cpp
    src/common/RangedDownload.h
    src/common/RequestGeneration.h
    src/common/SavedChanges.cpp
    src/common/SavedChanges.h
    src/common/FileLock.cpp
    src/common/FileLock.h
    src/common/StateFile.cpp
    src/common/StateFile.h
    src/common/StorageSpace.cpp
    src/common/StorageSpace.h
    src/common/UserErrorFormatter.cpp
    src/common/UserErrorFormatter.h
    src/common/OpenSslProviderPin.cpp
    src/common/OpenSslProviderPin.h
    src/common/TlsTrust.cpp
    src/common/TlsTrust.h
    src/common/VariantUtils.cpp
    src/common/VariantUtils.h
    src/media/MediaLength.cpp
    src/media/MediaLength.h
    src/media/MediaTypes.cpp
    src/media/MediaTypes.h
    src/media/LiveTv.h
    src/media/SeriesTrackPreferences.h
    src/models/LibraryListModel.cpp
    src/models/LibraryListModel.h
    src/models/MovieGridModel.cpp
    src/models/MovieGridModel.h
    src/provider/ArtworkSource.h
    src/provider/Catalog.h
    src/provider/GroupPlayback.h
    src/provider/PlaybackSource.h
    src/provider/PortableProvider.cpp
    src/provider/PortableProvider.h
    src/provider/Provider.h
    src/provider/ProviderCapabilities.h
    src/provider/ProviderCapabilityContract.cpp
    src/provider/ProviderCapabilityContract.h
    src/provider/ProviderExtensionData.cpp
    src/provider/ProviderExtensionData.h
    src/provider/ProviderLogging.h
    src/provider/ItemStateLedger.cpp
    src/provider/ItemStateLedger.h
    src/provider/PlaybackReply.cpp
    src/provider/PlaybackReply.h
    src/provider/ProviderIssue.cpp
    src/provider/ProviderIssue.h
    src/provider/ProviderMediaPage.cpp
    src/provider/ProviderMediaPage.h
    src/provider/ProviderPackage.cpp
    src/provider/ProviderPackage.h
    src/provider/ProviderQmlCache.cpp
    src/provider/ProviderQmlCache.h
    src/provider/MediaDomain.cpp
    src/provider/ProviderRegistry.cpp
    src/provider/AccountState.h
    src/provider/ProviderRegistry.h
    src/provider/ProviderStore.cpp
    src/provider/ProviderStore.h
    src/provider/ProviderUpdateSchedule.cpp
    src/provider/ProviderUpdateSchedule.h
    src/provider/ProviderUiContext.cpp
    src/provider/ProviderUiContext.h
    src/provider/ScriptBridge.cpp
    src/provider/ScriptBridge.h
    src/provider/LanProbe.cpp
    src/provider/LanProbe.h
    src/provider/ScriptRuntime.cpp
    src/provider/ScriptRuntime.h
    src/provider/LinkEstimate.cpp
    src/provider/LinkEstimate.h
    src/provider/SpeedTest.cpp
    src/provider/SpeedTest.h
    src/provider/SearchSource.h
    src/provider/DownloadSource.h
    src/provider/LiveTvSource.h
    src/provider/SourceHub.cpp
    src/provider/SourceHubRemote.cpp
    src/provider/SourceHub.h
    src/provider/SourceRanking.cpp
    src/provider/SourceRanking.h
    src/provider/StreamQualityControl.h
    src/provider/UserItemStateSink.h
    src/provider/WeakCollections.cpp
    src/provider/WeakCollections.h
    src/diagnostics/Diagnostics.cpp
    src/diagnostics/Diagnostics.h
    src/diagnostics/InputLatencyMonitor.cpp
    src/diagnostics/InputLatencyMonitor.h
    src/diagnostics/RenderBenchmark.cpp
    src/diagnostics/RenderBenchmark.h
    src/diagnostics/SystemPerformanceMonitor.cpp
    src/diagnostics/SystemPerformanceMonitor.h
)

# The one native provider: media in a folder, and the contract's fixture.
set(SPOOL_LOCAL_SOURCES
    src/providers/local/LocalProvider.cpp
    src/providers/local/LocalProvider.h
)

# Only DirectWrite needs its lazily populated font families warmed off the
# GUI thread (see FontFallbackWarmup.h); main.cpp starts it on Windows alone.
if(WIN32)
    list(APPEND SPOOL_SHELL_SOURCES
        src/common/FontFallbackWarmup.cpp
        src/common/FontFallbackWarmup.h
    )
endif()

set(SPOOL_CORE_SOURCES
    ${SPOOL_PLATFORM_SOURCES}
    ${SPOOL_PLAYER_SOURCES}
    ${SPOOL_SHELL_SOURCES}
    ${SPOOL_LOCAL_SOURCES}
)

add_library(spool-core STATIC ${SPOOL_CORE_SOURCES})
if(TARGET check-mpv-revision)
    add_dependencies(spool-core check-mpv-revision)
endif()

# Raw preview decoding uses the same libjpeg selected by the Qt toolchain,
# never a bundled second codec. The compact scene-graph textures use QRhi.
find_package(Qt6 REQUIRED COMPONENTS GuiPrivate)
find_package(Qt6BundledLibjpeg QUIET CONFIG)
if(TARGET Qt6::BundledLibjpeg)
    find_package(Qt6 REQUIRED COMPONENTS JpegPrivate)
    target_link_libraries(spool-core PUBLIC Qt6::BundledLibjpeg Qt6::JpegPrivate Qt6::GuiPrivate)
    target_compile_definitions(spool-core PUBLIC SPOOL_QT_BUNDLED_JPEG=1)
else()
    find_package(JPEG REQUIRED)
    target_link_libraries(spool-core PUBLIC JPEG::JPEG Qt6::GuiPrivate)
endif()

if(APPLE)
    target_sources(spool-core PRIVATE src/platform/apple/AppleNetworkInUse.mm)
    set_source_files_properties(src/platform/apple/AppleNetworkInUse.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(spool-core PRIVATE "-framework Network")
endif()

# The speed test alone, without a window or a profile: on a simulated line for
# tests/transport/speedlines.py, or from a shell on a device, beside the
# libraries of the installed app.
if(NOT ANDROID AND NOT SPOOL_APPLE_MOBILE)
    # Qt's helper, so that a static Qt brings its TLS plugin as it does for the app.
    qt_add_executable(spool-speed-probe tests/transport/speed_probe.cpp)
    set_target_properties(spool-speed-probe PROPERTIES EXCLUDE_FROM_ALL TRUE)
    target_include_directories(spool-speed-probe PRIVATE src)
    target_link_libraries(spool-speed-probe PRIVATE spool-core)
    if(SPOOL_WEBOS)
        set_target_properties(spool-speed-probe PROPERTIES BUILD_RPATH "\$ORIGIN/../lib")
    endif()
endif()

qt_add_executable(spool
    src/main.cpp
    src/app/GraphicsStartup.cpp
    src/app/GraphicsStartup.h
)

target_sources(spool PRIVATE
    src/automation/LocalCommandServer.cpp
    src/automation/LocalCommandServer.h
    src/automation/LocalControlProtocol.cpp
    src/automation/LocalControlProtocol.h
    src/automation/OpenHandOff.cpp
    src/automation/OpenHandOff.h
    src/automation/SceneQuery.cpp
    src/automation/SceneQuery.h
)
if(NOT ANDROID AND NOT SPOOL_WEBOS AND NOT SPOOL_APPLE_MOBILE)
    include(tools/cmake/Spoolet.cmake)
    if(UNIX AND NOT APPLE)
        set_target_properties(spoolet PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")
    endif()
    install(TARGETS spoolet RUNTIME DESTINATION bin)
endif()

find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
include(cmake/ProviderBundle.cmake)
spool_bundle_providers(spool)

set(SPOOL_TARGETS spool-core spool)
if(TARGET spoolet)
    list(APPEND SPOOL_TARGETS spoolet)
endif()
spool_configure_platform_targets(spool spool-core)
foreach(target IN LISTS SPOOL_TARGETS)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4)
        if(SPOOL_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
        target_link_options(${target} PRIVATE
            "$<$<CONFIG:Release,MinSizeRel>:/OPT:REF>"
            "$<$<CONFIG:Release,MinSizeRel>:/OPT:ICF>"
        )
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        if(SPOOL_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
        if(SPOOL_SANITIZERS)
            target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(${target} PRIVATE -fsanitize=address,undefined)
        endif()
    endif()
endforeach()
# PendingRowGuard reads Qt's private item-view state, a class Qt does not
# export, so UBSan's vptr check could not link against its typeinfo.
if(SPOOL_SANITIZERS AND NOT MSVC)
    set_source_files_properties(src/app/PendingRowGuard.cpp PROPERTIES COMPILE_OPTIONS -fno-sanitize=vptr)
endif()

if(SPOOL_SANITIZERS AND MSVC)
    message(FATAL_ERROR "SPOOL_SANITIZERS requires GCC or Clang")
endif()


if(NOT SPOOL_DEV_BUILD AND NOT SPOOL_SANITIZERS)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT SPOOL_IPO_SUPPORTED OUTPUT SPOOL_IPO_ERROR)
    if(SPOOL_IPO_SUPPORTED)
        foreach(target IN LISTS SPOOL_TARGETS)
            set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
            set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION_MINSIZEREL TRUE)
        endforeach()
    else()
        message(STATUS "Interprocedural optimization unavailable: ${SPOOL_IPO_ERROR}")
    endif()
endif()

if(NOT SPOOL_DEV_BUILD)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        foreach(target IN LISTS SPOOL_TARGETS)
            target_compile_options(${target} PRIVATE -ffunction-sections -fdata-sections)
            if(ANDROID)
                target_compile_options(${target} PRIVATE -fPIC)
                target_link_options(${target} PRIVATE -Wl,--gc-sections -Wl,--as-needed -Wl,-z,relro,-z,now)
            elseif(UNIX AND NOT APPLE)
                if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|ARM)")
                    target_compile_options(${target} PRIVATE -fPIC)
                    if(target STREQUAL "spool")
                        target_link_options(${target} PRIVATE -fPIC)
                    endif()
                else()
                    target_compile_options(${target} PRIVATE -fPIE)
                endif()
                target_link_options(${target} PRIVATE -pie -Wl,--gc-sections -Wl,--as-needed -Wl,-z,relro,-z,now)
            elseif(APPLE)
                target_link_options(${target} PRIVATE -Wl,-dead_strip)
            endif()
        endforeach()
    endif()
endif()
# Desktop renders the video item through the RHI, so the scene graph can be
# Vulkan and the target can be a floating-point image an HDR swapchain will
# accept. Android and webOS keep the framebuffer item.
#
# moc has to agree with the compiler about which class the item derives from,
# so the choice cannot be a platform check in the header -- moc knows the
# target platform only through what the build tells it. It is written to a
# generated header rather than passed as a compile definition because only a
# file is a dependency the generator can see: definitions reach moc through
# autogen's settings, so flipping one in a build tree that already exists
# (a restored CI cache, a local tree switching branches) can recompile every
# translation unit against the new base class while leaving the moc output
# generated for the old one in place. That mismatch fails the build with
# `use of undeclared identifier 'QQuickFramebufferObject'`.
if(ANDROID OR SPOOL_WEBOS OR SPOOL_APPLE_MOBILE)
    set(SPOOL_MPV_ITEM_RHI_ENABLED 0)
else()
    set(SPOOL_MPV_ITEM_RHI_ENABLED 1)
endif()
file(CONFIGURE
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/MpvVideoItemBase.h"
    CONTENT "// Generated by CMake. Do not edit.
#pragma once

#define SPOOL_MPV_ITEM_RHI @SPOOL_MPV_ITEM_RHI_ENABLED@
"
    @ONLY)
foreach(target IN LISTS SPOOL_TARGETS)
    target_include_directories(${target} PUBLIC "${CMAKE_CURRENT_BINARY_DIR}/generated")
endforeach()
if(SPOOL_DIAGNOSTICS)
    foreach(target IN LISTS SPOOL_TARGETS)
        target_compile_definitions(${target} PRIVATE SPOOL_DIAGNOSTICS=1)
    endforeach()
endif()
if(SPOOL_DIAGNOSTICS_STACKDUMP)
    foreach(target IN LISTS SPOOL_TARGETS)
        target_compile_definitions(${target} PRIVATE SPOOL_DIAGNOSTICS_STACKDUMP=1)
    endforeach()
endif()
if(SPOOL_DIAGNOSTICS_ABORT_ON_HANG)
    foreach(target IN LISTS SPOOL_TARGETS)
        target_compile_definitions(${target} PRIVATE SPOOL_DIAGNOSTICS_ABORT_ON_HANG=1)
    endforeach()
endif()
if(SPOOL_ARTWORK_ASPECT_DIAGNOSTICS)
    foreach(target IN LISTS SPOOL_TARGETS)
        target_compile_definitions(${target} PRIVATE SPOOL_ARTWORK_ASPECT_DIAGNOSTICS=1)
    endforeach()
endif()
if(SPOOL_IMAGE_SUBTITLE_DIAGNOSTICS)
    foreach(target IN LISTS SPOOL_TARGETS)
        target_compile_definitions(${target} PRIVATE SPOOL_IMAGE_SUBTITLE_DIAGNOSTICS=1)
    endforeach()
endif()


set_source_files_properties(
    qml/primitives/InputKeys.qml
    qml/theme/Metrics.qml
    qml/theme/Theme.qml
    qml/theme/Typography.qml
    PROPERTIES QT_QML_SINGLETON_TYPE TRUE
)

# Share the shipped catalogs with every core consumer, including native tests.
qt_add_translations(spool-core
    SOURCE_TARGETS spool spool-core
    TS_FILES
        i18n/spool_en_US.ts
        i18n/spool_en_GB.ts
        i18n/spool_en_AU.ts
    RESOURCE_PREFIX /i18n
)

set(SPOOL_QML_MODULE_OPTIONS)
if(QT6_IS_SHARED_LIBS_BUILD)
    list(APPEND SPOOL_QML_MODULE_OPTIONS NO_IMPORT_SCAN)
else()
    list(APPEND SPOOL_QML_MODULE_OPTIONS DISCARD_QML_CONTENTS)
endif()

qt_add_qml_module(spool
    ${SPOOL_QML_MODULE_OPTIONS}
    URI Spool
    VERSION 1.0
    QML_FILES
        qml/Main.qml
        qml/browse/BrowseSurface.qml
        qml/browse/ListBrowseView.qml
        qml/browse/RowStackView.qml
        qml/pages/HomePage.qml
        qml/pages/HomeProviderPicker.qml
        qml/pages/ItemDetailsPage.qml
        qml/pages/CollectionEditorPage.qml
        qml/pages/LocalFolders.qml
        qml/pages/RemoteControlPage.qml
        qml/pages/LibraryFilterChips.qml
        qml/pages/LibraryFilters.js
        qml/pages/LibraryGridPage.qml
        qml/pages/LibraryNavigation.js
        qml/pages/SourceChoices.js
        qml/pages/RemoteVisibility.js
        qml/pages/PlayProblem.js
        qml/pages/LiveTvGuide.qml
        qml/pages/LiveTvProgrammeSheet.qml
        qml/pages/LiveTvPage.qml
        qml/shell/ItemActivation.js
        qml/primitives/Artwork.js
        qml/primitives/ArtworkImage.qml
        qml/primitives/ItemTypes.js
        qml/primitives/ModelAccess.js
        qml/pages/OpenSourceNoticesPage.qml
        qml/pages/PersonDetailsPage.qml
        qml/pages/PlayerBrowsePanel.qml
        qml/pages/SettingsSyncPage.qml
        qml/pages/AudioFiltersPage.qml
        qml/pages/DesktopFileDialog.qml
        qml/pages/PlayerAudioSyncPanel.qml
        qml/pages/PlayerMusicStage.qml
        qml/pages/PlayerOverlayChrome.qml
        qml/pages/PlayerOverlayInput.qml
        qml/pages/PlayerOverlayPage.qml
        qml/pages/PlayerQueuePanel.qml
        qml/pages/PlayerChaptersPanel.qml
        qml/pages/PlayerPanelSurface.qml
        qml/pages/PlayerLiveBanner.qml
        qml/pages/ChapterNavigation.js
        qml/pages/PlayerQueueRow.qml
        qml/pages/PlayerSeekBar.qml
        qml/pages/PlayerSkipSegmentCard.qml
        qml/pages/PlayerStatsPanel.qml
        qml/pages/PlayerTouchSurface.qml
        qml/pages/PlayerTransportBar.qml
        qml/pages/PlayerTrickplayPreview.qml
        qml/pages/PlayerUpNextOverlay.qml
        qml/pages/SearchPage.qml
        qml/pages/SettingsPage.qml
        qml/pages/WatchHistoryPage.qml
        qml/pages/SettingsNavigation.js
        qml/pages/SubtitleAppearancePreview.qml
        qml/pages/SubtitleSettingsPanel.qml
        qml/pages/AccountsPage.qml
        qml/pages/AddProviderPage.qml
        qml/pages/ProviderScreenPage.qml
        qml/pages/ProviderDetailsPage.qml
        qml/pages/ProviderUpdateSection.qml
        qml/pages/SourceCard.qml
        qml/pages/IssueLine.qml
        qml/pages/SourceActions.js
        qml/primitives/ActionButton.qml
        qml/primitives/AppText.qml
        qml/primitives/AtomicViewReveal.qml
        qml/primitives/BusySpinner.qml
        qml/primitives/ConfirmationDialog.qml
        qml/primitives/EmptyPlaceholder.qml
        qml/primitives/FastWheelHandler.qml
        qml/primitives/GridPointerArea.qml
        qml/primitives/GroupHeader.qml
        qml/primitives/HoldNavigationController.qml
        qml/primitives/InlineSlider.qml
        qml/primitives/IconButton.qml
        qml/primitives/ImageCard.qml
        qml/primitives/LazyMenuPanel.qml
        qml/primitives/OptionPickerDialog.qml
        qml/primitives/OverlayPill.qml
        qml/primitives/PageHeader.qml
        qml/primitives/InputKeys.qml
        qml/primitives/MediaItemCard.qml
        qml/primitives/MediaListRow.qml
        qml/primitives/MediaRow.qml
        qml/primitives/MetadataChip.qml
        qml/primitives/MenuListView.qml
        qml/primitives/ListScrollBar.qml
        qml/primitives/LetterScrollBar.qml
        qml/primitives/LetterScale.js
        qml/primitives/MenuRow.qml
        qml/primitives/SecondaryText.qml
        qml/primitives/NavGrid.qml
        qml/primitives/MaterialIcon.qml
        qml/primitives/PanelHeader.qml
        qml/primitives/PopupMenuPanel.qml
        qml/primitives/PopupShield.qml
        qml/primitives/PullToRefresh.qml
        qml/primitives/ProfileTile.qml
        qml/primitives/ProviderIcon.qml
        qml/primitives/RowHoverHandler.qml
        qml/primitives/SectionHeader.qml
        qml/primitives/SourceBadge.qml
        qml/primitives/ServerCard.qml
        qml/primitives/SelectRow.qml
        qml/primitives/SettingRow.qml
        qml/primitives/SliderRow.qml
        qml/primitives/Surface.qml
        qml/primitives/SwitchIndicator.qml
        qml/primitives/TechMetadataLine.qml
        qml/primitives/TechnicalDetailsBar.qml
        qml/primitives/TextFieldRow.qml
        qml/primitives/ToggleRow.qml
        qml/primitives/TouchScroll.qml
        qml/primitives/TouchTapHandler.qml
        qml/shell/AppShell.qml
        qml/shell/MiniPlayerBar.qml
        qml/shell/SeekPreview.qml
        qml/shell/HdrUiLayer.qml
        qml/shell/KeyRouter.qml
        qml/shell/LiveTvKeys.js
        qml/shell/BusyOverlay.qml
        qml/shell/DiagnosticsOverlay.qml
        qml/shell/DiagnosticsExportDialog.qml
        qml/shell/GroupMenu.qml
        qml/shell/InputLatencyWarning.qml
        qml/shell/ItemContextMenu.qml
        qml/shell/DownloadActionsSheet.qml
        qml/shell/DownloadStatus.js
        qml/shell/DownloadsDialog.qml
        qml/shell/RememberedCertificatesDialog.qml
        qml/shell/MediaInfoOverlay.qml
        qml/shell/OverlayDialog.qml
        qml/shell/OpenLinkDialog.qml
        qml/shell/OpenMenu.qml
        qml/shell/PageBack.qml
        qml/shell/SettingsConflictPrompt.qml
        qml/shell/PlayProblemDialog.qml
        qml/shell/ShortcutsHelpDialog.qml
        qml/shell/ProviderSurface.qml
        qml/shell/NetworkConsentDialog.qml
        qml/shell/ServerLogin.qml
        qml/shell/ServerIdentityRow.qml
        qml/shell/ProviderCodePanel.qml
        qml/shell/ProviderLinkScreen.qml
        qml/shell/ProviderActionPicker.qml
        qml/shell/ProviderRemoteControls.qml
        qml/shell/ProviderUpdatePrompt.qml
        qml/shell/ProviderReviewDialog.qml
        qml/shell/ProviderUpdateNotices.qml
        qml/shell/PageReadiness.js
        qml/shell/RoutePolicy.js
        qml/shell/RouteStack.qml
        qml/shell/TlsTrustDialog.qml
        qml/shell/UpdateDialog.qml
        qml/shell/ProviderInstallDialog.qml
        qml/shell/ToastLayer.qml
        qml/shell/TopBar.qml
        qml/shell/VideoSurface.qml
        qml/theme/Metrics.qml
        qml/theme/Theme.qml
        qml/theme/Typography.qml
)

# Qt Quick consumes baked shader packages on every RHI backend. Keep the
# resource independent of the QML module so the early startup frame can use it.
qt_add_shaders(spool "hdr_ui_shaders"
    PREFIX "/shaders"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/qml/shell/shaders"
    FILES qml/shell/shaders/sdr-ui-to-scrgb.frag
)

qt_add_shaders(spool "trickplay_preview_shaders"
    PREFIX "/trickplay/shaders"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/src/app/shaders"
    BATCHABLE
    GLSL "100 es,120,150"
    FILES
        src/app/shaders/preview.vert
        src/app/shaders/rgb.frag
        src/app/shaders/yuv.frag
)
if(NOT SPOOL_WEBOS)
    qt_target_qml_sources(spool
        QML_FILES
            qml/pages/DesktopFolderDialog.qml
            qml/shell/FileDropDialog.qml
    )
endif()

if(SPOOL_WEBOS)
    qt_add_resources(spool "platform_branding"
        PREFIX "/branding"
        BASE "${CMAKE_CURRENT_SOURCE_DIR}/app/icons/png/spool"
        FILES app/icons/png/spool/64.png
    )
endif()

# The mark is part of the interface now, not only the desktop entry, so every
# platform carries its SVG source and requires QtSvg to render it.
qt_add_resources(spool "application_icons"
    PREFIX "/icons"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/app/icons"
    FILES
        app/icons/spool.svg
        app/icons/spool-film.svg
)

# The dp the Android system frame is drawn at, so Qt's first frame lands on
# the same pixels. Read from the same manifest the drawable was written from.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/tools/manifests/splash.json" spool_splash_manifest)
string(JSON spool_splash_core_width GET "${spool_splash_manifest}" core width)
string(JSON spool_splash_core_height GET "${spool_splash_manifest}" core height)
string(JSON spool_splash_fraction GET "${spool_splash_manifest}" desktop coreWidthFraction)
if(ANDROID)
    # One package draws either launch screen, so both sizes are compiled in and
    # the running device picks between them the same way the resource qualifier
    # does. See splashCoreWidthDp() in main.cpp.
    string(JSON spool_splash_tv_dp GET "${spool_splash_manifest}" android tvCoreWidthDp)
    string(JSON spool_splash_phone_dp GET "${spool_splash_manifest}" android phoneCoreWidthDp)
    target_compile_definitions(spool PRIVATE
        SPOOL_SPLASH_CORE_WIDTH_DP_TV=${spool_splash_tv_dp}
        SPOOL_SPLASH_CORE_WIDTH_DP_PHONE=${spool_splash_phone_dp}
    )
endif()
target_compile_definitions(spool PRIVATE
    SPOOL_SPLASH_CORE_ASPECT=${spool_splash_core_width}.0/${spool_splash_core_height}.0
    SPOOL_SPLASH_CORE_WIDTH_FRACTION=${spool_splash_fraction}
)

qt_add_resources(spool "startup_splash_qml"
    PREFIX "/startup"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/qml/shell"
    FILES
        qml/shell/StartupSplash.qml
        qml/shell/SplashContent.qml
        qml/shell/HdrUiLayer.qml
)
# webOS reads its launch screen off disk, where appinfo.json already names it.
if(NOT SPOOL_WEBOS)
    qt_add_resources(spool "startup_splash_image"
        PREFIX "/startup"
        BASE "${SPOOL_SPLASH_DIR}"
        FILES "${SPOOL_SPLASH_DIR}/splash-core.png"
    )
endif()

if(ANDROID)
    qt_add_resources(spool "android_fonts"
        PREFIX "/fonts"
        BASE "${CMAKE_CURRENT_SOURCE_DIR}/qml/fonts"
        FILES
            qml/fonts/AtkinsonHyperlegible-Bold.otf
            qml/fonts/AtkinsonHyperlegible-Regular.otf
            qml/fonts/IBMPlexSans-Variable.ttf
            qml/fonts/PTRootUI-Variable.ttf
            qml/fonts/MaterialIcons-Regular.ttf
    )
endif()


add_custom_target(spool_qmllint_strict
    COMMAND Qt6::qmllint
        --unqualified disable
        --missing-property disable
        --property-override warning
        "@${CMAKE_CURRENT_BINARY_DIR}/.rcc/qmllint/spool.rsp"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    COMMENT "Linting QML property overrides"
    VERBATIM
)
add_dependencies(spool_qmllint_strict all_qmltyperegistrations)

# The webOS platform files compile only against LG's SDK, so no host build
# reads them and a typo waits for the IPK job. Parse every one of them here;
# stand-ins copied from the four SDK headers cover those. The parse has
# spool-core's host definitions and none of the app target's, so a mistake
# behind a macro only the webOS build defines still waits for the IPK job.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT SPOOL_WEBOS)
    file(GLOB_RECURSE spool_webos_sources CONFIGURE_DEPENDS src/platform/webos/*.cpp)
    add_library(spool_webos_syntax OBJECT EXCLUDE_FROM_ALL ${spool_webos_sources})
    target_compile_options(spool_webos_syntax PRIVATE -fsyntax-only)
    target_compile_definitions(spool_webos_syntax PRIVATE
        SPOOL_WEBOS=1 $<TARGET_PROPERTY:spool-core,COMPILE_DEFINITIONS>)
    target_include_directories(spool_webos_syntax PRIVATE
        tools/webos/syntax-stubs src/platform/webos $<TARGET_PROPERTY:spool-core,INCLUDE_DIRECTORIES>)
    target_link_libraries(spool_webos_syntax PRIVATE spool-core)
elseif(SPOOL_WEBOS)
    # Here the SDK is at hand: hold each stand-in to the header it stands for.
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/webos/check-syntax-stubs.py"
            "${CMAKE_SYSROOT}/usr/include"
        RESULT_VARIABLE spool_webos_stand_in_check)
    if(NOT spool_webos_stand_in_check EQUAL 0)
        message(FATAL_ERROR "tools/webos/syntax-stubs differs from the webOS SDK headers")
    endif()
endif()

set_target_properties(spool PROPERTIES
    QT_QMLCACHEGEN_DIRECT_CALLS ON
)

# qmlimportscanner also scans the target's SOURCE_DIR recursively. This project
# keeps build trees and vendored sources below the repository root, so exclude
# them and let the generated QRC files provide the application's exact QML set.
set_property(TARGET spool APPEND PROPERTY
    QT_QML_IMPORT_SCANNER_EXTRA_ARGS
        -exclude build
        -exclude build-arm
        -exclude tests
        -exclude build-linux-dev
        -exclude dist
        -exclude mpv
        -exclude squashfs-root
        -exclude third_party
)
if(SPOOL_WEBOS)
    set_property(TARGET spool APPEND PROPERTY
        QT_QML_IMPORT_SCANNER_EXTRA_ARGS
            -exclude qml/pages/DesktopFolderDialog.qml
    )
endif()


get_target_property(SPOOL_INCLUDE_DIRS spool INCLUDE_DIRECTORIES)
if(SPOOL_INCLUDE_DIRS)
    list(REMOVE_ITEM SPOOL_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_BINARY_DIR}"
    )
    set_property(TARGET spool PROPERTY
        INCLUDE_DIRECTORIES "${SPOOL_INCLUDE_DIRS}"
    )
endif()

target_include_directories(spool-core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/player"
    "${MPV_ACTIVE_SOURCE_DIR}"
    "${MPV_ACTIVE_SOURCE_DIR}/include"
)

target_link_libraries(spool-core PUBLIC
    QCoro::Core
    QCoro::Network
    Qt6::Core
    Qt6::Gui
    Qt6::Network
    Qt6::Qml
    Qt6::Quick
    Qt6::Sql
    Qt6::OpenGL
    Qt6::WebSockets
    libzstd_static
)
# PendingRowGuard reaches an item view's pending row, which only the view's
# private state holds.
find_package(Qt6 REQUIRED COMPONENTS QuickPrivate)
target_link_libraries(spool-core PUBLIC Qt6::QuickPrivate)
if(ANDROID)
    target_link_libraries(spool-core PUBLIC Qt6::CorePrivate)
endif()
# Where Qt hashes through OpenSSL 3 (Linux, webOS, Android) QCryptographicHash
# loads and unloads OpenSSL's default provider per hash;
# src/common/OpenSslProviderPin.h says why Spool must hold one activation of it.
# The pin only works on the libcrypto Qt itself uses, so cross builds name the
# prefix Qt was linked against, and a static copy (its own provider store) is
# refused.
get_target_property(SPOOL_QT_CORE_PRIVATE_FEATURES Qt6::Core QT_ENABLED_PRIVATE_FEATURES)
if("openssl_hash" IN_LIST SPOOL_QT_CORE_PRIVATE_FEATURES)
    find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto)
    if(OPENSSL_CRYPTO_LIBRARY MATCHES "\\.a$")
        message(FATAL_ERROR "The OpenSSL provider pin needs the shared libcrypto Qt loads, "
                            "not ${OPENSSL_CRYPTO_LIBRARY}")
    endif()
    target_link_libraries(spool-core PUBLIC OpenSSL::Crypto)
    target_compile_definitions(spool-core PUBLIC SPOOL_PIN_OPENSSL_DEFAULT_PROVIDER)
endif()
if(NOT ANDROID)
    target_link_libraries(spool-core PUBLIC Qt6::GuiPrivate)
endif()

target_link_libraries(spool PRIVATE
    spool-core
    Qt6::Svg
)


if(BUILD_TESTING AND NOT SPOOL_WEBOS)
    # Registry sources are shared by host binaries and real emulator bundles.
    # Each phase links once; selectors run in isolated instances of that binary.
    set(SPOOL_TEST_GROUPS app cache common diagnostics media platform player providers)

    set(SPOOL_TESTS_app
        movie-grid-model tests/models/MovieGridModelTest.cpp
        rebuffer-monitor tests/app/RebufferMonitorTest.cpp
        link-meter tests/player/LinkMeterTest.cpp
        browse-session-controller tests/app/BrowseSessionControllerTest.cpp
        browse-sparse-listing tests/app/BrowseSparseListingTest.cpp
        artwork-concurrency tests/app/ArtworkConcurrencyTest.cpp
        artwork-service tests/app/ArtworkServiceTest.cpp
        localization-manager tests/app/LocalizationManagerTest.cpp
        settings-schema tests/app/SettingsSchemaTest.cpp
        settings-controller tests/app/SettingsControllerTest.cpp
        audio-filters tests/player/AudioFiltersTest.cpp
        audio-chain-file tests/app/AudioChainFileTest.cpp
        filter-catalog tests/app/FilterCatalogTest.cpp
        streaming-cache-policy tests/app/StreamingCachePolicyTest.cpp
        settings-sync-controller tests/app/SettingsSyncControllerTest.cpp
        settings-sync-document tests/app/SettingsSyncDocumentTest.cpp
        router-controller tests/app/RouterControllerTest.cpp
        shortcut-registry tests/app/ShortcutRegistryTest.cpp
        library-query tests/app/LibraryQueryTest.cpp
        library-list-model tests/app/LibraryListModelTest.cpp
        watch-history-model tests/app/WatchHistoryModelTest.cpp
        state-files tests/app/StateFilesTest.cpp
        content-model-controller tests/app/ContentModelControllerTest.cpp
        home-model-controller tests/app/HomeModelControllerTest.cpp
        item-state-ledger tests/app/ItemStateLedgerTest.cpp
        live-tv-models tests/app/LiveTvModelsTest.cpp
        live-tv-app tests/app/LiveTvAppTest.cpp
        app-browse-and-queue tests/app/AppControllerTest.cpp
        app-source-state tests/app/AppControllerTest.cpp
        app-state-refresh tests/app/AppControllerTest.cpp
        app-stop-and-retry tests/app/AppControllerTest.cpp
        play-outbox-reconnect tests/app/PlayOutboxTest.cpp
        play-outbox-history tests/app/PlayOutboxTest.cpp
        play-outbox-shutdown tests/app/PlayOutboxTest.cpp
        play-outbox-place-orders tests/app/PlayOutboxTest.cpp
        playback-source-switch tests/app/PlaybackSourceSwitchTest.cpp
        play-problem-start tests/app/PlayProblemTest.cpp
        play-problem-recovery tests/app/PlayProblemTest.cpp
        play-problem-server-retry tests/app/PlayProblemTest.cpp
        play-problem-rules tests/app/PlayProblemRulesTest.cpp
        collection-editing tests/app/CollectionEditingControllerTest.cpp
        download-manager tests/app/DownloadManagerTest.cpp
        download-answers tests/app/DownloadQueueTest.cpp
        download-seasons tests/app/DownloadQueueTest.cpp
        download-busy-server tests/app/DownloadQueueTest.cpp
        download-length tests/app/DownloadQueueTest.cpp
        download-space tests/app/DownloadQueueTest.cpp
        download-refused tests/app/DownloadQueueTest.cpp
        download-accounts tests/app/DownloadQueueTest.cpp
        remote-targets tests/app/RemoteTargetsControllerTest.cpp
        search-controller tests/app/SearchControllerTest.cpp
        group-clock tests/app/GroupClockTest.cpp
        group-playback-policy tests/app/GroupPlaybackPolicyTest.cpp
        group-playback-controller tests/app/GroupPlaybackControllerTest.cpp
        update-manifest tests/app/UpdateManifestTest.cpp
        launch-parameters tests/app/LaunchParametersTest.cpp
        open-requests tests/app/OpenRequestsTest.cpp
        startup-database-failure tests/app/StartupDatabaseFailureTest.cpp
        artwork-url tests/app/ArtworkUrlTest.cpp
        touch-speed tests/app/TouchSpeedTest.cpp
        trickplay tests/app/TrickplayTest.cpp
    )
    # Uses a FIFO as a file that opens slowly.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        list(APPEND SPOOL_TESTS_app play-sequences tests/app/PlaySequenceTest.cpp)
    endif()
    set(SPOOL_TESTS_cache
        database-manager tests/cache/DatabaseManagerTest.cpp
    )
    # Fake a full volume and a failing disk with seccomp filters, each in its own process.
    # The filters name the CPU's audit architecture, which SyscallFault.h knows
    # for these two; other CPUs skip the selectors.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|aarch64|arm64|ARM64)$")
        list(APPEND SPOOL_TESTS_cache
            database-storage-full tests/cache/DatabaseStorageFullTest.cpp
            database-io-error tests/cache/DatabaseIoErrorTest.cpp
        )
    endif()
    set(SPOOL_TESTS_common
        request-generation tests/common/RequestGenerationTest.cpp
        diagnostic-redaction tests/common/DiagnosticRedactionTest.cpp
        storage-space tests/common/StorageSpaceTest.cpp
        user-error-formatter tests/common/UserErrorFormatterTest.cpp
        tls-trust tests/common/TlsTrustTest.cpp
        openssl-provider-pin tests/common/OpenSslProviderPinTest.cpp
        ranged-download tests/common/RangedDownloadTest.cpp
        http-retry tests/common/HttpRetryTest.cpp
        home-network tests/common/HomeNetworkTest.cpp
        browse-descriptor tests/common/BrowseDescriptorTest.cpp
        meta-json tests/common/MetaJsonTest.cpp
        byte-size tests/common/ByteSizeTest.cpp
        bounded-zstd tests/common/BoundedZstdTest.cpp
        qml-collection tests/common/QmlCollectionTest.cpp
        test-supervisor tests/common/TestSupervisorTest.cpp
    )
    set(SPOOL_TESTS_diagnostics
        input-latency-monitor tests/diagnostics/InputLatencyMonitorTest.cpp
        route-transition-timing tests/diagnostics/RouteTransitionTimingTest.cpp
        system-performance-monitor tests/diagnostics/SystemPerformanceMonitorTest.cpp
        support-report tests/diagnostics/SupportReportTest.cpp
    )
    set(SPOOL_TESTS_media
        media-types tests/media/MediaTypesTest.cpp
        media-length tests/media/MediaLengthTest.cpp
    )
    set(SPOOL_TESTS_platform
        local-media-session tests/platform/LocalMediaSessionTest.cpp
        screensaver-inhibitor tests/platform/ScreenSaverInhibitorTest.cpp
        native-window-input tests/platform/NativeAppWindowInputTest.cpp
        platform-paths tests/platform/PlatformPathsTest.cpp
        core-dumps tests/platform/CoreDumpsTest.cpp
    )
    if(APPLE)
        list(APPEND SPOOL_TESTS_platform
            macos-titlebar tests/platform/MacOSTitlebarTest.mm
        )
    endif()
    if(APPLE AND NOT SPOOL_APPLE_MOBILE)
        list(APPEND SPOOL_TESTS_platform
            macos-native-menu tests/platform/MacOSMenuTest.mm
            apple-media-controls tests/platform/AppleMediaControlsTest.mm)
        set_source_files_properties(tests/platform/MacOSMenuTest.mm tests/platform/AppleMediaControlsTest.mm
            PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    endif()
    set(SPOOL_TESTS_providers
        local-provider tests/providers/LocalProviderTest.cpp
        script-runtime tests/providers/ScriptRuntimeTest.cpp
        provider-logging tests/providers/ProviderLoggingTest.cpp
        script-runtime-network tests/providers/ScriptRuntimeNetworkTest.cpp
        script-bridge tests/providers/ScriptBridgeTest.cpp
        portable-provider tests/providers/PortableProviderTest.cpp
        provider-media-page tests/providers/ProviderMediaPageTest.cpp
        provider-issue tests/providers/ProviderIssueTest.cpp
        provider-registry tests/providers/ProviderRegistryTest.cpp
        provider-activation tests/providers/ProviderActivationTest.cpp
        account-transitions tests/providers/AccountTransitionsTest.cpp
        artwork-authentication tests/providers/ArtworkAuthenticationTest.cpp
        provider-extension-data tests/providers/ProviderExtensionDataTest.cpp
        source-hub tests/providers/SourceHubTest.cpp
        link-estimate tests/providers/LinkEstimateTest.cpp
        source-hub-speed-test tests/providers/SourceHubSpeedTest.cpp
        source-ranking tests/providers/SourceRankingTest.cpp
        provider-store tests/providers/ProviderStoreTest.cpp
        provider-ui-context tests/providers/ProviderUiContextTest.cpp
        provider-qml-cache tests/providers/ProviderQmlCacheTest.cpp
        provider-package-unpack tests/providers/ProviderPackageTest.cpp
        stream-quality-control tests/providers/StreamQualityControlTest.cpp
        multi-episode-providers tests/providers/MultiEpisodeTest.cpp
        live-jellyfin tests/providers/LiveJellyfinTest.cpp
        live-jellyfin-tv tests/providers/LiveJellyfinTvTest.cpp
        live-jellyfin-settings-sync tests/providers/LiveJellyfinSettingsSyncTest.cpp
        live-emby tests/providers/LiveEmbyTest.cpp
        live-emby-settings-sync tests/providers/LiveEmbySettingsSyncTest.cpp
        live-library tests/providers/LiveLibraryTest.cpp
    )
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        list(APPEND SPOOL_TESTS_providers
            emby-provider-compatibility tests/providers/EmbyCompatibilityTest.cpp
            open-movies-provider tests/providers/OpenMoviesCompatibilityTest.cpp
            plex-provider-compatibility tests/providers/PlexCompatibilityTest.cpp
            stremio-addon-provider tests/providers/StremioAddonTest.cpp)
    endif()
    list(APPEND SPOOL_TESTS_providers
        provider-update-schedule tests/providers/ProviderUpdateScheduleTest.cpp
        provider-capability-contract tests/providers/ProviderCapabilityContractTest.cpp)
    set(SPOOL_TESTS_player
        media-segment-tracker tests/player/MediaSegmentTrackerTest.cpp
        playback-timeline tests/player/PlaybackTimelineTest.cpp
        playback-reporter tests/player/PlaybackReporterTest.cpp
        playback-track-parser tests/player/PlaybackTrackParserTest.cpp
        playback-track-state tests/player/PlaybackTrackStateTest.cpp
        playback-position-tracker tests/player/PlaybackPositionTrackerTest.cpp
        audio-route-lookup tests/platform/AudioRouteLookupTest.cpp
        audio-sync-policy tests/player/AudioSyncPolicyTest.cpp
        android-direct-output tests/player/AndroidDirectOutputTest.cpp
        android-window-size tests/player/AndroidWindowSizeTest.cpp
        android-zero-copy-policy tests/player/AndroidZeroCopyPolicyTest.cpp
        mpv-core tests/player/MpvCoreTest.cpp
        mpv-option-profile tests/player/MpvOptionProfileTest.cpp
        render-target-profile tests/player/RenderTargetProfileTest.cpp
        playback-failure-policy tests/player/PlaybackFailurePolicyTest.cpp
        play-queue-controller tests/player/PlayQueueControllerTest.cpp
        play-queue-outline-model tests/player/PlayQueueOutlineModelTest.cpp
        up-next-policy tests/player/UpNextPolicyTest.cpp
    )
    if(ANDROID OR SPOOL_APPLE_MOBILE)
        # Keep the existing mobile audio/stop owner in its traditional bundle.
        list(APPEND SPOOL_TESTS_player player-controller tests/player/PlayerControllerTest.cpp)
    endif()
    if(NOT ANDROID AND NOT SPOOL_APPLE_MOBILE)
        # Exercise the updater with an injected network transport and without
        # a device installer. Android/webOS own the real install integration.
        list(APPEND SPOOL_TESTS_platform update-controller tests/platform/UpdateControllerTest.cpp)
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        find_package(Qt6 REQUIRED COMPONENTS Test)
        add_executable(spool-linux-desktop-tests EXCLUDE_FROM_ALL
            src/platform/linux/LinuxApplicationServices.cpp
            tests/platform/LinuxDesktopTest.cpp
            src/app/GraphicsStartup.cpp
            src/platform/linux/LinuxPlatformStartup.cpp)
        target_link_libraries(spool-linux-desktop-tests PRIVATE spool-core Qt6::Test)
        add_library(spool-test-vulkan SHARED EXCLUDE_FROM_ALL tests/platform/FakeVulkan.cpp)
        target_compile_definitions(spool-linux-desktop-tests PRIVATE
            SPOOL_VULKAN_LOADER="$<TARGET_FILE:spool-test-vulkan>")
        add_dependencies(spool-linux-desktop-tests spool-test-vulkan)
        list(APPEND SPOOL_TESTS_platform
            linux-memory-policy tests/platform/LinuxMemoryPolicyTest.cpp
            linux-cpu-topology tests/platform/LinuxCpuTopologyTest.cpp
            webos-video-codecs tests/platform/WebOSVideoCodecsTest.cpp
            webos-update-installer tests/platform/WebOSUpdateInstallerTest.cpp
            linux-mpris-media-session tests/platform/LinuxMprisMediaSessionTest.cpp
        )
    endif()
    if(WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
        list(APPEND SPOOL_TESTS_platform windows-credential-store tests/platform/WindowsCredentialStoreTest.cpp)
    endif()
    if(WIN32)
        list(APPEND SPOOL_TESTS_common font-fallback-warmup tests/common/FontFallbackWarmupTest.cpp)
    endif()
    set(SPOOL_TEST_RENDER_BACKEND "all" CACHE STRING "GPU tests: all or opengl")
    set_property(CACHE SPOOL_TEST_RENDER_BACKEND PROPERTY STRINGS all opengl)
    if(NOT SPOOL_TEST_RENDER_BACKEND MATCHES "^(all|opengl)$")
        message(FATAL_ERROR "SPOOL_TEST_RENDER_BACKEND must be all or opengl")
    endif()


    get_target_property(SPOOL_QT_CORE_LOCATION Qt6::Core IMPORTED_LOCATION_RELEASE)
    if(NOT SPOOL_QT_CORE_LOCATION)
        get_target_property(SPOOL_QT_CORE_LOCATION Qt6::Core IMPORTED_LOCATION)
    endif()
    # Tests load both bundled resources with reproducible timestamps and
    # mutable fixture packages. Keep every test process independent of the
    # persistent QML/JavaScript cache, not only the provider test group.
    set(SPOOL_TEST_ENV "QML_DISABLE_DISK_CACHE=1")
    # Resolve the actual configured Qt packages, not a dylib's directory:
    # macOS framework locations and Nix's split QML package differ from the
    # ordinary Qt prefix layout. These are the same layouts the native launcher
    # admits, pinned by the imported package configurations used in this build.
    set(SPOOL_TEST_QML_DIRS "")
    set(SPOOL_TEST_PLUGIN_DIRS "")
    foreach(qt_package_dir IN ITEMS "${Qt6Core_DIR}" "${Qt6Qml_DIR}" "${Qt6Svg_DIR}")
        get_filename_component(qt_package_prefix "${qt_package_dir}/../../.." ABSOLUTE)
        foreach(qml_suffix IN ITEMS qml lib/qt-6/qml lib/qt6/qml)
            if(IS_DIRECTORY "${qt_package_prefix}/${qml_suffix}")
                list(APPEND SPOOL_TEST_QML_DIRS "${qt_package_prefix}/${qml_suffix}")
            endif()
        endforeach()
        foreach(plugin_suffix IN ITEMS plugins lib/qt-6/plugins lib/qt6/plugins)
            if(IS_DIRECTORY "${qt_package_prefix}/${plugin_suffix}")
                list(APPEND SPOOL_TEST_PLUGIN_DIRS "${qt_package_prefix}/${plugin_suffix}")
            endif()
        endforeach()
    endforeach()
    list(REMOVE_DUPLICATES SPOOL_TEST_QML_DIRS)
    list(REMOVE_DUPLICATES SPOOL_TEST_PLUGIN_DIRS)
    if(WIN32)
        set(qt_runtime_separator "\\;")
    else()
        set(qt_runtime_separator ":")
    endif()
    if(SPOOL_TEST_QML_DIRS)
        list(JOIN SPOOL_TEST_QML_DIRS "${qt_runtime_separator}" qt_test_qml_paths)
        list(APPEND SPOOL_TEST_ENV "QML2_IMPORT_PATH=${qt_test_qml_paths}" "QML_IMPORT_PATH=${qt_test_qml_paths}")
    endif()
    if(SPOOL_TEST_PLUGIN_DIRS)
        list(JOIN SPOOL_TEST_PLUGIN_DIRS "${qt_runtime_separator}" qt_test_plugin_paths)
        list(APPEND SPOOL_TEST_ENV "QT_PLUGIN_PATH=${qt_test_plugin_paths}")
    endif()
    set(SPOOL_TRADITIONAL_TEST_SOURCES src/platform/webos/WebOSAudioSyncPolicy.cpp tests/e2e/MediaBrowserFixture.cpp)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # webOS code that needs no sysroot, compiled here only so it can be tested.
        list(APPEND SPOOL_TRADITIONAL_TEST_SOURCES src/platform/webos/WebOSUpdateInstaller.cpp)
    endif()
    foreach(test_group IN LISTS SPOOL_TEST_GROUPS)
        list(LENGTH SPOOL_TESTS_${test_group} group_entry_count)
        math(EXPR group_entry_last "${group_entry_count} - 1")
        foreach(test_index RANGE 0 ${group_entry_last} 2)
            math(EXPR source_index "${test_index} + 1")
            list(GET SPOOL_TESTS_${test_group} ${source_index} test_source)
            list(APPEND SPOOL_TRADITIONAL_TEST_SOURCES "${test_source}")
        endforeach()
    endforeach()

    if(ANDROID OR SPOOL_APPLE_MOBILE)
        include(tests/platform/MobileTestBundles.cmake)
        spool_add_mobile_test_bundles()
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/spool-device-tests.json" "{\"format\":1}\n")
        if(ANDROID)
            set(SPOOL_TEST_DEVICE_PLATFORM android)
            set(SPOOL_TEST_DEVICE_ARTIFACTS "${CMAKE_CURRENT_SOURCE_DIR}/build/android/launch-test")
        elseif(IOS)
            set(SPOOL_TEST_DEVICE_PLATFORM ios)
            set(SPOOL_TEST_DEVICE_ARTIFACTS "${CMAKE_CURRENT_SOURCE_DIR}/build/ios/smoke")
        else()
            set(SPOOL_TEST_DEVICE_PLATFORM tvos)
            set(SPOOL_TEST_DEVICE_ARTIFACTS "${CMAKE_CURRENT_SOURCE_DIR}/build/tvos/smoke")
        endif()
        foreach(phase IN ITEMS traditional e2e)
            set(device_selectors "")
            if(SPOOL_APPLE_MOBILE AND phase STREQUAL "traditional")
                # Known at build time: no selector-listing launch.
                set(device_selectors --selectors "${CMAKE_CURRENT_BINARY_DIR}/spool-tests-selectors.txt")
            endif()
            add_test(NAME "${phase}-native-device"
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/run-device-tests.py"
                    --platform "${SPOOL_TEST_DEVICE_PLATFORM}" --phase "${phase}"
                    --artifact-dir "${SPOOL_TEST_DEVICE_ARTIFACTS}" ${device_selectors})
            set_tests_properties("${phase}-native-device" PROPERTIES LABELS "${phase}" TIMEOUT 0)
        endforeach()
    else()
    find_package(Threads REQUIRED)
    find_package(Qt6 REQUIRED COMPONENTS QuickTest QuickTestPrivate)
    # Packaged libmpv disables Meson's test executables. Keep its standalone
    # policy and accounting contracts in the native application's CI suite.
    foreach(transport_module IN ITEMS budget controller home policy)
        set(transport_test "spool-curl-${transport_module}-tests")
        add_executable(${transport_test} "${MPV_ACTIVE_SOURCE_DIR}/test/curl_${transport_module}.c")
        if(NOT transport_module STREQUAL "home") # all of it is in its header
            target_sources(${transport_test} PRIVATE "${MPV_ACTIVE_SOURCE_DIR}/stream/curl_${transport_module}.c")
        endif()
        target_include_directories(${transport_test} PRIVATE "${MPV_ACTIVE_SOURCE_DIR}")
        target_compile_features(${transport_test} PRIVATE c_std_11)
        target_compile_options(${transport_test} PRIVATE -UNDEBUG) # they test with assert()
        if(UNIX)
            target_link_libraries(${transport_test} PRIVATE m)
        endif()
        add_test(NAME "curl-${transport_module}" COMMAND ${transport_test})
        set_tests_properties("curl-${transport_module}" PROPERTIES LABELS traditional TIMEOUT 30)
    endforeach()
    get_target_property(SPOOL_APP_SOURCES spool SOURCES)
    set(SPOOL_TEST_PLATFORM_SOURCES ${SPOOL_APP_SOURCES})
    list(FILTER SPOOL_TEST_PLATFORM_SOURCES INCLUDE REGEX "/[A-Za-z]+PlatformCapabilities\\.cpp$")
    add_executable(spool-tests tests/TestRunner.cpp tests/CrashReport.cpp tests/TestVariants.cpp
        ${SPOOL_TRADITIONAL_TEST_SOURCES})
    if(NOT ANDROID AND NOT SPOOL_APPLE_MOBILE)
        target_sources(spool-tests PRIVATE src/platform/UpdateController.cpp src/platform/UpdateController.h)
        target_compile_definitions(spool-tests PRIVATE SPOOL_VERSION="${PROJECT_VERSION}")
    endif()
    target_include_directories(spool-tests PRIVATE tests src "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_compile_definitions(spool-tests PRIVATE TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
        SPOOL_TEST_RUNNER=1)
    target_link_libraries(spool-tests PRIVATE spool-core Threads::Threads ${SPOOL_PROVIDER_BUNDLE_TARGET})
    target_sources(spool-tests PRIVATE sdk/provider-contract-runner.cpp ${SPOOL_TEST_PLATFORM_SOURCES})
    if(TARGET spoolet)
        target_sources(spool-tests PRIVATE tests/automation/LocalControlProtocolTest.cpp
            tests/automation/LocalControlAdmissionTest.cpp tests/automation/LocalCommandServerTest.cpp
            tests/automation/OpenHandOffTest.cpp src/automation/OpenHandOff.cpp
            src/automation/LocalControlProtocol.cpp
            src/automation/LocalCommandServer.cpp src/automation/SceneQuery.cpp)
        add_dependencies(spool-tests spoolet)
        target_compile_definitions(spool-tests PRIVATE SPOOL_TEST_SPOOLET="$<TARGET_FILE:spoolet>")
    endif()
    cmake_host_system_information(RESULT _spool_host_cores QUERY NUMBER_OF_LOGICAL_CORES)
    if(NOT _spool_host_cores OR _spool_host_cores LESS 1)
        set(_spool_host_cores 4)
    endif()
    if(APPLE)
        if(_spool_host_cores GREATER 1)
            math(EXPR SPOOL_TRADITIONAL_PROCESSORS "${_spool_host_cores} - 1")
        else()
            set(SPOOL_TRADITIONAL_PROCESSORS 1)
        endif()
    elseif(_spool_host_cores GREATER 32)
        set(SPOOL_TRADITIONAL_PROCESSORS 32)
    else()
        set(SPOOL_TRADITIONAL_PROCESSORS "${_spool_host_cores}")
    endif()
    # Reserve the driver's full CTest budget (at most 32 slots). The native
    # supervisor overlaps more waiting children than there are cores.
    # Keep COST above the transport suites so this group starts first.
    # The limit only ends a hang, as for the window tests.
    add_test(NAME traditional-native COMMAND spool-tests --run-all --timeout-ms 600000 --results "${CMAKE_CURRENT_BINARY_DIR}/traditional-results.json")
    set_tests_properties(traditional-native PROPERTIES LABELS traditional ENVIRONMENT "${SPOOL_TEST_ENV}"
        PROCESSORS "${SPOOL_TRADITIONAL_PROCESSORS}" COST 500 RUN_SERIAL TRUE TIMEOUT 0)
    add_test(NAME bundled-jellyfin-interpreter-explicit-fixture
        COMMAND spool-tests --child bundled-jellyfin-interpreter "${CMAKE_CURRENT_BINARY_DIR}/missing-contract-fixture.mjs")
    set_tests_properties(bundled-jellyfin-interpreter-explicit-fixture PROPERTIES
        WILL_FAIL TRUE LABELS traditional ENVIRONMENT "${SPOOL_TEST_ENV}" TIMEOUT 15)
    add_test(NAME provider-sdk-tool
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/provider_package_test.py")
    add_test(NAME local-provider-overrides
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/LocalProviderOverridesTest.py")
    add_subdirectory(tools/chain-check)
    add_test(NAME chain-check-tool
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/ChainCheckTest.py"
            "$<TARGET_FILE:spool-chain-check>")
    if(SPOOL_WEBOS)
        set(SPOOL_FFMPEG_AUDIT_PLATFORM webos)
    elseif(APPLE)
        set(SPOOL_FFMPEG_AUDIT_PLATFORM macos)
    elseif(WIN32)
        set(SPOOL_FFMPEG_AUDIT_PLATFORM windows)
    else()
        set(SPOOL_FFMPEG_AUDIT_PLATFORM linux)
    endif()
    set(SPOOL_FFMPEG_CAPABILITY_HEADER
        "${CMAKE_CURRENT_BINARY_DIR}/generated/FfmpegCapabilities.h")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/ffmpeg-capabilities.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/manifests/ffmpeg-capabilities.json")
    execute_process(
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/ffmpeg-capabilities.py"
            cpp-header
            --platform "${SPOOL_FFMPEG_AUDIT_PLATFORM}"
            --output "${SPOOL_FFMPEG_CAPABILITY_HEADER}"
        RESULT_VARIABLE SPOOL_FFMPEG_HEADER_RESULT
        ERROR_VARIABLE SPOOL_FFMPEG_HEADER_ERROR
    )
    if(NOT SPOOL_FFMPEG_HEADER_RESULT EQUAL 0)
        message(FATAL_ERROR "FFmpeg capability header generation failed: ${SPOOL_FFMPEG_HEADER_ERROR}")
    endif()

    if(NOT WIN32)
        # Windows packages expose libmpv but do not ship FFmpeg development
        # libraries or pkg-config; keep its manifest generator test below,
        # but only build the linked compliance test where FFmpeg is available.
        # pkg_check_modules caches its result, so a tree carried over from an
        # earlier build keeps resolving whichever FFmpeg it first found. The
        # compliance test then audits a library the app no longer links, and
        # reports the previous build's licence and feature set. The capability
        # manifest is already a configure dependency; make the lookup follow it
        # rather than the cache.
        # pkg_check_modules caches both its search result and the absolute path
        # it resolved for every library, so a build tree carried over from an
        # earlier run keeps linking whichever FFmpeg it first found. The
        # compliance test then audits a library the app no longer links and
        # reports the previous build's licence and feature set. Clearing the
        # prefix is the documented way to make the lookup happen again; the
        # capability manifest is already a configure dependency, so this is what
        # makes the audit follow it.
        get_cmake_property(SPOOL_CACHE_VARIABLES CACHE_VARIABLES)
        foreach(cache_variable IN LISTS SPOOL_CACHE_VARIABLES)
            if(cache_variable MATCHES "^(pkgcfg_lib_FFMPEG_AUDIT_|__pkg_config_checked_FFMPEG_AUDIT|FFMPEG_AUDIT_)")
                unset(${cache_variable} CACHE)
            endif()
        endforeach()
        pkg_check_modules(FFMPEG_AUDIT REQUIRED IMPORTED_TARGET libavutil libavcodec libavformat libavfilter)
        target_sources(spool-tests PRIVATE tests/media/FfmpegComplianceTest.cpp tests/player/AudioFiltersLavfiTest.cpp)
        target_compile_definitions(spool-tests PRIVATE
            TEST_MEDIA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/media/fixtures")
        target_link_libraries(spool-tests PRIVATE PkgConfig::FFMPEG_AUDIT)
    endif()
    add_test(NAME ffmpeg-capability-generator
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/FfmpegCapabilitiesTest.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/ffmpeg-capabilities.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/manifests/ffmpeg-capabilities.json"
    )
    # Builds ELF fixtures with cc; the AppImage is the only package it audits.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME package-audit
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/PackageAuditTest.py"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/package-audit.py"
        )
        find_program(DESKTOP_FILE_VALIDATE desktop-file-validate)
        if(DESKTOP_FILE_VALIDATE)
            add_test(NAME desktop-entry
                COMMAND "${DESKTOP_FILE_VALIDATE}" "${CMAKE_CURRENT_SOURCE_DIR}/app/com.sachk.spool.desktop")
            set_tests_properties(desktop-entry PROPERTIES LABELS traditional)
        endif()
        add_test(NAME webos-tooling
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/WebosToolingTest.py")
        add_test(NAME bigalloc-table
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/BigallocTest.py")
    endif()
    add_test(NAME module-seam
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tools/check-module-seam.sh"
    )
    add_test(NAME viewer-words
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/check-viewer-words.py"
    )
    add_test(NAME toolchain-versions
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/ToolchainVersionsTest.py")

    add_test(NAME streaming-candidates
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/StreamingCandidatesTest.py")

    foreach(policy_test IN ITEMS AppleSimulatorSelectors ArtifactWorkflowPolicy CrashReports FailureCensus
        InfraFailure ProviderCompatibilityRunner RunnerHealth)
        add_test(NAME ${policy_test} COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/${policy_test}Test.py")
        set_tests_properties(${policy_test} PROPERTIES LABELS traditional TIMEOUT 30)
    endforeach()
    add_test(NAME network-shaper
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/NetworkShaperTest.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/network-shaper.py"
    )

    add_test(NAME jellyfin-latency-harness
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/JellyfinLatencyHarnessTest.py")
    set_tests_properties(jellyfin-latency-harness PROPERTIES LABELS traditional)

    add_test(NAME render-benchmark-report
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/RenderBenchmarkReportTest.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/compare-render-benchmark.py"
    )
    add_test(NAME profile-native
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/ProfileNativeTest.py"
    )
    set_tests_properties(profile-native PROPERTIES LABELS traditional TIMEOUT 30)
    add_test(NAME altstore-source
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/AltStoreSourceTest.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/apple/altstore-source.py"
    )
    add_test(NAME player-setup-report
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/PlayerSetupReportTest.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/report-player-setup.py")
    add_test(NAME test-driver-ordering
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/TestDriverTest.py")
    # These fixture trees exercise Bash scripts and POSIX executable stubs.
    if(UNIX)
        add_test(NAME build-metadata-tools
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/BuildMetadataTest.py")
        add_test(NAME module-seam-guard
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/ModuleSeamTest.py")
        add_test(NAME release-helpers
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/ReleaseHelpersTest.py")
        add_test(NAME prereq-cache
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/PrereqCacheTest.py")
    endif()

    # URL-only native playlists require real video-surface admission; the
    # desktop controller consumer therefore belongs to the serial GPU phase.
    set(SPOOL_E2E_SOURCES tests/TestRunner.cpp tests/CrashReport.cpp tests/QmlTestRunner.cpp
        tests/ExtensionIntegration.h tests/ArtworkIntegration.h tests/HomeSearchFixture.h
        tests/player/MpvVideoItemTest.cpp tests/player/MpvFullscreenTest.cpp tests/player/PlayerControllerTest.cpp
        tests/player/PlayerQuitHiddenTest.cpp
        tests/player/PlayerStuckCoreTest.cpp
        tests/player/PlayerSetupBenchmark.cpp tests/e2e/AppJourneyTest.cpp tests/e2e/AppJourneyEmbyTest.cpp
        tests/e2e/AppJourneyQuitCrashTest.cpp
        tests/e2e/MediaBrowserFixture.cpp)
    if(APPLE AND NOT SPOOL_APPLE_MOBILE)
        set_source_files_properties(tests/player/MpvFullscreenTest.cpp PROPERTIES LANGUAGE OBJCXX)
        list(APPEND SPOOL_E2E_SOURCES src/platform/macos/MacOSPlatformStartup.cpp)
    endif()
    qt_add_executable(spool-e2e-tests ${SPOOL_E2E_SOURCES})
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/native-spool-e2e-path.txt"
        CONTENT "$<TARGET_FILE:spool-e2e-tests>\n")
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/native-spoolet-path.txt"
        CONTENT "$<TARGET_FILE:spoolet>\n")
    target_include_directories(spool-e2e-tests PRIVATE tests src "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_compile_definitions(spool-e2e-tests PRIVATE SPOOL_E2E_BINARY=1 TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
        SPOOL_E2E_APP="$<TARGET_FILE:spool>" SPOOL_E2E_SPOOLET="$<TARGET_FILE:spoolet>")
    if(SPOOL_TEST_RENDER_BACKEND STREQUAL "opengl")
        target_compile_definitions(spool-e2e-tests PRIVATE SPOOL_TEST_OPENGL_ONLY=1)
    endif()
    target_link_libraries(spool-e2e-tests PRIVATE spool-core Qt6::QuickTest Qt6::QuickTestPrivate)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT SPOOL_WEBOS)
        target_compile_definitions(spool-e2e-tests PRIVATE SPOOL_TEST_WAYLAND=1)
        target_link_libraries(spool-e2e-tests PRIVATE PkgConfig::WAYLAND_CLIENT)
    endif()
    # tests/CrashReport.cpp names frames: Windows symbols come from DbgHelp,
    # Linux dladdr() sees only the dynamic symbol table.
    foreach(crash_reporting_target spool-tests spool-e2e-tests)
        if(WIN32)
            target_link_libraries(${crash_reporting_target} PRIVATE dbghelp)
        elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
            set_target_properties(${crash_reporting_target} PROPERTIES ENABLE_EXPORTS ON)
        endif()
    endforeach()
    add_dependencies(spool-e2e-tests spool spoolet)
    # The journey launches the actual build product, with its shipped runtime
    # fonts at the platform's normal application-root location.
    if(WIN32)
        set(SPOOL_E2E_FONT_DIR "$<TARGET_FILE_DIR:spool>/fonts")
    else()
        set(SPOOL_E2E_FONT_DIR "$<TARGET_FILE_DIR:spool>/../fonts")
    endif()
    add_custom_command(TARGET spool-e2e-tests POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/qml/fonts"
            "${SPOOL_E2E_FONT_DIR}"
        VERBATIM)
        set(SPOOL_QML_TESTS
            downloads-dialog tests/qml/tst_DownloadsDialog.qml
            route-policy tests/qml/tst_RoutePolicy.qml
            route-stack tests/qml/tst_RouteStack.qml
            row-stack-view tests/qml/tst_RowStackView.qml
            key-router tests/qml/tst_KeyRouter.qml
            shortcuts-help-dialog tests/qml/tst_ShortcutsHelpDialog.qml
            open-menu tests/qml/tst_OpenMenu.qml
            file-drop-dialog tests/qml/tst_FileDropDialog.qml
            player-overlay-input tests/qml/tst_PlayerOverlayInput.qml
            player-skip-segment tests/qml/tst_PlayerSkipSegment.qml
            player-up-next-overlay tests/qml/tst_PlayerUpNextOverlay.qml
            player-queue-panel tests/qml/tst_PlayerQueuePanel.qml
            item-context-menu tests/qml/tst_ItemContextMenu.qml
            collection-editor-page tests/qml/tst_CollectionEditorPage.qml
            media-info-overlay tests/qml/tst_MediaInfoOverlay.qml
            top-bar tests/qml/tst_TopBar.qml
            narrow-layout tests/qml/tst_NarrowLayout.qml
            search-page tests/qml/tst_SearchPage.qml
            popup-menu-input tests/qml/tst_PopupMenuInput.qml
            option-picker-input tests/qml/tst_OptionPickerInput.qml
            media-item-card tests/qml/tst_MediaItemCard.qml
            media-row tests/qml/tst_MediaRow.qml
            home-search tests/qml/tst_HomeSearch.qml
            metrics tests/qml/tst_Metrics.qml
            item-activation tests/qml/tst_ItemActivation.qml
            model-access tests/qml/tst_ModelAccess.qml
            tls-trust-dialogs tests/qml/tst_TlsTrustDialogs.qml
            startup-failure-dialog tests/qml/tst_StartupFailureDialog.qml
            nav-grid tests/qml/tst_NavGrid.qml
            grid-pointer-area tests/qml/tst_GridPointerArea.qml
            touch-scroll tests/qml/tst_TouchScroll.qml
            touch-tap tests/qml/tst_TouchTap.qml
            menu-sheet tests/qml/tst_MenuSheet.qml
            player-touch-surface tests/qml/tst_PlayerTouchSurface.qml
            viewport-focus-recovery tests/qml/tst_ViewportFocusRecovery.qml
            hold-navigation-controller tests/qml/tst_HoldNavigationController.qml
            library-navigation tests/qml/tst_LibraryNavigation.qml
            source-choices tests/qml/tst_SourceChoices.qml
            source-menu tests/qml/tst_SourceMenu.qml
            details-pages tests/qml/tst_DetailsPages.qml
            library-filters tests/qml/tst_LibraryFilters.qml
            live-tv-guide tests/qml/tst_LiveTvGuide.qml
            settings-navigation tests/qml/tst_SettingsNavigation.qml
            audio-filters-page tests/qml/tst_AudioFiltersPage.qml
            settings-sync-page tests/qml/tst_SettingsSyncPage.qml
            watch-history-page tests/qml/tst_WatchHistoryPage.qml
            remote-control-page tests/qml/tst_RemoteControlPage.qml
            mini-player-bar tests/qml/tst_MiniPlayerBar.qml
            provider-install-dialog tests/qml/tst_ProviderInstallDialog.qml
            provider-shell tests/qml/tst_ProviderShell.qml
            settings-disclosure tests/qml/tst_SettingsDisclosure.qml
            settings-row-identity tests/qml/tst_SettingsRowIdentity.qml
            atomic-view-reveal tests/qml/tst_AtomicViewReveal.qml
            input-latency-warning tests/qml/tst_InputLatencyWarning.qml
            toast-layer tests/qml/tst_ToastLayer.qml
            page-back tests/qml/tst_PageBack.qml
            player-seek-bar-hover tests/qml/tst_PlayerSeekBarHover.qml
            player-chapters-panel tests/qml/tst_PlayerChaptersPanel.qml
            player-overlay-fixes tests/qml/tst_PlayerOverlayFixes.qml
            list-scroll-bar tests/qml/tst_ListScrollBar.qml
            letter-scroll-bar tests/qml/tst_LetterScrollBar.qml
            inline-slider tests/qml/tst_InlineSlider.qml
        )
        list(APPEND SPOOL_QML_TESTS
            subtitle-settings-panel tests/qml/tst_SubtitleSettingsPanel.qml
        )
        list(APPEND SPOOL_QML_TESTS
            provider-update-section tests/qml/tst_ProviderUpdateSection.qml
            provider-update-prompt tests/qml/tst_ProviderUpdatePrompt.qml
            diagnostics-export-dialog tests/qml/tst_DiagnosticsExportDialog.qml
        )

        # Accounts list and source details, with in-QML fakes for the registry.
        list(APPEND SPOOL_QML_TESTS
            accounts-page tests/qml/tst_AccountsPage.qml
            provider-details-page tests/qml/tst_ProviderDetailsPage.qml
            source-actions tests/qml/tst_SourceActions.qml
        )
        # When Play can't start: the dialog, the line under Play and a title
        # its source only lists, on the real details page.
        list(APPEND SPOOL_QML_TESTS
            play-problem-dialog tests/qml/tst_PlayProblemDialog.qml
        )

        # Register component and integration selectors inside the GUI binary.
        list(APPEND SPOOL_QML_TESTS
            shell-focus tests/qml/tst_ShellFocus.qml
            extension-integration tests/qml/tst_ExtensionIntegration.qml
            provider-forms tests/qml/tst_ProviderForms.qml
            server-login tests/qml/tst_ServerLogin.qml
            artwork-integration tests/qml/tst_ArtworkIntegration.qml
            library-scale-profile tests/qml/tst_LibraryScaleProfile.qml)
        if(QT6_IS_SHARED_LIBS_BUILD)
            set_property(TARGET spool-e2e-tests PROPERTY QT_QML_MODULE_NO_IMPORT_SCAN TRUE)
        else()
            get_target_property(SPOOL_TEST_SCAN_ARGS spool QT_QML_IMPORT_SCANNER_EXTRA_ARGS)
            set_property(TARGET spool-e2e-tests PROPERTY QT_QML_IMPORT_SCANNER_EXTRA_ARGS ${SPOOL_TEST_SCAN_ARGS})
        endif()
        set(SPOOL_TEST_QML_RESOURCES ${SPOOL_APP_SOURCES})
        list(FILTER SPOOL_TEST_QML_RESOURCES INCLUDE REGEX "/qrc_(qmake_Spool|application_icons|startup_splash_qml|trickplay_preview_shaders|spool_raw_qml_[0-9]+(_extra_qmldirs)?)\\.cpp$")
        # Reuse the application's generated resources rather than declaring a
        # second Spool module (which would also overwrite qrc_qmake_Spool.cpp).
        target_sources(spool-e2e-tests PRIVATE ${SPOOL_TEST_PLATFORM_SOURCES} ${SPOOL_TEST_QML_RESOURCES})
        qt_add_resources(spool-e2e-tests "component_qml_tests"
            PREFIX "/qt/qml/Spool"
            FILES
                tests/qml/tst_MediaItemCard.qml
                tests/qml/tst_MediaRow.qml
                tests/qml/tst_ListScrollBar.qml
                tests/qml/tst_TouchScroll.qml
                tests/qml/tst_TouchTap.qml
                tests/qml/tst_MenuSheet.qml
                tests/qml/tst_PlayerTouchSurface.qml
                tests/qml/tst_RouteStack.qml
                tests/qml/tst_HomeSearch.qml
                tests/qml/SurfaceTestUtils.js
                tests/qml/LayoutAuditUtils.js
                tests/qml/ViewIncubation.js
                tests/qml/tst_PlayerQueuePanel.qml
                tests/qml/tst_ItemContextMenu.qml
                tests/qml/tst_CollectionEditorPage.qml
                tests/qml/tst_MediaInfoOverlay.qml
                tests/qml/tst_TopBar.qml
                tests/qml/tst_OpenMenu.qml
                tests/qml/tst_FileDropDialog.qml
                tests/qml/tst_NarrowLayout.qml
                tests/qml/tst_SearchPage.qml
                tests/qml/tst_RowStackView.qml
                tests/qml/tst_WatchHistoryPage.qml
                tests/qml/tst_SubtitleSettingsPanel.qml
                tests/qml/tst_AudioFiltersPage.qml
                tests/qml/tst_SettingsNavigation.qml
                tests/qml/tst_SettingsSyncPage.qml
                tests/qml/tst_RemoteControlPage.qml
                tests/qml/tst_MiniPlayerBar.qml
                tests/qml/tst_ProviderInstallDialog.qml
                tests/qml/tst_ProviderShell.qml
                tests/qml/tst_ShellFocus.qml
                tests/qml/tst_ExtensionIntegration.qml
                tests/qml/tst_ProviderForms.qml
                tests/qml/tst_ServerLogin.qml
                tests/qml/tst_ToastLayer.qml
                tests/qml/tst_PageBack.qml
                tests/qml/ScreenshotUtils.js
                tests/qml/tst_ProviderUpdateSection.qml
                tests/qml/tst_ProviderUpdatePrompt.qml
                tests/qml/tst_ArtworkIntegration.qml
                tests/qml/tst_LibraryScaleProfile.qml
                tests/qml/tst_LibraryFilters.qml
                tests/qml/tst_LiveTvGuide.qml
                tests/qml/tst_PlayerSeekBarHover.qml
                tests/qml/tst_PlayerChaptersPanel.qml
                tests/qml/tst_PlayerOverlayFixes.qml
                tests/qml/tst_PlayerSkipSegment.qml
                tests/qml/tst_PlayerUpNextOverlay.qml
                tests/qml/tst_SourceMenu.qml
                tests/qml/tst_DetailsPages.qml
                tests/qml/tst_OptionPickerInput.qml
                tests/qml/tst_LetterScrollBar.qml
                tests/qml/tst_DownloadsDialog.qml
                app/icons/png/spool/64.png
        )

        qt_add_resources(spool-e2e-tests "play_problem_qml_tests"
            PREFIX "/qt/qml/Spool"
            FILES
                tests/qml/tst_PlayProblemDialog.qml
        )

        qt_add_resources(spool-e2e-tests "accounts_qml_tests"
            PREFIX "/qt/qml/Spool"
            FILES
                tests/qml/tst_AccountsPage.qml
                tests/qml/tst_ProviderDetailsPage.qml
                tests/qml/tst_SourceActions.qml
                tests/qml/AccountsFixture.qml
                tests/qml/TestScreenshot.qml
        )

        set(qml_registry "${CMAKE_CURRENT_BINARY_DIR}/generated/QmlTestSelectors.cpp")
        file(WRITE "${qml_registry}" "#include \"TestMain.h\"\n#include <QByteArray>\nint spoolRunQml(int, char **, const char *);\nnamespace {\n")
        list(LENGTH SPOOL_QML_TESTS SPOOL_QML_TEST_COUNT)
        math(EXPR SPOOL_QML_TEST_LAST "${SPOOL_QML_TEST_COUNT} - 1")
        foreach(qml_index RANGE 0 ${SPOOL_QML_TEST_LAST} 2)
            math(EXPR qml_source_index "${qml_index} + 1")
            list(GET SPOOL_QML_TESTS ${qml_index} qml_test_name)
            list(GET SPOOL_QML_TESTS ${qml_source_index} qml_test_source)
            if(qml_test_name MATCHES "^(settings-navigation|downloads-dialog|list-scroll-bar|touch-scroll|touch-tap|menu-sheet|player-touch-surface|route-stack|player-queue-panel|item-context-menu|collection-editor-page|media-info-overlay|top-bar|narrow-layout|search-page|subtitle-settings-panel|audio-filters-page|settings-sync-page|remote-control-page|provider-install-dialog|provider-shell|player-seek-bar-hover|player-chapters-panel|media-row|home-search|row-stack-view|extension-integration|shell-focus|provider-forms|server-login|toast-layer|page-back|artwork-integration|library-filters|live-tv-guide|library-scale-profile|option-picker-input|watch-history-page|mini-player-bar|player-up-next-overlay|player-skip-segment|source-menu|details-pages|open-menu|file-drop-dialog)$")
                set(qml_input ":/qt/qml/Spool/${qml_test_source}")
            else()
                set(qml_input "${CMAKE_CURRENT_SOURCE_DIR}/${qml_test_source}")
            endif()
            if(qml_test_name MATCHES "^(accounts-page|provider-details-page|source-actions|play-problem-dialog|provider-update-section|provider-update-prompt)$")
                set(qml_input ":/qt/qml/Spool/${qml_test_source}")
            endif()
            set(qml_environment "")
            if(qml_test_name STREQUAL "route-stack")
                set(qml_environment "qputenv(\"SPOOL_ROUTE_STACK_TEST\", \"1\");")
            elseif(qml_test_name STREQUAL "details-pages")
                set(qml_environment "qputenv(\"SPOOL_SURFACE_TESTS\", \"1\"); qputenv(\"SPOOL_ACCESSIBILITY_TEST\", \"1\"); qputenv(\"SPOOL_ARTWORK_INTEGRATION\", \"1\");")
            elseif(qml_test_name MATCHES "^(page-back|player-queue-panel|player-overlay-input|player-overlay-fixes|item-context-menu|collection-editor-page|media-info-overlay|top-bar|narrow-layout|search-page|source-menu|live-tv-guide|file-drop-dialog)$")
                set(qml_environment "qputenv(\"SPOOL_SURFACE_TESTS\", \"1\");")
            elseif(qml_test_name STREQUAL "shell-focus")
                set(qml_environment "qputenv(\"SPOOL_EXTENSION_INTEGRATION\", \"1\"); qputenv(\"SPOOL_SURFACE_TESTS\", \"1\");")
            elseif(qml_test_name MATCHES "^(extension-integration|provider-shell|settings-navigation)$")
                set(qml_environment "qputenv(\"SPOOL_EXTENSION_INTEGRATION\", \"1\");")
            elseif(qml_test_name STREQUAL "watch-history-page")
                set(qml_environment "qputenv(\"SPOOL_WATCH_HISTORY_TEST\", \"1\");")
            elseif(qml_test_name STREQUAL "library-filters")
                set(qml_environment "qputenv(\"SPOOL_ARTWORK_INTEGRATION\", \"1\"); qputenv(\"SPOOL_ACCESSIBILITY_TEST\", \"1\");")
            elseif(qml_test_name MATCHES "^(artwork-integration|library-scale-profile)$")
                set(qml_environment "qputenv(\"SPOOL_ARTWORK_INTEGRATION\", \"1\");")
            elseif(qml_test_name STREQUAL "provider-forms")
                set(qml_environment "qputenv(\"SPOOL_PROVIDER_FORMS_TEST\", \"1\");")
            elseif(qml_test_name MATCHES "^(server-login|toast-layer|media-row|media-item-card|remote-control-page)$")
                set(qml_environment "qputenv(\"SPOOL_ACCESSIBILITY_TEST\", \"1\");")
            elseif(qml_test_name STREQUAL "home-search")
                set(qml_environment "qputenv(\"SPOOL_HOME_SEARCH_FIXTURE\", \"1\");")
            elseif(qml_test_name MATCHES "^(accounts-page|provider-details-page)$")
                set(qml_environment "qputenv(\"SPOOL_SURFACE_TESTS\", \"1\");")
            elseif(qml_test_name STREQUAL "play-problem-dialog")
                set(qml_environment "qputenv(\"SPOOL_SURFACE_TESTS\", \"1\");")
            endif()
            file(APPEND "${qml_registry}" "int test${qml_index}(int argc, char **argv) { ${qml_environment} return spoolRunQml(argc, argv, \"${qml_input}\"); }\nconst bool registered${qml_index} = SpoolTests::registerTest(\"${qml_test_name}\", &test${qml_index});\n")
        endforeach()
        file(APPEND "${qml_registry}" "}\n")
        target_sources(spool-e2e-tests PRIVATE "${qml_registry}")
        # On a Linux host the GUI selectors always get the private Weston/Xvfb
        # session, so a bare `ctest` cannot open windows on the developer's
        # desktop (or be disturbed by them using it).
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
            set(SPOOL_E2E_SESSION bash "${CMAKE_CURRENT_SOURCE_DIR}/tools/test-gpu-session.sh")
        else()
            set(SPOOL_E2E_SESSION "")
        endif()
        add_test(NAME gui-e2e-native COMMAND ${SPOOL_E2E_SESSION} $<TARGET_FILE:spool-e2e-tests> --run-all --workers 1 --timeout-ms 600000 --results "${CMAKE_CURRENT_BINARY_DIR}/e2e-results.json")
        set_tests_properties(gui-e2e-native PROPERTIES LABELS e2e ENVIRONMENT "${SPOOL_TEST_ENV}" TIMEOUT 0)
        add_test(NAME player-setup-performance
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/report-player-setup.py"
                "${CMAKE_CURRENT_BINARY_DIR}/player-setup-benchmark.json")
        set_tests_properties(player-setup-performance PROPERTIES LABELS e2e DEPENDS gui-e2e-native)
        # Exercise the event-thread lifecycle with a controllable client API.
        # Keep this separate from the core targets so the fake symbols cannot
        # interpose on the real libmpv used by the other player tests.
        find_package(Threads REQUIRED)
        add_executable(mpv-lifecycle-tests
            tests/player/MpvLifecycleTest.cpp
            src/player/MpvCore.cpp
            src/player/MpvLifecycle.cpp)
        target_include_directories(mpv-lifecycle-tests PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${MPV_ACTIVE_SOURCE_DIR}"
            "${MPV_ACTIVE_SOURCE_DIR}/include")
        # Native builds normally obtain installed headers from the libmpv
        # target. Import those paths without linking its real client symbols.
        foreach(mpv_headers_target IN ITEMS PkgConfig::MPV MPV::MPV)
            if(TARGET ${mpv_headers_target})
                target_include_directories(mpv-lifecycle-tests SYSTEM PRIVATE
                    "$<TARGET_PROPERTY:${mpv_headers_target},INTERFACE_INCLUDE_DIRECTORIES>")
            endif()
        endforeach()
        target_link_libraries(mpv-lifecycle-tests PRIVATE Qt6::Core Threads::Threads)
        set_target_properties(mpv-lifecycle-tests PROPERTIES
            AUTOMOC OFF
            AUTOUIC OFF
            AUTORCC OFF)
        add_test(NAME mpv-lifecycle COMMAND mpv-lifecycle-tests)
        set_tests_properties(mpv-lifecycle PROPERTIES LABELS e2e ENVIRONMENT "${SPOOL_TEST_ENV}" TIMEOUT 0)
        foreach(test_target IN ITEMS spool-tests spool-e2e-tests)
            set_target_properties(${test_target} PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF
                INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF INTERPROCEDURAL_OPTIMIZATION_MINSIZEREL OFF)
        endforeach()
        set_tests_properties(provider-sdk-tool local-provider-overrides chain-check-tool ffmpeg-capability-generator module-seam viewer-words toolchain-versions
            network-shaper streaming-candidates render-benchmark-report altstore-source player-setup-report test-driver-ordering PROPERTIES LABELS traditional)
        # Account for nested CMake/build work (toolchain-versions) and the
        # nested ctest --parallel 2 run inside test-driver-ordering; schedule
        # both early once slots open so they do not form a tail.
        set_tests_properties(toolchain-versions PROPERTIES PROCESSORS 2 COST 20)
        set_tests_properties(test-driver-ordering PROPERTIES PROCESSORS 2 COST 15)
        if(UNIX)
            set_tests_properties(build-metadata-tools module-seam-guard release-helpers prereq-cache
                PROPERTIES LABELS traditional)
            add_test(NAME streaming-dependencies COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/StreamingDependenciesTest.py")
            # Schedule early on macOS (27-46 s) so it does not form a late tail.
            set_tests_properties(streaming-dependencies PROPERTIES LABELS traditional PROCESSORS 2 COST 30 TIMEOUT 120)
        endif()
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            set_tests_properties(package-audit webos-tooling bigalloc-table PROPERTIES LABELS traditional)
            # Exercise the actual curl scheduler/counters, not just its exposed
            # option values. Meson tests are disabled in packaged native builds.
            set(SPOOL_CURL_TEST_MPV "${pkgcfg_lib_MPV_mpv}")
            # Twenty minutes of real playback, mostly waiting, in parts that the
            # script balances itself. Each has its own servers.
            set(transport_parts alone)
            foreach(n RANGE 1 16)
                list(APPEND transport_parts ${n}/16)
            endforeach()
            foreach(part IN LISTS transport_parts)
                string(REPLACE "/" "-of-" part_name ${part})
                add_test(NAME curl-transport-${part_name}
                    COMMAND "${Python3_EXECUTABLE}" "${MPV_ACTIVE_SOURCE_DIR}/test/curl_transport.py"
                        --libmpv "${SPOOL_CURL_TEST_MPV}" --part ${part} -v)
                set_tests_properties(curl-transport-${part_name} PROPERTIES
                    LABELS traditional PROCESSORS 2 COST 90 TIMEOUT 400)
            endforeach()
            # Its limits in seconds only hold while nothing else runs.
            set_tests_properties(curl-transport-alone PROPERTIES RUN_SERIAL TRUE COST 5)
            add_test(NAME transport-protocols COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/transport/protocols.py"
                --transport-helper "${MPV_ACTIVE_SOURCE_DIR}/test/curl_transport.py"
                --libmpv "${SPOOL_CURL_TEST_MPV}")
            # Runs nginx, openssl keygen, network-shaper, and libmpv concurrently.
            set_tests_properties(transport-protocols PROPERTIES LABELS traditional PROCESSORS 2 COST 20 TIMEOUT 300)
            add_test(NAME transport-simulator COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/transport/test_simulator.py")
            set_tests_properties(transport-simulator PROPERTIES LABELS traditional)
            add_test(NAME jellyfin-latency-e2e COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e/jellyfin_latency_e2e.py"
                --libmpv "${SPOOL_CURL_TEST_MPV}"
                --transport-helper "${MPV_ACTIVE_SOURCE_DIR}/test/curl_transport.py"
                --shaper-script "${CMAKE_CURRENT_SOURCE_DIR}/tools/network-shaper.py"
                --spool-tests "$<TARGET_FILE:spool-tests>")
            set_tests_properties(jellyfin-latency-e2e PROPERTIES LABELS e2e TIMEOUT 300 SKIP_RETURN_CODE 77)
            add_test(NAME transport-packet-performance COMMAND bash
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test-transport-netns.sh"
                --libmpv "${SPOOL_CURL_TEST_MPV}")
            set_tests_properties(transport-packet-performance PROPERTIES LABELS performance
                RUN_SERIAL TRUE RESOURCE_LOCK transport-network TIMEOUT 2400 SKIP_RETURN_CODE 77)
            add_test(NAME transport-routed-playback COMMAND bash
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test-transport-netns.sh"
                --quick --libmpv "${SPOOL_CURL_TEST_MPV}"
                --transport-helper "${MPV_ACTIVE_SOURCE_DIR}/test/curl_transport.py"
                --output "${CMAKE_CURRENT_BINARY_DIR}/transport-routed-playback.json")
            set_tests_properties(transport-routed-playback PROPERTIES LABELS performance
                RUN_SERIAL TRUE RESOURCE_LOCK transport-network TIMEOUT 120 SKIP_RETURN_CODE 77)
            add_test(NAME transport-lan-slow-origin COMMAND bash
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test-transport-netns.sh"
                --libmpv "${SPOOL_CURL_TEST_MPV}" --lan-slow-origin)
            set_tests_properties(transport-lan-slow-origin PROPERTIES LABELS performance
                RESOURCE_LOCK transport-network TIMEOUT 60 SKIP_RETURN_CODE 77)
            add_test(NAME transport-auto-wan COMMAND bash
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/test-transport-netns.sh"
                --libmpv "${SPOOL_CURL_TEST_MPV}" --auto-wan)
            set_tests_properties(transport-auto-wan PROPERTIES LABELS performance
                RESOURCE_LOCK transport-network TIMEOUT 90 SKIP_RETURN_CODE 77)
        endif()
    endif()
    # The test driver selects by phase. An unlabelled test silently skips CI.
    get_property(spool_tests DIRECTORY PROPERTY TESTS)
    foreach(test_name IN LISTS spool_tests)
        get_test_property("${test_name}" LABELS test_labels)
        if(NOT test_labels MATCHES "(^|;)(traditional|e2e|performance)(;|$)")
            message(FATAL_ERROR "Test '${test_name}' is missing a phase label (traditional, e2e or performance)")
        endif()
    endforeach()
    if(SPOOL_SANITIZERS AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        foreach(test_target IN ITEMS spool-tests spool-e2e-tests)
            target_compile_options(${test_target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(${test_target} PRIVATE -fsanitize=address,undefined)
        endforeach()
    endif()
endif()

# Static Qt: import plugins that the linker can't auto-discover. BUILD_SHARED_LIBS
# controls this project's libraries, not whether the imported Qt build is static.
get_target_property(SPOOL_QT_CORE_TARGET_TYPE Qt6::Core TYPE)
if(SPOOL_QT_CORE_TARGET_TYPE STREQUAL "STATIC_LIBRARY")
    spool_import_static_platform_plugins(spool)

    # Let qmlimportscanner derive the static QML plugin link set from the
    # application's imports. New imports now fail when their plugin is absent.
    qt_import_qml_plugins(spool)

    # Add linker GC to strip unused code from static libs.
    # macOS ld64 doesn't accept --gc-sections (uses -dead_strip instead, on by
    # default at -O), so only apply this on non-Apple platforms.
    if(NOT APPLE)
        target_link_options(spool PRIVATE
            "-Wl,--gc-sections"
        )
        target_compile_options(spool PRIVATE
            "-ffunction-sections"
            "-fdata-sections"
        )
    endif()
endif()

set_target_properties(spool PROPERTIES
    OUTPUT_NAME "spool"
)
if(APPLE)
    set_property(TARGET spool PROPERTY OUTPUT_NAME "Spool")
endif()
if(UNIX AND NOT APPLE AND NOT ANDROID)
    set_property(TARGET spool PROPERTY INSTALL_RPATH "$ORIGIN/../lib")
endif()
target_compile_definitions(spool PRIVATE
    SPOOL_VERSION="${PROJECT_VERSION}"
    SPOOL_PROVIDER_SOURCES="${SPOOL_PROVIDER_SOURCES}"
    $<$<BOOL:${TOUCHSCREEN}>:TOUCHSCREEN>
)

install(TARGETS spool
    LIBRARY DESTINATION lib
    BUNDLE DESTINATION .
    RUNTIME DESTINATION bin
)

if(NOT ANDROID AND NOT SPOOL_APPLE_MOBILE)
    set(SPOOL_FONT_INSTALL_DIRECTORY "fonts")
    if(APPLE)
        set(SPOOL_FONT_INSTALL_DIRECTORY "Spool.app/Contents/fonts")
    endif()
    install(FILES
        qml/fonts/AtkinsonHyperlegible-Bold.otf
        qml/fonts/AtkinsonHyperlegible-Regular.otf
        qml/fonts/IBMPlexSans-Variable.ttf
        qml/fonts/PTRootUI-Variable.ttf
        qml/fonts/MaterialIcons-Regular.ttf
        DESTINATION "${SPOOL_FONT_INSTALL_DIRECTORY}"
    )
endif()

if(UNIX AND NOT APPLE AND NOT ANDROID AND NOT SPOOL_WEBOS)
    install(FILES app/com.sachk.spool.desktop
        DESTINATION share/applications
    )
    install(FILES app/com.sachk.spool.metainfo.xml
        DESTINATION share/metainfo
        RENAME com.sachk.spool.appdata.xml
    )
    install(FILES app/icons/spool.svg
        DESTINATION share/icons/hicolor/scalable/apps
        RENAME com.sachk.spool.svg
    )
    foreach(icon_size 16 22 24 32 48 64 128 256 512)
        install(FILES "app/icons/png/spool/${icon_size}.png"
            DESTINATION "share/icons/hicolor/${icon_size}x${icon_size}/apps"
            RENAME com.sachk.spool.png
        )
    endforeach()
endif()
