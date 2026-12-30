// K.P4. Exercise the actual versioned readers without a server.
#include "src/cmd/serialize.cc"

int main() {
    using namespace tomo;
    unsigned cases = 0;
    using Bytes = std::vector<uint8_t>;
    auto verify = [&](Bytes encoded, auto accept, std::initializer_list<size_t> counts) {
        auto read = [&](size_t size) {
            ++cases;
            Reader r(encoded.data(), size);
            Bytes out;
            return accept(r, out);
        };
        if (!read(encoded.size())) { std::fprintf(stderr, "rejected valid %zu\n", encoded.size()); std::abort(); }
        for (size_t i = 0; i < encoded.size(); ++i)
            if (read(i)) { std::fprintf(stderr, "accepted %zu of %zu\n", i, encoded.size()); std::abort(); }
        for (auto offset : counts) {
            ++encoded[offset];
            if (read(encoded.size())) { std::fprintf(stderr, "accepted count at %zu of %zu\n", offset, encoded.size()); std::abort(); }
            --encoded[offset];
        }
    };
    for (auto type : {kRdbStream, kRdbStream2, kRdbStream3}) {
        Bytes b(type >= kRdbStream2 ? 9 : 4);
        auto groups = b.size();
        b.insert(b.end(), {1, 0, 0, 0}); // One group, empty name, ID 0-0
        if (type >= kRdbStream2) b.push_back(0);
        auto pel = b.size();
        b.push_back(1);
        b.resize(b.size() + 25); // pending ID, time and delivery count
        auto consumers = b.size();
        b.insert(b.end(), {1, 0});
        b.resize(b.size() + (type >= kRdbStream3 ? 16 : 8));
        auto pending = b.size();
        b.push_back(1);
        b.resize(b.size() + 16);
        verify(b, [=](Reader& r, Bytes& o) { return decode_stream(r, type, o); },
               {0, groups, pel, consumers, pending});
    }
    Bytes native(64);
    native[0] = 2;
    native[60] = 1;
    native.resize(64 + 21 + 8);
    native[64 + 17] = 1;
    native.push_back(1); // groups
    native.resize(93 + 4 + 36 + 20 + 36);
    native[93 + 32] = 1; // consumers
    native[93 + 36 + 20] = 1; // pending
    verify(native, encode_stream, {60, 81, 93, 125, 149});
    for (bool binary : {false,true}) {
        Bytes b(binary ? 9 : 2);
        if (!binary) b[1] = 254;
        auto decode = binary ? decode_binary_zset : decode_legacy_zset;
        verify(b, [=](Reader& r, Bytes& o) { return decode(r, 1, o); }, {});
        Reader r(b.data(), b.size());
        Bytes o;
        ++cases;
        if (decode(r, 2, o)) std::abort();
    }
    std::printf("K.P4 passed %u checks\n", cases);
}
