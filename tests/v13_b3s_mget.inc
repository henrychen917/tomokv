// Exercise actual scatter assembly, including a copied bulk large enough
// to separate two runs of loans. Charge metadata and framing, never values.
static size_t frame_storage(unsigned runs) {
    Client client(-1);
    Op op;
    ScatterState state;
    std::vector<ValueSlot> slots(3 * runs);
    state.values = slots.data();
    state.key_count = slots.size();
    const std::string copied(128, 'c'), loan(1536, 'x');
    std::string expected = "*" + std::to_string(slots.size()) + "\r\n";
    for (unsigned i = 0; i < slots.size(); ++i) {
        const bool copy = i % 3 == 0;
        const auto& value = copy ? copied : loan;
        auto& slot = slots[i];
        slot.ptr = value.data();
        slot.len = value.size();
        slot.kind = copy ? ValueKind::Owned : ValueKind::Borrow;
        slot.shard = i % 3;
        expected += "$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
    }
    assemble_mget(client, op, state, nullptr, nullptr, nullptr);
    check(!client.output_failed() && client.buffered_output_bytes() == expected.size(),
          "MGET accounting");
    const auto allocated = client.allocated_output_bytes();
    unsigned released = 0;
    std::string wire;
    while (client.has_pending_segments()) {
        bool borrow;
        uint32_t bytes;
        check(client.build_segment_iov(borrow, bytes) && bytes, "MGET progress");
        auto& msg = *client.send_msg();
        for (size_t i = 0; i < msg.msg_iovlen; ++i)
            wire.append(static_cast<const char*>(msg.msg_iov[i].iov_base), msg.msg_iov[i].iov_len);
        client.consume_segments(bytes, [&](int s, const char* p) {
            check(s == int(released % 2 + 1) && p == loan.data(), "MGET release");
            ++released;
        });
    }
    check(wire == expected && released == 2 * runs, "MGET bytes");
    return allocated;
}

static void mixed_mget() {
    auto first = frame_storage(kRobWindow);
    auto second = frame_storage(2 * kRobWindow);
    std::printf("MGET storage for %u/%u runs %zu/%zu\n", kRobWindow, 2*kRobWindow, first, second);
    expect(second <= 2 * first, "linear mixed MGET framing and metadata");
}
