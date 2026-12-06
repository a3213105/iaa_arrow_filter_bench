cmake_minimum_required(VERSION 3.20)
project(iaa_arrow_filter_bench LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(QPL_ROOT "" CACHE PATH "Intel QPL installation prefix")

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
find_package(QPL REQUIRED)
find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)

add_executable(iaa_workloads src/iaa_workloads.cc)
target_link_libraries(iaa_workloads PRIVATE QPL::qpl ZLIB::ZLIB Threads::Threads)
target_compile_options(iaa_workloads PRIVATE -O3 -Wall -Wextra -Wpedantic)
