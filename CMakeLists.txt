cmake_minimum_required( VERSION 3.16.3 )
project(SepiaCore)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# -march=native only when building for this machine: a cross-build runs on another.
if(CMAKE_CROSSCOMPILING)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O3 -fopenmp")
else()
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -march=native -O3 -fopenmp")
endif()
if(MINGW)
    # Without MinGW's runtime DLLs to ship alongside.
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -static")
endif()

# SepiaStream and SepiaComm's CMake package files give Sepia::Stream and Sepia::Comm. Installed elsewhere than
# /usr/local: -DCMAKE_PREFIX_PATH=<their prefix>.
find_package(SepiaStream REQUIRED)
find_package(SepiaComm REQUIRED)
find_package(Protobuf REQUIRED)
# camera_msgs.proto is imported from its own folder: CMake's FindProtobuf does so by default, Conan's protobuf not.
set(PROTOBUF_GENERATE_CPP_APPEND_PATH TRUE)

# OpenCV's own CMake files give OpenCV_LIBS, Conan's the opencv::opencv target.
find_package(OpenCV REQUIRED)
if(NOT OpenCV_LIBS)
    set(OpenCV_LIBS opencv::opencv)
endif()

add_subdirectory(SensorInterface)
add_subdirectory(AsiClient)
add_subdirectory(Test)
add_subdirectory(SensorConverter)
add_subdirectory(ImagePlayer)
add_subdirectory(SensorRecorder)

# The camera protocol, for programs outside SepiaCore that speak it (e.g. Cuttlefish): find_package(SepiaCore) gives
# its path in SepiaCore_CAMERA_MSGS_PROTO.
install(FILES camera_msgs.proto DESTINATION share/sepia)
include(CMakePackageConfigHelpers)
set(CAMERA_MSGS_PROTO_INSTALL share/sepia/camera_msgs.proto)
configure_package_config_file(cmake/SepiaCoreConfig.cmake.in ${CMAKE_CURRENT_BINARY_DIR}/SepiaCoreConfig.cmake
    INSTALL_DESTINATION lib/cmake/SepiaCore PATH_VARS CAMERA_MSGS_PROTO_INSTALL)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/SepiaCoreConfig.cmake DESTINATION lib/cmake/SepiaCore)
