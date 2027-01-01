project(ImagePlayer)

aux_source_directory(src SRC_LIST)
set( HEADER_FILES
     ${CMAKE_SOURCE_DIR}/ImagePlayer/defs/imageplayer.h )


include_directories(defs)

add_executable(${PROJECT_NAME} ${SRC_LIST} ${HEADER_FILES})
target_link_libraries( ${PROJECT_NAME} Sepia::Stream )
target_link_libraries( ${PROJECT_NAME} ${OpenCV_LIBS} )
