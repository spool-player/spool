function(spool_add_desktop_sources native_target core_target)
    target_sources(${core_target} PRIVATE
        src/platform/desktop/DesktopNativeAppWindow.cpp
        src/platform/desktop/DesktopMpvConfigPolicy.cpp
        src/platform/desktop/DesktopPlaybackSurface.cpp
        src/platform/desktop/DesktopPlaybackRuntime.cpp
    )
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET Qt6::DBus)
        target_sources(${native_target} PRIVATE src/platform/linux/LinuxApplicationServices.cpp)
    elseif(NOT APPLE AND NOT WIN32)
        target_sources(${native_target} PRIVATE src/platform/desktop/DesktopApplicationServices.cpp)
    endif()
endfunction()
