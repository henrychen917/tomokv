// O.N12. Interleave real registry writers with an acquiring reader, a held
// image, copied username, stale session handle and queued permission events.
#include "src/cmd/acl.cc"
#include <cstdio>
#include <thread>

namespace tomo {
namespace {
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", what);
        std::abort();
    }
}
void replace(AclUser* user) {
    auto image = acl_image(*user);
    image.perm.flags ^= AclAllKeys;
    check(acl_publish_image_locked(user, std::move(image)), "publish");
}
}

struct CoreConcurrencyTest {
    static void events(Server& server, uint32_t handle) {
        const auto& ios = server.placement().ifid_threads();
        check(ios.size() > 1, "remote IO");
        IoLoop origin;
        origin.srv_ = &server;
        origin.self_ = &server.thread(ios[0]);
        const AclPerm* sent;
        {
            std::lock_guard lock(g_acl_mu);
            auto* user = acl_slot(handle);
            sent = user->perm.load();
            acl_broadcast_user_change(origin, handle, sent, false);
            replace(user);
        }
        for (uint32_t io : ios) {
            if (io == ios[0]) continue;
            std::deque<PubSubEvent*> events;
            server.thread(io).take_pubsub_events(events);
            check(g_acl_retired_permissions == 1 && events.size() == 1 &&
                  events.front()->acl_permissions == sent &&
                  sent->key_patterns.front() == "held:*", "event owns exact retired generation");
            IoLoop peer;
            peer.srv_ = &server;
            peer.self_ = &server.thread(io);
            // Last peer takes the shutdown discard path.
            if (io != ios.back()) peer.pubsub_handle_event(*events.front());
            peer.pubsub_delete_event(events.front());
            server.thread(io).drain_clients([](Client*) {});
        }
        check(g_acl_retired_permissions == 0, "last event released");
        std::printf("permission events=%zu retired after discard=0\n", ios.size());
    }
};
}

int main() {
    using namespace tomo;
    Server server;
    Config cfg;
    cfg.shards = 16;
    cfg.databases = 1;
    cfg.key_lb = cfg.client_lb = 0;
    std::string error;
    if (!command_registry_init(false) || !server.prepare_boot(cfg) || !server.init(cfg) ||
        !acl_initialize(server, cfg, error)) return 2;
    const size_t before = g_acl_retired_permissions.load();
    uint32_t handle;
    {
        std::lock_guard lock(g_acl_mu);
        auto image = acl_new_image("held");
        image.perm.key_patterns.push_back("held:*");
        auto* user = acl_create_locked(std::move(image));
        check(user, "created");
        handle = user->index;
    }
    // Stop between loading the pointer and pinning it. The writer must
    // acknowledge this exact loader before the reader is allowed to leave.
    std::thread writer;
    const AclPerm* sampled;
    {
        AclLoad guard;
        sampled = acl_slot(handle)->perm.load();
        writer = std::thread([&] {
            std::lock_guard lock(g_acl_mu);
            replace(acl_slot(handle));
        });
        while (acl_load_slot.phase.load() != AclLoadSlot::Marked) std::this_thread::yield();
        AclGeneration::pin(sampled);
    }
    writer.join();
    check(sampled != acl_slot(handle)->perm.load() && g_acl_retired_permissions == 1,
          "pinned before grace");
    AclGeneration::release(sampled);
    CoreConcurrencyTest::events(server, handle);

    {
        // A worker holds the image it checks with by one pin, however many commands it checks.
        const auto image = [&] {
            return static_cast<const AclGeneration*>(acl_slot(handle)->perm.load());
        };
        const auto* first = image();
        check(acl_held.get(handle) == first && first->refs == 2, "held by one pin");
        for (int n = 0; n < 1000; ++n) check(acl_held.get(handle) == first, "held");
        check(first->refs == 2, "a check pins nothing");
        {
            std::lock_guard lock(g_acl_mu);
            replace(acl_slot(handle));
        }
        check(first->refs == 1 && g_acl_retired_permissions == 1, "only the holder keeps it");
        const auto* second = image();
        check(acl_held.get(handle) == second && !g_acl_retired_permissions,
              "the check after a change uses the new image and lets the old one go");
        {
            std::lock_guard lock(g_acl_mu);
            replace(acl_slot(handle));
        }
        acl_forget_held(handle);
        check(!g_acl_retired_permissions, "the event of a change lets go without a check");
        // Another handle on the same slot, then none at all.
        check(!acl_held.get(handle + kAclMaxUsers) && acl_held.get(handle) == image(),
              "a slot's handles are told apart");
        acl_forget_held(handle);
        check(image()->refs == 1, "nothing left behind");
    }

    Client session(-1);
    session.set_acl_user_idx(handle);
    {
        const AclRead read(handle);
        const auto* held = read.permissions;
        const auto flags = held->flags;
        const char* name = acl_username(handle);
        std::lock_guard lock(g_acl_mu);
        auto* user = acl_slot(handle);
        for (size_t n = 0; n < kRobWindow; ++n) {
            replace(user);
            check(held != user->perm.load() && held->flags == flags &&
                  g_acl_retired_permissions == 1, "only the held generation survives churn");
        }
        std::vector<AclUserImage> images{acl_image(*acl_slot(kAclDefaultUser))};
        check(acl_commit_images_locked(images) && !g_acl_names.contains("held") &&
              !acl_slot(handle) && !std::strcmp(name, "held"), "delete and copied name");
        g_acl_next_index = kAclMaxUsers;  // force the real free-list reuse arm
        const auto* reused = acl_create_locked(acl_new_image("replacement"));
        check(reused && reused->index == handle + kAclMaxUsers &&
              !AclRead(session.acl_user_idx()).permissions &&
              held->key_patterns.front() == "held:*" && g_acl_retired_permissions == 1,
              "stale session denied, held image readable through reuse");
    }
    const size_t after = g_acl_retired_permissions.load();
    std::printf("retired before=%zu held=1 after=%zu minimum retained bytes=%zu\n",
                before, after, after * sizeof(AclPerm));
    acl_shutdown();
    if (g_acl_retired_permissions) return 2;
    return before == after ? 0 : 1;
}
