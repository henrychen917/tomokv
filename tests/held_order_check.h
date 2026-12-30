// Each growth copies two independent orders. Walk both links before allowing
// any further insertion to repair a broken tail, count or membership.
template<class Check>
void check_held_order(tomo::r7::HeldOwner& h, tomo::Client (&clients)[8], unsigned first,
                      unsigned end, unsigned stamp_offset, Check check) {
    using namespace tomo::r7;
    unsigned cursor = h.head, prev = kHeldNil;
    for (unsigned i = first; i < end; ++i) {
        check(cursor < h.capacity, "FIFO link in bounds");
        const auto& e = h.queue[cursor];
        check(e.prev == prev && e.task.op_id == i && e.task.client == &clients[i%8] &&
              e.since == i + stamp_offset, "FIFO identity and timestamp after growth");
        prev = cursor;
        cursor = e.next;
    }
    check(cursor == kHeldNil && h.tail == prev && h.size == end-first, "exact FIFO length");
    for (unsigned c = 0; c < 8; ++c) {
        const auto& member = h.connections[h.slot(&clients[c])];
        cursor = member.first;
        prev = kHeldNil;
        unsigned count = 0;
        for (unsigned i = first; i < end; ++i) {
            if (i%8 != c) continue;
            check(cursor < h.capacity, "client link in bounds");
            const auto& e = h.queue[cursor];
            check(e.client_prev == prev && e.task.op_id == i && e.task.client == &clients[c],
                  "per-client order after growth");
            prev = cursor;
            cursor = e.client_next;
            ++count;
        }
        check(member.client == &clients[c] && member.count == count && member.last == prev &&
              cursor == kHeldNil, "exact client membership");
    }
}
