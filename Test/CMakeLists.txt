project(Test)
set( HEADER_FILES )

aux_source_directory(src SRC_LIST)
include_directories(defs)
add_executable(${PROJECT_NAME} ${SRC_LIST} ${HEADER_FILES})
target_link_libraries( ${PROJECT_NAME} Sepia::Stream )
find_package( ZLIB REQUIRED )
target_link_libraries( ${PROJECT_NAME} ZLIB::ZLIB )
