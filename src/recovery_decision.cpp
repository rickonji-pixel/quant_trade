#include "recovery.h"
RecoveryDecision
decide_order_recovery(const OrderEntry& local_order, const BrokerEvidence& evidence) noexcept {
    if (local_order.order.id != evidence.order_id || local_order.order.done) {
        return RecoveryDecision::HaltForReview;
    }

    if (evidence.kind == BrokerEvidenceKind::NeverSubmitted) {
        if (evidence.kind == BrokerEvidenceKind::NeverSubmitted) {
            if (local_order.order.filled_quantity || local_order.order.filled_amount ||
                local_order.order.fee || evidence.report.order_id != evidence.order_id ||
                !evidence.report.done || evidence.report.cumulative_filled_quantity ||
                evidence.report.cumulative_filled_amount || evidence.report.cumulative_fee ||
                !evidence.final_accounting_confirmed)
                return RecoveryDecision::HaltForReview;
            return RecoveryDecision::ApplyTerminal;
        }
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
