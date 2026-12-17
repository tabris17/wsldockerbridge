cmake_minimum_required(VERSION 3.10)
project(wsldockerbridge LANGUAGES C)

set(CMAKE_C_STANDARD 11)

if(MSVC)
    add_compile_options(/W3)
else()
    add_compile_options(-Wall -Wextra)
endif()

add_executable(wsldockerbridge src/main.c)
set_target_properties(wsldockerbridge PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/out"
)
target_link_libraries(wsldockerbridge ws2_32)