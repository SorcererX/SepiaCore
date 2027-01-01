project(SensorConverter)
aux_source_directory(src SRC_LIST)
set( HEADER_FILES
     ${CMAKE_SOURCE_DIR}/SensorConverter/defs/rectification.h
     ${CMAKE_SOURCE_DIR}/SensorConverter/defs/processthread.h
     ${CMAKE_SOURCE_DIR}/SensorConverter/defs/grfmt_jpeg.h )

include_directories(defs)
add_executable(${PROJECT_NAME} ${SRC_LIST} ${HEADER_FILES})
target_link_libraries( ${PROJECT_NAME} Sepia::Stream )
target_link_libraries( ${PROJECT_NAME} ${OpenCV_LIBS} )
find_package( JPEG REQUIRED )
target_link_libraries( ${PROJECT_NAME} JPEG::JPEG )
