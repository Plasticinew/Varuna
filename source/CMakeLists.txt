
include_directories(${PROJECT_SOURCE_DIR}/include)

set(BASE_SOURCE zQP.cc ib.cc)

add_library(zQP STATIC ${BASE_SOURCE})
target_link_libraries(zQP ibverbs rdmacm pthread rt mlx5 tbb profiler)

set(RAID_CORE_SOURCE
    raid/health_monitor.cc
    raid/completion_log.cc
    raid/core/verbs_rc.cc
    raid/core/nic_monitor.cc
    raid/core/ctrl_protocol.cc
    raid/core/tcp_bond.cc
    raid/core/routing_policy.cc
    raid/core/dc_bridge.cc
    raid/core/logical_queue.cc
    raid/core/node.cc
    raid/core/zqp_compat.cc
)

# Zero rdma_cm, zero mlx5dv: pure standard libibverbs + POSIX TCP core.
add_library(raid_core STATIC ${RAID_CORE_SOURCE})
target_link_libraries(raid_core ibverbs pthread)

# Optional pluggable mlx5dv DCQP (DCT + pooled DCI) acceleration plugin.
add_library(raid_dc_mlx5 STATIC raid/core/dc_bridge_mlx5.cc)
target_link_libraries(raid_dc_mlx5 raid_core mlx5 ibverbs pthread)

set(RAID_SOURCE
    raid/tcp_transport.cc
    raid/rdma_transport.cc
    raid/channel.cc
    raid/engine.cc
)

add_library(raid STATIC ${RAID_SOURCE})
target_link_libraries(raid raid_core raid_dc_mlx5 pthread)

add_executable(raid_m1_test ${CMAKE_SOURCE_DIR}/tests/raid_m1_test.cc)
target_link_libraries(raid_m1_test raid_core)

add_executable(raid_m2_test ${CMAKE_SOURCE_DIR}/tests/raid_m2_test.cc)
target_link_libraries(raid_m2_test raid_core)

add_executable(raid_m3_test ${CMAKE_SOURCE_DIR}/tests/raid_m3_test.cc)
target_link_libraries(raid_m3_test raid)

add_executable(zqp_setup_bench ${CMAKE_SOURCE_DIR}/tests/eval/zqp_setup_bench.cc)
target_link_libraries(zqp_setup_bench zQP)

add_executable(raid_demo raid_demo.cc)
target_link_libraries(raid_demo raid)

add_executable(raid_transport_test ${CMAKE_SOURCE_DIR}/tests/raid_transport_test.cc)
target_link_libraries(raid_transport_test raid)

add_executable(raid_rdma_tcp_eval ${CMAKE_SOURCE_DIR}/tests/eval/raid_rdma_tcp_eval.cc)
target_link_libraries(raid_rdma_tcp_eval raid)

add_executable(zServer zServer.cc)
target_link_libraries(zServer zQP )

add_executable(zClient zClient.cc)
target_link_libraries(zClient zQP )

add_executable(latency_test latency_test.cc)
target_link_libraries(latency_test zQP )

add_executable(bw_timeline bw_timeline.cc)
target_link_libraries(bw_timeline zQP )

add_executable(recover_correct recover_correct.cc)
target_link_libraries(recover_correct zQP )

add_executable(raid_micro ${CMAKE_SOURCE_DIR}/tests/eval/raid_micro.cc)
target_link_libraries(raid_micro raid)

add_executable(raid_faa_bench ${CMAKE_SOURCE_DIR}/tests/eval/raid_faa_bench.cc)
target_link_libraries(raid_faa_bench raid)

add_executable(raid_cluster_eval ${CMAKE_SOURCE_DIR}/tests/eval/raid_cluster_eval.cc)
target_link_libraries(raid_cluster_eval raid)

add_executable(raid_standby_rc_bench ${CMAKE_SOURCE_DIR}/tests/eval/raid_standby_rc_bench.cc)
target_link_libraries(raid_standby_rc_bench raid)

install(TARGETS zQP
        ARCHIVE DESTINATION lib
        LIBRARY DESTINATION lib
        RUNTIME DESTINATION bin
        PUBLIC_HEADER DESTINATION include)
