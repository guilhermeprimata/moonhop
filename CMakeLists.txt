cmake_minimum_required(VERSION 3.20)
project(moonhop C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(MHP_BUILD_TESTS "Build unit tests" ON)
option(MHP_BUILD_TOOLS "Build offline render and verification tools" ON)
option(MHP_ENABLE_SANITIZERS "Enable ASan + UBSan (Linux GCC/Clang)" OFF)
option(MHP_BUILD_WEB "Build Emscripten WebAssembly module" OFF)

if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Werror)
    if (MHP_ENABLE_SANITIZERS)
        add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
        add_link_options(-fsanitize=address,undefined)
    endif()
endif()

file(GLOB_RECURSE MHP_CORE_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/core/*.c"
)

add_library(mhp_core STATIC ${MHP_CORE_SOURCES})
target_include_directories(mhp_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/core/include"
)
if (UNIX AND NOT EMSCRIPTEN)
    target_link_libraries(mhp_core PUBLIC m)
endif()

if (MHP_BUILD_TESTS AND NOT EMSCRIPTEN)
    enable_testing()
    add_library(mhp_hal_test STATIC
        "${CMAKE_CURRENT_SOURCE_DIR}/platform/test/mhp_hal_test.c"
    )
    target_include_directories(mhp_hal_test PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/hal"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/include"
    )

    function(mhp_add_test name src)
        add_executable(${name} "${CMAKE_CURRENT_SOURCE_DIR}/${src}")
        target_include_directories(${name} PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/mhp_test"
            "${CMAKE_CURRENT_SOURCE_DIR}/hal"
        )
        target_link_libraries(${name} PRIVATE mhp_core mhp_hal_test)
        if (UNIX AND NOT APPLE)
            target_link_libraries(${name} PRIVATE m)
        endif()
        add_test(NAME ${name} COMMAND ${name})
    endfunction()

    mhp_add_test(test_moonhop_core tests/unit/test_moonhop_core.c)
endif()

if (MHP_BUILD_TOOLS AND NOT EMSCRIPTEN)
    add_executable(mhp_verify "${CMAKE_CURRENT_SOURCE_DIR}/tools/verify_suite/mhp_verify.c")
    target_link_libraries(mhp_verify PRIVATE mhp_core)
    if (UNIX AND NOT APPLE)
        target_link_libraries(mhp_verify PRIVATE m)
    endif()
    set_target_properties(mhp_verify PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tools")
endif()

if (EMSCRIPTEN OR MHP_BUILD_WEB)
    add_executable(moonhop_web "${CMAKE_CURRENT_SOURCE_DIR}/platform/web/main_web.c")
    target_include_directories(moonhop_web PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/hal")
    target_link_libraries(moonhop_web PRIVATE mhp_core)
    set_target_properties(moonhop_web PROPERTIES OUTPUT_NAME "moonhop" SUFFIX ".js")
    target_link_options(moonhop_web PRIVATE
        "-sMODULARIZE=1"
        "-sEXPORT_NAME=MoonHopModule"
        "-sALLOW_MEMORY_GROWTH=1"
        "-sEXPORTED_FUNCTIONS=['_malloc','_free','_mhp_web_init','_mhp_web_process','_mhp_web_service','_mhp_web_render','_mhp_web_fb_rgba','_mhp_web_button','_mhp_web_key','_mhp_web_encoder','_mhp_web_btn_led','_mhp_web_key_led']"
        "-sEXPORTED_RUNTIME_METHODS=['HEAPF32','HEAPU8']"
    )
endif()
