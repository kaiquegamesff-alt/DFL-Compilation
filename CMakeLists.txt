cmake_minimum_required(VERSION 3.18.1)
project(f16save LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(f16save SHARED
    src/save_bridge.cpp
)

target_link_libraries(f16save
    log
)

target_compile_options(f16save PRIVATE
    -O2
    -Wall
    -Wextra
    -fvisibility=hidden
)
