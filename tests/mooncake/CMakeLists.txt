cmake_minimum_required(VERSION 3.16)
project(mooncake_raid_eval LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O3 -g -Wall -Wextra -Wno-unused-parameter -fcoroutines -pthread")

get_filename_component(VARUNA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(MC_ROOT "${VARUNA_ROOT}/third_party/Mooncake")
set(MC_TE_DIR "${MC_ROOT}/mooncake-transfer-engine")
set(MC_BUILD_DIR "${MC_ROOT}/build-raid")
set(RAID_BUILD_DIR "${VARUNA_ROOT}/build")

add_executable(mooncake_raid_eval mooncake_raid_eval.cc)

target_compile_definitions(mooncake_raid_eval PRIVATE
  USE_RAID=1
  USE_TCP=1
  ASIO_DYN_LINK=1
  ASIO_SEPARATE_COMPILATION=1
  GLOG_USE_GLOG_EXPORT=1
)

target_include_directories(mooncake_raid_eval PRIVATE
  "${VARUNA_ROOT}/include"
  "${MC_TE_DIR}/include"
  "${MC_ROOT}/mooncake-common/include"
  "${MC_BUILD_DIR}/_deps/yalantinglibs-src/include"
  "${MC_BUILD_DIR}/_deps/yalantinglibs-src/include/ylt/thirdparty"
  "${MC_BUILD_DIR}/_deps/yalantinglibs-src/include/ylt/standalone"
  "/usr/include/jsoncpp"
)

set_target_properties(mooncake_raid_eval PROPERTIES
  BUILD_RPATH "$ORIGIN;${MC_BUILD_DIR}/mooncake-common"
  INSTALL_RPATH "$ORIGIN"
)

target_link_libraries(mooncake_raid_eval PRIVATE
  -Wl,--start-group
  "${MC_BUILD_DIR}/src/libtransfer_engine.a"
  "${MC_BUILD_DIR}/mooncake-common-src/libmooncake_common.a"
  "${MC_BUILD_DIR}/src/common/base/libbase.a"
  "${RAID_BUILD_DIR}/source/libraid.a"
  "${RAID_BUILD_DIR}/source/libraid_core.a"
  "${RAID_BUILD_DIR}/source/libraid_dc_mlx5.a"
  -Wl,--end-group
  "${MC_BUILD_DIR}/mooncake-common/libasio.so"
  mlx5
  ibverbs
  glog
  gflags
  jsoncpp
  yaml-cpp
  numa
  pthread
  rt
  dl
)
