# 可控券商是独立模块，交易核心只依赖 BrokerGateway / BrokerReportSource 接口。
add_library(trader_local_sim STATIC src/scripted_broker.cpp)
target_include_directories(trader_local_sim PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(trader_local_sim PUBLIC trader_core)
