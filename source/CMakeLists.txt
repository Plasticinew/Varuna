
include_directories(${PROJECT_SOURCE_DIR}/include)

set(BASE_SOURCE zQP.cc ib.cc)

add_library(zQP STATIC ${BASE_SOURCE})
target_link_libraries(zQP ibverbs rdmacm pthread rt mlx5 tbb profiler)

set(RAID_SOURCE
    raid/health_monitor.cc
    raid/completion_log.cc
    raid/tcp_transport.cc
    raid/rdma_transport.cc
    raid/channel.cc
    raid/engine.cc
)

add_library(raid STATIC ${RAID_SOURCE})
target_link_libraries(raid zQP pthread)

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
target_link_libraries(raid_micro zQP )

install(TARGETS zQP
        ARCHIVE DESTINATION lib
        LIBRARY DESTINATION lib
        RUNTIME DESTINATION bin
        PUBLIC_HEADER DESTINATION include)
