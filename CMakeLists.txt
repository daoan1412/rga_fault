cmake_minimum_required(VERSION 3.16)
project(rga_fault CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(AIBOX_RGA_ROOT "/usr" CACHE PATH "Path to system RGA root")

find_path(RGA_INCLUDE_DIR
  NAMES RgaApi.h
  HINTS
    ${AIBOX_RGA_ROOT}/include
    ${AIBOX_RGA_ROOT}/include/rga
  PATHS
    /usr/include
    /usr/include/rga
    /usr/local/include
    /usr/local/include/rga
  REQUIRED
)

find_library(RGA_LIBRARY
  NAMES rga librga
  HINTS
    ${AIBOX_RGA_ROOT}/lib
    ${AIBOX_RGA_ROOT}/lib64
    ${AIBOX_RGA_ROOT}/lib/aarch64-linux-gnu
  PATHS
    /usr/lib
    /usr/local/lib
    /usr/lib/aarch64-linux-gnu
    /usr/local/lib/aarch64-linux-gnu
  REQUIRED
)

add_executable(rga_fault
  main.cpp
)

target_include_directories(rga_fault PRIVATE
  ${RGA_INCLUDE_DIR}
)

target_link_libraries(rga_fault PRIVATE
  ${RGA_LIBRARY}
  pthread
)

get_filename_component(RGA_LIBRARY_DIR ${RGA_LIBRARY} DIRECTORY)
set_target_properties(rga_fault PROPERTIES
  BUILD_RPATH "${RGA_LIBRARY_DIR}"
)
