cmake_minimum_required(VERSION 3.20)

project(cpp_trader LANGUAGES CXX)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)
find_package(SQLite3 3.37 REQUIRED)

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
    src/order_report.cpp
    src/trading_runtime.cpp
    src/ipc_protocol.cpp
    src/ipc_broker.cpp
    src/unix_plan_server.cpp
    src/recovery.cpp
    src/recovery_decision.cpp
)
target_include_directories(trader_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(trader_core PUBLIC cxx_std_20)

add_library(trader_storage STATIC src/sqlite_storage.cpp src/storage_worker.cpp)
target_include_directories(trader_storage PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(trader_storage PUBLIC cxx_std_20)
if(TARGET SQLite3::SQLite3)
    target_link_libraries(trader_storage PUBLIC SQLite3::SQLite3)
else()
    target_link_libraries(trader_storage PUBLIC SQLite::SQLite3)
endif()
target_link_libraries(trader_storage PUBLIC Threads::Threads)

# 进入这个子目录，构建供测试使用的可控券商库。
add_subdirectory(adapters/local_sim)

# 正式交易服务：main 使用交易核心，也使用存储线程。
add_executable(cpp_trader src/main.cpp)
target_link_libraries(cpp_trader PRIVATE
    trader_core
    trader_storage
    Threads::Threads
)

# 离线订单核对工具。
add_executable(cpp_recover src/recovery_main.cpp)
target_link_libraries(cpp_recover PRIVATE
    trader_core
    trader_storage
    Threads::Threads
)

# 性能测量程序。
add_executable(engine_benchmark benchmark/engine_benchmark.cpp)
target_link_libraries(engine_benchmark PRIVATE
    trader_core
    trader_storage
    Threads::Threads
)

include(CTest)
if(BUILD_TESTING)
    foreach(quant_test IN ITEMS
        order_preparation
        engine_prepare
        engine_storage_ack
        order_pool
        spsc_queue
        storage_worker
        engine_poll
        engine_multi_order
        order_report
        engine_order_report
        scripted_broker
        trading_runtime
        ipc_broker
        unix_plan_server
        recovery
    )

    # 例如 trading_runtime → trading_runtime_test.cpp。
    add_executable(${quant_test}_test test/${quant_test}_test.cpp)

    target_link_libraries(${quant_test}_test PRIVATE
        trader_core
        Threads::Threads
    )

    # 注册后，ctest 才知道要运行这个测试程序。
    add_test(NAME ${quant_test} COMMAND ${quant_test}_test)
    set_tests_properties(${quant_test} PROPERTIES TIMEOUT 45)
    endforeach()

    target_link_libraries(storage_worker_test PRIVATE trader_storage)
    target_link_libraries(engine_poll_test PRIVATE trader_storage)
    target_link_libraries(engine_multi_order_test PRIVATE trader_storage)
    target_link_libraries(engine_order_report_test PRIVATE trader_storage)
    target_link_libraries(scripted_broker_test PRIVATE trader_local_sim)
    target_link_libraries(trading_runtime_test PRIVATE trader_local_sim trader_storage)
    target_link_libraries(recovery_test PRIVATE trader_storage)

    add_executable(sqlite_storage_test test/sqlite_storage_test.cpp)
    target_link_libraries(sqlite_storage_test PRIVATE trader_storage trader_core Threads::Threads)
    add_test(NAME sqlite_storage COMMAND sqlite_storage_test)
    set_tests_properties(sqlite_storage PROPERTIES TIMEOUT 45)
endif()

if(BUILD_TESTING)
    find_package(Python3 3.10 COMPONENTS Interpreter REQUIRED)

    add_test(
        NAME python_bridge
        COMMAND ${CMAKE_COMMAND} -E env
            "PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR}/adapters/python"
            "QUANT_CPP_SERVICE_BINARY=$<TARGET_FILE:cpp_trader>"
            ${Python3_EXECUTABLE} -B -m unittest discover
            -s ${CMAKE_CURRENT_SOURCE_DIR}/test/python
            -v
    )

    set_tests_properties(python_bridge PROPERTIES TIMEOUT 60)
endif()