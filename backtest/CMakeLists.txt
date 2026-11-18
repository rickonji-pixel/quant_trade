cmake_minimum_required(VERSION 3.20)
project(cpp_daily_backtest LANGUAGES CXX)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    message(FATAL_ERROR "Backtest requires GCC/Clang for checked 128-bit intermediates")
endif()
option(BACKTEST_SANITIZERS "Enable address and undefined behavior checks" OFF)
if(BACKTEST_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

# 独立配置：cmake -S backtest -B build/backtest -G Ninja
# 回测计算库不依赖交易服务的 SQLite、券商适配和网络线程。
add_library(backtest_core STATIC src/portfolio.cpp src/backtest_engine.cpp src/fill_model.cpp src/market_data.cpp src/strategy.cpp src/result.cpp
    src/historical_order.cpp ../src/order_preparation.cpp ../src/order_report.cpp ../src/engine.cpp)
target_include_directories(backtest_core PUBLIC include PRIVATE ../include)
target_compile_features(backtest_core PUBLIC cxx_std_20)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(backtest_core PUBLIC -Wall -Wextra -Wpedantic)
endif()

add_executable(cpp_backtest src/main.cpp src/python_strategy.cpp)
target_link_libraries(cpp_backtest PRIVATE backtest_core)
# 报告记录实际源码内容摘要；源码改动会触发重新配置，避免把旧摘要写进新程序。
file(GLOB_RECURSE BACKTEST_SOURCE_FILES CONFIGURE_DEPENDS src/*.cpp include/*.h)
# 只绑定交易引擎实际引用的共享头文件。
foreach(header IN ITEMS
    account.h broker_gateway.h engine.h local_queue.h
    order.h order_index.h order_pool.h order_preparation.h
    order_report.h order_state.h spsc_queue.h storage_message.h)
    list(APPEND BACKTEST_SOURCE_FILES "${CMAKE_CURRENT_SOURCE_DIR}/../include/${header}")
endforeach()
list(APPEND BACKTEST_SOURCE_FILES "${CMAKE_CURRENT_SOURCE_DIR}/../src/order_preparation.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/order_report.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../src/engine.cpp")
list(SORT BACKTEST_SOURCE_FILES)
list(APPEND BACKTEST_SOURCE_FILES "${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${BACKTEST_SOURCE_FILES})
set(BACKTEST_SOURCE_CONTENT "")
foreach(source_file IN LISTS BACKTEST_SOURCE_FILES)
    file(SHA256 "${source_file}" source_hash)
    string(APPEND BACKTEST_SOURCE_CONTENT "${source_hash}")
endforeach()
string(SHA256 BACKTEST_SOURCE_SHA256 "${BACKTEST_SOURCE_CONTENT}")
target_compile_definitions(cpp_backtest PRIVATE
    BACKTEST_SOURCE_SHA256="${BACKTEST_SOURCE_SHA256}"
    BACKTEST_COMPILER="${CMAKE_CXX_COMPILER_ID}-${CMAKE_CXX_COMPILER_VERSION}")

include(CTest)
if(BUILD_TESTING)
    add_executable(backtest_portfolio_test test/portfolio_test.cpp)
    target_link_libraries(backtest_portfolio_test PRIVATE backtest_core)
    add_test(NAME backtest_portfolio_checks COMMAND backtest_portfolio_test checks)
    add_test(NAME backtest_portfolio_accounting COMMAND backtest_portfolio_test accounting)
endif()

add_executable(backtest_benchmark benchmark/benchmark.cpp)
target_link_libraries(backtest_benchmark PRIVATE backtest_core)
if(BUILD_TESTING)
    add_executable(backtest_engine_test test/engine_test.cpp)
    target_link_libraries(backtest_engine_test PRIVATE backtest_core)
    add_test(NAME backtest_engine COMMAND backtest_engine_test)
    add_executable(backtest_opening_limit_test test/opening_limit_test.cpp)
    target_link_libraries(backtest_opening_limit_test PRIVATE backtest_core)
    add_test(NAME backtest_opening_limit COMMAND backtest_opening_limit_test)
    add_executable(backtest_parity_driver test/parity_driver.cpp)
    target_link_libraries(backtest_parity_driver PRIVATE backtest_core)
    set(QUANT_LAB_ROOT "" CACHE PATH "Optional quant_lab checkout for differential tests")
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME backtest_io COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_io.py $<TARGET_FILE:cpp_backtest>
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/prepare_data.py)
    endif()
    if(Python3_Interpreter_FOUND AND EXISTS "${QUANT_LAB_ROOT}/core/backtest.py")
        add_test(NAME backtest_python_parity COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_python_parity.py $<TARGET_FILE:backtest_parity_driver>
            ${QUANT_LAB_ROOT} ${CMAKE_CURRENT_SOURCE_DIR}/tools/prepare_data.py $<TARGET_FILE:cpp_backtest>)
        add_test(NAME backtest_python_strategy_socket COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_python_strategy.py $<TARGET_FILE:cpp_backtest>
            ${QUANT_LAB_ROOT} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_python_strategy.py)
        set_tests_properties(backtest_python_strategy_socket PROPERTIES TIMEOUT 80)
    endif()
endif()

if(BUILD_TESTING)
    add_executable(backtest_opening_minute_test test/opening_minute_test.cpp)
    target_link_libraries(backtest_opening_minute_test PRIVATE backtest_core)
    add_test(NAME backtest_opening_minute COMMAND backtest_opening_minute_test)
    add_executable(backtest_opening_window_test test/opening_window_test.cpp)
    target_link_libraries(backtest_opening_window_test PRIVATE backtest_core)
    add_test(NAME backtest_opening_window COMMAND backtest_opening_window_test)
    if(Python3_Interpreter_FOUND AND EXISTS "${QUANT_LAB_ROOT}/core/opening_window.py")
        add_test(NAME backtest_opening_window_parity COMMAND ${Python3_EXECUTABLE} -B
            ${CMAKE_CURRENT_SOURCE_DIR}/test/test_opening_window_parity.py $<TARGET_FILE:cpp_backtest>
            ${QUANT_LAB_ROOT} ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_python_strategy.py)
        set_tests_properties(backtest_opening_window_parity PROPERTIES TIMEOUT 80)
    endif()
endif()
