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

# SepiaStream and SepiaComm are installed as static libraries without CMake files: Sepia::Stream and Sepia::Comm add
# their headers and the libraries they need.
set(SEPIA_PREFIX /usr/local CACHE PATH "Install prefix of SepiaStream and SepiaComm")
find_package(Threads REQUIRED)
add_library(Sepia::Stream INTERFACE IMPORTED)
target_include_directories(Sepia::Stream INTERFACE ${SEPIA_PREFIX}/include)
target_link_libraries(Sepia::Stream INTERFACE ${SEPIA_PREFIX}/lib/libSepiaStream.a Threads::Threads)
if(WIN32)
    target_link_libraries(Sepia::Stream INTERFACE ws2_32)
elseif(NOT APPLE)
    target_link_libraries(Sepia::Stream INTERFACE rt)
endif()

find_package(Protobuf REQUIRED)
# camera_msgs.proto is imported from its own folder: CMake's FindProtobuf does so by default, Conan's protobuf not.
set(PROTOBUF_GENERATE_CPP_APPEND_PATH TRUE)
find_package(cppzmq REQUIRED)
find_package(yaml-cpp REQUIRED)
find_package(flatbuffers CONFIG REQUIRED)
add_library(Sepia::Comm INTERFACE IMPORTED)
target_link_libraries(Sepia::Comm INTERFACE ${SEPIA_PREFIX}/lib/libSepiaComm.a cppzmq yaml-cpp::yaml-cpp protobuf::libprotobuf flatbuffers::flatbuffers Sepia::Stream)
if(MINGW)
    # ZeroMQ built with MinGW uses winpthread; as a link option, so the compiler adds it after ZeroMQ.
    target_link_options(Sepia::Comm INTERFACE -pthread)
endif()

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

# The camera protocol, for programs outside SepiaCore that speak it (e.g. Cuttlefish).
install(FILES camera_msgs.proto DESTINATION share/sepia)
