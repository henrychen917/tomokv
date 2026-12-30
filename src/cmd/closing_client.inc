// The active walk asks this of a closing connection on every visit, until close_client may release
// it. Both IO engines call it in their already-closing branch; ordinary GET/SET dispatch does not.
bool IoLoop::closing_client_ready(Client* client) {
    multi_close_entry(*this, *client);
    if (__builtin_expect(!climon_fence_waits_.empty(), false)) climon_fence_settle();
    receive_eof_forget(client);  // a FIN seen before the close: its hold has no completion
    if (__builtin_expect(client->msr_armed(), false)) msr_cancel(client);
    if (client->output_owed()) {
        // Every reply goes out before an orderly close. Completions and writable edges resume a
        // started send; one that found no submission entry has neither.
        if (!epoll_ && !client->send_inflight()) enqueue_serve(client);
        return false;
    }
    // A receive armed before QUIT was parsed waits for a peer that may stay quiet, and a multishot
    // cancellation can come too late. End the input side of the socket: the request then completes,
    // which is the only thing that releases its pin.
    if (client->recv_armed()) (void)::shutdown(client->fd(), SHUT_RD);
    return client->safe_to_release();
}
