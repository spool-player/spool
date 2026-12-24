if(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD ${CMAKE_CXX_STANDARD})
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
endif()

function(spool_resolve_macos_dependencies)
    pkg_check_modules(MPV REQUIRED IMPORTED_TARGET mpv)
endfunction()

function(spool_configure_macos_targets native_target core_target)
    if(NOT SPOOL_MACOS_CREDENTIAL_SERVICE MATCHES "^[A-Za-z0-9_-]+(\\.[A-Za-z0-9_-]+)+$")
        message(FATAL_ERROR
            "SPOOL_MACOS_CREDENTIAL_SERVICE must be a non-empty reverse-DNS service name")
    endif()

    target_sources(${core_target} PRIVATE
        src/platform/apple/AppleSystemMediaControls.mm
        src/platform/desktop/DesktopSettingsPolicy.cpp
        src/platform/desktop/DesktopPlatformPaths.cpp
        src/platform/macos/MacOSCredentialStore.cpp
        src/platform/macos/MacOSApplicationServices.mm
        src/platform/macos/MacOSSystemProbes.cpp
        src/platform/macos/MacOSTitlebar.mm
        src/platform/macos/MacOSDisplayOutput.mm
        src/platform/macos/MacOSDisplayOutput.h
        src/platform/desktop/UnsupportedPerformanceSampler.cpp
    )
    set_source_files_properties(src/platform/apple/AppleSystemMediaControls.mm src/platform/macos/MacOSApplicationServices.mm
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_compile_definitions(${core_target} PRIVATE
        "SPOOL_MACOS_CREDENTIAL_SERVICE=\"${SPOOL_MACOS_CREDENTIAL_SERVICE}\""
    )
    target_sources(${native_target} PRIVATE
        src/platform/desktop/DesktopPlatformCapabilities.cpp
        src/platform/macos/MacOSScreenSaverInhibitor.cpp
        src/platform/macos/MacOSPlatformStartup.cpp
        src/platform/common/UnixProcessIntegration.cpp
    )
    if(SPOOL_MACOS_ICON)
        set_source_files_properties("${SPOOL_MACOS_ICON}" PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
        target_sources(${native_target} PRIVATE "${SPOOL_MACOS_ICON}")
    endif()
    target_link_libraries(${core_target} PUBLIC PkgConfig::MPV "-framework Security" "-framework AppKit" "-framework MediaPlayer")
    target_link_libraries(${core_target} PRIVATE "-framework CoreAudio")
    target_link_libraries(${native_target} PRIVATE "-framework IOKit")
    set_target_properties(${native_target} PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/app/macos/Info.plist.in"
        MACOSX_BUNDLE_BUNDLE_NAME "Spool"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.sachk.spool"
        MACOSX_BUNDLE_ICON_FILE "spool.icns"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        INSTALL_RPATH "@executable_path/../Frameworks"
    )
endfunction()
