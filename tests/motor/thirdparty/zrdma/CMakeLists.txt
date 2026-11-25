if(EXISTS "${CMAKE_SOURCE_DIR}/include/raid/core/node.h")
    set(RAID_ROOT "${CMAKE_SOURCE_DIR}")
else()
    get_filename_component(RAID_ROOT "${CMAKE_SOURCE_DIR}/../.." ABSOLUTE)
endif()

set(RAID_CORE_LIB "${RAID_ROOT}/build/source/libraid_core.a")
set(RAID_DC_LIB   "${RAID_ROOT}/build/source/libraid_dc_mlx5.a")
set(RAID_LIB      "${RAID_ROOT}/build/source/libraid.a")

if(NOT EXISTS "${RAID_CORE_LIB}" OR NOT EXISTS "${RAID_DC_LIB}")
    message(FATAL_ERROR "R-AID core libraries not found under ${RAID_ROOT}/build/source/. Build R-AID first: cmake -S ${RAID_ROOT} -B ${RAID_ROOT}/build && cmake --build ${RAID_ROOT}/build -j")
endif()

add_library(zrdma INTERFACE)
target_include_directories(zrdma INTERFACE
    ${RAID_ROOT}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)
target_link_libraries(zrdma INTERFACE
    ${RAID_LIB}
    ${RAID_DC_LIB}
    ${RAID_CORE_LIB}
    mlx5 ibverbs pthread rt
)
