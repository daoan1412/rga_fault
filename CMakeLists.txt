cmake_minimum_required(VERSION 3.16)
project(rga_fault CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(AIBOX_RGA_ROOT "/home/orangepi/Projects/ai-box-rk3588/libs/rockchips/rga" CACHE PATH "Path to ai-box rga folder")

find_path(RGA_INCLUDE_DIR
  NAMES RgaApi.h
  PATHS
    ${AIBOX_RGA_ROOT}/include
    /usr/include
    /usr/local/include
  REQUIRED
)

set(RGA_LIBRARY_BUNDLED "${AIBOX_RGA_ROOT}/libs/aarch64/librga.so")
if(EXISTS "${RGA_LIBRARY_BUNDLED}")
  set(RGA_LIBRARY "${RGA_LIBRARY_BUNDLED}" CACHE FILEPATH "librga path" FORCE)
else()
  find_library(RGA_LIBRARY
    NAMES rga librga
    PATHS
      /usr/lib
      /usr/local/lib
      /usr/lib/aarch64-linux-gnu
    REQUIRED
  )
endif()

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
