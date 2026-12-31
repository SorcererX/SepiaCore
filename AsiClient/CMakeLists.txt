project(AsiClient)

# libASICamera2.so with ZWO's ASI SDK API for the cameras SensorInterface opens (--interface ASI): programs written
# for ZWO's SDK (e.g. through winebridge-zwo-asicamera2, a Wine ASICamera2.dll) then get frames from SepiaStream and
# send commands over SepiaComm instead of opening the cameras. Needs ZWO's ASICamera2.h (ASI_SDK_DIR), not its library.
find_package(Protobuf REQUIRED)
find_package(Threads REQUIRED)
find_package(yaml-cpp REQUIRED)
set(SEPIA_PREFIX /usr/local CACHE PATH "Install prefix of SepiaStream and SepiaComm")
set(ASI_SDK_DIR "" CACHE PATH "ZWO ASI SDK folder")
find_path(ASI_INCLUDE_DIR ASICamera2.h HINTS ${ASI_SDK_DIR} ${ASI_SDK_DIR}/include)
if(NOT ASI_INCLUDE_DIR)
    message(STATUS "AsiClient: no ZWO ASICamera2.h found (set ASI_SDK_DIR), not building it")
    return()
endif()

PROTOBUF_GENERATE_CPP(PROTO_SRCS PROTO_HDRS ${CMAKE_SOURCE_DIR}/camera_msgs.proto)
add_library(${PROJECT_NAME} SHARED
    src/asiclient.cpp
    src/asicamera2.cpp
    defs/asiclient.h
    ${PROTO_SRCS}
    ${PROTO_HDRS})

# Named like ZWO's library, so it can take its place; exports only ZWO's API (exports.map).
set_target_properties(${PROJECT_NAME} PROPERTIES
    OUTPUT_NAME ASICamera2
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/exports.map)
target_include_directories(${PROJECT_NAME} PRIVATE
    defs
    ${CMAKE_CURRENT_BINARY_DIR}
    ${ASI_INCLUDE_DIR}
    ${SEPIA_PREFIX}/include
    ${PROTOBUF_INCLUDE_DIRS})
target_link_libraries(${PROJECT_NAME} PRIVATE
    -L${SEPIA_PREFIX}/lib -lSepiaComm -lSepiaStream -lzmq yaml-cpp
    ${PROTOBUF_LIBRARIES}
    Threads::Threads
    -lrt
    -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map
    -Wl,--exclude-libs,ALL
    -Wl,--no-undefined)

# In its own folder: in lib/ it would hide ZWO's library from SensorInterface.
install(TARGETS ${PROJECT_NAME} LIBRARY DESTINATION lib/asiclient)
