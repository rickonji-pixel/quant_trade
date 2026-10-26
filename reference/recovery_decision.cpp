#include "recovery.h"
RecoveryDecision
decide_order_recovery(const OrderEntry& local_order, const BrokerEvidence& evidence) noexcept {
    // 第一步：核对身份。查到了别人的订单，比没查到更危险，不能用于本单恢复。
    if (local_order.order.id != evidence.order_id || local_order.order.done) {
        return RecoveryDecision::HaltForReview;
    }
    // 外部核对工具确认：旧进程已停止，完整适配器账本没有本单的外发意图。
    // 这才是“肯定未发送”；释放本单预留，不是重发。本地已有成交时该证据自相矛盾。
    if (evidence.kind == BrokerEvidenceKind::NeverSubmitted) {
        if (local_order.order.filled_quantity || local_order.order.filled_amount ||
            local_order.order.fee || evidence.report.order_id != evidence.order_id ||
            !evidence.report.done || evidence.report.cumulative_filled_quantity ||
            evidence.report.cumulative_filled_amount || evidence.report.cumulative_fee ||
            !evidence.final_accounting_confirmed)
            return RecoveryDecision::HaltForReview;
        return RecoveryDecision::ApplyTerminal;
    }
    // 第二步：只有券商明确结束、金额费用也完整，才交给纯记账函数补齐差额。
    if (evidence.kind == BrokerEvidenceKind::MatchedTerminal) {
        if (evidence.report.order_id != evidence.order_id || !evidence.report.done ||
            !evidence.final_accounting_confirmed)
            return RecoveryDecision::HaltForReview;
        return RecoveryDecision::ApplyTerminal;
    }
    // 第三步：还在场内的订单先等它结束，或通过适配器撤单后重新查询；不能重新下一笔。
    if (evidence.kind == BrokerEvidenceKind::MatchedActive) return RecoveryDecision::WaitForBroker;
    // “没有查到”与“肯定没发”不同；不确定时保留冻结资金和订单，交给核对处理。
    return RecoveryDecision::HaltForReview;
}
