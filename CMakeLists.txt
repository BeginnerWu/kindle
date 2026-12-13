cmake_minimum_required(VERSION 3.16)
project(lightreader C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_executable(lightreader
    src/main.c
)

target_compile_options(lightreader PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    -ffunction-sections
    -fdata-sections
)

target_link_options(lightreader PRIVATE
    -Wl,--gc-sections
)

install(TARGETS lightreader RUNTIME DESTINATION bin)
