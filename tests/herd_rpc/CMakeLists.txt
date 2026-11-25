cmake_minimum_required(VERSION 3.2)
project(herd_rpc_test CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(RAID_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(RAID_CORE_LIB "${RAID_ROOT}/build/source/libraid_core.a")
set(RAID_DC_LIB   "${RAID_ROOT}/build/source/libraid_dc_mlx5.a")
set(RAID_LIB      "${RAID_ROOT}/build/source/libraid.a")

if(NOT EXISTS "${RAID_CORE_LIB}" OR NOT EXISTS "${RAID_DC_LIB}")
    message(FATAL_ERROR "R-AID core libraries not found under ${RAID_ROOT}/build/source/. Build R-AID first.")
endif()

add_executable(herd_rpc_test herd_rpc_test.cc)
add_executable(herd_rpc_rdma herd_rpc_rdma.cc)
add_executable(herd_rpc_bench herd_rpc_bench.cc)

target_include_directories(herd_rpc_bench PRIVATE "${RAID_ROOT}/include")
target_link_libraries(herd_rpc_rdma ibverbs pthread)
target_link_libraries(herd_rpc_bench
    ${RAID_LIB}
    ${RAID_DC_LIB}
    ${RAID_CORE_LIB}
    mlx5 ibverbs pthread rt
)
