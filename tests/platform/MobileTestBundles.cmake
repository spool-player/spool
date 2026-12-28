# tests/platform/apple-simulator-selectors.json names the traditional selectors
# that reach Apple mobile code. Return this platform's names and sources.
function(spool_apple_simulator_selectors out_sources out_names)
    if(IOS)
        set(platform ios)
    else()
        set(platform tvos)
    endif()
    set(path "${CMAKE_CURRENT_SOURCE_DIR}/tests/platform/apple-simulator-selectors.json")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
    file(READ "${path}" document)
    string(JSON count LENGTH "${document}" simulator)
    math(EXPR last "${count} - 1")
    set(sources "")
    set(names "")
    foreach(index RANGE ${last})
        string(JSON platforms GET "${document}" simulator ${index} platforms)
        if(platforms MATCHES "\"${platform}\"")
            string(JSON name GET "${document}" simulator ${index} name)
            string(JSON source GET "${document}" simulator ${index} source)
            list(APPEND names "${name}")
            list(APPEND sources "${source}")
        endif()
    endforeach()
    set(${out_sources} ${sources} PARENT_SCOPE)
    set(${out_names} ${names} PARENT_SCOPE)
endfunction()

# Mobile selectors run through Qt's real Activity/UIKit entry point. The host
# supervisor launches a fresh instance of the same phase bundle per selector;
# it never executes a desktop substitute or relies on an app launch exit code.
function(spool_add_mobile_test_bundles)
    if(NOT BUILD_TESTING OR NOT (ANDROID OR SPOOL_APPLE_MOBILE))
        return()
    endif()
    if(ANDROID)
        # Qt requires this in the cache to keep three APK deployment trees apart.
        set(QT_USE_TARGET_ANDROID_BUILD_DIR TRUE CACHE BOOL "Separate Android deployment trees" FORCE)
        get_target_property(android_min_sdk spool QT_ANDROID_MIN_SDK_VERSION)
        get_target_property(android_target_sdk spool QT_ANDROID_TARGET_SDK_VERSION)
    endif()

    set(traditional_sources ${SPOOL_TRADITIONAL_TEST_SOURCES})
    # These are desktop native APIs, not mobile implementations of the contract.
    list(FILTER traditional_sources EXCLUDE REGEX "MacOSTitlebarTest\\.mm$")
    list(FILTER traditional_sources EXCLUDE REGEX "LinuxMemoryPolicyTest\\.cpp$")
    # Mobile OSes do not support the host supervisor's fork/exec contract.
    list(FILTER traditional_sources EXCLUDE REGEX "TestSupervisorTest\\.cpp$")
    list(REMOVE_DUPLICATES traditional_sources)
    set(runner_variants tests/TestVariants.cpp sdk/provider-contract-runner.cpp)
    if(SPOOL_APPLE_MOBILE)
        # The macOS host runs every platform-independent selector; the
        # simulator bundle holds only those that reach Apple mobile code.
        spool_apple_simulator_selectors(traditional_sources simulator_selectors)
        set(runner_variants "")
        list(JOIN simulator_selectors "\n" simulator_selector_lines)
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/spool-tests-selectors.txt" "${simulator_selector_lines}\n")
    endif()
    qt_add_executable(spool-tests tests/TestRunner.cpp tests/CrashReport.cpp ${runner_variants}
        tests/platform/MobileTestFixtures.cpp ${traditional_sources})
    qt_add_executable(spool-e2e-tests tests/TestRunner.cpp tests/CrashReport.cpp
        tests/player/MpvVideoItemTest.cpp)
    if(ANDROID)
        # Android's NativeAppWindow is an application source, not in spool-core.
        foreach(target IN ITEMS spool-tests spool-e2e-tests)
            target_sources(${target} PRIVATE src/platform/android/AndroidNativeAppWindow.cpp)
        endforeach()
    endif()
    if(SPOOL_APPLE_MOBILE)
        set_source_files_properties(tests/platform/AppleMediaControlsTest.mm
            PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "tvOS")
        target_sources(spool-e2e-tests PRIVATE tests/platform/TvOSRuntimeSmoke.mm)
        target_compile_definitions(spool-tests PRIVATE SPOOL_TRADITIONAL_TEST_BUNDLE=1)
        set_source_files_properties(tests/platform/TvOSRuntimeSmoke.mm
            PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    endif()

    # Keep the tests' real filesystem consumers intact: LocalProvider scans and
    # FFmpeg open paths, while QML loads fromLocalFile URLs. Resource-only paths
    # would silently exercise a different boundary. The runner extracts these
    # resources into an isolated sandbox before dispatching a traditional case.
    file(GLOB_RECURSE fixture_files CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/*"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/media/fixtures/*"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/providers/fixtures/*"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/diagnostics/fixtures/*"
        "${CMAKE_CURRENT_SOURCE_DIR}/providers/bundled/*.tar.zst"
        "${CMAKE_CURRENT_SOURCE_DIR}/providers/bundled/*.szo"
        "${CMAKE_CURRENT_SOURCE_DIR}/qml/fonts/*.ttf"
        "${CMAKE_CURRENT_SOURCE_DIR}/qml/fonts/*.otf")
    list(APPEND fixture_files
        "${CMAKE_CURRENT_SOURCE_DIR}/providers/lock.json"
        "${CMAKE_CURRENT_SOURCE_DIR}/qml/shell/RouteStack.qml")
    add_library(spool-mobile-test-fixtures OBJECT)
    target_link_libraries(spool-mobile-test-fixtures PRIVATE Qt6::Core)
    # Explicit aliases are required: Qt's target resource helper mutates each
    # font source's global QT_RESOURCE_ALIAS for the separate production /fonts
    # resource, otherwise collapsing these independent fixture paths.
    set(fixture_qrc "<RCC>\n  <qresource prefix=\"/spool-mobile-fixtures\">\n")
    foreach(fixture_path IN LISTS fixture_files)
        file(RELATIVE_PATH fixture_alias "${CMAKE_CURRENT_SOURCE_DIR}" "${fixture_path}")
        foreach(xml_value IN ITEMS fixture_path fixture_alias)
            string(REPLACE "&" "&amp;" ${xml_value} "${${xml_value}}")
            string(REPLACE "<" "&lt;" ${xml_value} "${${xml_value}}")
            string(REPLACE "\"" "&quot;" ${xml_value} "${${xml_value}}")
        endforeach()
        string(APPEND fixture_qrc "    <file alias=\"${fixture_alias}\">${fixture_path}</file>\n")
    endforeach()
    string(APPEND fixture_qrc "  </qresource>\n</RCC>\n")
    file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/mobile-test-fixtures.qrc" CONTENT "${fixture_qrc}" @ONLY)
    qt_add_resources(fixture_sources "${CMAKE_CURRENT_BINARY_DIR}/mobile-test-fixtures.qrc")
    target_sources(spool-mobile-test-fixtures PRIVATE ${fixture_sources})
    file(GLOB mobile_fonts CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/qml/fonts/*.ttf"
        "${CMAKE_CURRENT_SOURCE_DIR}/qml/fonts/*.otf")
    if(ANDROID)
        # Use the same resource namespace consumed by AndroidPlatform's real
        # filesystem font exporter, not only the independent fixture prefix.
        qt_add_resources(spool-mobile-test-fixtures spool_mobile_native_fonts
            PREFIX "/fonts" BASE "${CMAKE_CURRENT_SOURCE_DIR}/qml/fonts"
            FILES ${mobile_fonts})
    endif()
    target_link_libraries(spool-tests PRIVATE ${SPOOL_PROVIDER_BUNDLE_TARGET})

    get_target_property(scan_args spool QT_QML_IMPORT_SCANNER_EXTRA_ARGS)
    foreach(target IN ITEMS spool-tests spool-e2e-tests)
        target_compile_definitions(${target} PRIVATE SPOOL_MOBILE_TEST_BUNDLE=1 SPOOL_TEST_RUNNER=1)
        target_link_libraries(${target} PRIVATE spool-mobile-test-fixtures)
        if(target STREQUAL "spool-e2e-tests")
            target_sources(${target} PRIVATE tests/platform/MobileTestFixtures.cpp)
        endif()
        target_include_directories(${target} PRIVATE src tests "${CMAKE_CURRENT_BINARY_DIR}/generated")
        target_link_libraries(${target} PRIVATE spool-core)
        set_target_properties(${target} PROPERTIES
            INTERPROCEDURAL_OPTIMIZATION OFF
            INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF
            INTERPROCEDURAL_OPTIMIZATION_MINSIZEREL OFF)
        if(scan_args)
            set_property(TARGET ${target} PROPERTY QT_QML_IMPORT_SCANNER_EXTRA_ARGS ${scan_args})
        endif()
        if(ANDROID)
            if(target STREQUAL "spool-tests")
                set(SPOOL_MOBILE_TEST_IDENTIFIER "com.sachk.spool.tests")
                set(SPOOL_MOBILE_TEST_NAME "Spool traditional tests")
            else()
                set(SPOOL_MOBILE_TEST_IDENTIFIER "com.sachk.spool.e2e_tests")
                set(SPOOL_MOBILE_TEST_NAME "Spool GUI tests")
            endif()
            set(package_dir "${CMAKE_CURRENT_BINARY_DIR}/android-package-${target}")
            file(MAKE_DIRECTORY "${package_dir}")
            configure_file(tests/platform/android/AndroidManifest.xml.in
                "${package_dir}/AndroidManifest.xml" @ONLY)
            configure_file(app/android-common/src/com/sachk/spool/SpoolActivity.java
                "${package_dir}/src/com/sachk/spool/SpoolActivity.java" COPYONLY)
            configure_file(tests/platform/android/DownloadDocuments.java
                "${package_dir}/src/com/sachk/spool/DownloadDocuments.java" COPYONLY)
            configure_file(tests/platform/android/lent_paths.xml
                "${package_dir}/res/xml/lent_paths.xml" COPYONLY)
            get_target_property(extra_libs spool QT_ANDROID_EXTRA_LIBS)
            set_target_properties(${target} PROPERTIES
                QT_ANDROID_PACKAGE_SOURCE_DIR "${package_dir}"
                QT_ANDROID_PACKAGE_NAME "${SPOOL_MOBILE_TEST_IDENTIFIER}"
                QT_ANDROID_APP_NAME "${SPOOL_MOBILE_TEST_NAME}"
                QT_ANDROID_MIN_SDK_VERSION "${android_min_sdk}"
                QT_ANDROID_TARGET_SDK_VERSION "${android_target_sdk}"
                QT_ANDROID_VERSION_NAME "${PROJECT_VERSION}"
                QT_ANDROID_VERSION_CODE 1
                QT_ANDROID_LEGACY_PACKAGING TRUE
                QT_ANDROID_EXTRA_LIBS "${extra_libs}")
            target_compile_definitions(${target} PRIVATE SPOOL_ANDROID=1)
            target_link_libraries(${target} PRIVATE log)
        else()
            # AppleMobile.cmake already assigns these exact shipped files the
            # production Resources/fonts bundle location.
            target_sources(${target} PRIVATE ${mobile_fonts})
            if(target STREQUAL "spool-tests")
                set(identifier "com.sachk.spool.tests")
            else()
                set(identifier "com.sachk.spool.e2e-tests")
            endif()
            if(IOS)
                set(test_plist "${CMAKE_CURRENT_SOURCE_DIR}/tests/platform/ios/Info.plist.in")
                set(test_family "1,2")
                target_compile_definitions(${target} PRIVATE TOUCHSCREEN)
            else()
                set(test_plist "${CMAKE_CURRENT_SOURCE_DIR}/tests/platform/tvos/Info.plist.in")
                set(test_family "3")
            endif()
            set_target_properties(${target} PROPERTIES
                MACOSX_BUNDLE TRUE
                MACOSX_BUNDLE_INFO_PLIST "${test_plist}"
                MACOSX_BUNDLE_GUI_IDENTIFIER "${identifier}"
                MACOSX_BUNDLE_BUNDLE_NAME "${target}"
                MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
                MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
                XCODE_ATTRIBUTE_TARGETED_DEVICE_FAMILY "${test_family}")
            spool_configure_apple_simulator_entitlements(${target})
            install(TARGETS ${target} BUNDLE DESTINATION tests COMPONENT NativeTests)
        endif()
    endforeach()
endfunction()
