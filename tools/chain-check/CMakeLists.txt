# The catalog checker builds from Spool's own validator sources with QtCore
# alone, so spool-player/spool-audio-chains can run it without Spool's toolchain.
cmake_minimum_required(VERSION 3.22)
project(spool-chain-check LANGUAGES CXX)

if(NOT TARGET Qt6::Core)
    find_package(Qt6 REQUIRED COMPONENTS Core)
endif()

set(spool_root "${CMAKE_CURRENT_LIST_DIR}/../..")
add_executable(spool-chain-check
    main.cpp
    "${spool_root}/src/app/AudioChainFile.cpp"
    "${spool_root}/src/app/AudioChainFile.h"
    "${spool_root}/src/common/SavedChanges.cpp"
    "${spool_root}/src/common/SavedChanges.h"
    "${spool_root}/src/player/AudioFilters.cpp"
    "${spool_root}/src/player/AudioFilters.h"
)
target_include_directories(spool-chain-check PRIVATE "${spool_root}/src")
target_compile_features(spool-chain-check PRIVATE cxx_std_20)
target_link_libraries(spool-chain-check PRIVATE Qt6::Core)
