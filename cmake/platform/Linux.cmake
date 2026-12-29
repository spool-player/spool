function(spool_resolve_linux_dependencies)
    pkg_check_modules(MPV REQUIRED IMPORTED_TARGET mpv)
    find_package(OpenGL REQUIRED)
    # The compositor is the only thing on Linux that knows what the display can
    # show, and wp_color_manager_v1 is how it says so.
    pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
    pkg_check_modules(XSS REQUIRED IMPORTED_TARGET xscrnsaver)
    pkg_check_modules(SECRET REQUIRED IMPORTED_TARGET libsecret-1)
    pkg_check_modules(PULSE REQUIRED IMPORTED_TARGET libpulse)
    # Generation runs on the build host, never through the target sysroot.
    find_program(WAYLAND_SCANNER_EXECUTABLE NAMES wayland-scanner
        REQUIRED NO_CMAKE_FIND_ROOT_PATH)
endfunction()

function(spool_wayland_protocol target protocol_xml)
    get_filename_component(protocol "${protocol_xml}" NAME_WE)
    set(protocol_output_dir "${CMAKE_CURRENT_BINARY_DIR}/generated/wayland/protocol")
    set(header "${protocol_output_dir}/${protocol}-client-protocol.h")
    set(code "${protocol_output_dir}/${protocol}-protocol.c")
    add_custom_command(
        OUTPUT "${header}" "${code}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${protocol_output_dir}"
        COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" client-header
            "${protocol_xml}" "${header}"
        COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code
            "${protocol_xml}" "${code}"
        DEPENDS "${protocol_xml}" "${WAYLAND_SCANNER_EXECUTABLE}"
        COMMENT "Generating Wayland ${protocol} client bindings"
        VERBATIM
    )
    set_source_files_properties("${header}" "${code}"
        PROPERTIES SKIP_AUTOGEN ON)
    target_sources(${target} PRIVATE "${header}" "${code}")
endfunction()

function(spool_configure_linux_targets native_target core_target)
    # Color management is pinned in source, with provenance beside the XML.
    spool_wayland_protocol(${core_target}
        "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/linux/protocol/color-management-v1.xml")
    pkg_get_variable(protocols wayland-protocols pkgdatadir)
    spool_wayland_protocol(${core_target}
        "${protocols}/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml")
    target_sources(${core_target} PRIVATE
        src/platform/desktop/DesktopSettingsPolicy.cpp
        src/platform/desktop/DesktopPlatformPaths.cpp
        src/platform/linux/LinuxCredentialStore.cpp
        src/platform/linux/LinuxSystemProbes.cpp
        src/platform/common/LinuxCpuTopology.cpp
        src/platform/linux/WaylandColorInfo.cpp
        src/platform/linux/WaylandFullscreen.cpp
        src/platform/linux/LinuxScreenSaverInhibitor.cpp
        src/platform/common/LinuxPerformanceSampler.cpp
    )
    target_sources(${native_target} PRIVATE
        src/platform/desktop/DesktopPlatformCapabilities.cpp
        src/platform/linux/LinuxPlatformStartup.cpp
        src/platform/common/UnixProcessIntegration.cpp
    )
    target_link_libraries(${native_target} PRIVATE Qt6::DBus)
    target_sources(${core_target} PRIVATE
        src/platform/linux/LinuxMprisMediaSession.cpp
        src/platform/linux/LinuxMprisMediaSession.h)
    target_link_libraries(${core_target} PUBLIC Qt6::DBus)
    target_link_libraries(${core_target} PUBLIC PkgConfig::MPV OpenGL::GL)
    target_link_libraries(${core_target} PRIVATE PkgConfig::SECRET)
    target_link_libraries(${core_target} PRIVATE PkgConfig::WAYLAND_CLIENT PkgConfig::XSS PkgConfig::PULSE Qt6::GuiPrivate)
    target_include_directories(${core_target} PUBLIC "${OPENGL_INCLUDE_DIR}")
    target_include_directories(${core_target} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated/wayland")
    target_compile_options(${core_target} PUBLIC "-I${OPENGL_INCLUDE_DIR}")
endfunction()
