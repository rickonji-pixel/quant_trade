#include "order_state.h"

// Separate translation unit, no LTO: the benchmark must actually call the allocator.
OrderEntry* benchmark_heap_acquire(const Order& order) {
    return new OrderEntry{.order = order};
}
void benchmark_heap_release(OrderEntry* entry) {
    delete entry;
}
