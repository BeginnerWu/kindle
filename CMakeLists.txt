cmake_minimum_required(VERSION 3.16)
project(lightreader C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_executable(lightreader
    src/main.c
    src/probe.c
    src/reader.c
    src/util.c
    src/config.c
    src/font.c
    src/text.c
    src/ui.c
    src/fb.c
    src/touch.c
)

target_include_directories(lightreader PRIVATE src)

target_compile_options(lightreader PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    -ffunction-sections
    -fdata-sections
)

target_link_libraries(lightreader PRIVATE m)

target_link_options(lightreader PRIVATE
    -Wl,--gc-sections
)

install(TARGETS lightreader RUNTIME DESTINATION bin)

# Host-side unit tests. Off by default so the Kindle build stays one binary.
option(LR_BUILD_TESTS "Build the host test binaries" OFF)
if(LR_BUILD_TESTS)
    enable_testing()
    add_executable(lr_text_test tests/text_test.c src/text.c src/util.c)
    target_include_directories(lr_text_test PRIVATE src)
    target_link_libraries(lr_text_test PRIVATE m)
    add_test(NAME text COMMAND lr_text_test)
endif()
