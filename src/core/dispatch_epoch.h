#pragma once
// Included by the scatter planner inside namespace tomo. Only values that can
// be compared without dereferencing a table or an earlier Op belong here.
struct DispatchEpoch {
    uint64_t connection, dispatch, watch, controls, placement, boundary;
    uint32_t io, user, db, map;
    uint8_t flags, security;
    bool authenticated, atomic, dirty, transaction;

    static DispatchEpoch capture(Server& server, Client& client, uint32_t io) {
        return {client.id(), client.rob().dispatch_id(), client.watch_generation(),
                server.dispatch_version(), server.lb_epoch(), server.boundary_epoch(), io,
                client.acl_user_idx(), client.session().db_index,
                kSingleDatabase ? 0u : DatabaseMap::Read(server.databases()).epoch(),
                client.op_route_flags(),
                server.security_flags(), client.authenticated(), server.atomic_enabled(),
                client.watch_dirty(), multi_session_active(client)};
    }
    bool operator==(const DispatchEpoch&) const = default;
};
