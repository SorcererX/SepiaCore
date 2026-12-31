project(SensorInterface)

find_package(PkgConfig REQUIRED)
pkg_check_modules(libusb REQUIRED libusb-1.0)
# Motion-JPEG from V4L2 cameras (libjpeg-turbo).
pkg_check_modules(jpeg REQUIRED libjpeg)
pkg_check_modules(aravis REQUIRED aravis-0.8)
find_package(Protobuf REQUIRED)
find_package(Threads REQUIRED)
find_package(yaml-cpp REQUIRED)
# Where SepiaStream and SepiaComm are installed.
set(SEPIA_PREFIX /usr/local CACHE PATH "Install prefix of SepiaStream and SepiaComm")
include_directories(${PROTOBUF_INCLUDE_DIRS})
include_directories(${CMAKE_CURRENT_BINARY_DIR})
PROTOBUF_GENERATE_CPP(PROTO_SRCS
                      PROTO_HDRS
                      ${CMAKE_SOURCE_DIR}/camera_msgs.proto)

include_directories(defs)
include_directories(${SEPIA_PREFIX}/include)


add_executable(${PROJECT_NAME} ${PROTO_SRCS} ${PROTO_HDRS})
target_include_directories(${PROJECT_NAME} PRIVATE
    ${libusb_INCLUDE_DIRS}
    ${jpeg_INCLUDE_DIRS}
    ${aravis_INCLUDE_DIRS})

target_link_libraries( ${PROJECT_NAME} PRIVATE
    -L${SEPIA_PREFIX}/lib -lSepiaStream -lSepiaComm -lzmq yaml-cpp
    ${libusb_LIBRARIES}
    ${jpeg_LIBRARIES}
    ${PROTOBUF_LIBRARIES}
    ${aravis_LIBRARIES}
    -lrt )

target_sources( ${PROJECT_NAME} PRIVATE
    src/araviscamera.cpp
    src/araviscapture.cpp
    src/cameraservice.cpp
    src/main.cpp
    src/sensorinterface.cpp
    src/v4l2camera.cpp
    src/v4l2capture.cpp
    src/usbreset.cpp
    defs/araviscamera.h
    defs/araviscapture.h
    defs/cameraservice.h
    defs/featurecamera.h
    defs/sensorinterface.h
    defs/usbreset.h
    defs/v4l2camera.h
    defs/v4l2capture.h )
target_link_libraries( ${PROJECT_NAME}  )

# ZWO ASI cameras (--interface ASI), when ZWO's SDK is found: ASICamera2.h and libASICamera2.so in ASI_SDK_DIR,
# or in its include/ and lib/x64/ as in ZWO's SDK download.
set(ASI_SDK_DIR "" CACHE PATH "ZWO ASI SDK folder")
find_path(ASI_INCLUDE_DIR ASICamera2.h HINTS ${ASI_SDK_DIR} ${ASI_SDK_DIR}/include)
find_library(ASI_LIBRARY ASICamera2 HINTS ${ASI_SDK_DIR} ${ASI_SDK_DIR}/lib/x64)
if(ASI_INCLUDE_DIR AND ASI_LIBRARY)
    message(STATUS "SensorInterface: ZWO ASI support with ${ASI_LIBRARY}")
    target_sources( ${PROJECT_NAME} PRIVATE src/asicapture.cpp defs/asicapture.h )
    target_include_directories( ${PROJECT_NAME} PRIVATE ${ASI_INCLUDE_DIR} )
    target_link_libraries( ${PROJECT_NAME} PRIVATE ${ASI_LIBRARY} )
    target_compile_definitions( ${PROJECT_NAME} PRIVATE SENSORINTERFACE_ASI )
else()
    message(STATUS "SensorInterface: no ZWO ASI SDK found (set ASI_SDK_DIR), building without ASI support")
endif()

# Installed, it still finds the libraries it was linked with outside the system folders (e.g. ZWO's).
set_target_properties( ${PROJECT_NAME} PROPERTIES INSTALL_RPATH_USE_LINK_PATH TRUE )
install( TARGETS ${PROJECT_NAME} RUNTIME DESTINATION bin )
