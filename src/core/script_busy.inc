// Included inside IoLoop. Cold, owner-only connection service inside a Lua count hook.
// No executor/control pass, quiescent publication, timer service or client reclamation.

    // TLS receive/handshake routines can pump output before returning early.
    // Collect the one-slot WB failure latch at that client's transport boundary,
    // before another client can consume it. Ordinary callers retain their existing
    // failure handling; the guard is active only during a restricted pass.
    struct ScriptBusyTransportGuard {
        IoLoop& loop;
        Client* client;
        ~ScriptBusyTransportGuard() {
            if (loop.script_busy_active_ && loop.wb_.take_send_failure())
                loop.close_client(client);
        }
    };

    [[gnu::cold]] [[gnu::noinline]] void script_busy_defer_epoll(const epoll_event& event) {
        // Level-triggered doorbells can repeat for an arbitrarily long script.
        // Retain one edge per tag, without draining any underlying control source.
        for (auto& pending : script_busy_epoll_) {
            if (pending.data.u64 != event.data.u64) continue;
            pending.events |= event.events;
            return;
        }
        script_busy_epoll_.push_back(event);
    }

    [[gnu::cold]] [[gnu::noinline]] bool script_busy_cqe_allowed(const io_uring_cqe& cqe) const {
        const auto kind = ur_kind(cqe.user_data);
        if (kind == UrKind::Accept || kind == UrKind::TlsAccept || kind == UrKind::UnixAccept) {
            return cqe.res >= 0 && cqe.user_data == accept_tag(kind);
        }
        if (kind != UrKind::Recv && kind != UrKind::TlsRecv && kind != UrKind::Send &&
            kind != UrKind::TlsSend && kind != UrKind::TlsReadPoll && kind != UrKind::TlsWritePoll &&
            kind != UrKind::RecvMulti)
            return false;
        Client* c = ur_ptr<Client>(cqe.user_data);
        if (!script_busy_eligible(c)) return false;
        // Single-shot cancellation belongs to buffer maintenance/normal EOF admission.
        // Multishot terminals must reach on_recv_multishot: only the original terminal
        // clears recv_armed, allowing this pass to arm the next receive after an adaptive
        // cancellation or ENOBUFS. That handler also preserves racing bytes and defers EOF.
        // A full ROB still pins every receive CQE, including the multishot terminal, so
        // it cannot overtake earlier deferred data from the same request.
        const bool receive = kind == UrKind::Recv || kind == UrKind::TlsRecv;
        const bool input_progress = receive || kind == UrKind::RecvMulti ||
                                    kind == UrKind::TlsReadPoll || kind == UrKind::TlsWritePoll;
        if ((receive && cqe.res <= 0) || (input_progress && c->rob().full())) return false;
        return true;
    }

    [[gnu::cold]] [[gnu::noinline]] bool script_busy_close_pending(const Client* client) const {
        for (const auto& close : script_busy_closes_)
            if (close.first == client) return true;
        return false;
    }

    [[gnu::cold]] [[gnu::noinline]] bool script_busy_pending(const Client* client) const {
        if (script_busy_close_pending(client)) return true;
        for (Client* pending : script_busy_client_posts_)
            if (pending == client) return true;
        for (const auto& end : script_busy_ends_)
            if (end.first == client) return true;
        for (const auto& event : script_busy_epoll_)
            if (ur_kind(event.data.u64) == UrKind::Recv &&
                ur_ptr<Client>(event.data.u64) == client) return true;
        return false;
    }

    template <bool kEp>
    [[gnu::cold]] [[gnu::noinline]] void script_busy_take_client(Client* client) {
        // UNIX accepts and claimed completion posts share an existing SPSC lane.
        // Only a new, unclaimed connection is adopted. Keep every completion and
        // pub/sub hint for the ordinary consumer, without touching the script client.
        if (!client || client == script_busy_client_ ||
            client->retire_queued().load(std::memory_order_acquire)) {
            script_busy_client_posts_.push_back(client);
            return;
        }
        adopt_accept_handoff<kEp>(client);
    }

    [[gnu::cold]] [[gnu::noinline]] void script_busy_replay_closes() {
        std::vector<std::pair<Client*, bool>> closes;
        closes.swap(script_busy_closes_);
        for (const auto& [client, drain] : closes) close_client(client, drain);
    }

    [[gnu::cold]] [[gnu::noinline]] void script_busy_replay_received_ends() {
        std::vector<std::pair<Client*, bool>> events;
        events.swap(script_busy_ends_);
        for (const auto& [client, ended] : events) {
            client->set_recv_armed(false);
            receive_fin(client, ended);
        }
    }

    void script_busy_replay_ends() {
        if (!script_busy_closes_.empty()) {
            script_busy_replay_closes();
        }
        if (script_busy_ends_.empty()) return;
        script_busy_replay_received_ends();
    }

    [[gnu::cold]] [[gnu::noinline]] Client* script_busy_origin(Op* body) {
        for (Client* client : self_->clients()) {
            auto& rob = client->rob();
            for (auto id = rob.flush_id(); id != rob.dispatch_id(); ++id) {
                auto& carrier = rob.at(id);
                // Compare addresses only: a foreign owner may be writing this Op.
                // EXEC binds its public carrier around the child interpreter call.
                if (&carrier == body) return client;
            }
        }
        return nullptr;
    }

    [[gnu::cold]] [[gnu::noinline]] bool script_busy_eligible(Client* c) const {
        if (script_busy_close_pending(c)) return false;
        return c && c != script_busy_client_ && c->ifid_thread() == self_->id() &&
               !c->dead() && !c->closing() && !find_client_migration(c) &&
               c->wb_slot() != Client::kWbMigrationInstalling;
    }

    [[gnu::cold]] [[gnu::noinline]] void script_busy_finish(Client* c, Op& op) {
        op.state.store(OpState::Done, std::memory_order_release);
        c->rob().publish();
        ++self_->sig().ops;
        enqueue_serve(c);
        mark_active(c);
    }

    [[gnu::cold]] [[gnu::noinline]] DispatchResult script_busy_parse(Client* c) {
        if (!script_busy_eligible(c)) return DispatchResult::Progress;
        /* TOMO_TOOL_R7 busy_pos */auto& rob = c->rob();/* TOMO_TOOL_END busy_pos */
        bool remote_busy_wait = false;
        auto admission = Server::DispatchPass(*srv_, self_->id());
        if (script_busy_active_) {
            script_busy_first_.try_emplace(c, rob.dispatch_id());
        } else {
            // A remote busy script can also own an older ordinary task. Inspect
            // the next frame before waiting, so its connection can still kill it.
            // The script caller itself (including an EXEC body) stays protected.
            for (auto id = rob.flush_id(); id != rob.dispatch_id(); ++id) {
                const Op& older = rob.at(id);
                if (older.state.load(std::memory_order_acquire) == OpState::Done) continue;
                if (older.spec && ((older.spec->flags & CmdFlags::ScriptRoute) ||
                                   Slice(older.spec->name) == Slice("EXEC")))
                    return DispatchResult::NeedInput;
                remote_busy_wait = true;
            }
            const uint64_t busy = script_busy_global_->load(std::memory_order_relaxed);
            script_busy_function_ = (busy >> 32) != 0 && (busy & 0xffffffffu) == 0;
        }
        // Existing barriers/blocked state retain their normal input ownership.
        if (c->busy_service_barrier() || c->parse_backpressure() || c->blocked())
            return DispatchResult::Progress;
        if (query_buffer_exceeded(*c)) {
            close_client(c);
            return DispatchResult::Error;
        }
        wblat::GroupScope wb_group(*c, wb_group_policy());
        PassVisit visit(*c, kRobWindow - rob.in_flight());
        limit_wait_visit(c, visit);
        while (c->has_input(visit.limit) && id_before(rob.dispatch_id(), visit.end)) {
            Op* op = rob.acquire<false>(c->op_route_flags());
            if (!op) {
                if (!op && !rob.full() && c->has_input(visit.limit)) {
                    force_close_client(c);
                    return DispatchResult::Error;
                }
                break;
            }
            wblat::prepare(*op);
            // acquire<false> keeps a fused slot's reply code and arming from its previous use
            // (the ordinary fused parser acquires coded slots). This pass writes byte replies only:
            // a stale code would be retired as "+OK"/":n" in front of this reply and shift every
            // later reply on the connection.
            op->clear_reply();
            op->reply_code_ok_ = 0;
            uint32_t pos = c->rpos();
            const char* error = nullptr;
            const auto security = admission.controls().security;
            const bool preauth = (security & Server::kSecurityAuth) && !c->authenticated();
            ParseResult parsed;
            if (c->has_frame())
                parsed = c->rebuild_frame(*op, &error, preauth ? 10 : 1024 * 1024,
                                          preauth ? 16384 : admission.controls().live.proto_max_bulk_len);
            else if (c->multibulk_pending())
                parsed = c->resume_multibulk(pos, *op, &error, preauth ? 10 : 1024 * 1024,
                                             preauth ? 16384 : admission.controls().live.proto_max_bulk_len, visit.limit);
            else if (pos < visit.limit && c->rbuf()[pos] != '*')
                parsed = resp_parse_inline(c->rbuf(), visit.limit, pos, *op, &error,
                                           c->inline_scanned());
            else
                parsed = resp_parse_t<true, true>(c->rbuf(), visit.limit, pos, *op, &error,
                                                  preauth ? 10 : 1024 * 1024,
                                                  preauth ? 16384 : admission.controls().live.proto_max_bulk_len,
                                                  &c->multibulk_frontier());
            if (parsed == ParseResult::Empty) {
                c->advance_parse(pos - c->rpos());
                continue;
            }
            if (parsed == ParseResult::Incomplete) {
                if (c->rpos() < visit.limit && c->rbuf()[c->rpos()] == '*') c->suspend_multibulk();
                c->note_partial(visit.limit);
                visit.incomplete = true;
                return visit.limit == c->rlen() ? DispatchResult::NeedInput : DispatchResult::Progress;
            }
            if (visit.pass) ++visit.pass->used;
            if (parsed == ParseResult::Error) {
                multi_mark_queue_error(*c);
                if (!op->reply.size()) reply_err(op->sink(), error ? error : "ERR protocol error");
                c->advance_parse(visit.limit - c->rpos());
                script_busy_finish(c, *op);
                c->mark_closing();
                return DispatchResult::Error;
            }
            const uint32_t consumed = c->frame_at(pos);
            const CommandSpec* spec = command_lookup(op->cmd_name());
            if (!spec && command_is_cross_protocol(*op)) {
                close_cross_protocol(c);
                return DispatchResult::Error;
            }
            if (TOMO_TEST_BLOCKED(busy_commit, !admission.current())) break;
            op->spec = spec;
            /* TOMO_TOOL_R7 busy_check */const bool busy_escape = command_is_busy_escape(*op);/* TOMO_TOOL_END busy_check */
            if (remote_busy_wait && !busy_escape) return DispatchResult::NeedInput;
#ifndef TOMO_BROAD_ORDER_NEGATIVE_CONTROL
            // AUTH/HELLO and other broad session work still join the prefix.
            // KILL/NOSAVE must escape: owner tasks and local reads cannot drain
            // inside this hook. Their effects cross clients; replies stay in ROB order.
            if ((!strict_order_ || kStrictBuild) && !busy_escape && spec && command_is_broad_route(*op) && !broad_all_finished(rob))
                return DispatchResult::Progress;
#endif
            // Consume only reply suppression state. The ordinary armed gate can
            // feed MONITOR, track keys or pause commands and is not re-entrant.
            auto* receipt = climon_conn_find(c->id());
            if (receipt && receipt->gate_op_id == rob.dispatch_id()) {
                if (receipt->gate_reply_skip) op->mark_reply_skip();
                tracking_give_up(*receipt, *op);
            } else climon_mark_reply(c, *op);
            bool refused = true;  // answered by one of the checks that come before a handler
            if (!spec) {
                multi_mark_queue_error(*c);
                command_reply_unknown(*op);
            } else if (command_reply_child_error(*op, *spec)) {
                multi_mark_queue_error(*c);
            } else if (!command_arity_ok(*spec, op->argc())) {
                multi_mark_queue_error(*c);
                std::string name(spec->name);
                for (char& ch : name) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
                // EXEC ends its transaction also when it is refused for its arguments, and says so.
                const bool exec = (spec->flags & CmdFlags::Transaction) && name == "exec";
                if (exec && c->multi_session()) multi_exec_refused_entry(*this, *c, spec);
                const std::string message =
                    std::string(exec ? "EXECABORT Transaction discarded because of: wrong" : "ERR wrong") +
                    " number of arguments for '" + name + "' command";
                reply_err(op->sink(), message.c_str());
            } else if ((spec->flags & (CmdFlags::SubcmdRoute | CmdFlags::ClientCommandName)) &&
                       command_reply_container_subcommand_arity(*op, *spec, c)) {
                multi_mark_queue_error(*c);
            } else if (security && acl_dispatch_entry(*this, *c, *op, consumed, security)) {
                // ACL rejection already published this frame through the normal local helper.
                continue;
            } else {
                refused = false;
            }
            // Nothing below keeps this frame for a later pass, so its bytes are consumed here,
            // before any handler runs, as the ordinary parser does. A handler may end the
            // connection (QUIT): Client::mark_closing then forgets the framed mark, and an advance
            // after it moved the cursor a second time, past the end of the buffer.
            c->advance_parse(consumed);
            if (!refused) {
                const auto name = op->cmd_name();
                const bool kill = (name.eq_icase("script") || name.eq_icase("function")) &&
                                  op->argc() == 2 && op->arg(1).eq_icase("kill");
                const bool stats = name.eq_icase("function") && op->argc() == 2 &&
                                   op->arg(1).eq_icase("stats");
                // Redis shutdownCommand runs during a busy script: syntax errors and ABORT answer
                // as always and every NOSAVE form shuts down; only saving forms answer BUSY.
                bool shutdown = false;
                if (name.eq_icase("shutdown")) {
                    bool nosave = false, abort = false, known = true;
                    for (uint32_t i = 1; i < op->argc(); ++i) {
                        const Slice word = op->arg(i);
                        if (word.eq_icase("nosave")) nosave = true;
                        else if (word.eq_icase("abort")) abort = true;
                        else if (!word.eq_icase("save") && !word.eq_icase("now") &&
                                 !word.eq_icase("force")) known = false;
                    }
                    shutdown = nosave || abort || !known;
                }
                // RESET is local only when there is no subscription or observer cleanup to
                // perform. A transaction and its watches it gives up as on the ordinary path.
                const bool reset = name.eq_icase("reset") &&
                                   pubsub_local_.find(c->id()) == pubsub_local_.end() &&
                                   !climon_conn_find(c->id()) && multi_abandon_entry(*this, *c);
                // Redis ALLOW_BUSY commands this pass can run without an owner. Inside MULTI they
                // are queued instead (multi_busy_local), as Redis queues them.
                const bool allow_busy = name.eq_icase("auth") || name.eq_icase("hello") || kill ||
                                        stats || shutdown;
                const bool local = allow_busy || name.eq_icase("quit") || reset;
                const char* busy = script_busy_function_ ? kScriptBusyFunction : kScriptBusyEval;
                Client* saved_client = command_local_client();
                ThreadCtx* saved_thread = command_local_thread();
                const auto saved_snapshot = snapshot_io_context();
                command_set_local_context(c, self_);
                snapshot_bind_io(self_, &ring_);
                const MultiBusy transaction =
                    multi_busy_local(*this, *srv_, *c, *op, self_->id(), allow_busy, busy);
                // Every command but CLIENT ends the CACHING choice, a refused one too, unless it
                // stands in an open transaction (Redis's resetClient).
                if (!(spec->flags & CmdFlags::PreserveCaching) && !multi_session_active(*c))
                    if (auto* tracking = climon_conn_find(c->id())) {
                        tracking->caching_armed = false;
                        tracking_exec_end(*c);
                    }
                if (transaction == MultiBusy::Done) {
                } else if (local && transaction == MultiBusy::Pass) {
                    spec->handler(srv_->shard(0), *op); // audited handlers never read shard 0
                } else {
                    multi_mark_queue_error(*c);
                    reply_err(op->sink(), busy);
                    srv_->script_busy_reply(self_->id());
                }
                snapshot_bind_io(saved_snapshot.thread, saved_snapshot.ring);
                command_set_local_context(saved_client, saved_thread);
            }
            if (strict_order_ && !kStrictBuild && busy_escape && !broad_all_finished(rob) &&
                !c->barrier_held_by(BarrierOwner::BusyEscape))
                barrier_arm(c, BarrierOwner::BusyEscape);
            script_busy_finish(c, *op);
            if (c->closing() || self_->stop_flag().load(std::memory_order_relaxed)) break;
        }
        return DispatchResult::Progress;
    }

    // All Done + all plain makes the scan stable: no asynchronous completion can
    // extend drain into a special retire callback after validation. Unsafe older
    // work waits for the ordinary loop. No op is cancelled or marked Done here.
    [[gnu::cold]] [[gnu::noinline]] bool script_busy_can_serve(Client* c) {
        auto& rob = c->rob();
        if (rob.plain_hold().live() || wb_.retiring(*c)) return false;
        const auto first = script_busy_first_.find(c);
        for (auto id = rob.flush_id(); id != rob.dispatch_id(); ++id) {
            auto& op = rob.at(id);
            if (op.state.load(std::memory_order_acquire) != OpState::Done || op.zc_ptr)
                return false;
            if (climon_local_trackers_ && op.spec && (op.spec->flags & CmdFlags::Readonly) &&
                (first == script_busy_first_.end() || id < first->second))
                return false; // older tracked reads need ordinary retirement; BUSY is not a read

        }
        // This pass requires the entire ROB to be Done, so the acquired prefix
        // cannot grow during its direct WB drain. Apply the ordinary strict ack
        // ceiling before allowing that drain, including suppressed/TLS replies.
        if (srv_->cfg().strict_order && strict_retire_limit(*c) != rob.dispatch_id()) return false;
        // Newly answered errors/local controls create no persistence obligation.
        // Older completed commands retain the ordinary gate. Already-staged bytes
        // crossed that gate before they were staged by the ordinary serving phase.
        const bool local_only = first != script_busy_first_.end() && rob.flush_id() >= first->second;
        return local_only || !srv_->aof().configured() || !aof_shows_uncovered(*c);
    }

    template <bool kEp>
    [[gnu::cold]] [[gnu::noinline]] void script_busy_connections(Op* body, bool function, uint64_t generation) {
        if (script_busy_active_) return;
        PassRequestSuspend request_budget;
        if (generation != script_busy_generation_) {
            script_busy_first_.clear();
            script_busy_generation_ = generation;
        }
        Client* origin = script_busy_origin(body);
        // The enclosing TLS read may have pumped a failed write before parsing
        // the script. Its caller still owns that error; do not let a nested
        // client's transport consume or inherit it.
        const bool enclosing_failure = wb_.take_send_failure();
        script_busy_active_ = true;
        script_busy_client_ = origin;
        script_busy_function_ = function;
        srv_->script_busy_pass(self_->id());
        cached_now_s_ = static_cast<uint32_t>(now_ns() / 1000000000ull);
        if constexpr (kEp) {
            EpollSet::Batch events;
            const int count = ep_.wait_into(events);
            for (int i = 0; i != count; ++i) {
                const auto& ev = events[i];
                const auto kind = ur_kind(ev.data.u64);
                if (kind == UrKind::Accept || kind == UrKind::TlsAccept || kind == UrKind::UnixAccept) {
                    if (ev.data.u64 == accept_tag(kind)) epoll_accept<true, false>(kind);
                } else if (kind == UrKind::Recv) {
                    auto* c = ur_ptr<Client>(ev.data.u64);
                    if (c == script_busy_client_) {
                        script_busy_defer_epoll(ev);
                    } else if (script_busy_eligible(c)) {
                        c->set_recv_armed(false);
                        if (auto* tls = tls_slot_conn(c)) {
                            tls->set_poll_armed(TlsOp::WantRead, false);
                            tls->set_poll_armed(TlsOp::WantWrite, false);
                        }
                        mark_active(c);
                    }
                    // Ordinary epoll ignores dead/foreign/migrating clients too.
                    // Do not extend stale Client pointers past their reaping grace.
                } else {
                    script_busy_defer_epoll(ev);
                }
            }
        } else {
            // DEFER_TASKRUN can keep an already completed accept/recv invisible
            // until a GETEVENTS entry. Reap without waiting before inspecting CQ.
            ring_.submit_and_reap();
            ring_.for_each_cqe_filtered([&](io_uring_cqe* cqe) {
                if (!script_busy_cqe_allowed(*cqe)) return false;
                const auto kind = ur_kind(cqe->user_data);
                if (kind == UrKind::Accept || kind == UrKind::TlsAccept || kind == UrKind::UnixAccept) {
                    on_accept<false, false>(cqe, kind);
                    return true;
                }
                if (kind == UrKind::Send) on_plain_send_cqe<false, false>(cqe);
                else if (kind == UrKind::TlsSend) on_tls_send_cqe<false, false>(cqe);
                else on_cqe<true, false, false>(cqe);
                return true;
            });
            msr_publish();
        }
        {
            // Ordinary client-channel callbacks never run an EVAL/FCALL body:
            // plain UNIX adoption only arms input; completion callbacks mark ready.
            // Thus this consumer cannot be re-entering an active client-lane pop.
            flush_handoffs();
            self_->drain_clients([&](Client* c) { script_busy_take_client<kEp>(c); });
        }
        // Snapshot the list: accepts can grow it and transport callbacks can mark
        // active, but close_client never removes or frees a client inside this pass.
        const auto clients = self_->clients();
        auto* pass = pass_requests_local;
        const size_t start = pass && !clients.empty() ? pass->cursor % clients.size() : 0;
        for (size_t i = 0; i < clients.size(); ++i) {
            const size_t idx = (start + i) % clients.size();
            Client* c = clients[idx];
            if (!script_busy_eligible(c)) continue;
            TlsConn* tls = tls_engine(c);
            if (!c->rob().full() && !c->blocked() && !c->busy_service_barrier() && !c->parse_backpressure()) {
                if (tls) {
                    if (kEp || !c->recv_armed() || tls->socket_userspace())
                        (void)drive_tls<kEp, false>(c);
                } else if constexpr (kEp) {
                    if (!c->recv_armed()) arm_recv<true>(c);
                }
                if (!c->closing() && c->has_input() && (!pass || !pass->full())) {
                    const auto before = pass ? pass->used : 0;
                    script_busy_parse_entry(c);
                    if (pass && pass->used != before) pass->cursor = idx + 1;
                }
            }
            if (!script_busy_eligible(c) && !c->closing()) continue;
            receive_frontier<kEp>(c, tls);
            if (script_busy_can_serve(c)) {
                if (climon_reply_suppressed(c)) {
                    bool submit_allowed = true;
                    // No callback and no observer refresh in the hook. A tracking
                    // read cannot reach this arm (the safe-serve scan declines it).
                    wb_.prepare_suppressing(*c, submit_allowed, false);
                    if (submit_allowed) {
                        if (tls) wb_.pump_tls<kEp>(*c, *tls);
                        else wb_.pump<kEp>(*c);
                    }
                } else if (tls && tls->userspace()) wb_.serve_tls<kEp, false, true>(*c, *tls);
                else if (c->is_tls()) wb_.serve_ktls<kEp, false, true>(*c);
                else wb_.serve<kEp, false, true>(*c);
                if (wb_.take_send_failure()) close_client(c);
            }
            if (script_busy_eligible(c) && !c->rob().full() && !c->blocked() && !c->busy_service_barrier()) {
                if (c->rob().quiesced() && (kEp || !c->recv_armed())) c->reset_rbuf_at_quiescence();
                // Multishot bytes parked behind a full read buffer: the next busy pass parses
                // them, as it would a single-shot recv armed here.
                if constexpr (!kEp)
                    if (msr_on_ && c->msr_held()) msr_deliver_visit(c);
                if (!script_busy_eligible(c)) continue;
                if (tls && tls->memory_bio()) arm_tls_recv<kEp, false>(c);
                else if (!tls) arm_recv<kEp>(c);
            }
        }
        if constexpr (!kEp) {
            if (recv_ring_controls[self_->id()]) msr_ring_pass(0);
            // SQ starvation must not introduce a dependency on returning to the
            // ordinary loop before a fresh killer can be accepted.
            {
                if (accept_pending_) listener_retry_accept(UrKind::Accept);
                if (tls_accept_pending_) listener_retry_accept(UrKind::TlsAccept);
                if (unix_accept_pending_) listener_retry_accept(UrKind::UnixAccept);
            }
            ring_.submit_and_reap();
        }
        script_busy_client_ = nullptr;
        script_busy_active_ = false;
        wb_.restore_send_failure(enclosing_failure);
    }
