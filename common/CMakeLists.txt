cmake_minimum_required(VERSION 3.20.0)

add_library(common STATIC
    src/mesh_core.c
    src/ir_code.c
    src/shot_judge.c
    src/gesture.c
    src/ir_hw.c
)
target_include_directories(common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(common PUBLIC zephyr_interface)
