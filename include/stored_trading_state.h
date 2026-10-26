#pragma once
#include <map>

#include "order_state.h"
#include "storage_message.h"

// 启动/离线核对读取的数据库当前状态。没有逐条历史重算。
// account_snapshot只放当前账户、保存序号和最大订单编号，不借用某笔订单承载账户元数据。
// orders包含所有未结束订单及最近一批订单；数据库本身保留历史上每一笔订单，不删除终态单。
struct StoredTradingState {
    StorageSnapshot
        account_snapshot{};  // 当前账户 + 保存序号 + 最大订单编号（对应 account_current 一行）
    std::map<std::int64_t, OrderEntry> orders;  // 未结束订单 + 最近一批订单，按订单编号索引
    std::int64_t max_order_id{};  // 历史最大订单编号；重启后新计划编号必须大于它，防止编号复用
    bool has_account{};           // false=全新空库还没有账户；true=account_snapshot 已有内容
};
