#pragma once
#include "../base/slice.h"
#include <string>
#include <new>
#include <utility>
namespace tomo {
// A lookup borrows immutable bytes and the routing hash. Map insertion copies
// the encoded identity, so no owner queue depends on a particular claimant's life.
class TxnKeyName {
    std::string owned_;
    Slice bytes_;
    uint64_t hash_ = 0;
    bool whole_ = true;
    void bind_owned() {
        whole_ = owned_.empty();
        bytes_ = whole_ ? Slice{} : Slice(owned_.data() + 1, owned_.size() - 1,
                                          static_cast<uint8_t>(owned_[0]));
    }
public:
    static uint64_t hash_slice(Slice);
    TxnKeyName() = default;
    TxnKeyName(const std::string& encoded) : owned_(encoded) {
        bind_owned(); hash_ = whole_ ? 0 : hash_slice(bytes_);
    }
    TxnKeyName(std::string&& encoded) : owned_(std::move(encoded)) {
        bind_owned(); hash_ = whole_ ? 0 : hash_slice(bytes_);
    }
    TxnKeyName(const char* encoded) : TxnKeyName(std::string(encoded)) {}
    static TxnKeyName borrowed(Slice key, uint64_t hash) {
        TxnKeyName result;
        result.bytes_ = key; result.hash_ = hash; result.whole_ = false;
        return result;
    }
    TxnKeyName(const TxnKeyName& other) : owned_(other.encoded()), hash_(other.hash_) {
        bind_owned();
    }
    TxnKeyName(TxnKeyName&& other) noexcept
        : owned_(std::move(other.owned_)), bytes_(other.bytes_), hash_(other.hash_), whole_(other.whole_) {
        if (!owned_.empty()) bind_owned();
    }
    TxnKeyName& operator=(TxnKeyName other) noexcept {
        this->~TxnKeyName(); new (this) TxnKeyName(std::move(other)); return *this;
    }
    bool empty() const { return whole_; }
    size_t size() const { return whole_ ? 0 : bytes_.n + 1; }
    char operator[](size_t i) const { return i ? bytes_.p[i - 1] : static_cast<char>(bytes_.ns); }
    Slice slice() const { return bytes_; }
    uint64_t hash() const { return hash_; }
    std::string encoded() const {
        if (whole_) return {};
        std::string result(1, static_cast<char>(bytes_.ns));
        result.append(bytes_.p, bytes_.n); return result;
    }
    // Only owner map entries expose this: their copy constructor owns encoding.
    const std::string& owned_encoding() const { return owned_; }
    operator std::string() const { return encoded(); } // cold WATCH surfaces and fixtures
    bool operator==(const TxnKeyName& other) const {
        return whole_ == other.whole_ && (whole_ ||
            (bytes_.ns == other.bytes_.ns && bytes_ == other.bytes_));
    }
};
struct TxnKeyHash {
    size_t operator()(const TxnKeyName& key) const noexcept { return key.hash(); }
};
}
