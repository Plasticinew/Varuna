file(GLOB CORO_RPC_SOURCES "*.cpp")

if(CMAKE_VERSION VERSION_LESS "3.18")
  find_package(Python3 COMPONENTS Interpreter Development REQUIRED)
else()
  find_package(Python3 COMPONENTS Interpreter Development.Module REQUIRED)
endif()

add_library(rpc_communicator OBJECT ${CORO_RPC_SOURCES})

target_link_libraries(rpc_communicator
    PUBLIC
    pybind11::headers
    yalantinglibs::yalantinglibs
    PRIVATE
    glog::glog
    pthread
)

target_include_directories(rpc_communicator
    PRIVATE
    ${Python3_INCLUDE_DIRS}
)
