cmake_minimum_required(VERSION 3.20)

project(cpp_trader LANGUAGES CXX)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

# 检测版本独立构建；不能把它的耗时当作正常版本的性能。
set(QUANT_SANITIZER "" CACHE STRING "Runtime checks: empty, address-undefined, thread")
set_property(CACHE QUANT_SANITIZER PROPERTY STRINGS "" address-undefined thread)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options(-Wall -Wextra -Wpedantic)
elseif(MSVC)
    add_compile_options(/W4)
endif()

if(NOT QUANT_SANITIZER STREQUAL "")
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        message(FATAL_ERROR "QUANT_SANITIZER currently requires Clang or GCC")
    endif()
    if(QUANT_SANITIZER STREQUAL "address-undefined")
        set(quant_sanitizer_flag -fsanitize=address,undefined)
    elseif(QUANT_SANITIZER STREQUAL "thread")
        set(quant_sanitizer_flag -fsanitize=thread)
    else()
        message(FATAL_ERROR "Unknown QUANT_SANITIZER: ${QUANT_SANITIZER}")
    endif()
    add_compile_options(${quant_sanitizer_flag} -fno-omit-frame-pointer -fno-sanitize-recover=all)
    add_link_options(${quant_sanitizer_flag})
endif()

add_library(trader_core STATIC
    src/order_preparation.cpp
    src/engine.cpp
)
target_include_directories(trader_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(trader_core PUBLIC cxx_std_20)

add_executable(cpp_trader src/main.cpp)
target_link_libraries(cpp_trader PRIVATE trader_core Threads::Threads)

include(CTest)
if(BUILD_TESTING)
    foreach(quant_test IN ITEMS order_preparation engine_prepare order_pool spsc_queue)
        add_executable(${quant_test}_test test/${quant_test}_test.cpp)
        target_link_libraries(${quant_test}_test PRIVATE trader_core Threads::Threads)
        add_test(NAME ${quant_test} COMMAND ${quant_test}_test)
        set_tests_properties(${quant_test} PROPERTIES TIMEOUT 45)
    endforeach()
endif()
