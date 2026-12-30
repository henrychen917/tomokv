// Serverless registry and ACL freeze. Include the real ACL implementation to test
// private rule helpers and SAVE/LOAD without adding product entry points.
#include "src/cmd/acl.cc"
#include <fstream>
#include <iostream>

namespace {
using namespace tomo;

void check(bool ok, const std::string& why) {
    if (!ok) {
        std::cerr << why << '\n';
        std::exit(1);
    }
}

Slice view(const std::string& s) { return {s.data(), static_cast<uint32_t>(s.size())}; }

void apply_acl(AclSelector& selector, const std::string& rule) {
    std::string error;
    if (!acl_apply_command_rule(selector, view(rule), error)) check(false, rule + " " + error);
}

void registry(bool armed) {
    check(command_registry_init(true, true, armed), "registry init");
    const auto count = command_registry_size();
    check(command_registry_at(count) == nullptr, "past end of public registry");
    for (uint32_t i = 0; i < count; ++i) {
        const auto* spec = command_registry_at(i);
        check(spec && spec->name, "invalid public row");
        const std::string name = spec->name;
        check(command_lookup(view(name)) == spec && command_lookup_registry(view(name)) == spec,
              "lookup " + name);
        const auto* meta = command_metadata_for(*spec);
        check(meta && meta == command_metadata_lookup(view(name)), "metadata " + name);
        AclSelector acl;
        apply_acl(acl, "+" + name);
        check(acl_command_bit(acl, spec->id), "allow " + name);
        apply_acl(acl, "-" + name);
        check(!acl_command_bit(acl, spec->id), "deny " + name);

        const auto* notify = command_notify_variant(spec);
        const auto* tls = command_tls_variant(spec);
        const auto* both = command_tls_variant(notify);
        check(notify && notify->handler == spec->handler_notify, "notify " + name);
        check(tls && both && both->handler == tls->handler_notify, "TLS " + name);
        std::cout << "cmd\t" << spec->id << '\t' << name << '\t' << spec->min_arity << '\t'
                  << spec->max_arity << '\t' << spec->first_key << '\t' << spec->last_key << '\t'
                  << spec->key_step << '\t' << command_acl_category_mask(*spec);
#if TOMO_STRICT_BUILD
        check(strict_order_rows[spec->id].name == spec->name &&
                  strict_row_bits(*spec) == strict_row_bits_slow(*spec), "strict class " + name);
        std::cout << '\t' << unsigned(strict_reader_classes[spec->id]) << '\t'
                  << unsigned(strict_row_bits(*spec)) << '\t' << unsigned(strict_lean_shapes[spec->id]);
#endif
        for (auto* row : {spec, notify, tls, both}) {
            check(row->id == spec->id && name == row->name &&
                      command_metadata_for(*row) == meta && row->handler, "variant " + name);
            std::cout << '\t' << row->flags << '\t' << reinterpret_cast<uintptr_t>(row->handler);
        }
        std::cout << '\n';
    }
    for (const auto& category : kAclCategories) {
        AclSelector acl;
        apply_acl(acl, std::string("+@") + category.name);
        for (uint32_t i = 0; i < count; ++i) {
            const auto& spec = *command_registry_at(i);
            check(acl_command_bit(acl, spec.id) ==
                      bool(command_acl_category_mask(spec) & category.bit), spec.name);
        }
        apply_acl(acl, std::string("-@") + category.name);
        for (uint32_t i = 0; i < count; ++i)
            check(!acl_command_bit(acl, command_registry_at(i)->id), "category deny");
    }
    AclSelector all;
    apply_acl(all, "+@all");
    check(acl_command_bit(all, 244) && acl_future_commands(all), "all coverage");
    std::cout << "hole\tall\t" << acl_command_bit(all, 199) << '\n';
    std::cout << "hole\tlookup\t" << bool(command_lookup(Slice("flip"))) << '\n';
    std::cout << "hole\tmetadata\t" << bool(command_metadata_lookup(Slice("flip"))) << '\n';
    for (uint32_t i = 0; i < command_metadata_size(); ++i) {
        const auto* meta = command_metadata_at(i);
        check(meta && command_metadata_index(*meta) == i, "metadata index");
        const auto name = command_metadata_name(*meta);
        check(command_metadata_lookup(name) == meta, "metadata lookup");
        if (command_metadata_is_subcommand(*meta)) {
            AclSelector acl;
            apply_acl(acl, "+" + std::string(name.sv()));
            check(acl_subcommand_bit(acl, *meta), "child allow");
            apply_acl(acl, "-" + std::string(name.sv()));
            check(!acl_subcommand_bit(acl, *meta), "child deny");
        }
        std::cout << "meta\t" << name.sv() << '\t' << command_metadata_first_key(*meta)
                  << '\t' << command_metadata_categories(*meta) << '\t'
                  << command_metadata_is_container(*meta) << '\n';
    }
}

void round_trip(const std::string& filename) {
    // A fresh process owns the global registry. No Server, socket or thread is initialized.
    g_acl_filename = filename;
    auto image = acl_new_image("default");
    image.flags = AclUserEnabled | AclUserNoPass | AclUserSanitize;
    for (unsigned i = 0; i < command_registry_size(); ++i) {
        const auto& spec = *command_registry_at(i);
        if (spec.id != 199) apply_acl(image.perm, "+" + std::string(spec.name));
    }
    apply_acl(image.perm, "-select");
    apply_acl(image.perm, "-config|set");
    check(acl_create_locked(std::move(image), kAclDefaultUser), "ACL creation");
    g_acl_initialized = true;
    check(acl_save_file_locked(), "ACL SAVE");
    std::vector<AclUserImage> loaded;
    std::string error;
    check(acl_parse_file(filename, loaded, error) && loaded.size() == 1, "ACL LOAD");
    const auto& perm = loaded.front().perm;
    for (unsigned i = 0; i < command_registry_size(); ++i) {
        const auto& spec = *command_registry_at(i);
        check(acl_command_bit(perm, spec.id) == (spec.id != 199 && spec.id != 201), spec.name);
    }
    check(!acl_command_bit(perm, 199), "reserved ACL bit");
    const auto* child = command_metadata_lookup(Slice("config|set"));
    check(child && !acl_subcommand_bit(perm, *child), "child ACL round trip");
    const auto* info = command_lookup(Slice("info"));
    check(info && info->id == 200, "INFO ordinal");
    acl_shutdown();

    for (const char* rule : {"+flip", "-flip"}) {
        std::ofstream(filename) << "user default on " << rule << '\n';
        loaded.clear();
        error.clear();
        const bool accepted = acl_parse_file(filename, loaded, error);
        check(accepted || error.find("Unknown command or category name in ACL") !=
                              std::string::npos, "unexpected ACL refusal");
        std::cout << "stale\t" << rule << '\t' << accepted << '\n';
    }
}

void wire(const std::string& directory) {
    Shard scratch;
    for (int protocol : {2, 3}) {
        for (const std::string suffix : {"", "COUNT", "LIST", "INFO", "DOCS"}) {
            Op op;
            op.reset();
            if (protocol == 3) op.mark_resp3();
            check(op.push_arg(Slice("COMMAND")), "COMMAND argument");
            if (!suffix.empty()) check(op.push_arg(view(suffix)), "subcommand");
            op.spec = command_lookup(op.cmd_name());
            check(op.spec, "COMMAND lookup");
            op.spec->handler(scratch, op);
            check(!op.reply.empty() && op.reply.data()[0] != '-', "COMMAND " + suffix);
            const auto path = directory + "/resp" + std::to_string(protocol) + "-COMMAND" + suffix;
            std::ofstream file(path, std::ios::binary);
            file.write(op.reply.data(), op.reply.size());
            file.close();
            check(bool(file), "write " + path);
        }
    }
}
}  // namespace

int main(int argc, char** argv) {
    check(argc == 3 || argc == 4, "usage: registry ARMED SCRATCH_ACL [WIRE_DIR]");
    registry(std::string(argv[1]) == "1");
    if (argc == 4) wire(argv[3]);
    round_trip(argv[2]);
}
