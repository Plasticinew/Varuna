file(GLOB RAID_TRANSPORT_SOURCES "*.cpp")
add_library(raid_mooncake_transport OBJECT ${RAID_TRANSPORT_SOURCES})
set_target_properties(raid_mooncake_transport PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(
  raid_mooncake_transport
  PUBLIC ${RAID_ROOT_DIR}/include
         ${CMAKE_CURRENT_SOURCE_DIR}/../../../include)
target_link_libraries(
  raid_mooncake_transport
  PRIVATE JsonCpp::JsonCpp yalantinglibs::yalantinglibs glog::glog pthread)
