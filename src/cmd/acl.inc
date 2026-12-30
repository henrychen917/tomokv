// acl.inc -- Redis 7.4 ACL machinery, textually included once by acl.cc.

#include "t_sort.h"

namespace tomo {

bool acl_pattern_allowed(const AclSelector& perm, Slice value);
__attribute__((noinline)) AclDeniedReason acl_check_metadata_keys(
    const AclSelector& perm, const CommandSpec& spec, uint32_t argc, const void* argument_context,
    Slice (*argument_at)(const void*, uint32_t), uint32_t* denied_arg);

namespace {

// A user handle (Client::acl_user_idx) is its slot plus kAclMaxUsers per earlier reuse of that
// slot. The slot array bounds simultaneously LIVE users only: a deleted user's slot is reused,
// oldest deletion first, once no never-used slot remains. Reuse publishes a new handle, so a
// stale handle still held by a closing client of the deleted user resolves to no user and is
// denied; it can never name the new account. Handle 0 is always the default user's.
constexpr uint32_t kAclMaxUsers = 65536;
constexpr uint32_t kAclSlotMask = kAclMaxUsers - 1;
static_assert((kAclMaxUsers & kAclSlotMask) == 0,
              "handle slot bits need a power-of-two slot count");
std::mutex g_acl_mu;
std::array<std::atomic<AclUser*>, kAclMaxUsers> g_acl_slots{};
std::unordered_map<std::string, uint32_t> g_acl_names;  // name -> live handle
uint32_t g_acl_next_index = 1;                          // first never-used slot
uint32_t g_acl_live_users = 0;
std::deque<uint32_t> g_acl_free_handles;  // deleted handles, oldest first
std::vector<uint32_t> g_acl_free_lent;    // those of AclLent, the last one first: few slots serve
bool g_acl_initialized = false;
bool g_acl_pubsub_default_all = false;
Server* g_acl_server = nullptr;
std::string g_acl_filename;

struct AclLogEntry {
    uint64_t count = 1;
    AclDeniedReason reason = AclDeniedReason::None;
    AclLogContext context = AclLogContext::Toplevel;
    std::string object;
    std::string username;
    int64_t updated_ms = 0;
    std::string client_info;
    uint64_t entry_id = 0;
    int64_t created_ms = 0;
};

struct AclLogStore {
    std::mutex mutex;
    std::deque<AclLogEntry> entries;
};

std::array<std::atomic<AclLogStore*>, kMaxThreads> g_acl_logs{};
struct AclLogCleanup {
    ~AclLogCleanup() {
        // Only static teardown reclaims stores, after the workers have joined.
        for (auto& slot : g_acl_logs) delete slot.load(std::memory_order_relaxed);
    }
} g_acl_log_cleanup;

AclLogStore* acl_log_store(uint32_t id) {
    auto& slot = g_acl_logs[id];
    auto* store = slot.load(std::memory_order_acquire);
    if (store) return store;
    try {
        auto fresh = std::make_unique<AclLogStore>();
        if (slot.compare_exchange_strong(store, fresh.get(), std::memory_order_release,
                                         std::memory_order_acquire))
            store = fresh.release();
    } catch (const std::bad_alloc&) {
    }
    return store;
}
std::atomic<uint64_t> g_acl_log_max_len{128};
std::atomic<uint64_t> g_acl_log_next_id{0};

int64_t acl_wall_milliseconds() {
    timespec now{};
    ::clock_gettime(CLOCK_REALTIME, &now);
    return static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

struct AclUserImage {
    std::string name;
    AclPerm perm;
    std::vector<std::array<uint64_t, 4>> passwords;
    uint32_t flags = AclUserDisabled | AclUserSanitize;
};

bool acl_equal_icase(Slice value, const char* literal) {
    const size_t length = std::strlen(literal);
    if (value.n != length) return false;
    for (size_t i = 0; i < length; i++) {
        unsigned char left = static_cast<unsigned char>(value.p[i]);
        unsigned char right = static_cast<unsigned char>(literal[i]);
        if (left >= 'A' && left <= 'Z') left = static_cast<unsigned char>(left + ('a' - 'A'));
        if (right >= 'A' && right <= 'Z') right = static_cast<unsigned char>(right + ('a' - 'A'));
        if (left != right) return false;
    }
    return true;
}

std::string acl_lower(Slice value) {
    std::string result(value.p, value.n);
    for (char& byte : result)
        if (byte >= 'A' && byte <= 'Z') byte = static_cast<char>(byte + ('a' - 'A'));
    return result;
}

const AclCategoryDefinition* acl_category(Slice name) {
    for (const AclCategoryDefinition& category : kAclCategories)
        if (acl_equal_icase(name, category.name)) return &category;
    return nullptr;
}

bool acl_digest_equal(const std::array<uint64_t, 4>& left, const std::array<uint64_t, 4>& right) {
    uint64_t difference = 0;
    for (uint32_t i = 0; i < left.size(); i++) difference |= left[i] ^ right[i];
    return difference == 0;
}

int acl_hex_nibble(char byte) {
    if (byte >= '0' && byte <= '9') return byte - '0';
    if (byte >= 'a' && byte <= 'f') return byte - 'a' + 10;
    return -1;
}

bool acl_parse_hash(Slice value, std::array<uint64_t, 4>& digest) {
    if (value.n != 64) return false;
    uint8_t bytes[32];
    for (uint32_t i = 0; i < 32; i++) {
        const int high = acl_hex_nibble(value.p[i * 2]);
        const int low = acl_hex_nibble(value.p[i * 2 + 1]);
        if (high < 0 || low < 0) return false;
        bytes[i] = static_cast<uint8_t>((high << 4) | low);
    }
    std::memcpy(digest.data(), bytes, sizeof(bytes));
    return true;
}

std::string acl_hex_hash(const std::array<uint64_t, 4>& digest) {
    static constexpr char hex[] = "0123456789abcdef";
    const auto* bytes = reinterpret_cast<const uint8_t*>(digest.data());
    std::string result(64, '0');
    for (uint32_t i = 0; i < 32; i++) {
        result[i * 2] = hex[bytes[i] >> 4];
        result[i * 2 + 1] = hex[bytes[i] & 15];
    }
    return result;
}

bool acl_command_bit(const AclSelector& perm, uint32_t id) {
    return perm.allowed_commands[id >> 6] & (uint64_t{1} << (id & 63));
}

void acl_set_command_bit(AclSelector& perm, uint32_t id, bool value) {
    if (id >= kAclFutureCommandBit) return;
    const uint64_t bit = uint64_t{1} << (id & 63);
    if (value)
        perm.allowed_commands[id >> 6] |= bit;
    else
        perm.allowed_commands[id >> 6] &= ~bit;
}

bool acl_future_commands(const AclSelector& perm) {
    return (perm.allowed_commands[kAclFutureCommandBit >> 6] &
            (uint64_t{1} << (kAclFutureCommandBit & 63))) != 0;
}

void acl_reset_commands(AclSelector& perm, bool all) {
    for (uint64_t& word : perm.allowed_commands) word = all ? UINT64_MAX : 0;
    acl_set_command_bit(perm, kReservedCommandId, false);
    if (all)
        perm.flags |= AclAllCommands;
    else
        perm.flags &= ~AclAllCommands;
    perm.command_rules.clear();
    perm.allowed_subcommands.clear();
    perm.allowed_firstargs.clear();
}

bool acl_subcommand_bit(const AclSelector& perm, const CommandMetadata& metadata) {
    if (perm.allowed_subcommands.empty()) return acl_future_commands(perm);
    const uint32_t id = command_metadata_index(metadata);
    return perm.allowed_subcommands[id >> 6] & (uint64_t{1} << (id & 63));
}

void acl_set_subcommand_bit(AclSelector& perm, const CommandMetadata& metadata, bool allow) {
    if (perm.allowed_subcommands.empty())
        perm.allowed_subcommands.assign((command_metadata_size() + 63) / 64,
                                        acl_future_commands(perm) ? UINT64_MAX : 0);
    const uint32_t id = command_metadata_index(metadata);
    const uint64_t bit = uint64_t{1} << (id & 63);
    if (allow)
        perm.allowed_subcommands[id >> 6] |= bit;
    else {
        perm.allowed_subcommands[id >> 6] &= ~bit;
        perm.flags &= ~AclAllCommands;
    }
}

void acl_change_command(AclSelector& perm, const CommandSpec& spec, bool allow) {
    acl_set_command_bit(perm, spec.id, allow);
    if (!allow) perm.flags &= ~AclAllCommands;
    std::erase_if(perm.allowed_firstargs,
                  [&](const auto& entry) { return entry.first == spec.id; });
    for (uint32_t i = 0; i < command_metadata_size(); i++) {
        const auto& metadata = *command_metadata_at(i);
        if (!command_metadata_is_subcommand(metadata)) continue;
        const Slice name = command_metadata_name(metadata);
        const char* separator = static_cast<const char*>(std::memchr(name.p, '|', name.n));
        if (separator && acl_equal_icase(Slice(name.p, separator - name.p), spec.name))
            acl_set_subcommand_bit(perm, metadata, allow);
    }
}

void acl_update_command_rule(AclSelector& perm, const std::string& rule) {
    const std::string target =
        acl_lower(Slice(rule.data() + 1, static_cast<uint32_t>(rule.size() - 1)));
    for (size_t i = 0; i < perm.command_rules.size();) {
        const std::string& old = perm.command_rules[i];
        const std::string previous = acl_lower(Slice(old.data() + 1, old.size() - 1));
        if (previous == target ||
            (previous.size() > target.size() && previous.compare(0, target.size(), target) == 0 &&
             previous[target.size()] == '|'))
            perm.command_rules.erase(perm.command_rules.begin() + i);
        else
            i++;
    }
    std::string normalized;
    normalized.push_back(rule[0]);
    normalized += target;
    perm.command_rules.push_back(std::move(normalized));
}

bool acl_apply_command_rule(AclSelector& perm, Slice rule, std::string& error,
                            bool remember = true) {
    // Redis's command-rule parser and remembered spelling consume C strings.
    // A NUL ends the modifier, including before a later pipe. Retain the same
    // spelling in GETUSER/LIST and SAVE so LOAD cannot change the live grant.
    if (const void* nul = rule.n ? std::memchr(rule.p, 0, rule.n) : nullptr)
        rule.n = static_cast<uint32_t>(static_cast<const char*>(nul) - rule.p);
    if (rule.n < 2 || (rule.p[0] != '+' && rule.p[0] != '-')) {
        error = "Syntax error";
        return false;
    }
    const bool allow = rule.p[0] == '+';
    const Slice target(rule.p + 1, rule.n - 1);
    if (target.n > 1 && target.p[0] == '@') {
        const Slice category_name(target.p + 1, target.n - 1);
        if (acl_equal_icase(category_name, "all")) {
            acl_reset_commands(perm, allow);
            return true;
        }
        const AclCategoryDefinition* category = acl_category(category_name);
        if (!category) {
            error = "Unknown command or category name in ACL";
            return false;
        }
        for (uint32_t id = 0; id < command_registry_size(); id++) {
            const CommandSpec* spec = command_registry_at(id);
            if (command_acl_category_mask(*spec) & category->bit)
                acl_change_command(perm, *spec, allow);
        }
        for (uint32_t i = 0; i < command_metadata_size(); i++) {
            const auto& metadata = *command_metadata_at(i);
            if (command_metadata_is_subcommand(metadata) &&
                (command_metadata_categories(metadata) & category->bit))
                acl_set_subcommand_bit(perm, metadata, allow);
        }
        if (!allow) perm.flags &= ~AclAllCommands;
    } else {
        const std::string normalized = acl_lower(target);
        const size_t separator = normalized.rfind('|');
        const CommandMetadata* metadata = command_metadata_lookup(target);
        if (allow && separator != std::string::npos) {
            const Slice parent(normalized.data(), separator);
            const auto* parent_metadata = command_metadata_lookup(parent);
            const CommandSpec* spec = command_lookup(parent);
            if (parent_metadata && command_metadata_is_subcommand(*parent_metadata)) {
                error = "Allowing first-arg of a subcommand is not supported";
                return false;
            }
            if (!spec) {
                error = "Unknown command or category name in ACL";
                return false;
            }
            if (separator + 1 == normalized.size()) {
                error = "Syntax error";
                return false;
            }
            if (metadata && command_metadata_is_subcommand(*metadata)) {
                acl_set_subcommand_bit(perm, *metadata, true);
            } else {
                // A first-argument rule is valid only for a non-container.
                bool container = false;
                for (uint32_t i = 0; i < command_metadata_size(); i++) {
                    const Slice name = command_metadata_name(*command_metadata_at(i));
                    container |= name.n > parent.n && name.p[parent.n] == '|' &&
                                 !std::memcmp(name.p, normalized.data(), parent.n);
                }
                if (container) {
                    error = "Unknown command or category name in ACL";
                    return false;
                }
                const std::pair<uint32_t, std::string> entry(spec->id,
                                                             normalized.substr(separator + 1));
                if (std::find(perm.allowed_firstargs.begin(), perm.allowed_firstargs.end(),
                              entry) == perm.allowed_firstargs.end())
                    perm.allowed_firstargs.push_back(entry);
            }
        } else if (metadata && command_metadata_is_subcommand(*metadata)) {
            acl_set_subcommand_bit(perm, *metadata, allow);
        } else if (const CommandSpec* spec = command_lookup(target)) {
            acl_change_command(perm, *spec, allow);
        } else {
            error = "Unknown command or category name in ACL";
            return false;
        }
    }
    if (remember) acl_update_command_rule(perm, std::string(rule.p, rule.n));
    return true;
}

void acl_add_unique(std::vector<std::string>& patterns, Slice value) {
    for (const std::string& old : patterns)
        if (old.size() == value.n && !std::memcmp(old.data(), value.p, value.n)) return;
    patterns.emplace_back(value.p, value.n);
}

bool acl_valid_username(Slice name) {
    if (!name.n) return false;
    for (uint32_t i = 0; i < name.n; i++)
        if (name.p[i] == '\0' || name.p[i] == ' ' || name.p[i] == '\t' || name.p[i] == '\r' ||
            name.p[i] == '\n')
            return false;
    return true;
}

AclUserImage acl_new_image(const std::string& name) {
    AclUserImage image;
    image.name = name;
    image.flags = AclUserDisabled | AclUserSanitize;
    if (g_acl_pubsub_default_all) image.perm.flags |= AclAllChannels;
    return image;
}

// Redis ACLStringHasSpaces: isspace() in the C locale, or NUL. ACL SAVE writes patterns raw and
// ACL LOAD splits on single spaces, so a pattern holding one of these could never reload.
bool acl_has_spaces(Slice value) {
    for (uint32_t i = 0; i < value.n; i++) {
        const char byte = value.p[i];
        if (byte == ' ' || byte == '\t' || byte == '\n' || byte == '\v' || byte == '\f' ||
            byte == '\r' || byte == '\0')
            return true;
    }
    return false;
}

bool acl_apply_permission_rule(AclSelector& perm, Slice rule, std::string& error) {
    if (acl_equal_icase(rule, "allkeys") || acl_equal_icase(rule, "~*")) {
        perm.flags |= AclAllKeys;
        perm.key_patterns.clear();
    } else if (acl_equal_icase(rule, "resetkeys")) {
        perm.flags &= ~AclAllKeys;
        perm.key_patterns.clear();
    } else if (acl_equal_icase(rule, "allchannels") || acl_equal_icase(rule, "&*")) {
        perm.flags |= AclAllChannels;
        perm.channel_patterns.clear();
    } else if (acl_equal_icase(rule, "resetchannels")) {
        perm.flags &= ~AclAllChannels;
        perm.channel_patterns.clear();
    } else if (acl_equal_icase(rule, "allcommands")) {
        acl_reset_commands(perm, true);
    } else if (acl_equal_icase(rule, "nocommands")) {
        acl_reset_commands(perm, false);
    } else if (rule.p[0] == '%') {
        error =
            "Read/write key patterns are not supported until command key specifications are available";
        return false;
    } else if (rule.p[0] == '~') {
        if (perm.flags & AclAllKeys) {
            error =
                "Adding a pattern after the * pattern (or the 'allkeys' flag) is not valid and does not have any effect. Try 'resetkeys' to start with an empty list of patterns";
            return false;
        }
        if (acl_has_spaces(Slice(rule.p + 1, rule.n - 1))) {
            error = "Syntax error";
            return false;
        }
        acl_add_unique(perm.key_patterns, Slice(rule.p + 1, rule.n - 1));
    } else if (rule.p[0] == '&') {
        if (perm.flags & AclAllChannels) {
            error =
                "Adding a pattern after the * pattern (or the 'allchannels' flag) is not valid and does not have any effect. Try 'resetchannels' to start with an empty list of channels";
            return false;
        }
        if (acl_has_spaces(Slice(rule.p + 1, rule.n - 1))) {
            error = "Syntax error";
            return false;
        }
        acl_add_unique(perm.channel_patterns, Slice(rule.p + 1, rule.n - 1));
    } else if (!acl_apply_command_rule(perm, rule, error)) {
        return false;
    }
    return true;
}

AclUserImage acl_image(const AclUser& user) {
    AclUserImage image;
    image.name = user.name;
    image.flags = user.flags;
    image.passwords = user.passwords;
    const AclPerm* perm = user.perm.load(std::memory_order_acquire);
    if (perm) image.perm = *perm;
    return image;
}

bool acl_apply_rule(AclUserImage& image, Slice rule, std::string& error) {
    if (!rule.n) return true;
    if (acl_equal_icase(rule, "on")) {
        image.flags |= AclUserEnabled;
        image.flags &= ~AclUserDisabled;
    } else if (acl_equal_icase(rule, "off")) {
        image.flags |= AclUserDisabled;
        image.flags &= ~AclUserEnabled;
    } else if (acl_equal_icase(rule, "sanitize-payload")) {
        image.flags |= AclUserSanitize;
        image.flags &= ~AclUserSkipSanitize;
    } else if (acl_equal_icase(rule, "skip-sanitize-payload")) {
        image.flags |= AclUserSkipSanitize;
        image.flags &= ~AclUserSanitize;
    } else if (acl_equal_icase(rule, "nopass")) {
        image.flags |= AclUserNoPass;
        image.passwords.clear();
    } else if (acl_equal_icase(rule, "resetpass")) {
        image.flags &= ~AclUserNoPass;
        image.passwords.clear();
    } else if (acl_equal_icase(rule, "reset")) {
        image.passwords.clear();
        image.flags = AclUserDisabled | AclUserSanitize;
        image.perm = AclPerm{};
        if (g_acl_pubsub_default_all) image.perm.flags |= AclAllChannels;
    } else if (acl_equal_icase(rule, "clearselectors")) {
        image.perm.selectors.clear();
    } else if (rule.p[0] == '>' || rule.p[0] == '#') {
        std::array<uint64_t, 4> digest;
        if (rule.p[0] == '>')
            digest = auth_password_digest(Slice(rule.p + 1, rule.n - 1));
        else if (!acl_parse_hash(Slice(rule.p + 1, rule.n - 1), digest)) {
            error =
                "The password hash must be exactly 64 characters and contain only lowercase hexadecimal characters";
            return false;
        }
        bool duplicate = false;
        for (const auto& password : image.passwords)
            duplicate |= acl_digest_equal(password, digest);
        if (!duplicate) image.passwords.push_back(digest);
        image.flags &= ~AclUserNoPass;
    } else if (rule.p[0] == '<' || rule.p[0] == '!') {
        std::array<uint64_t, 4> digest;
        if (rule.p[0] == '<')
            digest = auth_password_digest(Slice(rule.p + 1, rule.n - 1));
        else if (!acl_parse_hash(Slice(rule.p + 1, rule.n - 1), digest)) {
            error =
                "The password hash must be exactly 64 characters and contain only lowercase hexadecimal characters";
            return false;
        }
        auto found =
            std::find_if(image.passwords.begin(), image.passwords.end(),
                         [&](const auto& password) { return acl_digest_equal(password, digest); });
        if (found == image.passwords.end()) {
            error = "The password you are trying to remove from the user does not exist";
            return false;
        }
        image.passwords.erase(found);
    } else if (rule.p[0] == '(' || rule.p[rule.n - 1] == ')') {
        error = "Syntax error";
        return false;
    } else if (!acl_apply_permission_rule(image.perm, rule, error)) {
        return false;
    }
    return true;
}

bool acl_apply_rules(AclUserImage& image, const std::vector<std::string>& rules, size_t begin,
                     std::string& error, std::string* failed = nullptr) {
    for (size_t i = begin; i < rules.size(); i++) {
        if (!rules[i].empty() && rules[i][0] == '(') {
            error = "ACL selectors are not supported";
            if (failed) *failed = rules[i];
            return false;
        }
        const Slice rule(rules[i].data(), static_cast<uint32_t>(rules[i].size()));
        if (!acl_apply_rule(image, rule, error)) {
            if (failed) *failed = rules[i];
            return false;
        }
    }
    return true;
}

void acl_verify_command_description(const AclSelector& perm) {
    AclSelector predicted;
    acl_reset_commands(predicted, acl_future_commands(perm));
    for (const std::string& rule : perm.command_rules) {
        std::string error;
        if (!acl_apply_command_rule(
                predicted, Slice(rule.data(), static_cast<uint32_t>(rule.size())), error, false))
            std::abort();
    }
    if (std::memcmp(predicted.allowed_commands, perm.allowed_commands,
                    sizeof(perm.allowed_commands)))
        std::abort();
    for (uint32_t i = 0; i < command_metadata_size(); i++) {
        const auto& metadata = *command_metadata_at(i);
        if (command_metadata_is_subcommand(metadata) &&
            acl_subcommand_bit(predicted, metadata) != acl_subcommand_bit(perm, metadata))
            std::abort();
    }
    if (!std::is_permutation(predicted.allowed_firstargs.begin(), predicted.allowed_firstargs.end(),
                             perm.allowed_firstargs.begin(), perm.allowed_firstargs.end()))
        std::abort();
}

std::string acl_describe_commands(const AclSelector& perm) {
    acl_verify_command_description(perm);
    std::string result = acl_future_commands(perm) ? "+@all" : "-@all";
    for (const std::string& rule : perm.command_rules) {
        result.push_back(' ');
        result += rule;
    }
    return result;
}

std::string acl_join_patterns(const AclSelector& perm, bool channel) {
    std::string result;
    if (channel) {
        if (perm.flags & AclAllChannels) return "&*";
        result = "resetchannels";
        for (const std::string& pattern : perm.channel_patterns) {
            result += " &";
            result += pattern;
        }
    } else {
        if (perm.flags & AclAllKeys) return "~*";
        for (const std::string& pattern : perm.key_patterns) {
            if (!result.empty()) result.push_back(' ');
            result.push_back('~');
            result += pattern;
        }
    }
    return result;
}

std::string acl_getuser_channels(const AclSelector& perm) {
    if (perm.flags & AclAllChannels) return "&*";
    std::string result;
    for (const std::string& pattern : perm.channel_patterns) {
        if (!result.empty()) result.push_back(' ');
        result.push_back('&');
        result += pattern;
    }
    return result;
}

std::string acl_describe_image(const AclUserImage& image) {
    std::string result;
    auto flag = [&](const char* text) {
        if (!result.empty()) result.push_back(' ');
        result += text;
    };
    if (image.flags & AclUserEnabled) flag("on");
    if (image.flags & AclUserDisabled) flag("off");
    if (image.flags & AclUserNoPass) flag("nopass");
    if (image.flags & AclUserSkipSanitize) flag("skip-sanitize-payload");
    if (image.flags & AclUserSanitize) flag("sanitize-payload");
    for (const auto& password : image.passwords) flag(("#" + acl_hex_hash(password)).c_str());
    const std::string keys = acl_join_patterns(image.perm, false);
    if (!keys.empty()) flag(keys.c_str());
    flag(acl_join_patterns(image.perm, true).c_str());
    flag(acl_describe_commands(image.perm).c_str());
    for (const AclSelector& selector : image.perm.selectors) {
        std::string description = "(";
        const std::string keys = acl_join_patterns(selector, false);
        if (!keys.empty()) description += keys + " ";
        description += acl_join_patterns(selector, true);
        description.push_back(' ');
        description += acl_describe_commands(selector);
        description.push_back(')');
        flag(description.c_str());
    }
    return result;
}

AclUser* acl_slot(uint32_t handle) {
    AclUser* user = g_acl_slots[handle & kAclSlotMask].load(std::memory_order_seq_cst);
    return user && user->index == handle ? user : nullptr;
}

bool acl_default_permission_unrestricted_locked() {
    AclUser* user = acl_slot(kAclDefaultUser);
    if (!user || !(user->flags & AclUserEnabled)) return false;
    const AclPerm* perm = user->perm.load(std::memory_order_acquire);
    return perm && (perm->flags & (AclAllKeys | AclAllCommands | AclAllChannels)) ==
                       (AclAllKeys | AclAllCommands | AclAllChannels);
}

// A physical reader announces only the load-to-pin interval. Slots are
// thread-local, registered once and unlinked at thread exit. The writer
// serializes with registration, never with permission checks or event use.
// SC orders enter -> load against unpublish -> mark. If the load saw the
// old pointer, the writer either sees its exit or marks that particular
// acquisition. A subsequent entry cannot extend the marked interval.
struct AclLoadSlot {
    enum Phase : uint8_t { Idle, Loading, Marked };
    std::atomic<Phase> phase{Idle};
    AclLoadSlot* next;
    static inline std::mutex registry;
    static inline AclLoadSlot* head = nullptr;

    AclLoadSlot() {
        std::lock_guard lock(registry);
        next = std::exchange(head, this);
    }
    ~AclLoadSlot() {
        std::lock_guard lock(registry);
        auto** link = &head;
        while (*link != this) link = &(*link)->next;
        *link = next;
    }
    static void synchronize() {
        std::lock_guard lock(registry);
        for (auto* slot = head; slot; slot = slot->next) {
            Phase expected = Loading;
            if (slot->phase.compare_exchange_strong(expected, Marked))
                slot->phase.wait(Marked, std::memory_order_acquire);
        }
    }
};
thread_local AclLoadSlot acl_load_slot;

struct AclLoad {
    AclLoad() { acl_load_slot.phase.store(AclLoadSlot::Loading, std::memory_order_seq_cst); }
    ~AclLoad() {
        if (acl_load_slot.phase.exchange(AclLoadSlot::Idle, std::memory_order_release) ==
            AclLoadSlot::Marked)
            acl_load_slot.phase.notify_one();
    }
};

// One registry reference, plus an exact pin per reader and per queued IO
// event. Only the unique last releaser examines retired, ordered by the
// registry's release decrement. Retiring never allocates.
std::atomic<size_t> g_acl_retired_permissions{};
struct AclGeneration final : AclPerm {
    explicit AclGeneration(AclPerm&& perm) : AclPerm(std::move(perm)) {}
    mutable std::atomic<size_t> refs{1};
    mutable bool retired = false;

    static void pin(const AclPerm* perm) {
        if (perm)
            static_cast<const AclGeneration*>(perm)->refs.fetch_add(1, std::memory_order_relaxed);
    }
    static void release(const AclPerm* perm) {
        auto* image = static_cast<const AclGeneration*>(perm);
        if (image && image->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (image->retired) g_acl_retired_permissions.fetch_sub(1, std::memory_order_relaxed);
            delete image;
        }
    }
    static void retire(const AclPerm* perm) {
        if (!perm) return;
        AclLoadSlot::synchronize();
        static_cast<const AclGeneration*>(perm)->retired = true;
        g_acl_retired_permissions.fetch_add(1, std::memory_order_relaxed);
        if (g_acl_server) g_acl_server->acl_perm_retired();
        release(perm);
    }
};

struct AclRead {
    const AclPerm* permissions;
    explicit AclRead(uint32_t handle) {
        AclLoad guard;
        const auto* user = acl_slot(handle);
        permissions = user ? user->perm.load(std::memory_order_seq_cst) : nullptr;
        AclGeneration::pin(permissions);
    }
    AclRead(const AclRead&) = delete;
    AclRead& operator=(const AclRead&) = delete;
    ~AclRead() { AclGeneration::release(permissions); }
};

// Every published change of any user's permissions: an image exchanged, a slot filled or emptied.
// Bumped after the change is visible, so whoever reads the new count finds the change.
// Written by ACL commands only, hence shared by all workers in their caches, on a line of its own.
alignas(kCacheLine) std::atomic<uint64_t> g_acl_changes{1};
void acl_note_change_locked() { g_acl_changes.fetch_add(1, std::memory_order_seq_cst); }

// The permission images that this thread uses, one per user it serves, each held by one pin for as
// long as no ACL change was published since. A permission check compares one counter and writes
// nothing: pinning at every command made all workers that serve one user write to one counter.
// A worker lets go of a changed user's image when it handles the event of that change
// (acl_forget_held), at the latest when it next asks for the user.
// The table reaches to the highest user slot this thread has served.
class AclHeld {
    struct Entry {
        const AclPerm* perm = nullptr;
        uint64_t change = 0;  // g_acl_changes before the image was read; 0 is no count
        uint32_t handle = 0;
    };
    std::vector<Entry> entries_;
    Entry spare_;  // serves a user for whom the table could not grow

    __attribute__((noinline)) const AclPerm* refresh(uint32_t handle, uint64_t change) {
        const uint32_t slot = handle & kAclSlotMask;
        if (slot >= entries_.size()) {
            try {
                entries_.resize(size_t{slot} + 1);
            } catch (const std::bad_alloc&) {
            }
        }
        Entry& entry = slot < entries_.size() ? entries_[slot] : spare_;
        AclRead read(handle);
        AclGeneration::release(std::exchange(entry.perm, std::exchange(read.permissions, nullptr)));
        entry.change = change;
        entry.handle = handle;
        return entry.perm;
    }

public:
    ~AclHeld() {
        for (const Entry& entry : entries_) AclGeneration::release(entry.perm);
        AclGeneration::release(spare_.perm);
    }
    // Valid until this thread's next call.
    const AclPerm* get(uint32_t handle) {
        const uint64_t change = g_acl_changes.load(std::memory_order_acquire);
        const uint32_t slot = handle & kAclSlotMask;
        if (__builtin_expect(slot < entries_.size(), true)) {
            const Entry& entry = entries_[slot];
            if (__builtin_expect(entry.change == change && entry.handle == handle, true))
                return entry.perm;
        }
        return refresh(handle, change);
    }
    void forget(uint32_t handle) {
        const uint32_t slot = handle & kAclSlotMask;
        if (slot < entries_.size())
            AclGeneration::release(std::exchange(entries_[slot], Entry{}).perm);
        AclGeneration::release(std::exchange(spare_, Entry{}).perm);
    }
};
thread_local AclHeld acl_held;

void acl_refresh_security_locked() {
    if (!g_acl_server) return;
    AclUser* user = acl_slot(kAclDefaultUser);
    bool required = true;
    if (user) {
        required = !(user->flags & AclUserEnabled) || !(user->flags & AclUserNoPass);
    }
    g_acl_server->set_acl_policy(
        required, g_acl_live_users > 1 || !acl_default_permission_unrestricted_locked());
}

bool acl_publish_image_locked(AclUser* user, AclUserImage&& image) {
    auto* perm = new (std::nothrow) AclGeneration(std::move(image.perm));
    if (!perm) return false;
    const AclPerm* retired = user->perm.exchange(perm, std::memory_order_seq_cst);
    acl_note_change_locked();
    user->passwords = std::move(image.passwords);
    user->flags = image.flags;
    AclGeneration::retire(retired);
    return true;
}
void acl_tombstone_user_locked(uint32_t index) {
    // Clients and plans store a generational handle only. Unlink the
    // slot before waiting for the last load of its name or permissions.
    AclUser* user = acl_slot(index);
    if (!user) return;
    g_acl_slots[index & kAclSlotMask].store(nullptr, std::memory_order_seq_cst);
    acl_note_change_locked();
    AclGeneration::retire(user->perm.load(std::memory_order_relaxed));
    const bool lent = user->lent;
    delete user;
    if (index > UINT32_MAX - kAclMaxUsers) return;
    if (lent)
        g_acl_free_lent.push_back(index);
    else
        g_acl_free_handles.push_back(index);
}

// A user by handle only.
AclUser* acl_place_locked(AclUserImage&& image, uint32_t requested_index, bool lent = false) {
    // Choose without consuming: a refused creation leaves every slot and the free list unchanged.
    uint32_t handle = requested_index;
    const bool again = lent && !g_acl_free_lent.empty();
    const bool fresh = !again && handle == UINT32_MAX && g_acl_next_index < kAclMaxUsers;
    if (again)
        handle = g_acl_free_lent.back() + kAclMaxUsers;
    else if (fresh)
        handle = g_acl_next_index;
    else if (handle == UINT32_MAX && !g_acl_free_handles.empty())
        handle = g_acl_free_handles.front() + kAclMaxUsers;
    else if (handle == UINT32_MAX)
        return nullptr;
    auto* user = new (std::nothrow) AclUser;
    if (!user) return nullptr;
    user->name = image.name;
    user->index = handle;
    user->lent = lent;
    if (!acl_publish_image_locked(user, std::move(image))) {
        delete user;
        return nullptr;
    }
    g_acl_slots[handle & kAclSlotMask].store(user, std::memory_order_seq_cst);
    acl_note_change_locked();
    if (again)
        g_acl_free_lent.pop_back();
    else if (fresh)
        g_acl_next_index++;
    else if (requested_index == UINT32_MAX)
        g_acl_free_handles.pop_front();
    return user;
}

AclUser* acl_create_locked(AclUserImage&& image, uint32_t requested_index = UINT32_MAX) {
    const auto [at, unused] = g_acl_names.emplace(image.name, 0);
    if (!unused) return nullptr;
    AclUser* user = acl_place_locked(std::move(image), requested_index);
    if (!user) {
        g_acl_names.erase(at);
        return nullptr;
    }
    at->second = user->index;
    g_acl_live_users++;
    return user;
}

bool acl_channel_allowed(const AclSelector& perm, Slice value, bool literal_pattern) {
    for (const std::string& pattern : perm.channel_patterns) {
        const Slice allowed(pattern.data(), static_cast<uint32_t>(pattern.size()));
        if (literal_pattern ? (allowed.n == value.n && !std::memcmp(allowed.p, value.p, value.n))
                            : command_glob_match(allowed, value))
            return true;
    }
    return false;
}

bool acl_command_granted(const AclSelector& perm, const CommandSpec& spec, Slice first_arg) {
    if (perm.flags & AclAllCommands) return true;
    if (const auto* child = command_metadata_subcommand(spec, first_arg))
        return acl_subcommand_bit(perm, *child);
    if (acl_command_bit(perm, spec.id)) return true;
    if (perm.allowed_firstargs.empty()) return false;
    // Legacy first-argument permissions use strcasecmp in Redis. This bounds
    // only the permission comparison; the command still receives its full,
    // binary-safe argument (and key-pattern checks still see the whole key).
    if (const void* nul = first_arg.n ? std::memchr(first_arg.p, 0, first_arg.n) : nullptr)
        first_arg.n = static_cast<uint32_t>(static_cast<const char*>(nul) - first_arg.p);
    for (const auto& entry : perm.allowed_firstargs)
        if (entry.first == spec.id && acl_equal_icase(first_arg, entry.second.c_str())) return true;
    return false;
}

bool acl_command_allowed(const AclSelector& perm, const CommandSpec& spec, Slice first_arg) {
    // A script needs no more than its own command: acl_check_script asks again for each command
    // that it runs.
    return acl_command_granted(perm, spec, first_arg);
}

// A SORT/SORT_RO option denial is reported as a key denial whose argument carries this bit: it is
// the command's own error in Redis, so it is answered without an ACL LOG entry or denial counter.
constexpr uint32_t kAclSortOptionDenied = 0x80000000u;

bool acl_parse_log_count(Slice value, int64_t& count);  // string2ll grammar, defined below

// Redis sort.c parses SORT/SORT_RO options left to right and replies to the first error it meets.
// Without unrestricted key access, GET and a BY pattern containing '*' are such errors. Return the
// index of the first one the parse reaches, or UINT32_MAX if it ends first, including at a syntax
// or LIMIT integer error that the command reports itself. Use the same token boundary as the SORT
// parser. The unrestricted-key check for GET applies even to a self projection.
template <typename GetArg>
uint32_t acl_sort_restricted_option(uint32_t argc, GetArg&& get_arg, bool readonly) {
    for (uint32_t arg = 2; arg < argc; arg++) {
        const Slice option = get_arg(arg);
        const uint32_t operands = argc - arg - 1;
        int64_t ignored = 0;
        if (option.eq_icase("asc") || option.eq_icase("desc") || option.eq_icase("alpha")) {
            continue;
        } else if (option.eq_icase("limit") && operands >= 2) {
            if (!acl_parse_log_count(get_arg(arg + 1), ignored) ||
                !acl_parse_log_count(get_arg(arg + 2), ignored))
                return UINT32_MAX;
            arg += 2;
        } else if (!readonly && option.eq_icase("store") && operands >= 1) {
            arg++;
        } else if (option.eq_icase("by") && operands >= 1) {
            const Slice pattern = get_arg(arg + 1);
            if (sort_pattern_reads_key(pattern)) return arg;
            arg++;
        } else if (option.eq_icase("get") && operands >= 1) {
            return arg;
        } else {
            return UINT32_MAX;
        }
    }
    return UINT32_MAX;
}

// Which arguments of a command name channels, counted from its own name.
struct AclChannelArgs {
    bool named = false;
    bool publish = false;  // only the first one; all of them otherwise
    bool pattern = false;
    uint32_t end(uint32_t argc) const { return publish ? std::min(argc, 2u) : argc; }
};
AclChannelArgs acl_channel_args(const CommandSpec& spec) {
    switch (spec.verb()) {
        case CommandVerb::Publish:
        case CommandVerb::Spublish:
            return {true, true, false};
        case CommandVerb::Subscribe:
        case CommandVerb::Ssubscribe:
            return {true, false, false};
        case CommandVerb::Psubscribe:
            return {true, false, true};
        default:
            return {};
    }
}

template <typename GetArg>
AclDeniedReason acl_check_arguments(const AclSelector& perm, const CommandSpec& spec, uint32_t argc,
                                    GetArg&& get_arg, uint32_t* denied_arg) {
    // Admission runs before MULTI queues an IO-local command. EXEC uses this
    // same predicate against both live ACLs and its preceding SETUSER shadow.
    // Check within one selector, so command and channel grants cannot be mixed.
    if (!(perm.flags & AclAllChannels)) {
        if (const AclChannelArgs channels = acl_channel_args(spec); channels.named) {
            const uint32_t end = channels.end(argc);
            for (uint32_t arg = 1; arg < end; ++arg) {
                if (acl_channel_allowed(perm, get_arg(arg), channels.pattern)) continue;
                if (denied_arg) *denied_arg = arg;
                return AclDeniedReason::Channel;
            }
        }
    }
    if (perm.flags & AclAllKeys) return AclDeniedReason::None;
    using Arguments = std::remove_reference_t<GetArg>;
    // The declared keys first (SORT's source and final STORE target, as sortGetKeys): Redis's
    // ACL check precedes the command, so a denied key answers NOPERM before any option error.
    const AclDeniedReason keys = acl_check_metadata_keys(
        perm, spec, argc, &get_arg,
        [](const void* arguments, uint32_t arg) {
            return (*static_cast<const Arguments*>(arguments))(arg);
        },
        denied_arg);
    if (keys != AclDeniedReason::None) return keys;
    const bool sort = spec.verb() == CommandVerb::Sort;
    if (sort || spec.verb() == CommandVerb::SortRo) {
        const uint32_t option = acl_sort_restricted_option(argc, get_arg, !sort);
        if (option != UINT32_MAX) {
            if (denied_arg) *denied_arg = option | kAclSortOptionDenied;
            return AclDeniedReason::Key;
        }
    }
    return AclDeniedReason::None;
}

template <typename GetArg>
__attribute__((always_inline)) inline AclDeniedReason acl_check_rules(const AclPerm& permissions,
                                                                      const CommandSpec& spec,
                                                                      uint32_t argc,
                                                                      GetArg&& get_arg,
                                                                      uint32_t* denied_arg) {
    // A user without restrictions: nothing about the command has to be asked.
    constexpr uint32_t everything = AclAllKeys | AclAllCommands | AclAllChannels;
    if ((permissions.flags & everything) == everything) return AclDeniedReason::None;

    bool command_allowed = false;
    uint32_t first_denied_arg = UINT32_MAX;
    AclDeniedReason argument_denied = AclDeniedReason::Key;
    auto check = [&](const AclSelector& selector) {
        if (!acl_command_allowed(selector, spec, argc > 1 ? get_arg(1) : Slice{})) return false;
        command_allowed = true;
        uint32_t candidate = UINT32_MAX;
        const AclDeniedReason denied =
            acl_check_arguments(selector, spec, argc, get_arg, &candidate);
        if (denied == AclDeniedReason::None) return true;
        if (first_denied_arg == UINT32_MAX || denied > argument_denied) {
            first_denied_arg = candidate;
            argument_denied = denied;
        }
        return false;
    };
    if (check(permissions)) return AclDeniedReason::None;
    for (const AclSelector& selector : permissions.selectors)
        if (check(selector)) return AclDeniedReason::None;
    if (!command_allowed) return AclDeniedReason::Command;
    if (denied_arg) *denied_arg = first_denied_arg;
    return argument_denied;
}

template <typename GetArg>
__attribute__((noinline)) AclDeniedReason acl_check_permission(uint32_t user_index,
                                                               const CommandSpec& spec,
                                                               uint32_t argc, GetArg&& get_arg,
                                                               uint32_t* denied_arg = nullptr) {
    if (spec.flags & CmdFlags::AclExempt) return AclDeniedReason::None;
    const AclPerm* permissions = acl_held.get(user_index);
    if (!permissions) return AclDeniedReason::Command;
    return acl_check_rules(*permissions, spec, argc, get_arg, denied_arg);
}

// Redis's fullname: `client|kill`, not the container `client`.
std::string acl_full_name(Op& op) {
    if (const auto* metadata = command_metadata_resolve(op, 0)) {
        const Slice name = command_metadata_name(*metadata);
        return std::string(name.p, name.n);
    }
    return acl_lower(op.cmd_name());
}

void acl_reply_denied(Client& client, Op& op, uint32_t user_index, AclDeniedReason reason,
                      uint32_t denied_arg, ThreadCtx& thread) {
    if (acl_reply_sort_option_denied(op, reason, denied_arg)) return;
    LoopSignals& signals = thread.sig();
    const char* username_text = acl_username(user_index);
    const Slice username(username_text, static_cast<uint32_t>(std::strlen(username_text)));
    Slice object = op.cmd_name();
    std::string full_name;
    if (reason == AclDeniedReason::Command) {
        full_name = acl_full_name(op);
        object = Slice(full_name.data(), static_cast<uint32_t>(full_name.size()));
    }
    if ((reason == AclDeniedReason::Key || reason == AclDeniedReason::Channel) &&
        denied_arg < op.argc())
        object = op.arg(denied_arg);
    acl_log_denial(thread, client, reason, object, username);
    if (reason == AclDeniedReason::Command) {
        signals.acl_access_denied_cmd++;
        std::string message = op.cmd_name().eq_icase("exec")
                                  ? "EXECABORT Transaction discarded because of: NOPERM User "
                                  : "NOPERM User ";
        message += username_text;
        message += " has no permissions to run the '";
        message += full_name;
        message += "' command";
        reply_err(op.sink(), message.c_str());
    } else if (reason == AclDeniedReason::Key) {
        signals.acl_access_denied_key++;
        reply_err(op.sink(), "NOPERM No permissions to access a key");
    } else if (reason == AclDeniedReason::Channel) {
        signals.acl_access_denied_channel++;
        reply_err(op.sink(), "NOPERM No permissions to access a channel");
    }
}

bool acl_parse_file(const std::string& filename, std::vector<AclUserImage>& images,
                    std::string& errors) {
    std::FILE* file = std::fopen(filename.c_str(), "r");
    if (!file) {
        errors = "Error loading ACLs, opening file '" + filename + "': " + std::strerror(errno);
        return false;
    }
    std::string contents;
    char chunk[4096];
    while (const size_t count = std::fread(chunk, 1, sizeof(chunk), file))
        contents.append(chunk, count);
    if (std::ferror(file)) errors += "Error loading ACLs, reading file '" + filename + "'. ";
    std::fclose(file);
    uint32_t lineno = 0;
    std::unordered_set<std::string> names;
    size_t position = 0;
    while (position < contents.size()) {
        lineno++;
        const size_t newline = contents.find('\n', position);
        const size_t end = newline == std::string::npos ? contents.size() : newline;
        std::string line = contents.substr(position, end - position);
        position = newline == std::string::npos ? contents.size() : newline + 1;
        // Redis ACLLoadFromFile: trim " \t\r\n" from the line, split it on single spaces with no
        // quoting or escapes (ACL SAVE writes every rule raw), and trim "\t\r\n" from each rule.
        const auto line_space = [](char byte) {
            return byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n';
        };
        size_t first = 0, last = line.size();
        while (first < last && line_space(line[first])) first++;
        while (last > first && line_space(line[last - 1])) last--;
        if (first == last || line[first] == '#') continue;
        std::vector<std::string> words;
        for (size_t start = first;;) {
            size_t space = line.find(' ', start);
            if (space == std::string::npos || space > last) space = last;
            words.emplace_back(line, start, space - start);
            if (space == last) break;
            start = space + 1;
        }
        for (size_t word = 2; word < words.size(); word++) {
            std::string& rule = words[word];
            const auto rule_space = [](char byte) {
                return byte == '\t' || byte == '\r' || byte == '\n';
            };
            size_t begin = 0, finish = rule.size();
            while (begin < finish && rule_space(rule[begin])) begin++;
            while (finish > begin && rule_space(rule[finish - 1])) finish--;
            rule = rule.substr(begin, finish - begin);
        }
        if (words[0] != "user" || words.size() < 2) {
            errors += filename + ":" + std::to_string(lineno) +
                      " should start with user keyword followed by the username. ";
            continue;
        }
        if (!acl_valid_username(Slice(words[1].data(), words[1].size()))) {
            errors += "'" + filename + ":" + std::to_string(lineno) + ": username '" + words[1] +
                      "' contains invalid characters. ";
            continue;
        }
        if (!names.insert(words[1]).second) {
            errors += "WARNING: Duplicate user '" + words[1] + "' found on line " +
                      std::to_string(lineno) + ". ";
            continue;
        }
        AclUserImage image = acl_new_image(words[1]);
        std::string error, failed;
        if (!acl_apply_rules(image, words, 2, error, &failed)) {
            if (error == "Unknown command or category name in ACL")
                errors += filename + ":" + std::to_string(lineno) +
                          ": Error in applying operation '" + failed + "': " + error + ". ";
            else
                errors += filename + ":" + std::to_string(lineno) + ": " + error + ". ";
            continue;
        }
        images.push_back(std::move(image));
    }
    if (!errors.empty()) {
        errors +=
            "WARNING: ACL errors detected, no change to the previously active ACL rules was performed";
        return false;
    }
    bool has_default = false;
    for (const auto& image : images) has_default |= image.name == "default";
    if (!has_default) {
        AclUserImage image = acl_new_image("default");
        image.flags = AclUserEnabled | AclUserNoPass | AclUserSanitize;
        image.perm.flags = AclAllKeys | AclAllChannels;
        acl_reset_commands(image.perm, true);
        images.push_back(std::move(image));
    }
    return true;
}

bool acl_commit_images_locked(std::vector<AclUserImage>& images, IoLoop* loop = nullptr) {
    std::unordered_set<std::string> incoming;
    for (const auto& image : images) incoming.insert(image.name);
    for (auto it = g_acl_names.begin(); it != g_acl_names.end();) {
        if (it->first != "default" && !incoming.count(it->first)) {
            if (loop) acl_broadcast_user_change(*loop, it->second, nullptr, true);
            acl_tombstone_user_locked(it->second);
            g_acl_live_users--;
            it = g_acl_names.erase(it);
        } else {
            ++it;
        }
    }
    for (AclUserImage& image : images) {
        auto found = g_acl_names.find(image.name);
        if (found == g_acl_names.end()) {
            if (!acl_create_locked(std::move(image))) return false;
        } else {
            AclUser* user = acl_slot(found->second);
            if (!user) return false;
            if (!acl_publish_image_locked(user, std::move(image))) return false;
            if (loop)
                acl_broadcast_user_change(*loop, user->index,
                                          user->perm.load(std::memory_order_acquire), false);
        }
    }
    acl_refresh_security_locked();
    return true;
}

std::vector<AclUser*> acl_sorted_users_locked() {
    std::vector<AclUser*> users;
    users.reserve(g_acl_names.size());
    for (const auto& entry : g_acl_names) {
        AclUser* user = acl_slot(entry.second);
        if (user) users.push_back(user);
    }
    std::sort(users.begin(), users.end(),
              [](const AclUser* left, const AclUser* right) { return left->name < right->name; });
    return users;
}

std::string acl_registry_text_locked() {
    std::string contents;
    for (AclUser* user : acl_sorted_users_locked()) {
        contents += "user ";
        contents += user->name;
        contents.push_back(' ');
        contents += acl_describe_image(acl_image(*user));
        contents.push_back('\n');
    }
    return contents;
}

bool acl_save_file_locked() {
    const std::string contents = acl_registry_text_locked();
    timespec ts{};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    const std::string temporary = g_acl_filename + ".tmp-" + std::to_string(::getpid()) + "-" +
                                  std::to_string(ts.tv_sec * 1000ll + ts.tv_nsec / 1000000);
    int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT, 0644);
    if (fd < 0) return false;
    bool ok = true;
    size_t offset = 0;
    while (offset < contents.size()) {
        const ssize_t written = ::write(fd, contents.data() + offset, contents.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            ok = false;
            break;
        }
        offset += static_cast<size_t>(written);
    }
    if (ok && ::fsync(fd) != 0) ok = false;
    if (::close(fd) != 0) ok = false;
    if (ok && ::rename(temporary.c_str(), g_acl_filename.c_str()) != 0) ok = false;
    if (ok) {
        const size_t slash = g_acl_filename.rfind('/');
        const std::string directory =
            slash == std::string::npos ? "." : (slash == 0 ? "/" : g_acl_filename.substr(0, slash));
        const int dirfd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY);
        if (dirfd < 0 || ::fsync(dirfd) != 0) ok = false;
        if (dirfd >= 0) ::close(dirfd);
    }
    if (!ok) ::unlink(temporary.c_str());
    return ok;
}

void acl_reply_category(Op& op) {
    if (op.argc() == 2) {
        reply_array_header(op.sink(), kAclCategoryCount);
        for (const AclCategoryDefinition& category : kAclCategories)
            reply_bulk(op.sink(), Slice(category.name, std::strlen(category.name)));
        return;
    }
    const AclCategoryDefinition* category = acl_category(op.arg(2));
    if (!category) {
        const size_t length = std::min<size_t>(op.arg(2).n, 128);
        std::string message = "ERR Unknown category '";
        message.append(op.arg(2).p, length);
        message.push_back('\'');
        reply_err(op.sink(), message.c_str());
        return;
    }
    std::vector<const CommandMetadata*> commands;
    for (uint32_t id = 0; id < command_metadata_size(); id++) {
        const CommandMetadata* spec = command_metadata_at(id);
        if (command_metadata_categories(*spec) & category->bit) commands.push_back(spec);
    }
    std::sort(commands.begin(), commands.end(),
              [](const CommandMetadata* left, const CommandMetadata* right) {
                  const Slice left_name = command_metadata_name(*left);
                  const Slice right_name = command_metadata_name(*right);
                  const size_t common = std::min(left_name.n, right_name.n);
                  const int order = std::memcmp(left_name.p, right_name.p, common);
                  return order ? order < 0 : left_name.n < right_name.n;
              });
    reply_array_header(op.sink(), commands.size());
    for (const CommandMetadata* spec : commands)
        reply_bulk(op.sink(), command_metadata_name(*spec));
}

const char* kAclNoFileError =
    "ERR This Redis instance is not configured to use an ACL file. You may want to specify users via the ACL SETUSER command and then issue a CONFIG REWRITE (assuming you have a Redis configuration file set) in order to store users in the Redis configuration.";

const char* acl_log_reason_name(AclDeniedReason reason) {
    switch (reason) {
        case AclDeniedReason::Command:
            return "command";
        case AclDeniedReason::Key:
            return "key";
        case AclDeniedReason::Channel:
            return "channel";
        case AclDeniedReason::Auth:
            return "auth";
        default:
            return "unknown";
    }
}

const char* acl_log_context_name(AclLogContext context) {
    switch (context) {
        case AclLogContext::Toplevel:
            return "toplevel";
        case AclLogContext::Multi:
            return "multi";
        case AclLogContext::Lua:
            return "lua";
        case AclLogContext::Module:
            return "module";
    }
    return "unknown";
}

void acl_log_reset() {
    for (auto& slot : g_acl_logs) {
        auto* value = slot.load(std::memory_order_acquire);
        if (!value) continue;
        AclLogStore& store = *value;
        std::lock_guard<std::mutex> lock(store.mutex);
        store.entries.clear();
    }
}

bool acl_parse_log_count(Slice value, int64_t& count) {
    if (!value.n || value.n > 20) return false;
    uint32_t position = 0;
    bool negative = false;
    if (value.p[0] == '-') {
        negative = true;
        position = 1;
    }
    if (position == value.n) return false;
    // ACL LOG count has the same string2ll grammar as SLOWLOG GET: canonical decimal only.
    if (value.p[position] == '0') {
        if (negative || position + 1 != value.n) return false;
        count = 0;
        return true;
    }
    if (value.p[position] < '1' || value.p[position] > '9') return false;
    uint64_t parsed = 0;
    for (; position < value.n; position++) {
        const char byte = value.p[position];
        if (byte < '0' || byte > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(byte - '0');
        if (parsed > (UINT64_MAX - digit) / 10) return false;
        parsed = parsed * 10 + digit;
    }
    const uint64_t limit = negative ? (uint64_t{1} << 63) : (uint64_t{1} << 63) - 1;
    if (parsed > limit) return false;
    count = negative ? (parsed == (uint64_t{1} << 63) ? INT64_MIN : -static_cast<int64_t>(parsed))
                     : static_cast<int64_t>(parsed);
    return true;
}

void acl_reply_log(Op& op) {
    if (op.argc() == 3 && op.arg(2).eq_icase("reset")) {
        acl_log_reset();
        reply_ok(op.sink());
        return;
    }
    int64_t requested = 10;
    if (op.argc() == 3 && !acl_parse_log_count(op.arg(2), requested)) {
        reply_err(op.sink(), "ERR value is not an integer or out of range");
        return;
    }
    if (requested < 0) requested = 0;
    std::vector<AclLogEntry> entries;
    for (auto& slot : g_acl_logs) {
        auto* value = slot.load(std::memory_order_acquire);
        if (!value) continue;
        AclLogStore& store = *value;
        std::lock_guard<std::mutex> lock(store.mutex);
        entries.insert(entries.end(), store.entries.begin(), store.entries.end());
    }
    std::sort(entries.begin(), entries.end(),
              [](const AclLogEntry& left, const AclLogEntry& right) {
                  if (left.updated_ms != right.updated_ms)
                      return left.updated_ms > right.updated_ms;
                  return left.entry_id > right.entry_id;
              });
    if (static_cast<uint64_t>(requested) < entries.size())
        entries.resize(static_cast<size_t>(requested));
    reply_array_header(op.sink(), entries.size());
    const int64_t now = acl_wall_milliseconds();
    for (const AclLogEntry& entry : entries) {
        auto sink = op.sink();
        reply_map_header(sink, 10, op.resp3());
        reply_bulk(sink, Slice("count", 5));
        reply_int(sink, static_cast<long long>(entry.count));
        reply_bulk(sink, Slice("reason", 6));
        const char* reason = acl_log_reason_name(entry.reason);
        reply_bulk(sink, Slice(reason, std::strlen(reason)));
        reply_bulk(sink, Slice("context", 7));
        const char* context = acl_log_context_name(entry.context);
        reply_bulk(sink, Slice(context, std::strlen(context)));
        reply_bulk(sink, Slice("object", 6));
        reply_bulk(sink, Slice(entry.object.data(), entry.object.size()));
        reply_bulk(sink, Slice("username", 8));
        reply_bulk(sink, Slice(entry.username.data(), entry.username.size()));
        reply_bulk(sink, Slice("age-seconds", 11));
        reply_double(sink, std::max<int64_t>(0, now - entry.updated_ms) / 1000.0, op.resp3());
        reply_bulk(sink, Slice("client-info", 11));
        reply_bulk(sink, Slice(entry.client_info.data(), entry.client_info.size()));
        reply_bulk(sink, Slice("entry-id", 8));
        reply_int(sink, static_cast<long long>(entry.entry_id));
        reply_bulk(sink, Slice("timestamp-created", 17));
        reply_int(sink, static_cast<long long>(entry.created_ms));
        reply_bulk(sink, Slice("timestamp-last-updated", 22));
        reply_int(sink, static_cast<long long>(entry.updated_ms));
    }
}

}  // namespace

void acl_set_log_max_len(uint64_t max_len) {
    g_acl_log_max_len.store(max_len, std::memory_order_release);
    for (auto& slot : g_acl_logs) {
        auto* value = slot.load(std::memory_order_acquire);
        if (!value) continue;
        AclLogStore& store = *value;
        std::lock_guard<std::mutex> lock(store.mutex);
        while (store.entries.size() > max_len) store.entries.pop_back();
    }
}

void acl_log_denial(ThreadCtx& thread, const Client& client, AclDeniedReason reason, Slice object,
                    Slice username) {
    // The line of CLIENT INFO, which only the connection's own worker can read. A parked command
    // that its shard's owner refuses is known there by the connection's id alone.
    acl_log_entry(thread,
                  thread.id() == client.ifid_thread()
                      ? command_client_info_line(client, now_ns() / 1000000ull)
                      : "id=" + std::to_string(client.id()),
                  reason,
                  multi_session_active(client) ? AclLogContext::Multi : AclLogContext::Toplevel,
                  object, username);
}

void acl_log_entry(ThreadCtx& thread, std::string client_info, AclDeniedReason reason,
                   AclLogContext context, Slice object, Slice username) {
    uint64_t max_len = g_acl_log_max_len.load(std::memory_order_acquire);
    if (!max_len || thread.id() >= g_acl_logs.size()) return;
    const int64_t now = acl_wall_milliseconds();
    AclLogEntry candidate;
    candidate.reason = reason;
    candidate.context = context;
    candidate.object.assign(object.p, object.n);
    candidate.username.assign(username.p, username.n);
    candidate.updated_ms = now;
    candidate.created_ms = now;
    candidate.client_info = std::move(client_info);

    AclLogStore* target = acl_log_store(thread.id());
    if (!target) return;
    AclLogStore& store = *target;
    std::lock_guard<std::mutex> lock(store.mutex);
    max_len = g_acl_log_max_len.load(std::memory_order_acquire);
    if (!max_len) return;
    const size_t scan = std::min<size_t>(10, store.entries.size());
    for (size_t i = 0; i < scan; i++) {
        AclLogEntry& old = store.entries[i];
        if (old.reason != reason || old.context != context || old.object != candidate.object ||
            old.username != candidate.username || now - old.updated_ms > 60000)
            continue;
        old.count++;
        old.updated_ms = now;
        old.client_info = std::move(candidate.client_info);
        if (i) {
            AclLogEntry updated = std::move(old);
            store.entries.erase(store.entries.begin() + static_cast<ptrdiff_t>(i));
            store.entries.push_front(std::move(updated));
        }
        return;
    }
    candidate.entry_id = g_acl_log_next_id.fetch_add(1, std::memory_order_relaxed);
    store.entries.push_front(std::move(candidate));
    while (store.entries.size() > max_len) store.entries.pop_back();
}

void Server::acl_retain_event(const void* perm) {
    AclGeneration::pin(static_cast<const AclPerm*>(perm));
}
void Server::acl_release_event(const void* perm) {
    AclGeneration::release(static_cast<const AclPerm*>(perm));
}

void acl_forget_held(uint32_t user_index) { acl_held.forget(user_index); }

void acl_broadcast_user_change(IoLoop& loop, uint32_t user_index, const AclPerm* permissions,
                               bool deleted) {
    loop.acl_broadcast_user_change(user_index, permissions, deleted);
}

bool acl_initialize(Server& server, const Config& config, std::string& error) {
    std::lock_guard<std::mutex> lock(g_acl_mu);
    if (g_acl_initialized) return true;
    g_acl_server = &server;
    g_acl_filename = config.aclfile ? config.aclfile : "";
    g_acl_pubsub_default_all = config.acl_pubsub_allchannels != 0;
    g_acl_log_max_len.store(config.acllog_max_len, std::memory_order_relaxed);
    AclUserImage default_image = acl_new_image("default");
    default_image.flags = AclUserEnabled | AclUserNoPass | AclUserSanitize;
    default_image.perm.flags = AclAllKeys | AclAllChannels;
    acl_reset_commands(default_image.perm, true);
    if (!cfg_requirepass(config).empty()) {
        default_image.flags &= ~AclUserNoPass;
        default_image.passwords.push_back(auth_password_digest(cfg_requirepass(config)));
    }
    if (!acl_create_locked(std::move(default_image), kAclDefaultUser)) {
        error = "ACL initialization failed: out of memory";
        return false;
    }
    g_acl_initialized = true;

    if (!g_acl_filename.empty()) {
        std::vector<AclUserImage> images;
        if (!acl_parse_file(g_acl_filename, images, error) || !acl_commit_images_locked(images)) {
            if (error.empty()) error = "ACL initialization failed: out of memory";
            return false;
        }
    } else if (!config.acl_users.empty()) {
        std::unordered_set<std::string> names;
        std::vector<AclUserImage> images;
        for (const auto& definition : config.acl_users) {
            if (definition.empty()) continue;
            if (!names.insert(definition[0]).second) {
                error = "Duplicate user found. A user can only be defined once in config files";
                return false;
            }
            AclUserImage image = acl_new_image(definition[0]);
            std::string rule_error, failed;
            if (!acl_apply_rules(image, definition, 1, rule_error, &failed)) {
                error = "Error in ACL SETUSER modifier '" + failed + "': " + rule_error;
                return false;
            }
            images.push_back(std::move(image));
        }
        bool has_default = false;
        for (const auto& image : images) has_default |= image.name == "default";
        if (!has_default) images.push_back(acl_image(*acl_slot(kAclDefaultUser)));
        if (!acl_commit_images_locked(images)) {
            error = "ACL initialization failed: out of memory";
            return false;
        }
    } else {
        acl_refresh_security_locked();
    }
    return true;
}

void acl_config_rewrite(std::string& output) {
    std::lock_guard<std::mutex> lock(g_acl_mu);
    // CONFIG REWRITE never owns the contents of an external ACL file.
    if (g_acl_initialized && g_acl_filename.empty()) output += acl_registry_text_locked();
}

void acl_shutdown() {
    std::lock_guard<std::mutex> lock(g_acl_mu);
    if (!g_acl_initialized) return;
    // Never past the slot array, whatever the creation history.
    for (uint32_t index = 0; index < std::min(g_acl_next_index, kAclMaxUsers); index++) {
        AclUser* user = g_acl_slots[index].exchange(nullptr, std::memory_order_acq_rel);
        if (!user) continue;
        AclGeneration::release(user->perm.load(std::memory_order_relaxed));
        delete user;
    }
    g_acl_free_handles.clear();
    g_acl_free_lent.clear();
    g_acl_names.clear();
    g_acl_next_index = 1;
    g_acl_live_users = 0;
    g_acl_initialized = false;
    g_acl_server = nullptr;
}

template <typename User>
static void acl_set_requirepass(User& user, Slice password) {
    user.passwords.clear();
    if (password.empty())
        user.flags |= AclUserNoPass;
    else {
        user.flags &= ~AclUserNoPass;
        user.passwords.push_back(auth_password_digest(password));
    }
}

bool acl_update_default_requirepass(Server&, Slice password) {
    std::lock_guard<std::mutex> lock(g_acl_mu);
    if (!g_acl_initialized) return false;
    AclUser* user = acl_slot(kAclDefaultUser);
    if (!user) return false;
    acl_set_requirepass(*user, password);
    acl_refresh_security_locked();
    return g_acl_server != nullptr;
}

bool acl_authenticate(Slice username, Slice password, uint32_t& user_index) {
    // The lock covers what the registry knows about the user and nothing that depends on what the
    // client sent: neither the name's copy nor the digest of the password, however long it is.
    // An ACL change that comes in between counts as made after this login. If it deletes the user,
    // its event reaches this thread after the client carries the user's handle, and closes it.
    const std::string name(username.p, username.n);
    decltype(AclUser::passwords) passwords;
    uint32_t index;
    {
        std::lock_guard<std::mutex> lock(g_acl_mu);
        auto found = g_acl_names.find(name);
        if (found == g_acl_names.end()) return false;
        AclUser* user = acl_slot(found->second);
        if (!user || !(user->flags & AclUserEnabled)) return false;
        index = user->index;
        if (user->flags & AclUserNoPass) {
            user_index = index;
            return true;
        }
        passwords = user->passwords;
    }
    const auto candidate = auth_password_digest(password);
    bool match = false;
    for (const auto& digest : passwords) match |= acl_digest_equal(candidate, digest);
    if (match) user_index = index;
    return match;
}

bool acl_find_user(Slice username, uint32_t& user_index) {
    std::lock_guard<std::mutex> lock(g_acl_mu);
    auto found = g_acl_names.find(std::string(username.p, username.n));
    if (found == g_acl_names.end() || !acl_slot(found->second)) return false;
    user_index = found->second;
    return true;
}

bool acl_default_nopass() {
    std::lock_guard<std::mutex> lock(g_acl_mu);
    AclUser* user = acl_slot(kAclDefaultUser);
    return user && (user->flags & AclUserNoPass);
}

const char* acl_username(uint32_t user_index) {
    // All callers consume the name before this thread's next lookup.
    // The returned bytes must survive deletion or reuse of the handle.
    thread_local std::string name;
    AclLoad guard;
    const auto* user = acl_slot(user_index);
    if (!user) return "default";
    name = user->name;
    return name.c_str();
}

void acl_set_pubsub_default(bool allchannels) {
    std::lock_guard<std::mutex> lock(g_acl_mu);
    g_acl_pubsub_default_all = allchannels;
}

bool acl_channel_allowed_any(const AclPerm& permissions, Slice channel, bool literal_pattern) {
    auto allowed = [&](const AclSelector& selector) {
        return (selector.flags & AclAllChannels) ||
               acl_channel_allowed(selector, channel, literal_pattern);
    };
    if (allowed(permissions)) return true;
    for (const AclSelector& selector : permissions.selectors)
        if (allowed(selector)) return true;
    return false;
}

__attribute__((cold, noinline)) bool acl_finish_dispatch_denial(IoLoop& loop, Client& client,
                                                                Op& op, uint32_t consumed,
                                                                AclDeniedReason denied,
                                                                uint32_t denied_arg) {
    multi_mark_queue_error(client);
    // An EXEC that is not permitted ends its transaction, as in Redis.
    if (client.multi_session()) multi_exec_refused_entry(loop, client, op.spec);
    client.advance_parse(consumed);
    // Redis counts a SORT option denial as a call of SORT (its own error reply), not a rejection.
    if (denied == AclDeniedReason::Key && (denied_arg & kAclSortOptionDenied))
        loop.self_->note_command(op.spec->id);
    else
        loop.self_->note_command_rejected(op.spec->id);
    acl_reply_denied(client, op, client.acl_user_idx(), denied, denied_arg, *loop.self_);
    loop.finish_prebuilt(&client, op);
    return true;
}

bool acl_dispatch_entry(IoLoop& loop, Client& client, Op& op, uint32_t consumed,
                        uint8_t security_flags) {
    const bool unauthenticated =
        (security_flags & Server::kSecurityAuth) && !client.authenticated();
    const bool acl_active = (security_flags & Server::kSecurityAcl) != 0;
    if (auth_arity_reply(op, *op.spec, unauthenticated)) {
        multi_mark_queue_error(client);
        client.advance_parse(consumed);
        loop.self_->note_command_rejected(op.spec->id);
        loop.finish_prebuilt(&client, op);
        return true;
    }
    if (unauthenticated && auth_dispatch_entry(loop, client, op, consumed)) {
        return true;
    }
    if (!acl_active) return false;

    const CommandSpec& spec = *op.spec;
    if (spec.flags & CmdFlags::AclExempt) return false;
    uint32_t denied_arg = UINT32_MAX;
    const AclDeniedReason denied = acl_check_permission(
        client.acl_user_idx(), spec, op.argc(), [&](uint32_t arg) { return op.arg(arg); },
        &denied_arg);
    if (denied == AclDeniedReason::None) return false;
    // Redis admits the declared keys now; BY/GET restrictions are a command
    // error inside EXEC. Its preparation already retains the caller identity.
    if (denied == AclDeniedReason::Key && (denied_arg & kAclSortOptionDenied) &&
        multi_session_active(client))
        return false;
    return acl_finish_dispatch_denial(loop, client, op, consumed, denied, denied_arg);
}

std::string acl_command_full_name(Op& op) { return acl_full_name(op); }

static const char* acl_sort_option_text(const Op& op, uint32_t denied_arg) {
    return op.arg(denied_arg & ~kAclSortOptionDenied).eq_icase("by")
               ? "ERR BY option of SORT denied due to insufficient ACL permissions."
               : "ERR GET option of SORT denied due to insufficient ACL permissions.";
}

bool acl_reply_sort_option_denied(Op& op, AclDeniedReason reason, uint32_t denied_arg) {
    if (reason != AclDeniedReason::Key || !(denied_arg & kAclSortOptionDenied)) return false;
    reply_err(op.sink(), acl_sort_option_text(op, denied_arg));
    return true;
}

AclDeniedReason acl_check_queued(uint32_t user_index, const CommandSpec& spec,
                                 const std::vector<std::string>& argv, uint32_t* denied_arg) {
    return acl_check_permission(
        user_index, spec, static_cast<uint32_t>(argv.size()),
        [&](uint32_t arg) {
            const std::string& value = argv[arg];
            return Slice(value.data(), static_cast<uint32_t>(value.size()));
        },
        denied_arg);
}

namespace {
// The live handle in a slot. A deleted user leaves none, and what its last scripts still run is
// denied. A slot is used again only when every slot has been used once.
uint32_t acl_slot_handle(uint32_t slot) {
    AclLoad guard;
    const AclUser* user = g_acl_slots[slot & kAclSlotMask].load(std::memory_order_seq_cst);
    return user ? user->index : UINT32_MAX;
}
}  // namespace

AclDeniedReason acl_check_script(uint32_t slot, const CommandSpec& spec, const Op& nested,
                                 uint32_t* denied_arg) {
    return acl_check_permission(
        acl_slot_handle(slot), spec, nested.argc(), [&](uint32_t arg) { return nested.arg(arg); },
        denied_arg);
}

std::string acl_script_denial(ThreadCtx* thread, uint32_t slot, Op& nested, AclDeniedReason reason,
                              uint32_t denied_arg) {
    if (reason == AclDeniedReason::Key && denied_arg != UINT32_MAX &&
        (denied_arg & kAclSortOptionDenied))
        return acl_sort_option_text(nested, denied_arg);
    const uint32_t handle = acl_slot_handle(slot);
    const char* name = handle == UINT32_MAX ? "" : acl_username(handle);
    const Slice username(name, static_cast<uint32_t>(std::strlen(name)));
    const std::string command = acl_full_name(nested);
    const Slice object = reason == AclDeniedReason::Command
                             ? Slice(command.data(), static_cast<uint32_t>(command.size()))
                             : nested.arg(denied_arg);
    std::string text = "ERR ACL failure in script: ";
    if (reason == AclDeniedReason::Command)
        text += "User " + std::string(name) + " has no permissions to run the '" + command +
                "' command";
    else
        text += reason == AclDeniedReason::Key ? "No permissions to access a key"
                                               : "No permissions to access a channel";
    if (!thread) return text;
    LoopSignals& signals = thread->sig();
    (reason == AclDeniedReason::Command ? signals.acl_access_denied_cmd
     : reason == AclDeniedReason::Key   ? signals.acl_access_denied_key
                                        : signals.acl_access_denied_channel)++;
    // The caller's connection belongs to another worker, so this row names no address.
    acl_log_entry(*thread, {}, reason, AclLogContext::Lua, object, username);
    return text;
}

AclLent::~AclLent() {
    if (handles_.empty()) return;
    std::lock_guard<std::mutex> lock(g_acl_mu);
    for (const uint32_t handle : handles_) acl_tombstone_user_locked(handle);
}

uint32_t AclLent::add(const std::string& name, const AclPerm& permissions) {
    AclUserImage image;
    image.name = name;
    image.perm = permissions;
    handles_.reserve(handles_.size() + 1);
    std::lock_guard<std::mutex> lock(g_acl_mu);
    const AclUser* user = acl_place_locked(std::move(image), UINT32_MAX, true);
    if (!user) throw std::bad_alloc();
    handles_.push_back(user->index);
    return user->index;
}

static const Slice kAclDefaultName("default", 7);

struct AclPlan::Ahead {
    // Who was changed, by name. Without an image: deleted. Whoever is not here is as in the
    // registry, or is nobody once ACL LOAD has named everybody.
    std::unordered_map<std::string, std::optional<AclUserImage>> users;
    bool everybody = false;
    std::optional<std::vector<AclUserImage>> file;  // what ACL SAVE will have written
    std::optional<bool> all_channels;               // what acl-pubsub-default will be
    AclUserImage self;                              // who runs the next command
    uint32_t lent = UINT32_MAX;                     // and his handle, if a script asked for one

    std::optional<AclUserImage> find(const std::string& name) const {
        if (const auto at = users.find(name); at != users.end()) return at->second;
        if (everybody) return std::nullopt;
        std::lock_guard<std::mutex> lock(g_acl_mu);
        const auto at = g_acl_names.find(name);
        const AclUser* user = at == g_acl_names.end() ? nullptr : acl_slot(at->second);
        return user ? std::optional(acl_image(*user)) : std::nullopt;
    }
    AclUserImage default_user() const { return *find("default"); }  // nobody can delete it
    void run_as(AclUserImage image) {
        self = std::move(image);
        lent = UINT32_MAX;
    }
    // The user of the connection may be gone. The rest runs as the default user then, as in Redis.
    void refresh_self() {
        auto image = find(self.name);
        run_as(image ? std::move(*image) : default_user());
    }
    void change(AclUserImage image) {
        const std::string name = image.name;
        users[name] = std::move(image);
        if (name == self.name) refresh_self();
    }
    void set_user(const Op& op) {
        if (!acl_valid_username(op.arg(2))) return;
        const std::string name(op.arg(2).sv());
        auto image = find(name);
        if (!image) {
            image = acl_new_image(name);
            if (all_channels) {
                image->perm.flags &= ~AclAllChannels;
                if (*all_channels) image->perm.flags |= AclAllChannels;
            }
        }
        std::vector<std::string> rules;
        for (uint32_t i = 3; i < op.argc(); ++i) rules.emplace_back(op.arg(i).sv());
        std::string error;
        if (acl_apply_rules(*image, rules, 0, error)) change(std::move(*image));
    }
    void delete_users(const Op& op) {
        for (uint32_t i = 2; i < op.argc(); ++i)
            if (op.arg(i) == kAclDefaultName) return;  // an error, and nobody is deleted
        for (uint32_t i = 2; i < op.argc(); ++i) users[std::string(op.arg(i).sv())] = std::nullopt;
        refresh_self();
    }
    void save() {
        std::vector<AclUserImage> all;
        for (const auto& [name, image] : users)
            if (image) all.push_back(*image);
        if (!everybody) {
            std::lock_guard<std::mutex> lock(g_acl_mu);
            for (const AclUser* user : acl_sorted_users_locked())
                if (!users.count(user->name)) all.push_back(acl_image(*user));
        }
        file = std::move(all);
    }
    void load() {
        std::vector<AclUserImage> images;
        std::string error;
        if (file)
            images = *file;
        else if (!acl_parse_file(g_acl_filename, images, error))
            return;
        users.clear();
        everybody = true;
        for (auto& image : images) users[image.name] = image;
        refresh_self();
    }
};

AclPlan::AclPlan(uint32_t user) : user_(user) {}
AclPlan::~AclPlan() = default;

AclPlan::Ahead& AclPlan::ahead() {
    if (!ahead_) {
        auto next = std::make_unique<Ahead>();
        next->self.name = acl_username(user_);
        next->refresh_self();
        ahead_ = std::move(next);
    }
    return *ahead_;
}

AclDeniedReason AclPlan::check(const CommandSpec& spec, const Op& op, uint32_t* denied_arg) {
    const auto arg = [&](uint32_t i) { return op.arg(i); };
    changes_ =
        (spec.flags & (CmdFlags::AclExempt | CmdFlags::ConfigRoute)) || arg(0).eq_icase("acl");
    if (__builtin_expect(ahead_ != nullptr, false))
        return spec.flags & CmdFlags::AclExempt
                   ? AclDeniedReason::None
                   : acl_check_rules(ahead_->self.perm, spec, op.argc(), arg, denied_arg);
    // Nobody is restricted. The permissions are shared by all workers, so counting a reader for
    // every command costs them all.
    if (!changes_ && g_acl_server && !g_acl_server->acl_active()) return AclDeniedReason::None;
    return acl_check_permission(user_, spec, op.argc(), arg, denied_arg);
}

void AclPlan::login(Slice username, Slice password) {
    if (!ahead_) {
        (void)acl_authenticate(username, password, user_);
        return;
    }
    auto image = ahead_->find(std::string(username.sv()));
    if (!image || !(image->flags & AclUserEnabled)) return;
    bool match = image->flags & AclUserNoPass;
    if (!match) {
        const auto candidate = auth_password_digest(password);
        for (const auto& digest : image->passwords) match |= acl_digest_equal(candidate, digest);
    }
    if (match) ahead_->run_as(std::move(*image));
}

void AclPlan::note(const Op& op) {
    const Slice name = op.arg(0), sub = op.argc() > 1 ? op.arg(1) : Slice{};
    if (name.eq_icase("auth")) {
        if (op.argc() == 3) return login(op.arg(1), op.arg(2));
        // It names the default user, and is an error if that one needs no password.
        const bool open =
            ahead_ ? ahead_->default_user().flags & AclUserNoPass : acl_default_nopass();
        if (op.argc() == 2 && !open) login(kAclDefaultName, op.arg(1));
    } else if (name.eq_icase("hello")) {
        HelloCall call;
        std::string error;
        if (auth_parse_hello(op, call, error) && call.has_auth) login(call.username, call.password);
    } else if (name.eq_icase("config") && sub.eq_icase("set")) {
        for (uint32_t i = 2; i + 1 < op.argc(); i += 2) {
            if (op.arg(i).eq_icase("acl-pubsub-default"))
                ahead().all_channels = op.arg(i + 1).eq_icase("allchannels");
            if (!op.arg(i).eq_icase("requirepass")) continue;
            auto image = ahead().default_user();
            acl_set_requirepass(image, op.arg(i + 1));
            ahead().change(std::move(image));
        }
    } else if (name.eq_icase("acl")) {
        if (sub.eq_icase("setuser") && op.argc() >= 3) ahead().set_user(op);
        if (sub.eq_icase("deluser") && op.argc() >= 3) ahead().delete_users(op);
        if (g_acl_filename.empty() || op.argc() != 2) return;
        if (sub.eq_icase("save")) ahead().save();
        if (sub.eq_icase("load")) ahead().load();
    }
}

std::string AclPlan::username() const { return ahead_ ? ahead_->self.name : acl_username(user_); }

uint32_t AclPlan::script_user(std::unique_ptr<AclLent>& lent) const {
    if (!ahead_) return user_;
    if (ahead_->lent == UINT32_MAX) {
        if (!lent) lent = std::make_unique<AclLent>();
        ahead_->lent = lent->add(ahead_->self.name, ahead_->self.perm);
    }
    return ahead_->lent;
}

bool acl_pubsub_channel_entry(Client& client, Op& op, bool pattern, ThreadCtx& thread) {
    const AclPerm* perm = acl_held.get(client.acl_user_idx());
    if (!perm) {
        acl_reply_denied(client, op, client.acl_user_idx(), AclDeniedReason::Channel, 1, thread);
        return false;
    }
    const uint32_t first = 1, last = acl_channel_args(*op.spec).end(op.argc());
    auto allowed = [&](const AclSelector& selector) {
        if (!acl_command_allowed(selector, *op.spec, op.argc() > 1 ? op.arg(1) : Slice{}))
            return false;
        if (selector.flags & AclAllChannels) return true;
        for (uint32_t arg = first; arg < last; arg++)
            if (!acl_channel_allowed(selector, op.arg(arg), pattern)) return false;
        return true;
    };
    if (allowed(*perm)) return true;
    for (const AclSelector& selector : perm->selectors)
        if (allowed(selector)) return true;
    acl_reply_denied(client, op, client.acl_user_idx(), AclDeniedReason::Channel, first, thread);
    return false;
}

bool acl_recheck_blocking(Client& client, Op& op, ThreadCtx& thread, bool tell) {
    if (!g_acl_server || !g_acl_server->acl_active()) return false;
    uint32_t denied_arg = UINT32_MAX;
    const AclDeniedReason denied = acl_check_permission(
        client.acl_user_idx(), *op.spec, op.argc(), [&](uint32_t arg) { return op.arg(arg); },
        &denied_arg);
    if (denied == AclDeniedReason::None) return false;
    if (!tell) return true;
    op.clear_reply();  // direct bytes and the reply code too, or the denial is a SECOND reply
    acl_reply_denied(client, op, client.acl_user_idx(), denied, denied_arg, thread);
    return true;
}

static constexpr SubcommandArity kAclSubcommands[] = {
    {"cat", 2, 3, SubcommandArityError::UnknownOrWrong},
    {"deluser", 3, -1},
    {"dryrun", 4, -1},
    {"genpass", 2, 3, SubcommandArityError::UnknownOrWrong},
    {"getuser", 3, 3},
    {"list", 2, 2},
    {"load", 2, 2},
    {"log", 2, 3, SubcommandArityError::UnknownOrWrong},
    {"save", 2, 2},
    {"setuser", 3, -1},
    {"users", 2, 2},
    {"whoami", 2, 2},
    {"help", 2, 2},
};

// A DRYRUN inspects one immutable permission image. It never dispatches the
// embedded command, touches its keys, changes the connection, or logs a denial.
void acl_dryrun(Op& op) {
    uint32_t user_index = 0;
    if (!acl_find_user(op.arg(2), user_index)) {
        std::string error = "ERR User '";
        error.append(op.arg(2).p, op.arg(2).n);
        error += "' not found";
        reply_err(op.sink(), error.c_str());
        return;
    }
    const CommandSpec* spec = command_lookup(op.arg(3));
    const CommandMetadata* metadata = command_metadata_resolve(op, 3);
    if (!spec || !metadata) {
        std::string error = "ERR Command '";
        error.append(op.arg(3).p, op.arg(3).n);
        error += "' not found";
        reply_err(op.sink(), error.c_str());
        return;
    }
    const Slice name = command_metadata_name(*metadata);
    if (!command_metadata_arity_ok(*metadata, op.argc() - 3)) {
        std::string error = "ERR wrong number of arguments for '";
        error.append(name.p, name.n);
        error += "' command";
        reply_err(op.sink(), error.c_str());
        return;
    }
    const AclRead read(user_index);
    const AclPerm* perm = read.permissions;
    AclDeniedReason reason = AclDeniedReason::Command;
    uint32_t denied_arg = 3;
    std::vector<CommandKeyMetadata> keys;
    (void)command_metadata_collect_keys(op, 3, *metadata, keys);
    const AclChannelArgs channels = acl_channel_args(*spec);
    auto check = [&](const AclSelector& selector) {
        if (!(spec->flags & CmdFlags::AclExempt) &&
            !acl_command_granted(selector, *spec, op.argc() > 4 ? op.arg(4) : Slice{}))
            return false;
        auto denied = [&](AclDeniedReason why, uint32_t argument) {
            if (why > reason || (why == reason && argument > denied_arg)) {
                reason = why;
                denied_arg = argument;
            }
            return false;
        };
        if (!(selector.flags & AclAllKeys))
            for (const auto& key : keys)
                if (!acl_pattern_allowed(selector, op.arg(key.argument)))
                    return denied(AclDeniedReason::Key, key.argument);
        if (channels.named && !(selector.flags & AclAllChannels)) {
            const uint32_t end = 3 + channels.end(op.argc() - 3);
            for (uint32_t arg = 4; arg < end; arg++)
                if (!acl_channel_allowed(selector, op.arg(arg), channels.pattern))
                    return denied(AclDeniedReason::Channel, arg);
        }
        return true;
    };
    bool allowed = perm && check(*perm);
    if (perm && !allowed)
        for (const auto& selector : perm->selectors)
            if (check(selector)) {
                allowed = true;
                break;
            }
    if (allowed) {
        reply_ok(op.sink());
        return;
    }
    std::string error = "User ";
    error.append(op.arg(2).p, op.arg(2).n);
    error += reason == AclDeniedReason::Command ? " has no permissions to run the '"
                                                : " has no permissions to access the '";
    const Slice object = reason == AclDeniedReason::Command ? name : op.arg(denied_arg);
    error.append(object.p, object.n);
    error += reason == AclDeniedReason::Command ? "' command"
             : reason == AclDeniedReason::Key   ? "' key"
                                                : "' channel";
    reply_bulk(op.sink(), Slice(error.data(), error.size()));
}

void acl_command_entry(IoLoop& loop, Client& client, Op& op) {
    loop.acl_caller_ = &client;
    acl_command_run(loop, client, op);
    loop.acl_caller_ = nullptr;
    // Its own user is gone, or a channel it listens to: the reply leaves, then the connection
    // closes. Marked last, because a closing connection begins no fence and would not wait for the
    // commands that others had under way.
    if (std::exchange(loop.acl_caller_ended_, false)) {
        command_client_closing(&client);
        client.mark_closing();
        loop.mark_active(&client);
    }
}

void acl_command_run(IoLoop& loop, Client& client, Op& op) {
    if (auth_arity_reply(op, *op.spec, false)) return;
    if (!command_validate_subcommand(op, "ACL", kAclSubcommands,
                                     sizeof(kAclSubcommands) / sizeof(kAclSubcommands[0])))
        return;
    const Slice sub = op.arg(1);
    if (sub.eq_icase("dryrun")) {
        acl_dryrun(op);
        return;
    }
    if (sub.eq_icase("cat") && (op.argc() == 2 || op.argc() == 3)) {
        acl_reply_category(op);
        return;
    }
    if (sub.eq_icase("setuser") && op.argc() >= 3) {
        if (!acl_valid_username(op.arg(2))) {
            reply_err(op.sink(), "ERR Usernames can't contain spaces or null characters");
            return;
        }
        std::lock_guard<std::mutex> lock(g_acl_mu);
        const std::string name(op.arg(2).p, op.arg(2).n);
        auto found = g_acl_names.find(name);
        AclUser* user = found == g_acl_names.end() ? nullptr : acl_slot(found->second);
        AclUserImage image = user ? acl_image(*user) : acl_new_image(name);
        std::vector<std::string> rules;
        rules.reserve(op.argc() - 3);
        for (uint32_t arg = 3; arg < op.argc(); arg++) {
            const Slice rule = op.arg(arg);
            rules.emplace_back(rule.p, rule.n);
        }
        std::string error, failed;
        if (!acl_apply_rules(image, rules, 0, error, &failed)) {
            std::string message = "ERR ";
            if (error.rfind("Unmatched parenthesis", 0) == 0)
                message += error;
            else {
                // Redis formats the modifier with %s: a NUL ends the modifier, not the reply.
                message += "Error in ACL SETUSER modifier '";
                message += failed.c_str();
                message += "': " + error;
            }
            reply_err(op.sink(), message.c_str());
            return;
        }
        if (user ? !acl_publish_image_locked(user, std::move(image))
                 : !acl_create_locked(std::move(image))) {
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
        if (user)
            acl_broadcast_user_change(loop, user->index, user->perm.load(std::memory_order_acquire),
                                      false);
        acl_refresh_security_locked();
        reply_ok(op.sink());
        // Connections may have lost rights. The OK leaves when what they had under way has taken
        // effect. A new user has no connections.
        if (user) loop.climon_fence_begin(client, op);
        return;
    }
    if (sub.eq_icase("getuser") && op.argc() == 3) {
        std::lock_guard<std::mutex> lock(g_acl_mu);
        auto found = g_acl_names.find(std::string(op.arg(2).p, op.arg(2).n));
        if (found == g_acl_names.end()) {
            reply_null(op.sink(), op.resp3());
            return;
        }
        AclUser* user = acl_slot(found->second);
        const AclUserImage image = acl_image(*user);
        auto sink = op.sink();
        reply_map_header(sink, 6, op.resp3());
        reply_bulk(sink, Slice("flags", 5));
        uint32_t nflags = !!(image.flags & AclUserEnabled) + !!(image.flags & AclUserDisabled) +
                          !!(image.flags & AclUserNoPass) + !!(image.flags & AclUserSanitize) +
                          !!(image.flags & AclUserSkipSanitize);
        reply_set_header(sink, nflags, op.resp3());
        if (image.flags & AclUserEnabled) reply_bulk(sink, Slice("on", 2));
        if (image.flags & AclUserDisabled) reply_bulk(sink, Slice("off", 3));
        if (image.flags & AclUserNoPass) reply_bulk(sink, Slice("nopass", 6));
        if (image.flags & AclUserSkipSanitize) reply_bulk(sink, Slice("skip-sanitize-payload", 21));
        if (image.flags & AclUserSanitize) reply_bulk(sink, Slice("sanitize-payload", 16));
        reply_bulk(sink, Slice("passwords", 9));
        reply_array_header(sink, image.passwords.size());
        for (const auto& password : image.passwords) {
            const std::string text = acl_hex_hash(password);
            reply_bulk(sink, Slice(text.data(), text.size()));
        }
        reply_bulk(sink, Slice("commands", 8));
        const std::string commands = acl_describe_commands(image.perm);
        reply_bulk(sink, Slice(commands.data(), commands.size()));
        reply_bulk(sink, Slice("keys", 4));
        const std::string keys = acl_join_patterns(image.perm, false);
        reply_bulk(sink, Slice(keys.data(), keys.size()));
        reply_bulk(sink, Slice("channels", 8));
        const std::string channels = acl_getuser_channels(image.perm);
        reply_bulk(sink, Slice(channels.data(), channels.size()));
        reply_bulk(sink, Slice("selectors", 9));
        reply_array_header(sink, image.perm.selectors.size());
        for (const AclSelector& selector : image.perm.selectors) {
            reply_map_header(sink, 3, op.resp3());
            reply_bulk(sink, Slice("commands", 8));
            const std::string selector_commands = acl_describe_commands(selector);
            reply_bulk(sink, Slice(selector_commands.data(), selector_commands.size()));
            reply_bulk(sink, Slice("keys", 4));
            const std::string selector_keys = acl_join_patterns(selector, false);
            reply_bulk(sink, Slice(selector_keys.data(), selector_keys.size()));
            reply_bulk(sink, Slice("channels", 8));
            const std::string selector_channels = acl_getuser_channels(selector);
            reply_bulk(sink, Slice(selector_channels.data(), selector_channels.size()));
        }
        return;
    }
    if ((sub.eq_icase("users") || sub.eq_icase("list")) && op.argc() == 2) {
        std::lock_guard<std::mutex> lock(g_acl_mu);
        const auto users = acl_sorted_users_locked();
        reply_array_header(op.sink(), users.size());
        for (AclUser* user : users) {
            std::string text;
            if (sub.eq_icase("list"))
                text = "user " + user->name + " " + acl_describe_image(acl_image(*user));
            else
                text = user->name;
            reply_bulk(op.sink(), Slice(text.data(), text.size()));
        }
        return;
    }
    if (sub.eq_icase("whoami") && op.argc() == 2) {
        const char* name = acl_username(client.acl_user_idx());
        reply_bulk(op.sink(), Slice(name, std::strlen(name)));
        return;
    }
    if (sub.eq_icase("deluser") && op.argc() >= 3) {
        for (uint32_t arg = 2; arg < op.argc(); arg++)
            if (op.arg(arg) == Slice("default", 7)) {
                reply_err(op.sink(), "ERR The 'default' user cannot be removed");
                return;
            }
        std::lock_guard<std::mutex> lock(g_acl_mu);
        long long deleted = 0;
        for (uint32_t arg = 2; arg < op.argc(); arg++) {
            auto found = g_acl_names.find(std::string(op.arg(arg).p, op.arg(arg).n));
            if (found == g_acl_names.end()) continue;
            acl_broadcast_user_change(loop, found->second, nullptr, true);
            acl_tombstone_user_locked(found->second);
            g_acl_names.erase(found);
            g_acl_live_users--;
            deleted++;
        }
        acl_refresh_security_locked();
        reply_int(op.sink(), deleted);
        if (deleted) loop.climon_fence_begin(client, op);  // as for SETUSER
        return;
    }
    if (sub.eq_icase("log") && (op.argc() == 2 || op.argc() == 3)) {
        acl_reply_log(op);
        return;
    }
    if ((sub.eq_icase("load") || sub.eq_icase("save")) && g_acl_filename.empty()) {
        reply_err(op.sink(), kAclNoFileError);
        return;
    }
    if (sub.eq_icase("load") && op.argc() == 2) {
        std::vector<AclUserImage> images;
        std::string error;
        if (!acl_parse_file(g_acl_filename, images, error)) {
            // Redis addReplyError supplies ERR for unprefixed ACL-file diagnostics.
            error.insert(0, "ERR ");
            reply_err(op.sink(), error.c_str());
            return;
        }
        std::lock_guard<std::mutex> lock(g_acl_mu);
        if (!acl_commit_images_locked(images, &loop)) {
            reply_err(op.sink(), "ERR out of memory");
        } else {
            reply_ok(op.sink());
            loop.climon_fence_begin(client, op);  // as for SETUSER
        }
        return;
    }
    if (sub.eq_icase("save") && op.argc() == 2) {
        std::lock_guard<std::mutex> lock(g_acl_mu);
        if (acl_save_file_locked())
            reply_ok(op.sink());
        else
            reply_err(
                op.sink(),
                "ERR There was an error trying to save the ACLs. Please check the server logs for more information");
        return;
    }
    if (sub.eq_icase("genpass") && (op.argc() == 2 || op.argc() == 3)) {
        uint64_t bits = 256;
        if (op.argc() == 3) {
            int64_t requested = 0;
            if (!acl_parse_log_count(op.arg(2), requested)) {
                reply_err(op.sink(), "ERR value is not an integer or out of range");
                return;
            }
            bits = requested < 0 ? 0 : static_cast<uint64_t>(requested);
        }
        if (!bits || bits > 4096) {
            reply_err(
                op.sink(),
                "ERR ACL GENPASS argument must be the number of bits for the output password, a positive number up to 4096");
            return;
        }
        const size_t chars = (bits + 3) / 4;
        std::string random(chars, '0');
        if (::getrandom(random.data(), random.size(), 0) != static_cast<ssize_t>(random.size())) {
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
        static constexpr char hex[] = "0123456789abcdef";
        for (char& byte : random) byte = hex[static_cast<unsigned char>(byte) & 15];
        reply_bulk(op.sink(), Slice(random.data(), random.size()));
        return;
    }
    if (sub.eq_icase("help") && op.argc() == 2) {
        static constexpr const char* help[] = {
            "ACL <subcommand> [<arg> [value] [opt] ...]. Subcommands are:",
            "CAT [<category>]",
            "    List all commands that belong to <category>, or all command categories",
            "    when no category is specified.",
            "DELUSER <username> [<username> ...]",
            "    Delete a list of users.",
            "DRYRUN <username> <command> [<arg> ...]",
            "    Returns whether the user can execute the given command without executing the command.",
            "GETUSER <username>",
            "    Get the user's details.",
            "GENPASS [<bits>]",
            "    Generate a secure 256-bit user password. The optional `bits` argument can",
            "    be used to specify a different size.",
            "LIST",
            "    Show users details in config file format.",
            "LOAD",
            "    Reload users from the ACL file.",
            "LOG [<count> | RESET]",
            "    Show the ACL log entries.",
            "SAVE",
            "    Save the current config to the ACL file.",
            "SETUSER <username> <attribute> [<attribute> ...]",
            "    Create or modify a user with the specified attributes.",
            "USERS",
            "    List all the registered usernames.",
            "WHOAMI",
            "    Return the current connection username.",
            "HELP",
            "    Print this help."};
        reply_array_header(op.sink(), sizeof(help) / sizeof(help[0]));
        for (const char* line : help) reply_simple(op.sink(), line);
        return;
    }
    reply_err(op.sink(),
              "ERR Unknown subcommand or wrong number of arguments for 'acl'. Try ACL HELP.");
}

void cmd_acl(Shard&, Op& op) {
    // ACL is executed only by acl_command_entry, which has the owning IO/client context.
    reply_err(op.sink(), "ERR ACL is not supported in this execution context");
}

}  // namespace tomo
