if(EXISTS "${CMAKE_SOURCE_DIR}/include/zQP.h")
    set(RAID_ROOT "${CMAKE_SOURCE_DIR}")
else()
    get_filename_component(RAID_ROOT "${CMAKE_SOURCE_DIR}/../.." ABSOLUTE)
endif()

set(RAID_ZQP_LIB "${RAID_ROOT}/build/source/libzQP.a")
if(NOT EXISTS "${RAID_ZQP_LIB}")
    message(FATAL_ERROR "R-AID libzQP.a not found at ${RAID_ZQP_LIB}. Build R-AID first: cmake -S ${RAID_ROOT} -B ${RAID_ROOT}/build && cmake --build ${RAID_ROOT}/build -j")
endif()

add_library(zrdma INTERFACE)
target_include_directories(zrdma INTERFACE
    ${RAID_ROOT}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)
target_link_libraries(zrdma INTERFACE
    ${RAID_ZQP_LIB}
    ibverbs rdmacm pthread rt mlx5 tbb profiler
)
