# quant_lab 与交易服务的 Python 接口

正式模拟盘从 quant_lab 运行 `paper-plan`。它按需查询常驻 C++ 服务的账户，调用冻结策略，把买卖意图写入开盘执行服务监听的目录。开盘执行服务再通过本机套接字报单。当天的输入样例和两个常驻服务的启动命令见[半小时执行说明](../../backtest/docs/opening_window.md#模拟盘输入与启动)。

下文保留旧V2配置和直接提交计划接口供已有部署复算；新部署按上面的V4说明操作。

正式服务流程和两端启动命令先看 [main到主循环](../../docs/09-service-main.md)。
`decision_service`属于决策侧；`runner`由C++自动启动，负责券商适配，支持富途、离线demo和延迟木桩模式。

从项目根目录：`export PYTHONPATH="$PWD/adapters/python"`。
离线演示只用Python标准库。连接富途时，在你自己的Python环境安装官方 `futu-api`，运行并登录OpenD；代码不携带账户密钥，只允许明确指定的CN模拟账户。

## 旧版已定价计划的接入

入口：`python3 -m quant_bridge.prepare`。
旧V2需要显式使用 `--execution-model opening_limit_v2 --opening-offset-ticks 3`，买入开盘价加3档、卖出减3档。9:30不切换卖一价。完整流程和回测对应见 [开盘限价说明](../../backtest/docs/opening_limit.md)。
连接券商辅助进程时加 `--broker-config /交易服务的配置.json`：先同步完整quote再发布计划，避免手工修改两份价格；原配置的账户、模式等字段保留。
必须提供 `--lab-repo /Users/rickon/src/learn/quant_lab --workspace <研究工作区> --task <任务> --release <冻结编号> --input <输入JSON> --output <新计划JSON>`。
输入结构：

```json
{
  "execution_id": 1,
  "symbol": "600036.SH",
  "account": [100000000, 0, 0, 0, 0],
  "buy_quantity": 100,
  "order_id": 1,
  "history": [],
  "quote": {
    "symbol": "600036.SH", "price_type": "raw", "open_price": 200000,
    "trading_day": "2026-11-06", "auction_complete": true,
    "upper_limit": 220000, "lower_limit": 180000,
    "observed_at_ns": 0, "expires_at_ns": 0
  },
  "limits": {
    "max_order_quantity": 1000, "max_position": 2000,
    "buy_quantity_step": 100, "price_tick": 100, "fee_reserve": 100000
  }
}
```

示例日期、开盘价、涨跌停价和时间戳必须来自当天真实行情：采集时间应在上海时间9:25后，截止时间不晚于9:30。仅当集合竞价确已结束才能设置 `auction_complete: true`。历史只含执行日前已结束的日线。金额整数单位为1/10000元。`execution_id`固定绑定同一账户配置，不随重启改变。旧调用若直接提供 `price` 委托限价，必须显式选择 `--execution-model provided_limit`，该模式仍限制报价有效期不超过60秒。
`prepare`会调用quant_lab自己的冻结验证，然后在Worker子进程执行策略。普通process模式只有进程与资源隔离；正式运行不可信研究代码时，应使用系统沙箱。

## 富途模拟盘

先读账户：

```sh
python3 -m quant_bridge.inspect_futu --execution-id 1 --symbol 600036.SH --account-id 你的模拟账户编号
```

交易配置保持 `plans: []`，富途模式启动时直接查询券商账户，按 `09-service-main.md` 分别启动C++和决策端。交易配置示例：

```json
{
  "execution_id": 1,
  "symbol": "600036.SH",
  "environment": "SIMULATE",
  "broker_account_id": 123456,
  "plans": [],
  "quote": {
    "symbol": "600036.SH", "price_type": "raw", "price": 200000,
    "observed_at_ns": 0, "expires_at_ns": 0
  }
}
```

这里的报价和时间戳只是字段示例，需换成当次有效报价。新开盘规则使用prepare输出的完整 `quote` 更新这里，包括开盘价、定价参数及计算后的 `price`，不能只复制原始开盘价。启动账户由富途查询取得。辅助进程每次外发前读取配置中的quote，要求标的、限价、定价参数和时间与本单一致；用临时文件加原子替换更新配置。决定买卖的计划由上游经Unix socket发送，不塞在这份配置中。

`prepare --output /tmp/quant-live/plans/新的文件名.json` 会原子发布计划；发送服务持续拾取。文件发布后不要修改，同一编号也不能换内容。

运行目录需先创建。该账户须无其他活动订单、无其他证券持仓；当前核心是一账户、一标的、只做多的执行单元。

### 费用凭据为什么是显式输入

富途官方文档明确：模拟盘不支持[当日成交查询](https://openapi.futunn.com/futu-api-doc/trade/get-order-fill-list.html)和[订单费用查询](https://openapi.futunn.com/futu-api-doc/trade/order-fee-query.html)。不能用回报均价或估计费率冒充完整成交账单，也不能默认未知费用为零。

`receipts.json`按富途订单编号提供核对后的累计金额与费用：

```json
{
  "富途订单编号": {
    "symbol": "600036.SH", "quantity": 100,
    "amount": 20000000, "fee": 50000, "confirmed": true
  }
}
```

只有外部订单明确结束且该凭据齐全，适配器才发 `done=true`。文件更新应先写临时文件再原子替换。没有凭据就等待、超时保留状态；不会伪装资金已经核清。
本地demo无需这份文件，因为全部成交和费用本来就由测试脚本明确给定。

## 重启与异常核对

正常完成后，新的订单编号要大于历史最大编号。`cpp_trader`自动识别已有数据库，直接加载当前表并查询券商账户；不需要手动改配置余额或追加空闲检查点。旧格式库先用 `tools/migrate_storage_v1.py` 停机迁移一次。C++与Python账本、旁边的identity文件都要保留，不得删除其中一份当成全新任务。

异常退出先检查：

```sh
/tmp/quant-service-build/build/cpp_recover /tmp/quant-futu/core.db
python3 -m quant_bridge.inspect_futu --execution-id 1 --symbol 600036.SH \
  --account-id 你的模拟账户编号 --journal /tmp/quant-futu/adapter.db \
  --core-db /tmp/quant-futu/core.db --receipts /tmp/quant-futu/receipts.json \
  --output /tmp/quant-futu/recovery.bin
/tmp/quant-service-build/build/cpp_recover /tmp/quant-futu/core.db --apply /tmp/quant-futu/recovery.bin
```

跨日查询增加明确的 `--start YYYY-MM-DD --end YYYY-MM-DD`。工具同时取得两个进程锁，按唯一remark和富途编号核对。没有外发意图的本地活动订单，才可被归类为“确定从未提交”；已有attempting记录却查不到券商订单，继续保留未知。
恢复只补记账，不自动重新下单，也不自动撤单。跨日结算/公司行动造成的账户差额需独立核对，当前工具会拒绝静默覆盖。

## 进程与性能

C++拥有交易状态；SQLite在独立线程；Python同步调用SDK。IPC为80字节固定帧、本地socket、固定容量C++队列。Python SDK调用串行，富途查询有频率限制；核心基准不包含这些外部等待。

## 延迟木桩与服务压力测试

`cpp_trader --mode stub`在Python辅助进程中使用可配置延迟的木桩同步接口。默认等待1毫秒返回模拟受理编号，再延迟1毫秒产生完整终态；只使用模拟账户，不连接富途。配置写在交易JSON的`stub`对象，字段为`ack_delay_ms`、`completion_delay_ms`、`jitter_ms`、`seed`和可选的新采样文件`trace_path`。

完整压测入口为`tools/service_load.py`，自动生成配置并启动正式服务，以固定到达率发送决策请求，记录接单回执、木桩OK、积压、丢弃和尾延迟。具体命令、计时口径和实测结果见 [完整服务压测](../../docs/11-service-load.md)。
