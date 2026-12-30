// Many short histories of random commands on a few keys, each checked against the guarantees: see docs/CORRECTNESS.md.
//
//   hunt HOST PORT [--rules redis|strict|default] [--seconds N] [--histories N] [--seed N] [--out DIR] [--mix a,b] [--kinds a,b]
//        [--hooks] [--side handoff,bgsave,rewrite,oom,pause,log,kill,grow,shrink,client] [--small] [--cache] [--single] [--keep-going] [--no-shrink]
//        [--big]                        long pipelines on many connections: only whether every command gets its reply
//        [--late-ms N]                  no reply may be so late without the machine's fault (class Machine); 0: not asked
//        [--witness FILE]               when a server of a few lines was late as well: then the machine is at fault
//        [--look COMMAND]               for the shell, once, while a reply is as late as that: a debugger on the server
//   hunt HOST PORT --replay FILE [--tries N] [--rules ...]     the program of FILE again, until it fails or N times;
//        [--shrink SECONDS]             then smaller ones that fail as well
//   hunt check redis|strict|default FILE...                    judges histories that were written before; needs no server
//   hunt witness FILE N                                        N servers of a few lines, until the program is ended
//
// One thread drives all connections of a history and reads one clock, so "answered before sent" is certain.
#include "lag.h"
#include "program.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cstddef>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <iterator>
#include <optional>
#include <set>
#include <thread>
#include <utility>

using namespace history;

namespace {

long long now_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1'000'000'000LL + t.tv_nsec;
}

std::string encode(const std::vector<std::string>& args) {
    std::string out = "*" + std::to_string(args.size()) + "\r\n";
    for (const auto& a : args) out += "$" + std::to_string(a.size()) + "\r\n" + a + "\r\n";
    return out;
}

// One reply from the bytes at `at`; false: it is not complete yet.
bool parse(const std::string& in, size_t& at, Reply& r) {
    const size_t end = in.find("\r\n", at);
    if (end == std::string::npos) return false;
    const char kind = in[at];
    const std::string line = in.substr(at + 1, end - at - 1);
    size_t next = end + 2;
    switch (kind) {
        case '+': r = status(line); break;
        case '-': r = error(line); break;
        case ':': r = integer(std::atoll(line.c_str())); break;
        case '$': {
            const long long n = std::atoll(line.c_str());
            if (n < 0) { r = nil(); break; }
            if (in.size() < next + n + 2) return false;
            r = bulk(in.substr(next, n));
            next += n + 2;
            break;
        }
        case '_': r = nil(); break;
        case '#': r = integer(line == "t"); break;
        case ',': r = bulk(line); break;
        case '*': case '~': case '%': case '>': { // RESP3 has sets, maps (as many pairs) and pushes besides
            const long long n = std::atoll(line.c_str()) * (kind == '%' ? 2 : 1);
            if (n < 0) { r = nil(); break; }
            r = array({});
            if (kind == '>') r.kind = kind;
            for (long long i = 0; i < n; i++) {
                r.items.emplace_back();
                if (!parse(in, next, r.items.back())) return false;
            }
            break;
        }
        default:
            fprintf(stderr, "no reply starts with byte %d\n", kind);
            exit(2);
    }
    at = next;
    return true;
}

bool patient = false; // the server may be down for a moment
// What to say when the server goes away in the middle of a history.
std::function<void()> last_words = [] {};

class Connection {
public:
    int fd = -1;
    std::string in;

    Connection(const std::string& host, int port) {
        to_.sin_family = AF_INET;
        to_.sin_port = htons(static_cast<uint16_t>(port));
        inet_pton(AF_INET, host.c_str(), &to_.sin_addr);
        if (!open() && patient) again();
        else if (closed) {
            fprintf(stderr, "no server at %s:%d\n", host.c_str(), port);
            exit(3);
        }
    }
    // Once more, after the server was killed: waits until it runs and has read its log.
    void again() {
        const bool closing = std::exchange(may_close, true); // a server that starts tries its port first
        for (int i = 0; i < 20'000; i++, usleep(3'000)) {
            if (!open()) continue;
            send_all(encode({"PING"}));
            for (const long long end = now_ns() + 5'000'000'000LL; now_ns() < end && !closed && in.find("\r\n") == std::string::npos;) {
                pollfd p{fd, POLLIN, 0};
                poll(&p, 1, 100);
                if (p.revents) receive();
            }
            if (in == "+PONG\r\n") {
                in.clear();
                may_close = closing;
                return;
            }
        }
        fprintf(stderr, "the server has not come back\n");
        exit(3);
    }
    Connection(const Connection&) = delete;
    ~Connection() { close(fd); }

    void send_all(const std::string& bytes) {
        for (size_t at = 0; at < bytes.size();) {
            const ssize_t n = ::send(fd, bytes.data() + at, bytes.size() - at, MSG_NOSIGNAL);
            if (n > 0) { at += n; continue; }
            if (errno != EAGAIN && errno != EINTR) {
                if (!may_close) gone();
                closed = true;
                return;
            }
            pollfd p{fd, POLLOUT, 0};
            poll(&p, 1, 100);
        }
    }
    // What has come; false: nothing.
    bool receive() {
        static char buffer[1 << 20];
        const ssize_t n = recv(fd, buffer, sizeof buffer, 0);
        if (n > 0) { in.append(buffer, n); return true; }
        if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
            if (!may_close) gone();
            closed = true;
        }
        return false;
    }
    // What a client with CLIENT TRACKING may still believe: its replies, without those whose keys were invalidated since.
    struct Kept { Command command; Reply reply; };
    bool tracks = false;
    std::vector<Kept> kept;
    std::vector<Reply> pushed; // came while something else was waited for
    int database = 0;                       // that was selected last
    long long id = 0;                       // of the server, for CLIENT KILL
    bool may_close = false, closed = false; // somebody kills connections
    Reply ask(const std::vector<std::string>& args, int timeout_ms = 60000) {
        send_all(encode(args));
        return wait(timeout_ms);
    }
    Reply wait(int timeout_ms = 60000) {
        Reply r;
        size_t at = 0;
        const long long end = now_ns() + timeout_ms * 1'000'000LL;
        while (!parse(in, at, r) || r.kind == '>') {
            if (r.kind == '>') {
                pushed.push_back(std::move(r));
                in.erase(0, at), at = 0, r = {};
                continue;
            }
            if (closed) return r;
            if (now_ns() > end) {
                fprintf(stderr, "no reply for %d ms\n", timeout_ms);
                exit(4);
            }
            pollfd p{fd, POLLIN, 0};
            poll(&p, 1, 100);
            if (p.revents) receive();
            at = 0;
        }
        in.erase(0, at);
        return r;
    }

private:
    sockaddr_in to_{};

    bool open() {
        if (fd >= 0) close(fd);
        fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        in.clear();
        database = 0;
        closed = true;
        if (connect(fd, reinterpret_cast<sockaddr*>(&to_), sizeof to_) != 0) return false;
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        fcntl(fd, F_SETFL, O_NONBLOCK);
        closed = false;
        return true;
    }
    [[noreturn]] void gone() {
        printf("the server closed a connection\n");
        last_words();
        exit(5);
    }
};

// Two hunts on one server would find each other's keys. The name is free again when the process ends.
void alone(int port) {
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un name{};
    name.sun_family = AF_UNIX;
    const int n = snprintf(name.sun_path + 1, sizeof name.sun_path - 1, "history-hunt-%d", port);
    if (bind(fd, reinterpret_cast<sockaddr*>(&name), static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + n)) == 0) return;
    fprintf(stderr, "another hunt uses the server on port %d\n", port);
    exit(6);
}

// Replies come late for two reasons. The machine has other things to do: a thread of the server, or this one, could run and has no
// CPU. The kernel counts that time (schedstat). Whatever is left belongs to the server: usually somebody sleeps who should have been
// told, until a timer brings him back. (The server has to run on this machine.)
//
// On a CPU with much to do, what goes over the loopback is delivered by a thread of the kernel, ksoftirqd, and that one stands in line
// like everybody else. A question passes one such line and its answer another, so the two longest count.
//
// And a thread that needs a page of its program which is not in memory sleeps until the disk has brought it. The kernel says how often
// that was (major faults), not how long it took: a silence with such a page in it says nothing about the server.
//
// What no account shows, a witness tells (below).
class Machine {
public:
    explicit Machine(long long pid) : tasks_{"/proc/" + std::to_string(pid) + "/task", "/proc/self/task"} {
        std::set<std::string> wanted;
        for (const std::string& who : {std::to_string(pid), std::string("self")})
            for (const int cpu : allowed("/proc/" + who + "/status")) wanted.insert("ksoftirqd/" + std::to_string(cpu));
        std::error_code gone;
        for (const auto& process : std::filesystem::directory_iterator("/proc", gone)) {
            std::ifstream in(process.path() / "comm");
            if (std::string name; std::getline(in, name) && wanted.contains(name)) network_.push_back(process.path());
        }
    }
    struct Lines {
        std::map<std::string, long long> threads, network;  // by thread: how long it has stood in line for a CPU so far, ns
        long long pages = 0;                                // that these threads have waited for the disk to bring
    };
    // No threads: such a server is not to be seen here.
    Lines now() const {
        Lines out;
        for (const auto& tasks : tasks_) {
            std::error_code gone;
            for (const auto& task : std::filesystem::directory_iterator(tasks, gone)) {
                note(out.threads, task.path());
                out.pages += pages(task.path());
            }
            if (gone) return {};
        }
        for (const auto& thread : network_) note(out.network, thread);
        return out;
    }
    // What the machine has taken since then, ns. Nothing: nobody knows.
    std::optional<long long> taken(const Lines& then) const {
        const Lines last = now();
        if (last.pages != then.pages) return {};
        const auto since = [](const auto& before, const auto& entry) {
            const auto at = before.find(entry.first);
            return entry.second - (at == before.end() ? 0 : at->second);
        };
        long long all = 0, longest = 0, second = 0;
        for (const auto& entry : last.threads) all += since(then.threads, entry);
        for (const auto& entry : last.network)
            if (const long long stood = since(then.network, entry); stood > longest) second = std::exchange(longest, stood);
            else second = std::max(second, stood);
        return all + longest + second;
    }

    // What each thread of the server is doing: running or asleep, on which CPU, where in the kernel, how long it has run and stood in
    // line for a CPU so far.
    std::string threads() const {
        std::string out;
        std::error_code gone;
        for (const auto& task : std::filesystem::directory_iterator(tasks_[0], gone)) {
            const auto line = [&](const char* name) {
                std::ifstream in(task.path() / name);
                std::string got;
                std::getline(in, got);
                return got;
            };
            const std::string stat = line("stat");
            std::istringstream rest(stat.substr(std::min(stat.size(), stat.rfind(')') + 1)));
            const std::vector<std::string> field{std::istream_iterator<std::string>(rest), {}};
            long long ran = 0, stood = 0;
            std::istringstream(line("schedstat")) >> ran >> stood;
            if (field.size() < 37) continue;
            out += "      " + task.path().filename().string() + " " + line("comm") + ": " + field[0] + " cpu " + field[36] + " in " + line("wchan") +
                   ", ran " + std::to_string(ran / 1000) + " us, in line " + std::to_string(stood / 1000) + " us, own " + field[11] +
                   "0 ms, kernel " + field[12] + "0 ms, faults " + field[7] + "\n";
        }
        return out;
    }

private:
    static void note(std::map<std::string, long long>& out, const std::filesystem::path& thread) {
        std::ifstream in(thread / "schedstat");
        if (long long ran = 0, stood = 0; in >> ran >> stood) out[thread.filename()] = stood;
    }
    static long long pages(const std::filesystem::path& thread) {
        std::ifstream in(thread / "stat");
        std::string line;
        std::getline(in, line);
        std::istringstream rest(line.substr(std::min(line.size(), line.rfind(')') + 1))); // the name before it may hold anything
        std::string field;
        for (int i = 0; i < 9; i++) rest >> field;                                         // state .. cminflt
        long long major = 0;
        rest >> major;
        return major;
    }
    static std::vector<int> allowed(const std::string& status) {
        std::vector<int> out;
        std::ifstream in(status);
        for (std::string line; std::getline(in, line);) {
            if (!line.starts_with("Cpus_allowed_list:")) continue;
            std::istringstream parts(line.substr(line.find(':') + 1));
            for (std::string part; std::getline(parts, part, ',');) {
                int low = 0, high = 0;
                const int n = std::sscanf(part.c_str(), "%d-%d", &low, &high);
                for (int cpu = low; n > 0 && cpu <= (n == 2 ? high : low); cpu++) out.push_back(cpu);
            }
        }
        return out;
    }
    std::vector<std::string> tasks_;
    std::vector<std::filesystem::path> network_;
};

// Servers of a few lines: one thread sends some bytes, another sends them back. When that takes long although neither of the two stood
// in line, the machine is at fault, and the server under test has no part in it. For instance: many processes end at once and give their
// memory back. Until that is done, whoever needs a page waits in the kernel, for up to 0.3 s, and who is to be woken on such a CPU
// sleeps on. FILE gets when each of these times began and ended, ns.
constexpr long long kWitnessLate = 5'000'000; // beside many busy servers it is 0.5 ms
constexpr size_t kWitnessBytes = 32 << 10;    // so that it needs pages, as they do
int witness(const char* file, int pairs) {
    const int out = open(file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (out < 0) return perror(file), 2;
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    const auto stood = [](int account) {  // in line for a CPU so far, ns
        char text[96] = {};
        long long ran = 0, line = 0;
        if (pread(account, text, sizeof text - 1, 0) > 0) sscanf(text, "%lld %lld", &ran, &line);
        return line;
    };
    std::vector<std::thread> threads;
    for (int i = 0; i < pairs; i++) {
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof at;
        const int door = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), asker = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1;
        if (bind(door, reinterpret_cast<sockaddr*>(&at), size) || listen(door, 1) || getsockname(door, reinterpret_cast<sockaddr*>(&at), &size) ||
            connect(asker, reinterpret_cast<sockaddr*>(&at), size)) return perror("witness"), 2;
        const int answerer = accept4(door, nullptr, nullptr, SOCK_CLOEXEC);
        close(door);
        for (const int fd : {asker, answerer}) setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        std::promise<int> account;
        auto its = account.get_future();
        threads.emplace_back([answerer, account = std::move(account)]() mutable {
            account.set_value(open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC));
            std::vector<char> bytes(kWitnessBytes);
            for (ssize_t n; (n = recv(answerer, bytes.data(), bytes.size(), 0)) > 0 && send(answerer, bytes.data(), n, MSG_NOSIGNAL) == n;) {}
        });
        threads.emplace_back([=, other = its.get()] {
            const int own = open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC);
            for (std::vector<char> bytes(kWitnessBytes);; usleep(500)) {
                const long long line = stood(own) + stood(other), asked = now_ns();
                const ssize_t all = kWitnessBytes;
                if (send(asker, bytes.data(), all, MSG_NOSIGNAL) != all || recv(asker, bytes.data(), all, MSG_WAITALL) != all) return;
                const long long answered = now_ns();
                if (answered - asked < kWitnessLate || answered - asked - (stood(own) + stood(other) - line) < kWitnessLate) continue;
                dprintf(out, "%lld %lld\n", asked, answered);
            }
        });
    }
    for (auto& t : threads) t.join();
    return 0;
}
// Such a time hits one here and another there. So whatever is within a second of ours counts.
bool witness_late(const std::string& file, long long from, long long until) {
    if (file.empty()) return false;
    if (const long long left = until + 1'100'000'000 - now_ns(); left > 0) usleep(static_cast<useconds_t>(left / 1000));
    std::ifstream in(file);
    for (long long began, ended; in >> began >> ended;)
        if (began < until + 1'000'000'000 && ended > from - 1'000'000'000) return true;
    return false;
}

struct Options {
    std::string host;
    int port = 0;
    std::string rules = "default";
    double seconds = 10;
    long long histories = LLONG_MAX;
    uint64_t seed = 1;
    std::string out = ".";
    std::string replay;
    int tries = 20000;
    double smaller = 0; // seconds to look for a smaller program than the one of --replay
    int timeout_ms = 15000;
    int stall_ms = 2000; // nobody gets a reply for so long, and then they do: somebody was waiting for a clock
    int late_ms = 20;    // the same, without the time that the machine has taken
    std::string witness; // the file of `hunt witness`
    std::string look;    // a command for the shell, once, while a reply is late: a debugger, say
    int connections = 10;
    bool keep_going = false, shrink = true, verbose = false;
    std::string names = "h"; // how the names of the keys begin
    bool durable = false;    // somebody kills the server and starts it again on its log: what it holds then has to fit too
    bool alone = false;      // and no other hunt is on that server: histories of whole databases are possible
    bool small = false;      // collections change their encoding at two or three elements
    bool cache = false;      // every second client keeps what it reads, with CLIENT TRACKING, and nothing old may stay there
    std::string reader;      // "PORT COMMAND...": a server that is started on the file of each BGSAVE; the file has to hold one moment
    Shape shape;
};

class Driver {
public:
    int crashes = 0;     // histories in which the server was killed
    long long moved = 0; // connections that went to another worker
    long long kept = 0;  // replies that tracking clients still held at the end of a history
    std::string stale;   // what was wrong with one of them
    long long files = 0, scheduled = 0; // files of a BGSAVE that were read, and how many of these saves had to wait
    long long latest = 0; // of all histories: how late a reply was without the machine, ns
    long long unknown = 0;   // so many long silences do not count, because somebody waited for the disk in them
    long long witnessed = 0; // and so many, because a server of a few lines was late as well

    explicit Driver(const Options& o) : o_(o), control_(o.host, o.port), side_(o.host, o.port) {
        control_.may_close = side_.may_close = o.durable;
        if (o.durable) control_.again();
        for (int i = 0; i < o.connections; i++) clients_.push_back(connected());
        listener_ = connected();
        channel_ = o.names + "-messages";
        listener_->ask({"SUBSCRIBE", channel_});
        if (!o.reader.empty())
            for (const char* name : {"dir", "dbfilename"}) place_[name] = control_.ask({"CONFIG", "GET", name}).items.at(1).text;
        for (size_t i = 0; o.cache && i < clients_.size(); i += 2) {
            clients_[i]->ask({"HELLO", "3"});
            clients_[i]->ask(i % 4 ? std::vector<std::string>{"CLIENT", "TRACKING", "ON", "BCAST"} : std::vector<std::string>{"CLIENT", "TRACKING", "ON"});
            clients_[i]->tracks = true;
        }
        for (int i = 0; i < 2000; i++) names_.push_back(o.names + std::to_string(i));
        if (!o.durable) control_.ask({"FLUSHALL"});
        if (std::count(o.shape.side.begin(), o.shape.side.end(), "client")) {
            const Reply can = control_.ask({"DEBUG", "CLIENT-LB", "0"});
            if (can.text.find("positive client ID") == std::string::npos) {
                fprintf(stderr, "--side client needs a server that was built with -DTOMO_TEST_CLIENT_MOVE: %s\n", text(can).c_str());
                exit(2);
            }
            for (int i = 0; i < 12; i++) movers_.push_back({connected()});
        }
        if (!o.durable) { // the same scripts by their digest and as functions: a server that is killed would forget the first
            std::string library = "#!lua name=history\n";
            for (const Script& s : kScripts) {
                digests_[s.name] = control_.ask({"SCRIPT", "LOAD", s.lua}).text;
                library += "redis.register_function{function_name='history_" + std::string(s.name + 1) + "', callback=function(KEYS, ARGV) " + s.lua + " end" +
                           (s.write ? "" : ", flags={'no-writes'}") + "}\n";
            }
            if (control_.ask({"FUNCTION", "LOAD", "REPLACE", library}).kind == '-') digests_.clear();
        }
        if (o.small)
            for (const auto& [name, value] : std::vector<std::pair<std::string, std::string>>{
                     {"hash-max-listpack-entries", "2"}, {"set-max-intset-entries", "2"}, {"set-max-listpack-entries", "3"}, {"zset-max-listpack-entries", "2"},
                     {"list-max-listpack-size", "2"}, {"stream-node-max-entries", "2"}})
                control_.ask({"CONFIG", "SET", name, value});
        do {
            if (control_.closed) control_.again();
            locate();
        } while (control_.closed);
        // A log is waited for as long as the disk takes.
        if (o.late_ms && !o.durable && o.host.starts_with("127.") && says("aof_enabled:") == 0) machine_.emplace(says("process_id:", "server"));
        if (machine_ && machine_->now().threads.empty()) machine_.reset();
    }

    int workers() const { return std::max<int>(1, static_cast<int>(by_worker_.size())); }
    Connection& control() { return control_; }

    // Asks the server again where the shards are: the balancer and DEBUG HANDOFF move them.
    void locate() {
        by_worker_.clear();
        std::vector<std::string> ask{"DEBUG", "SHARDS"};
        ask.insert(ask.end(), names_.begin(), names_.end());
        const Reply r = control_.ask(ask);
        if (r.kind != '*' || r.items.size() != names_.size()) return; // Redis: there is one place
        for (size_t i = 0; i < names_.size(); i++) {
            by_worker_[r.items[i].items[1].number][r.items[i].items[0].number].push_back(names_[i]);
            shards_[names_[i]] = r.items[i].items[0].number;
        }
    }
    long long shard_of(int k) const {
        const auto it = shards_.find(keys_[static_cast<size_t>(k)]);
        return it == shards_.end() ? 0 : it->second;
    }

    void hooks(const std::vector<std::pair<std::string, long long>>& wanted) {
        for (const auto& [name, value] : armed_)
            if (std::find_if(wanted.begin(), wanted.end(), [&](const auto& w) { return w.first == name; }) == wanted.end()) arm(name, 0);
        for (const auto& [name, value] : wanted) arm(name, value);
        armed_ = wanted;
    }

    // Runs a program once and records it. False: some reply did not come.
    bool run(const Program& p, Rng& rng, History& h) {
        lost_ = false;
        if (control_.closed || side_.closed) restarted();
        lost_ = false;
        for (auto& mover : movers_)
            for (; mover.owed; mover.owed--) moved += mover.c->wait().kind == '+'; // refused: another move, a save, already there
        hooks(p.hooks);
        if (control_.database && p.databases == 1) control_.ask({"SELECT", "0"}), control_.database = 0;
        scale_ = p.scale;
        wide_ = p.wide;
        scripts_ = digests_.empty() ? 0 : below(rng, 3);
        sorts_ = has(p, Verb::SortSet);
        if (!o_.reader.empty()) saves_ = says("rdb_saves:");
        crowded_ |= std::any_of(p.side.begin(), p.side.end(), [](const auto& x) { return x.second == "grow"; });
        choose_names(p, rng);
        h = {};
        stale.clear();
        late_ = 0;
        prompt_ = machine_ && p.wide == 1 && p.scale == 1 && std::none_of(p.side.begin(), p.side.end(), [](const auto& x) { return x.second.starts_with("CLIENT PAUSE") || x.second.starts_with("CONFIG SET appendonly"); });
        for (auto& c : clients_) c->kept.clear();
        h.keys = static_cast<int>(p.places.size());
        h.shared = o_.durable;
        // The start: everything is gone, then the first values.
        std::vector<Op> start(1);
        std::vector<std::string> reset{"RESET"};
        start[0].commands.push_back(command(reset));
        start.insert(start.end(), p.start.begin(), p.start.end());
        if (!straight(start, h, false)) return false;
        if (lost_) return run(p, rng, h);
        if (!together(p, rng, h)) return false;
        if (lost_) crashes++, h.lossy = o_.rules != "strict";
        // Every key whose time is up has to be gone at the end.
        long long last = 0;
        for (const Op& op : h.ops)
            for (const Command& c : op.commands)
                if (c.lifetime) last = std::max(last, op.answered + c.lifetime * 1'000'000 + Deadlines::kSlack + 500'000);
        for (long long left; (left = last - now_ns()) > 0;) usleep(static_cast<useconds_t>(left / 1000 + 1));
        if (std::any_of(p.side.begin(), p.side.end(), [](const auto& x) { return x.second.starts_with("CONFIG SET maxmemory"); }))
            control_.ask({"CONFIG", "SET", "maxmemory", "0"});
        if (!o_.reader.empty() && !lost_) saved(p, h);
        const bool fits = look(p, h);
        if (o_.cache && fits && p.databases == 1) caches(h);
        if (late_ > o_.late_ms * 1'000'000LL && witness_late(o_.witness, late_until_ - late_, late_until_)) witnessed++, late_ = 0;
        latest = std::max(latest, late_);
        if (late_ > o_.late_ms * 1'000'000LL && stale.empty())
            stale = "  the server meanwhile:\n" + doing_ + "  for " + std::to_string(late_ / 1'000'000) + " ms no reply came though one was due, and the machine was not the reason (" +
                    (wakes_missed().empty() ? "no wake was missing" : wakes_missed()) + ")\n";
        if (!lost_ || !fits) return fits;
        // Killed while it was looked at.
        h.lossy = h.lossy || o_.rules != "strict";
        return fits;
    }

    // The file of a BGSAVE beside the history is one look at all keys, between the call and the reply: a server that starts on it says
    // what it holds.
    struct Save { long long asked = 0, sent = 0, answered = 0; } save_; // answered 0: it is to begin soon
    long long saves_ = 0;                                               // of the server, before this history
    std::map<std::string, std::string> place_;                          // where the server writes the file
    // Nothing is under way any more. So nobody holds a key for a read, and a SET changes its value where it is: it makes
    // no version. Who has forgotten to let go costs every later write, and no reply shows it.
    std::string left_over() {
        const auto quiet = [&] {
            for (int i = 0; i < 1000 && says("atomic_pending_entries:", "all"); i++) usleep(5000);
            return says("atomic_pending_entries:", "all") == 0;
        };
        if (says("atomic_pending_entries:", "all") < 0) return {}; // Redis
        control_.ask({"SELECT", "0"}), control_.database = 0;
        if (!quiet()) return "versions of keys are left over though nobody reads them";
        const long long before = says("atomic_entries:", "all");
        for (const auto& name : names_) control_.ask({"SET", name, "1"});
        const long long made = says("atomic_entries:", "all") - before;
        return made ? std::to_string(made) + " of " + std::to_string(names_.size()) + " SETs made a version though nobody reads" : "";
    }

    // Whoever leaves work for a worker that sleeps owes it a wake (docs/design/sleep-and-wakeup.md). A worker that wakes for a timer and
    // finds such work counts it: without the timer the work would still lie there. Who waits for that work waits for a timer
    // of up to 100 ms. Once in some millions of histories a worker counts such work although no reply was late: that is no fault.
    std::string wakes_missed() {
        const long long missing = says("park_wakes_missing:", "server"), unannounced = says("park_work_unannounced:", "server");
        if (missing <= 0 && unannounced <= 0) return {}; // -1: Redis
        const std::string text = "the server counts " + std::to_string(missing) + " wakes that never came and " + std::to_string(unannounced) + " times work that nobody announced";
        if (missing > 0 || unannounced > 1 || latest > 5'000'000) return text;
        printf("%s, but no reply was late\n", text.c_str());
        return {};
    }

    long long says(const std::string& field, const char* section = "persistence") {
        const std::string text = control_.ask({"INFO", section}).text;
        const size_t at = text.find(field);
        return at == std::string::npos ? -1 : std::atoll(text.c_str() + at + field.size());
    }
    void saved(const Program& p, History& h) {
        size_t began = 0;
        for (const auto& x : p.side) began += x.second == "bgsave";
        if (!save_.sent || began != 1) return;
        for (const Op& op : h.ops) {
            if (op.client == 0 && op.sent > save_.sent) return; // a push for waiting pops: the order of this connection would be wrong
            for (const Command& c : op.commands)
                if (c.lifetime) return;
        }
        const long long end = now_ns() + o_.timeout_ms * 1'000'000LL;
        while (says("rdb_saves:") == saves_ || says("rdb_bgsave_in_progress:")) {
            if (now_ns() > end) {
                stale = "  a BGSAVE was accepted, and no file has come of it for " + std::to_string(o_.timeout_ms) + " ms\n";
                return;
            }
            usleep(500);
        }
        if (!save_.answered) scheduled++, save_.answered = now_ns();
        std::vector<std::string> args;
        std::istringstream words(o_.reader);
        int port = 0;
        words >> port;
        for (std::string w; words >> w;) args.push_back(w == "''" ? "" : w);
        const std::string directory = o_.out + "/reader-" + std::to_string(port);
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);
        std::filesystem::copy_file(place_["dir"] + "/" + place_["dbfilename"], directory + "/file");
        for (const char* more : {"--dbfilename", "file", "--bind", "127.0.0.1", "--port"}) args.push_back(more);
        args.push_back(std::to_string(port));
        args.push_back("--dir");
        args.push_back(directory);
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        const auto start = [&] {
            const pid_t child = fork();
            if (child) return child;
            prctl(PR_SET_PDEATHSIG, SIGKILL);
            const int log = open((directory + "/log").c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
            dup2(log, 1), dup2(log, 2);
            execv(argv[0], argv.data());
            _exit(127);
        };
        pid_t reader = start();
        // 1.2.1 ends at once when a connection of the reader before it still closes on this port.
        for (int i = 0; i < 100 && (usleep(20'000), waitpid(reader, nullptr, WNOHANG)) == reader; i++) reader = start();
        patient = true;
        {
            Connection c("127.0.0.1", port);
            c.again();
            patient = false;
            if (c.ask({"INFO", "server"}).text.find("process_id:" + std::to_string(reader) + "\r") == std::string::npos) {
                fprintf(stderr, "somebody else has the port %d of --reader\n", port);
                kill(reader, SIGKILL);
                exit(2);
            }
            Op op;
            op.exec = true;
            op.sent = save_.sent, op.answered = save_.answered;
            op.got = array({});
            const auto ask = [&](std::vector<std::string> words) {
                Op one = single(std::move(words));
                size_t frames = 0;
                c.send_all(wire(c, one));
                while (!accept(one, frames, c.wait())) {}
                op.commands.push_back(one.commands[0]);
                op.got.items.push_back(one.got);
                return op.got.items.back().text;
            };
            for (int k = 0; k < h.keys; k++) {
                const std::string key = "k" + std::to_string(k), type = ask({"TYPE", key});
                for (auto& words : contents(p, key, type)) ask(std::move(words));
            }
            h.ops.push_back(std::move(op));
            files++;
        }
        kill(reader, SIGKILL);
        waitpid(reader, nullptr, 0);
    }
    // The commands that say what a key holds.
    static std::vector<std::vector<std::string>> contents(const Program& p, const std::string& key, const std::string& type) {
        if (type == "string") return {{has(p, Verb::PfAdd) || has(p, Verb::PfMerge) ? "PFCOUNT" : "GET", key}};
        if (type == "list") return {{"LRANGE", key, "0", "-1"}};
        if (type == "set") return {{"SMEMBERS", key}};
        if (type == "hash" && has(p, Verb::HPExpire)) return {{"HGETALL", key}, {"HPTTL", key, "f0"}, {"HPTTL", key, "f1"}, {"HPTTL", key, "f2"}};
        if (type == "hash") return {{"HGETALL", key}};
        if (type == "zset") return {{"ZRANGE", key, "0", "-1", "WITHSCORES"}};
        if (type == "stream") return {{"XRANGE", key, "-", "+"}, {"XPENDING", key, "g"}};
        return {};
    }

    // CLIENT TRACKING: a reply that a client still holds is what the server answers now. When it is not, the word may be on its way,
    // but it has to come.
    void caches(const History& h) {
        for (const Op& op : h.ops)
            for (const Command& c : op.commands)
                if (c.lifetime) return; // the word that a key has gone comes when somebody finds it
        for (auto& c : clients_) {
            pushes(*c);
            kept += static_cast<long long>(c->kept.size());
            for (size_t i = 0; i < c->kept.size(); i++) {
                const auto held = c->kept[i];
                Op op;
                op.commands.push_back(held.command);
                control_.send_all(wire(control_, op));
                size_t frames = 0;
                while (!accept(op, frames, control_.wait())) {}
                if (same(op.got, held.reply)) continue;
                const auto still = [&] {
                    return std::any_of(c->kept.begin(), c->kept.end(), [&](const auto& x) { return x.command.args == held.command.args && x.reply == held.reply; });
                };
                for (const long long end = now_ns() + 3'000'000'000LL; still() && now_ns() < end; pushes(*c)) {
                    pollfd p{c->fd, POLLIN, 0};
                    poll(&p, 1, 100);
                    if (p.revents) c->receive();
                }
                if (still()) {
                    stale = std::string("  a client with CLIENT TRACKING ") + ((&c - &clients_[0]) & 2 ? "BCAST " : "") + "still holds " + text(held.reply) + " for " + text(held.command) + ", the server answers " + text(op.got) +
                            " now, and no word has come for 3 s\n";
                    return;
                }
                i = static_cast<size_t>(-1); // the list is another one now
            }
        }
    }
    void pushes(Connection& c) {
        for (const Reply& push : std::exchange(c.pushed, {})) invalidated(c, push);
        size_t at = 0;
        for (Reply r; at < c.in.size() && parse(c.in, at, r); r = {}) invalidated(c, r);
        c.in.erase(0, at);
    }
    void invalidated(Connection& c, const Reply& push) const {
        if (push.items.size() < 2 || push.items[0].text != "invalidate") return;
        if (push.items[1].kind == '_') return c.kept.clear(); // everything
        uint32_t gone = 0;
        for (const Reply& name : push.items[1].items)
            for (size_t k = 0; k < keys_.size(); k++)
                if (keys_[k] == name.text) gone |= 1u << k;
        std::erase_if(c.kept, [&](const auto& x) { return x.command.touches & gone; });
    }
    static void keep(Connection& c, const Op& op) {
        static const std::set<Verb> cached{Verb::Get, Verb::StrLen, Verb::MGet, Verb::Exists, Verb::Type, Verb::LRange, Verb::LLen, Verb::SMembers, Verb::SCard,
                                           Verb::SIsMember, Verb::SInter, Verb::SUnion, Verb::SDiff, Verb::SInterCard, Verb::HGet, Verb::HGetAll, Verb::HLen, Verb::ZRange,
                                           Verb::ZCard, Verb::ZScore, Verb::ZUnion, Verb::ZInter, Verb::ZDiff, Verb::ZInterCard, Verb::Lcs, Verb::XRange, Verb::XLen, Verb::GetRange, Verb::PfCount, Verb::EvalRo};
        for (size_t i = 0; i < op.commands.size(); i++) {
            if (op.exec && (op.got.kind != '*' || i >= op.got.items.size())) break;
            const Reply& reply = op.exec ? op.got.items[i] : op.got;
            if (!cached.count(op.commands[i].verb) || reply.kind == '-') continue;
            std::erase_if(c.kept, [&](const auto& x) { return x.command.args == op.commands[i].args; }); // asked once more: the newer reply takes its place
            c.kept.push_back({op.commands[i], reply});
        }
    }
    // RESP3 gives some replies another shape: XREAD is a map, members and scores come in pairs.
    static void as_resp2(const Op& op, Reply& r) {
        const auto one = [](const Command& c, Reply& x) {
            const bool map = c.verb == Verb::XRead || c.verb == Verb::XReadGroup;
            const bool pairs = c.args.back() == "WITHSCORES" || (c.verb == Verb::ZPop && !x.items.empty() && x.items[0].kind == '*');
            if (x.kind != '*' || !(map || pairs)) return;
            Reply out = array({});
            for (size_t i = 0; map && i + 1 < x.items.size(); i += 2) out.items.push_back(array({x.items[i], x.items[i + 1]}));
            for (size_t i = 0; pairs && i < x.items.size(); i++) out.items.insert(out.items.end(), x.items[i].items.begin(), x.items[i].items.end());
            x = std::move(out);
        };
        if (!op.exec) one(op.commands[0], r);
        else if (r.kind == '*')
            for (size_t i = 0; i < op.commands.size() && i < r.items.size(); i++) one(op.commands[i], r.items[i]);
    }
    static bool same(Reply a, Reply b) { // sets come in any order
        const auto less = [](const Reply& x, const Reply& y) { return text(x) < text(y); };
        std::sort(a.items.begin(), a.items.end(), less);
        std::sort(b.items.begin(), b.items.end(), less);
        return a == b;
    }

    // The end: what does every key hold?
    bool look(const Program& p, History& h) {
        const size_t before = h.ops.size();
        std::vector<Op> types;
        for (int k = 0; k < h.keys; k++) types.push_back(single({"TYPE", "k" + std::to_string(k)}));
        const size_t first = h.ops.size();
        if (!straight(types, h, true)) return false;
        std::vector<Op> values;
        if (h.ops.size() < first + types.size()) h.ops.resize(first); // killed in between
        for (int k = 0; k < h.keys && h.ops.size() > first; k++) {
            for (auto& words : contents(p, "k" + std::to_string(k), h.ops[first + k].got.text)) values.push_back(single(std::move(words)));
        }
        if (!straight(values, h, true)) return false;
        if (!control_.closed) return true;
        restarted();
        h.ops.resize(before);
        return look(p, h);
    }

    static bool has(const Program& p, Verb verb) {
        for (const auto& c : p.clients)
            for (const auto& b : c)
                for (const Op& op : b.ops)
                    for (const Command& x : op.commands)
                        if (x.verb == verb) return true;
        for (const Op& op : p.start)
            if (op.commands[0].verb == verb) return true;
        return false;
    }

    std::string since_start(const History& h) const {
        if (!back_ || h.ops.empty()) return "";
        char text[96];
        snprintf(text, sizeof text, "#  the server had been back for %.1f ms when it began\n", static_cast<double>(h.ops[0].sent - back_) / 1e6);
        return text;
    }
    std::string places() { // for the report: where the keys of the last history lie
        std::string out;
        std::vector<std::string> ask{"DEBUG", "SHARDS"};
        ask.insert(ask.end(), keys_.begin(), keys_.end());
        const Reply r = control_.ask(ask);
        for (size_t i = 0; i < keys_.size(); i++) {
            out += "  k" + std::to_string(i) + "=" + keys_[i];
            if (r.kind == '*') out += " (shard " + std::to_string(r.items[i].items[0].number) + ", worker " + std::to_string(r.items[i].items[1].number) + ")";
        }
        return out;
    }

private:
    const Options& o_;
    Connection control_, side_;
    int names_each_ = 1;              // so many keys in each database
    std::vector<std::string> others_; // keys that are there only to fill the tables
    bool crowded_ = false;            // there are such keys, or there will be in this history
    struct Mover { std::unique_ptr<Connection> c; int owed = 0; };
    std::vector<Mover> movers_; // on several workers: DEBUG CLIENT-LB brings a client to the worker of whoever asks
    std::vector<std::unique_ptr<Connection>> clients_;
    std::vector<std::string> names_, keys_, before_;
    std::map<long long, std::map<long long, std::vector<std::string>>> by_worker_; // worker -> shard -> names
    std::unordered_map<std::string, long long> shards_; // where each name lies; that never changes
    std::vector<std::pair<std::string, long long>> armed_;
    int scale_ = 1;
    int wide_ = 1;       // for one element so many
    std::unique_ptr<Connection> listener_; // gets every message that the histories publish
    std::string channel_;
    long long number_ = 0;                 // of the history, in its messages
    std::map<std::string, std::string> digests_; // of the scripts, by their names
    int scripts_ = 0;    // they run as EVAL, EVALSHA or FCALL
    std::optional<Machine> machine_;
    bool prompt_ = false;    // nothing in this program may hold a reply back
    bool looked_ = false;    // --look has run
    long long late_ = 0;     // the longest time in this history that a reply was due, without the time that the machine took
    struct Silence {
        long long since = 0, seen = 0;
        Machine::Lines stood;
        long long next = 0, looking = 0; // when to look at the server again, and how long that has taken
        int looks = 0;
        std::string doing;
    } silence_;
    std::string doing_;  // the server's threads, during the longest such time
    long long late_until_ = 0; // when it ended
    bool lost_ = false;  // the server was killed during this history
    long long back_ = 0; // when it was back the last time
    bool sorts_ = false; // SORTSET: lists hold what stands behind the first letter of a name

    std::unique_ptr<Connection> connected() const {
        auto c = std::make_unique<Connection>(o_.host, o_.port);
        c->may_close = o_.durable;
        c->id = c->ask({"CLIENT", "ID"}).number;
        return c;
    }
    // The server was killed: all connections again when it is back.
    void restarted() {
        lost_ = true;
        armed_.clear();
        do {
            control_.again();
            side_.again();
            for (auto& c : clients_) c->again();
            listener_->again();
            listener_->ask({"SUBSCRIBE", channel_});
        } while (control_.closed);
        back_ = now_ns();
    }
    // A reply is due, and nothing has come or gone out since then. When to look again, ns.
    long long still_due(long long since, long long now) {
        constexpr long long soon = 1'000'000;
        if (!prompt_) return LLONG_MAX;
        if (silence_.since != since) {
            silence_ = {};
            silence_.since = since;
        }
        if (silence_.seen && silence_.looks < 5) {  // while it lasts
            if (now < silence_.next) return silence_.next;
            silence_.looks++;
            silence_.doing += "    after " + std::to_string((now - silence_.seen) / 1'000'000) + " ms:\n" + machine_->threads();
            silence_.next = now_ns();
            silence_.looking += silence_.next - now;
            return silence_.next += o_.late_ms * 500'000LL;
        }
        if (silence_.seen && !o_.look.empty()) {
            const long long then = silence_.seen + o_.late_ms * 1'000'000LL;
            if (now < then) return then;
            // Beside this thread, which goes on listening: how long the look takes is not the server's time.
            const std::string look = "HUNT_PID=" + std::to_string(getpid()) + "; export HUNT_PID; (" + o_.look + ") &";
            if (!std::exchange(looked_, true) && std::system(look.c_str())) printf("(%s: failed)\n", o_.look.c_str());
            return LLONG_MAX;
        }
        if (silence_.seen) return LLONG_MAX;
        if (now - since < soon) return since + soon;
        silence_.stood = machine_->now();
        silence_.seen = now_ns();  // behind the reading: while that waits for a CPU, nobody counts it
        return silence_.next = silence_.seen + o_.late_ms * 500'000LL;
    }
    // It has come, or none is due any more.
    void silence_over(long long now) {
        const Silence s = std::exchange(silence_, {});
        if (!s.seen) return;
        if (const auto taken = machine_->taken(s.stood)) {
            const long long late = now - s.seen - s.looking - *taken;
            if (late > late_) late_ = late, late_until_ = now, doing_ = s.doing;
        }
        else if (now - s.seen > o_.late_ms * 1'000'000LL) unknown++;
    }
    static Op single(std::vector<std::string> args) {
        Op op;
        op.commands.push_back(command(std::move(args)));
        return op;
    }
    void arm(const std::string& name, long long value) {
        const Reply r = control_.ask({"DEBUG", name, std::to_string(value)});
        if (r.kind != '+' && !control_.closed) {
            fprintf(stderr, "DEBUG %s %lld: %s\n", name.c_str(), value, text(r).c_str());
            exit(2);
        }
    }

    void choose_names(const Program& p, Rng& rng) {
        before_ = std::move(keys_);
        keys_.clear();
        names_each_ = static_cast<int>(p.places.size()) / p.databases;
        std::set<std::string> used;
        const auto take = [&](const std::vector<std::string>& names) {
            for (;;)
                if (const auto& n = one_of(rng, names); used.insert(n).second) { keys_.push_back(n); return; }
        };
        std::vector<long long> workers;
        for (const auto& [w, shards] : by_worker_) workers.push_back(w);
        std::shuffle(workers.begin(), workers.end(), rng);
        std::map<int, std::vector<long long>> shards; // by worker class: its shards in some order
        for (int i = 0; i < names_each_; i++) {
            if (workers.empty()) { take(names_); continue; }
            const auto [wc, sc] = p.places[static_cast<size_t>(i)];
            const auto& mine = by_worker_.at(workers[wc % workers.size()]);
            auto& order = shards[wc];
            if (order.empty()) {
                for (const auto& [s, names] : mine) order.push_back(s);
                std::shuffle(order.begin(), order.end(), rng);
            }
            take(mine.at(order[sc % order.size()]));
        }
        const std::vector<std::string> names = keys_;
        for (int d = 1; d < p.databases; d++) keys_.insert(keys_.end(), names.begin(), names.end());
    }

    std::string wire(const Command& c) const {
        if (c.verb == Verb::Reset && (o_.alone || names_each_ < static_cast<int>(keys_.size()))) return encode({"FLUSHALL"});
        if (c.verb == Verb::Reset) { // the keys of the history before go as well: DBSIZE and KEYS see all of them
            std::vector<std::string> args{"DEL"};
            args.insert(args.end(), keys_.begin(), keys_.end());
            args.insert(args.end(), before_.begin(), before_.end());
            return encode(args);
        }
        std::vector<std::string> args = c.args;
        if (c.verb == Verb::SwapDb) return encode({"SWAPDB", "0", "1"});
        if (c.verb == Verb::HPExpire) return encode({"HPEXPIRE", keys_[c.keys[0]], "5000000", "FIELDS", "1", args[2]});
        if (c.verb == Verb::HPersist || c.verb == Verb::HPTtl) return encode({args[0], keys_[c.keys[0]], "FIELDS", "1", args[2]});
        if (c.verb == Verb::Move) return encode({"MOVE", keys_[c.keys[0]], std::to_string(database(c.keys[1]))});
        if (c.verb == Verb::Copy && database(c.keys[0]) != database(c.keys[1]))
            args.insert(args.begin() + 3, {"DB", std::to_string(database(c.keys[1]))});
        if (c.verb == Verb::KeysAll && crowded_) args[1] = o_.names + "*";
        if (c.verb == Verb::Publish) return encode({"PUBLISH", channel_, std::to_string(number_) + ":" + args[2]});
        if (c.verb == Verb::SortSet) { // what stands behind the first letter of the names
            args = {"EVAL", "redis.call('DEL',KEYS[1]) return redis.call('RPUSH',KEYS[1],unpack(ARGV))", "1", keys_[c.keys[0]]};
            for (size_t i = 1; i < c.keys.size(); i++) args.push_back(keys_[c.keys[i]].substr(1));
            return encode(args);
        }
        if (c.verb == Verb::SortGet) return encode({"SORT", keys_[c.keys[0]], "BY", "nosort", "GET", keys_[0].substr(0, 1) + "*"});
        if (c.verb == Verb::SortBy) {
            std::vector<std::string> out{"SORT", keys_[c.keys[0]], "BY", keys_[0].substr(0, 1) + "*", "ALPHA", "GET", keys_[0].substr(0, 1) + "*"};
            if (c.args[0] == "SORTTOP") out.insert(out.end(), {"LIMIT", "0", "1"});
            return encode(out);
        }
        if (c.verb == Verb::GeoStore) return encode({"GEOSEARCHSTORE", keys_[c.keys[0]], keys_[c.keys[1]], "FROMLONLAT", "-180", "-85", "BYRADIUS", "30000", "km"});
        if (c.verb == Verb::SortStore) return encode({"SORT", keys_[c.keys[0]], "ALPHA", "STORE", keys_[c.keys[1]]});
        if (scale_ > 1) lengthen(c, args);
        if (wide_ > 1) widen(c, args);
        for (size_t i = 1; i < args.size(); i++) {
            int k;
            if (key_number(args[i], k)) args[i] = keys_[k];
            else if (args[i][0] == '@') {
                const bool read = args[0] == "EVAL_RO";
                if (scripts_ == 1) args[0] = read ? "EVALSHA_RO" : "EVALSHA", args[i] = digests_.at(args[i]);
                else if (scripts_ == 2) args[0] = read ? "FCALL_RO" : "FCALL", args[i] = "history_" + args[i].substr(1);
                else args[i] = script(args[i])->lua;
            }
        }
        return encode(args);
    }
    // Every letter of a value becomes scale_ bytes on the wire, and the same number of equal bytes becomes a letter again. A
    // value that is not made of such blocks is a mixture of two.
    void lengthen(const Command& c, std::vector<std::string>& args) const {
        const auto longer = [&](std::string& v) {
            std::string out;
            out.reserve(v.size() * static_cast<size_t>(scale_));
            for (const char ch : v) out.append(static_cast<size_t>(scale_), ch);
            v = std::move(out);
        };
        switch (c.verb) {
            case Verb::Set: case Verb::GetSet: case Verb::SetNx: case Verb::Append: longer(args[2]); break;
            case Verb::MSet: case Verb::MSetNx: for (size_t i = 2; i < args.size(); i += 2) longer(args[i]); break;
            case Verb::LPush: case Verb::RPush: for (size_t i = 2; i < args.size(); i++) longer(args[i]); break;
            case Verb::Eval: for (size_t i = 3 + c.keys.size(); i < args.size(); i++) longer(args[i]); break;
            case Verb::SetRange: args[2] = std::to_string(std::stol(args[2]) * scale_); longer(args[3]); break;
            case Verb::GetRange:
                args[2] = std::to_string(std::stol(args[2]) * scale_);
                args[3] = std::to_string((std::stol(args[3]) + 1) * scale_ - 1);
                break;
            default: break;
        }
    }
    void shorten(const Command& c, Reply& r) const {
        if (r.kind == ':' && (c.verb == Verb::Append || c.verb == Verb::StrLen || c.verb == Verb::SetRange || c.verb == Verb::BitOp))
            r.number = r.number % scale_ ? -r.number : r.number / scale_;
        for (Reply& x : r.items) shorten(c, x);
        const auto block = static_cast<size_t>(scale_);
        const bool names = c.verb == Verb::LMPop || c.verb == Verb::BLMPop || c.verb == Verb::BLPop || c.verb == Verb::BRPop;
        if (r.kind != '$' || r.text.empty() || (names && r.text.size() < block)) return; // the name of the key
        std::string out;
        for (size_t at = 0; at < r.text.size(); at += block) {
            const size_t end = std::min(at + block, r.text.size());
            const bool whole = end - at == block && r.text.find_first_not_of(r.text[at], at) >= end;
            if (!whole) {
                out += "MIXTURE at " + std::to_string(at) + " of " + std::to_string(r.text.size());
                break;
            }
            out += r.text[at];
        }
        r.text = std::move(out);
    }

    // An element e of a collection is e#0000 e#0001 ... on the wire. A read has to find all of them or none, in their order.
    void widen(const Command& c, std::vector<std::string>& args) const {
        const auto index = [&](std::string& at, bool last) { // of a list or a sorted set
            if (const long n = std::stol(at); n >= 0) at = std::to_string(last ? (n + 1) * wide_ - 1 : n * wide_);
        };
        size_t step = 1, name = 0; // elements stand in groups of `step` arguments, the name of one at `name`
        switch (c.verb) {
            case Verb::LTrim: index(args[2], false), index(args[3], true); return;
            case Verb::ZRangeStore: index(args[4], true); return;
            case Verb::LPop: case Verb::RPop: case Verb::ZPop: args.push_back(std::to_string(wide_)); return;
            case Verb::HGet: args[2] = part(args[2], wide_ / 2); return;
            case Verb::LPush: case Verb::RPush: case Verb::SAdd: case Verb::SRem: case Verb::HDel: case Verb::ZRem: break;
            case Verb::HSet: step = 2; break;
            case Verb::ZAdd: step = 2, name = 1; break;
            default: return;
        }
        std::vector<std::string> out(args.begin(), args.begin() + 2);
        for (size_t i = 2; i + step <= args.size(); i += step)
            for (int n = 0; n < wide_; n++)
                for (size_t j = 0; j < step; j++) out.push_back(j == name ? part(args[i + j], c.verb == Verb::LPush ? wide_ - 1 - n : n) : args[i + j]);
        args = std::move(out);
    }
    static std::string part(const std::string& element, int n) {
        char number[8];
        snprintf(number, sizeof number, "#%04d", n % 10000);
        return element + number;
    }
    void narrow(const Command& c, Reply& r) const {
        bool sorted = true, backwards = false;
        size_t step = c.args.back() == "WITHSCORES" ? 2 : 1;
        switch (c.verb) {
            case Verb::LPush: case Verb::RPush: case Verb::LLen: case Verb::SAdd: case Verb::SRem: case Verb::SCard: case Verb::SInterStore: case Verb::SUnionStore:
            case Verb::SDiffStore: case Verb::SInterCard: case Verb::HSet: case Verb::HDel: case Verb::HLen: case Verb::ZAdd: case Verb::ZRem: case Verb::ZCard:
            case Verb::ZUnionStore: case Verb::ZInterStore: case Verb::ZDiffStore: case Verb::ZRangeStore: case Verb::GeoStore: case Verb::ZInterCard:
                if (r.kind == ':' && r.number % wide_) r = error("elements in part: " + std::to_string(r.number) + " / " + std::to_string(wide_));
                r.number /= wide_;
                return;
            case Verb::SMembers: case Verb::SInter: case Verb::SUnion: case Verb::SDiff: sorted = false; break;
            case Verb::HGetAll: sorted = false, step = 2; break;
            case Verb::ZPop: step = 2, backwards = c.args[0] == "ZPOPMAX"; break;
            case Verb::RPop: backwards = true; break;
            case Verb::LPop: case Verb::LRange: case Verb::ZRange: case Verb::ZUnion: case Verb::ZInter: case Verb::ZDiff: break;
            default: return;
        }
        if (r.kind != '*') return;
        struct Group { std::string element, with; std::vector<int> parts; };
        std::vector<Group> groups;
        for (size_t i = 0; i + step <= r.items.size(); i += step) {
            const std::string &text = r.items[i].text, with = step == 2 ? r.items[i + 1].text : "";
            const size_t mark = std::min(text.rfind('#'), text.size());
            const std::string element = text.substr(0, mark);
            auto group = groups.end();
            if (!sorted) group = std::find_if(groups.begin(), groups.end(), [&](const Group& g) { return g.element == element; });
            else if (!groups.empty() && groups.back().element == element && static_cast<int>(groups.back().parts.size()) < wide_) group = groups.end() - 1;
            if (group == groups.end()) groups.push_back({element, with, {}}), group = groups.end() - 1;
            if (group->with != with) group->with = "both " + with + " and " + group->with.substr(0, 40);
            group->parts.push_back(std::atoi(text.c_str() + std::min(mark + 1, text.size())));
        }
        Reply out = array({});
        for (Group& g : groups) {
            if (!sorted) std::sort(g.parts.begin(), g.parts.end());
            bool whole = static_cast<int>(g.parts.size()) == wide_;
            for (int n = 0; whole && n < wide_; n++) whole = g.parts[static_cast<size_t>(n)] == (backwards ? wide_ - 1 - n : n);
            out.items.push_back(bulk(whole ? g.element : g.element + " in part: " + std::to_string(g.parts.size()) + " of " + std::to_string(wide_)));
            if (step == 2) out.items.push_back(bulk(g.with));
        }
        const bool one = (c.verb == Verb::LPop || c.verb == Verb::RPop) && out.items.size() == 1;
        r = one ? Reply(out.items[0]) : std::move(out);
    }

    int database(int k) const { return k / names_each_; }
    // The bytes of a command on this connection. What names no key works in any database; the others may need a SELECT before them.
    // A transaction ends where it began, whether it is executed or not.
    std::string wire(Connection& on, Op& op) const {
        op.selects = 0, op.home = on.database;
        const auto select = [&](const Command& c) -> std::string {
            if (c.whole || c.keys.empty() || database(c.keys[0]) == on.database) return "";
            on.database = database(c.keys[0]);
            op.selects++;
            return encode({"SELECT", std::to_string(on.database)});
        };
        if (!op.exec) {
            const std::string before = select(op.commands[0]);
            return before + wire(op.commands[0]);
        }
        std::string out = encode({"MULTI"});
        for (const auto& c : op.commands) {
            const std::string before = select(c);
            out += before + wire(c);
        }
        if (on.database != op.home) {
            out += encode({"SELECT", std::to_string(op.home)});
            on.database = op.home, op.selects++;
        }
        return out + encode({"EXEC"});
    }
    // Names of keys in replies become k0, k1 ... again.
    void rename(const Command& c, Reply& r) const {
        switch (c.verb) {
            case Verb::LMPop: case Verb::ZMPop: case Verb::KeysAll: case Verb::BLPop: case Verb::BRPop: case Verb::BLMPop: case Verb::BZPopMin:
            case Verb::BZPopMax: case Verb::BZMPop: break;
            case Verb::RandomKey:
                if (r.kind != '$') return;
                rename_one(c, r);
                if (r.text[0] != 'k' && crowded_) r.text = "another";
                return;
            case Verb::LRange:
                for (auto& x : r.items)
                    for (size_t k = 0; sorts_ && k < keys_.size(); k++)
                        if (x.text == keys_[k].substr(1)) { x.text = "#" + std::to_string(k); break; }
                return;
            case Verb::XRead: case Verb::XReadGroup:
                for (auto& stream : r.items)
                    if (!stream.items.empty()) rename_one(c, stream.items[0]);
                return;
            default: return;
        }
        for (auto& x : r.items) rename_one(c, x);
    }
    void rename_one(const Command& c, Reply& name) const {
        const auto is = [&](size_t k) { return name.text == keys_[k] && (name.text = "k" + std::to_string(k), true); };
        if (std::any_of(c.keys.begin(), c.keys.end(), is)) return; // the other database has the same names
        for (size_t k = 0; k < keys_.size(); k++)
            if (is(k)) break;
    }
    // A reply has come for op: the whole one, or +OK and +QUEUED before the array of a transaction.
    bool accept(Op& op, size_t& frames, Reply r) const {
        if (frames < static_cast<size_t>(op.selects) + (op.exec ? 1 + op.commands.size() : 0)) {
            frames++;
            if (r.kind == '-') op.got = std::move(r); // a command that was not queued: EXEC will say EXECABORT
            return false;
        }
        frames = 0;
        if (op.exec && op.selects && r.kind == '*') { // the replies of the SELECTs in between
            int at = op.home;
            Reply out = array({});
            size_t i = 0;
            for (const Command& c : op.commands) {
                if (!c.whole && !c.keys.empty() && database(c.keys[0]) != at) at = database(c.keys[0]), i++;
                if (i < r.items.size()) out.items.push_back(std::move(r.items[i++]));
            }
            r = std::move(out);
        }
        const auto back = [&](const Command& c, Reply& x) {
            if (c.verb == Verb::HPTtl && x.kind == '*' && x.items.size() == 1 && x.items[0].number > 0) x.items[0].number = 1;
            if (scale_ > 1) shorten(c, x);
            if (wide_ > 1) narrow(c, x);
        };
        if (!op.exec) back(op.commands[0], r);
        else if (r.kind == '*')
            for (size_t i = 0; i < op.commands.size() && i < r.items.size(); i++) back(op.commands[i], r.items[i]);
        if (op.exec && r.kind == '*')
            for (size_t i = 0; i < op.commands.size() && i < r.items.size(); i++) rename(op.commands[i], r.items[i]);
        else if (!op.exec) rename(op.commands[0], r);
        op.got = std::move(r);
        return true;
    }

    // Commands of the control connection, one after the other; `last`: they look at the end, each after the one before.
    bool straight(const std::vector<Op>& ops, History& h, bool) {
        for (const auto& template_op : ops) {
            Op op = template_op;
            op.sent = now_ns();
            control_.send_all(wire(control_, op));
            size_t frames = 0;
            for (;;) {
                Reply r;
                size_t at = 0;
                const long long end = now_ns() + o_.timeout_ms * 1'000'000LL;
                while (at = 0, !parse(control_.in, at, r)) {
                    if (now_ns() > end) {
                        h.ops.push_back(op);
                        return false;
                    }
                    pollfd p{control_.fd, POLLIN, 0};
                    poll(&p, 1, still_due(op.sent, now_ns()) == LLONG_MAX ? 100 : 1);
                    if (p.revents) silence_over(now_ns()), control_.receive();
                    if (control_.closed) { // the caller begins again
                        lost_ = true;
                        return true;
                    }
                }
                control_.in.erase(0, at);
                if (accept(op, frames, std::move(r))) break;
            }
            op.answered = now_ns();
            h.ops.push_back(std::move(op));
        }
        return true;
    }

    struct Run {
        Connection* c = nullptr;
        std::vector<int> ops;      // numbers in h.ops
        std::vector<size_t> ends;  // after each batch
        size_t batch = 0, sent = 0, answered = 0, frames = 0;
        long long due = 0;
        bool watching = false;
    };
    // The replies that have come on one connection.
    long long take_replies(History& h, Run& run) {
        const long long now = now_ns();
        size_t at = 0;
        Reply r;
        while (at < run.c->in.size() && parse(run.c->in, at, r)) {
            if (r.kind == '>') {
                invalidated(*run.c, r);
                r = {};
                continue;
            }
            Op& op = h.ops[run.ops.at(run.answered)];
            if (run.c->tracks) as_resp2(op, r);
            if (accept(op, run.frames, std::move(r))) {
                op.answered = now;
                run.answered++;
                if (run.c->tracks) keep(*run.c, op);
            }
            r = {};
        }
        run.c->in.erase(0, at);
        return now;
    }

    bool together(const Program& p, Rng& rng, History& h) {
        std::vector<Connection*> free;
        for (auto& c : clients_) free.push_back(c.get());
        std::shuffle(free.begin(), free.end(), rng);
        std::vector<Run> runs;
        for (size_t c = 0; c < p.clients.size(); c++) {
            Run run;
            run.c = free.at(c);
            if (run.c->database && p.databases == 1) run.c->ask({"SELECT", "0"}), run.c->database = 0;
            for (const auto& b : p.clients[c]) {
                for (const auto& op : b.ops) {
                    run.ops.push_back(static_cast<int>(h.ops.size()));
                    h.ops.push_back(op);
                    Op& mine = h.ops.back();
                    mine.client = static_cast<int>(c) + 1;
                    for (Command& command : mine.commands)
                        for (int k : command.keys) command.scattered |= shard_of(k) != shard_of(command.keys[0]);
                    if (mine.exec) run.watching = false;
                    else if (mine.commands[0].verb == Verb::Watch) run.watching = true;
                }
                run.ends.push_back(run.ops.size());
            }
            runs.push_back(std::move(run));
        }
        const long long begin = now_ns();
        for (size_t c = 0; c < runs.size(); c++)
            if (!p.clients[c].empty()) runs[c].due = begin + p.clients[c][0].wait_us * 1000LL;
        size_t side_sent = 0, side_owed = 0; // commands beside the history that have gone out, and replies that are due
        std::deque<bool> side_saves;         // for each of these replies: is it that of a BGSAVE
        save_ = {};
        number_++;
        std::map<std::string, int> messages; // which command sends it
        for (size_t i = 0; i < h.ops.size(); i++)
            for (Command& c : h.ops[i].commands)
                if (c.verb == Verb::Publish) { // every message is another one
                    c.args[2] = "m" + std::to_string(messages.size());
                    messages[std::to_string(number_) + ":" + c.args[2]] = static_cast<int>(i);
                }
        std::map<int, int> last; // for each client the last command whose message has come
        // The command has happened when its message is there.
        const auto listen = [&] {
            size_t at = 0;
            Reply r;
            for (; at < listener_->in.size() && parse(listener_->in, at, r); r = {}) {
                const auto message = r.items.size() == 3 ? messages.find(r.items[2].text) : messages.end();
                if (message == messages.end()) continue; // of an earlier history
                Op& op = h.ops[static_cast<size_t>(message->second)];
                op.heard = std::min(op.heard, now_ns());
                if (auto [before, first] = last.try_emplace(op.client, message->second); !first && std::exchange(before->second, message->second) > message->second)
                    stale = "  the messages of client " + std::to_string(op.client) + " came in another order\n";
                messages.erase(message);
            }
            listener_->in.erase(0, at);
        };
        long long progress = begin;            // when the last reply came
        long long waited = 0, quiet = 0;       // in poll() since anything arrived, and the most: own work does not count
        long long spoke = begin;               // when the last command went out
        size_t rescue_frames = 0;
        int rescue = -1, rescued = 0; // a push of the control connection for whoever still waits
        // For which client that is. Once the push is answered and nobody has got the element, it is this one's.
        int meant = -1, fed = -1;
        const bool kills = o_.durable || std::any_of(p.side.begin(), p.side.end(), [](const auto& x) { return x.second == "kill"; });
        std::vector<pollfd> polls;
        for (;;) {
            // Long pipelines on a busy machine take their time: what counts is the time without any reply.
            const long long give_up = progress + o_.timeout_ms * 1'000'000LL;
            long long now = now_ns(), next = give_up;
            bool open = false;
            for (size_t c = 0; c < runs.size(); c++) {
                Run& run = runs[c];
                const auto& batches = p.clients[c];
                while (run.batch < batches.size() && !run.c->closed) {
                    const Batch& b = batches[run.batch];
                    if (run.sent - run.answered > static_cast<size_t>(b.in_flight)) break;
                    if (run.due > now) { next = std::min(next, run.due); break; }
                    std::string bytes;
                    for (size_t i = run.sent; i < run.ends[run.batch]; i++) bytes += wire(*run.c, h.ops[run.ops[i]]);
                    now = spoke = now_ns();
                    for (size_t i = run.sent; i < run.ends[run.batch]; i++) h.ops[run.ops[i]].sent = now;
                    run.c->send_all(bytes);
                    run.sent = run.ends[run.batch++];
                    if (run.batch < batches.size()) run.due = now + batches[run.batch].wait_us * 1000LL;
                }
                open |= !run.c->closed && run.answered < run.ops.size(); // sending may have found out that it is closed
            }
            while (side_sent < p.side.size()) {
                const long long due = begin + p.side[side_sent].first * 1000LL;
                if (due > now) { next = std::min(next, due); break; }
                std::vector<std::string> args;
                if (p.side[side_sent].second == "client") {
                    Mover& mover = movers_[static_cast<size_t>(below(rng, static_cast<int>(movers_.size())))];
                    mover.c->send_all(encode({"DEBUG", "CLIENT-LB", std::to_string(one_of(rng, clients_)->id)}));
                    mover.owed++, side_sent++;
                    continue;
                }
                const std::string what = p.side[side_sent++].second;
                if (what == "grow" || what == "shrink") { // the tables of all shards, with keys that nobody else names
                    std::string bytes;
                    for (int n = 100 + below(rng, 500); n > 0 && (what == "grow" || !others_.empty()); n--, side_owed++, side_saves.push_back(false)) {
                        const std::string name = what == "grow" ? "other" + std::to_string(rng() >> 24) : others_.back();
                        if (what == "grow") others_.push_back(name);
                        else others_.pop_back();
                        bytes += what == "grow" ? encode({"SET", name, "x"}) : encode({"DEL", name});
                    }
                    side_.send_all(bytes);
                    continue;
                }
                std::istringstream words(side_command(what, rng));
                for (std::string w; words >> w;) args.push_back(w);
                if (what == "bgsave") save_.asked = now_ns();
                side_.send_all(encode(args));
                side_owed++;
                side_saves.push_back(what == "bgsave");
            }
            const auto killed = [&] {
                // What the others had been answered is still in their sockets.
                for (auto& run : runs) {
                    pollfd socket{run.c->fd, POLLIN, 0};
                    while (!run.c->closed && poll(&socket, 1, 5000) > 0) run.c->receive();
                    take_replies(h, run);
                }
                for (Op& op : h.ops)
                    if (op.answered == LLONG_MAX) op.got = {};
                std::erase_if(h.ops, [](const Op& op) { return op.sent == 0 && op.unanswered(); });
                restarted();
                return true;
            };
            if (o_.durable && (side_.closed || control_.closed || std::any_of(runs.begin(), runs.end(), [](const Run& r) { return r.c->closed; }))) return killed();
            if (side_owed || rescue >= 0) open = true;
            if (!open && side_sent == p.side.size()) {
                if (quiet > o_.stall_ms * 1'000'000LL) stale = "  for " + std::to_string(quiet / 1'000'000) + " ms nothing came from the server\n";
                // What was answered has a message, and it comes. An EXEC that did nothing sends none.
                const auto owed = [&] {
                    return std::any_of(messages.begin(), messages.end(), [&](const auto& m) { const Op& op = h.ops[static_cast<size_t>(m.second)]; return op.got.kind == ':' || op.got.kind == '*'; });
                };
                for (const long long late = now_ns() + 3'000'000'000LL; owed() && stale.empty(); listen()) {
                    if (o_.durable && (listener_->closed || control_.closed)) return killed(); // it died with the server
                    if (now_ns() > late) stale = "  a message was not delivered for 3 s\n";
                    pollfd p{listener_->fd, POLLIN, 0};
                    poll(&p, 1, 100);
                    if (p.revents) listener_->receive();
                }
                for (Op& op : h.ops)
                    if (!op.unanswered()) op.answered = std::min(op.answered, op.heard);
                for (auto& run : runs) // a WATCH without its EXEC would reach into the next history of the connection
                    if (run.watching && !run.c->closed) run.c->ask({"UNWATCH"});
                end_killed(h);
                return true;
            }
            polls.clear();
            for (auto& run : runs) polls.push_back({run.answered < run.sent && !run.c->closed ? run.c->fd : -1, POLLIN, 0});
            polls.push_back({side_owed ? side_.fd : -1, POLLIN, 0});
            now = now_ns();
            if (now >= give_up) return false;
            // Is a reply due? A pop may wait, until something has been pushed for it.
            bool due = rescue >= 0;
            for (size_t c = 0; c < runs.size(); c++)
                if (const Run& run = runs[c]; run.answered < run.sent && !run.c->closed)
                    due |= !h.ops[run.ops[run.answered]].blocking() || fed == static_cast<int>(c);
            if (due) next = std::min(next, still_due(std::max(progress, spoke), now));
            else silence_over(now), silence_ = {};
            // When nothing moves any more because pops wait, the control connection pushes something for one of them, and so on.
            if (rescue < 0 && fed < 0) {
                std::vector<int> waiting;
                bool still = !side_owed && side_sent == p.side.size();
                for (size_t c = 0; c < runs.size(); c++) {
                    const Run& run = runs[c];
                    if (run.answered == run.ops.size() || run.c->closed) continue;
                    const bool pop = run.answered < run.sent && h.ops[run.ops[run.answered]].blocking();
                    still &= pop;
                    if (pop) waiting.push_back(run.ops[run.answered]);
                }
                if (still && !waiting.empty()) {
                    if (now - progress > 400'000) {
                        const Op& pop = h.ops[one_of(rng, waiting)];
                        const Command& c = pop.commands[0];
                        meant = kills || c.verb == Verb::XRead ? -1 : pop.client - 1; // XREAD can wait for a later entry
                        const std::string key = "k" + std::to_string(c.verb == Verb::BLMove ? c.keys[0] : one_of(rng, c.keys));
                        const std::string element = "r" + std::to_string(++rescued);
                        const bool sorted = c.verb == Verb::BZPopMin || c.verb == Verb::BZPopMax || c.verb == Verb::BZMPop;
                        const bool stream = c.verb == Verb::XRead || c.verb == Verb::XReadGroup;
                        Op op = single(sorted ? std::vector<std::string>{"ZADD", key, std::to_string(100 + rescued), element}
                                       : stream ? std::vector<std::string>{"XADD", key, "7-*", "f", element}
                                                : std::vector<std::string>{"RPUSH", key, element});
                        op.sent = spoke = now;
                        control_.send_all(wire(control_, op));
                        rescue = static_cast<int>(h.ops.size());
                        h.ops.push_back(std::move(op));
                    } else next = std::min(next, progress + 400'000);
                }
            }
            polls.push_back({rescue >= 0 ? control_.fd : -1, POLLIN, 0});
            polls.push_back({messages.empty() ? -1 : listener_->fd, POLLIN, 0});
            const long long wait = std::max(0LL, next - now);
            timespec t{wait / 1'000'000'000, wait % 1'000'000'000};
            const long long before = now_ns();
            const int ready = ppoll(polls.data(), polls.size(), &t, nullptr);
            quiet = std::max(quiet, waited += now_ns() - before);
            if (ready <= 0) continue;
            waited = 0;
            for (size_t c = 0; c < runs.size(); c++) {
                if (!polls[c].revents) continue;
                Run& run = runs[c];
                if (!run.c->receive()) continue;
                const size_t before = run.answered;
                progress = take_replies(h, run);
                silence_over(progress);
                if (run.answered != before) meant = fed = -1;
            }
            if (polls.back().revents && listener_->receive()) listen();
            if (polls[runs.size() + 1].revents && control_.receive()) {
                size_t at = 0;
                Reply r;
                while (rescue >= 0 && at < control_.in.size() && parse(control_.in, at, r)) {
                    const bool pushed = r.kind != '-';
                    if (!accept(h.ops[rescue], rescue_frames, std::move(r))) continue; // of the SELECT in front
                    if (pushed) fed = meant;
                    h.ops[rescue].answered = progress = now_ns();
                    silence_over(progress);
                    rescue = -1;
                }
                control_.in.erase(0, at);
            }
            if (polls[runs.size()].revents && side_.receive()) {
                size_t at = 0;
                Reply r;
                for (; at < side_.in.size() && parse(side_.in, at, r); side_owed--, side_saves.pop_front())
                    if (side_saves.front() && r.kind == '+') save_.sent = save_.asked, save_.answered = r.text == "Background saving started" ? now_ns() : 0; // else: scheduled
                side_.in.erase(0, at);
            }
        }
    }

    // Connections that were killed: what they never sent has no part in the history. New ones take their places.
    void end_killed(History& h) {
        bool any = false;
        for (auto& c : clients_)
            if (c->closed) c = connected(), any = true;
        if (any) std::erase_if(h.ops, [](const Op& op) { return op.sent == 0 && op.unanswered(); });
    }

    // "handoff" becomes DEBUG HANDOFF of the shard of a key to some worker, "kill" CLIENT KILL of some connection.
    std::string side_command(const std::string& what, Rng& rng) {
        if (what == "kill") {
            Connection& victim = *one_of(rng, clients_);
            victim.may_close = true;
            return "CLIENT KILL ID " + std::to_string(victim.id);
        }
        if (what == "handoff" && !by_worker_.empty()) {
            const auto& name = keys_[below(rng, static_cast<int>(keys_.size()))];
            for (const auto& [w, shards] : by_worker_)
                for (const auto& [s, names] : shards)
                    if (std::find(names.begin(), names.end(), name) != names.end())
                        return "DEBUG HANDOFF " + std::to_string(s) + " " + std::to_string(below(rng, workers()));
        }
        if (what == "bgsave") return "BGSAVE";
        if (what == "rewrite") return "BGREWRITEAOF";
        return what;
    }
};

// Judges histories under the rules of a mode, and says what is wrong with one.
class Judge {
public:
    Checker checker;
    LagChecker lag;
    long long lagged = 0; // histories that need what the default order leaves open

    explicit Judge(const std::string& rules, const std::set<std::string>& known = {})
        : rules_(rules == "redis" ? Rules::Redis : rules == "strict" ? Rules::Strict : Rules::Relaxed) {
        checker.pops_look_apart = lag.pops_look_apart = known.count("pops");
        lag.own_splits_groups = known.count("own-splits");
        lag.xread_looks_apart = known.count("xread-apart");
        lag.old_instant = known.count("old-instant");
        lag.sources_older = known.count("sources");
        checker.keys_twice(known.count("keys-twice"));
        lag.keys_twice(known.count("keys-twice"));
    }
    Verdict judge(const History& h) {
        Verdict v = checker.check(h, rules_);
        with_lag_ = false;
        if (rules_ != Rules::Relaxed || v.kind == Verdict::Fits) return v;
        v = lag.check(h);
        with_lag_ = true;
        lagged += v.kind == Verdict::Fits;
        return v;
    }
    std::string explain(const History& h, const Verdict& v) {
        return (with_lag_ ? lag.explain(v) : checker.explain(h, rules_, v)) + core(h);
    }
    // A history without some of its reads has every order that the whole one has. So the reads that can go while there is still
    // no order say nothing about the fault, and the others are what contradicts it.
    std::string core(const History& h) {
        History less = h;
        std::vector<int> number(h.ops.size());
        for (size_t i = 0; i < number.size(); i++) number[i] = static_cast<int>(i);
        for (size_t i = less.ops.size(); i-- > 0;) {
            const Op& op = less.ops[i];
            if (!inert(op)) continue;
            bool watched = false;
            for (const Op& other : less.ops) watched |= op.exec && other.client == op.client && other.commands[0].verb == Verb::Watch;
            if (watched) continue;
            History without = less;
            without.ops.erase(without.ops.begin() + static_cast<long>(i));
            const Verdict v = with_lag_ ? lag.check(without) : checker.check(without, rules_);
            if (v.kind != Verdict::Violation) continue;
            less = std::move(without);
            number.erase(number.begin() + static_cast<long>(i));
        }
        std::string out = "  what is left when the reads go that have no part in it (" + std::to_string(less.ops.size()) + " commands):";
        for (int i : number) out += " " + std::to_string(i);
        return out + "\n";
    }

private:
    Rules rules_;
    bool with_lag_ = false;
};

// How a program fails: 0 not at all in so many runs, 1 no legal order, 2 a reply did not come.
int fails(Driver& driver, Judge& judge, const Program& p, int tries, Rng& rng, History& h, Verdict& v, int* needed = nullptr) {
    for (int i = 0; i < tries; i++) {
        if (!driver.run(p, rng, h)) {
            if (needed) *needed = i + 1;
            return 2;
        }
        v = judge.judge(h);
        if (v.kind == Verdict::Violation || !driver.stale.empty()) {
            if (needed) *needed = i + 1;
            return 1;
        }
    }
    return 0;
}

// Leaves out whatever is not needed for the failure: clients, batches, commands, hooks, first values.
Program shrink(Driver& driver, Judge& judge, Program p, Rng& rng, double seconds) {
    History h;
    Verdict v;
    int needed = 1, worst = 0;
    for (int i = 0; i < 3; i++) {
        if (fails(driver, judge, p, 20000, rng, h, v, &needed) != 1) return p;
        worst = std::max(worst, needed);
    }
    fprintf(stderr, "shrinking: %zu commands, fails about once in %d runs\n", p.commands(), worst);
    const long long end = now_ns() + static_cast<long long>(seconds * 1e9);
    const auto still = [&](const Program& q) {
        const int tries = std::min(30000, worst * 6 + 200);
        if (fails(driver, judge, q, tries, rng, h, v, &needed) != 1) return false;
        worst = std::max(needed, worst / 2);
        return true;
    };
    for (bool again = true; again && now_ns() < end;) {
        again = false;
        const auto attempt = [&](Program q) {
            if (now_ns() > end || !still(q)) return false;
            p = std::move(q);
            again = true;
            return true;
        };
        for (size_t c = p.clients.size(); c-- > 0;) {
            Program q = p;
            q.clients.erase(q.clients.begin() + static_cast<long>(c));
            attempt(std::move(q));
        }
        for (size_t i = p.hooks.size(); i-- > 0;) {
            Program q = p;
            q.hooks.erase(q.hooks.begin() + static_cast<long>(i));
            attempt(std::move(q));
        }
        for (size_t i = p.side.size(); i-- > 0;) {
            Program q = p;
            q.side.erase(q.side.begin() + static_cast<long>(i));
            attempt(std::move(q));
        }
        for (size_t c = 0; c < p.clients.size(); c++)
            for (size_t b = p.clients[c].size(); b-- > 0;) {
                Program q = p;
                q.clients[c].erase(q.clients[c].begin() + static_cast<long>(b));
                if (q.clients[c].empty() || attempt(std::move(q))) continue;
                for (size_t i = p.clients[c][b].ops.size(); i-- > 0;) {
                    q = p;
                    auto& ops = q.clients[c][b].ops;
                    ops.erase(ops.begin() + static_cast<long>(i));
                    if (ops.empty() || attempt(std::move(q))) continue;
                    if (!p.clients[c][b].ops[i].exec) continue;
                    for (size_t j = p.clients[c][b].ops[i].commands.size(); j-- > 0 && p.clients[c][b].ops[i].commands.size() > 1;) {
                        q = p;
                        auto& inner = q.clients[c][b].ops[i].commands;
                        inner.erase(inner.begin() + static_cast<long>(j));
                        attempt(std::move(q));
                    }
                }
                if (p.clients[c][b].wait_us || p.clients[c][b].in_flight) {
                    q = p;
                    q.clients[c][b].wait_us = q.clients[c][b].in_flight = 0;
                    attempt(std::move(q));
                }
            }
        for (size_t i = p.start.size(); i-- > 0;) {
            Program q = p;
            q.start.erase(q.start.begin() + static_cast<long>(i));
            attempt(std::move(q));
        }
        fprintf(stderr, "shrinking: %zu commands, once in %d runs\n", p.commands(), worst);
    }
    return p;
}

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    for (std::string w; std::getline(in, w, ',');) out.push_back(w);
    return out;
}

} // namespace

int main(int argc, char** argv) {
    Options o;
    if (argc == 4 && std::string(argv[1]) == "witness") return witness(argv[2], std::atoi(argv[3]));
    if (argc > 3 && std::string(argv[1]) == "check") {
        std::string rules = argv[2]; // "default+pops+own-splits": with these known defects
        std::set<std::string> known;
        for (size_t plus; (plus = rules.rfind('+')) != std::string::npos; rules.resize(plus)) known.insert(rules.substr(plus + 1));
        Judge judge(rules, known);
        int bad = 0;
        for (int i = 3; i < argc; i++) {
            std::ifstream in(argv[i]);
            int n = 0;
            for (const History& h : parse_histories(in)) {
                const Verdict v = judge.judge(h);
                printf("%s #%d: %s, %zu commands, %llu steps\n", argv[i], ++n,
                       v.kind == Verdict::Fits ? "fits" : v.kind == Verdict::Undecided ? "undecided" : "NO LEGAL ORDER", h.ops.size(), v.steps);
                bad += v.kind == Verdict::Violation;
                if (v.kind == Verdict::Violation && std::getenv("EXPLAIN")) printf("%s", judge.explain(h, v).c_str());
            }
        }
        return bad ? 1 : 0;
    }
    if (argc < 3) {
        fprintf(stderr, "hunt HOST PORT [options]: see the head of hunt.cc\n");
        return 2;
    }
    o.host = argv[1];
    o.port = std::atoi(argv[2]);
    for (int i = 3; i < argc; i++) {
        const std::string a = argv[i];
        const auto value = [&] { return std::string(i + 1 < argc ? argv[++i] : ""); };
        if (a == "--rules") o.rules = value();
        else if (a == "--seconds") o.seconds = std::stod(value());
        else if (a == "--histories") o.histories = std::stoll(value());
        else if (a == "--seed") o.seed = std::stoull(value());
        else if (a == "--out") o.out = value();
        else if (a == "--replay") o.replay = value();
        else if (a == "--tries") o.tries = std::stoi(value());
        else if (a == "--timeout-ms") o.timeout_ms = std::stoi(value());
        else if (a == "--stall-ms") o.stall_ms = std::atoi(value().c_str());
        else if (a == "--late-ms") o.late_ms = std::atoi(value().c_str());
        else if (a == "--look") o.look = value();
        else if (a == "--witness") o.witness = value();
        else if (a == "--connections") o.connections = std::stoi(value());
        else if (a == "--mix") o.shape.only_mixes = split(value());
        else if (a == "--kinds") o.shape.only_kinds = split(value());
        else if (a == "--side") {
            o.shape.side = split(value());
            const auto has = [&](const char* what) { return std::count(o.shape.side.begin(), o.shape.side.end(), what) != 0; };
            if (has("kill") && has("oom")) { // a command without an answer would have been refused, or not: nothing to check
                fprintf(stderr, "--side kill and --side oom exclude each other\n");
                return 2;
            }
        }
        else if (a == "--known") for (auto& k : split(value())) o.shape.known.insert(k);
        else if (a == "--big") o.shape.big = true;
        else if (a == "--single") o.shape.single = true;
        else if (a == "--hooks") o.shape.hooks = true;
        else if (a == "--keep-going") o.keep_going = true;
        else if (a == "--no-shrink") o.shrink = false;
        else if (a == "--shrink") o.smaller = std::atof(value().c_str());
        else if (a == "--verbose") o.verbose = true;
        else if (a == "--names") o.names = value();
        else if (a == "--durable") o.durable = true;
        else if (a == "--alone") o.alone = true;
        else if (a == "--small") o.small = true;
        else if (a == "--cache") o.cache = true;
        else if (a == "--reader") o.reader = value();
        else {
            fprintf(stderr, "no option %s\n", a.c_str());
            return 2;
        }
    }
    patient = o.durable;
    o.shape.killed = o.durable || std::count(o.shape.side.begin(), o.shape.side.end(), "kill");
    if (!o.durable) alone(o.port); // otherwise several share the server, each with names of its own
    o.shape.shared = o.durable && !o.alone;
    for (const auto& mix : mixes())
        if (o.shape.shared && takes_databases(mix) && std::count(o.shape.only_mixes.begin(), o.shape.only_mixes.end(), mix.name)) {
            fprintf(stderr, "--mix %s takes whole databases: --durable needs --alone for it\n", mix.name.c_str());
            return 2;
        }
    Driver driver(o);
    Judge judge(o.rules, o.shape.known);
    o.shape.workers = driver.workers();
    o.shape.exact_dbsize = o.rules == "default";
    o.shape.strict = o.rules == "strict";
    History h;
    const long long begin = now_ns();
    const auto elapsed = [&] { return static_cast<double>(now_ns() - begin) / 1e9; };

    const auto report = [&](const Program& p, const Verdict& v, const std::string& title) {
        std::string out = "# " + title + "\n" + text(p) + "end\n\n# what was seen (number, client, us sent .. answered):\n" + text(h);
        out += "#" + driver.places() + "\n" + driver.since_start(h) + driver.stale;
        if (v.kind == Verdict::Violation) out += judge.explain(h, v);
        return out;
    };

    if (!o.replay.empty()) {
        std::ifstream in(o.replay);
        const Program p = parse_program(in);
        last_words = [&] { printf("CRASH\n%send\n\n%s", text(p).c_str(), text(h).c_str()); };
        Rng rng(o.seed);
        Verdict v;
        int needed = 0;
        const int how = fails(driver, judge, p, o.tries, rng, h, v, &needed);
        if (!how) {
            const std::string rest = o.durable ? "" : driver.left_over();
            if (rest.empty()) printf("ok: %d runs of the program, a legal order for each, no reply later than %.1f ms\n", o.tries, static_cast<double>(driver.latest) / 1e6);
            else printf("# after %d runs of the program: %s\n%send\n", o.tries, rest.c_str(), text(p).c_str());
            return !rest.empty();
        }
        printf("%s", report(p, v, how == 2 ? "a reply did not come, run " + std::to_string(needed) : (v.kind == Verdict::Violation ? "no legal order (" : "see the last line (") + o.rules + "), run " + std::to_string(needed)).c_str());
        if (how == 1 && o.smaller > 0) {
            fflush(stdout);
            const Program small = shrink(driver, judge, p, rng, o.smaller);
            if (fails(driver, judge, small, 30000, rng, h, v, &needed) == 1)
                printf("SMALL\n%s", report(small, v, "no legal order (" + o.rules + "), run " + std::to_string(needed)).c_str());
        }
        return 1;
    }

    long long histories = 0, commands = 0, undecided = 0, violations = 0, steps = 0;
    for (uint64_t n = 0; elapsed() < o.seconds && histories < o.histories; n++) {
        const uint64_t seed = o.seed * 1'000'003 + n;
        const Program p = make_program(seed, o.shape);
        Rng rng(seed ^ 0x5bd1e995);
        last_words = [&] {
            const std::string out = "# seed " + std::to_string(seed) + ": the server went away\n" + text(p) + "end\n\n" + text(h);
            std::ofstream(o.out + "/crash-" + std::to_string(seed) + ".txt") << out;
            printf("CRASH\n%s", out.c_str());
            fflush(stdout);
        };
        if (n % 256 == 255 && !o.shape.side.empty()) driver.locate();
        if (!driver.run(p, rng, h)) {
            const std::string out = report(p, {}, "seed " + std::to_string(seed) + ": a reply did not come within " + std::to_string(o.timeout_ms) + " ms");
            std::ofstream(o.out + "/hang-" + std::to_string(seed) + ".txt") << out;
            printf("HANG\n%s", out.c_str());
            return 1;
        }
        histories++;
        commands += static_cast<long long>(h.ops.size());
        const Verdict v = o.shape.big ? Verdict{} : judge.judge(h);
        steps += static_cast<long long>(v.steps);
        if (v.kind == Verdict::Undecided) undecided++;
        if (o.verbose) printf("%s%s\n", text(p).c_str(), text(h).c_str());
        if (v.kind != Verdict::Violation && driver.stale.empty()) continue;
        violations++;
        std::string out = report(p, v, "seed " + std::to_string(seed) + (v.kind == Verdict::Violation ? ": no legal order (" : ": see the last line (") + o.rules + ")");
        std::ofstream(o.out + "/violation-" + std::to_string(seed) + ".txt") << out;
        printf("VIOLATION\n%s", out.c_str());
        fflush(stdout);
        if (o.shrink) {
            const Program small = shrink(driver, judge, p, rng, 120);
            Verdict sv;
            if (fails(driver, judge, small, 30000, rng, h, sv) == 1) {
                out = report(small, sv, "seed " + std::to_string(seed) + ", the smallest program that still fails (" + o.rules + ")");
                std::ofstream(o.out + "/small-" + std::to_string(seed) + ".txt") << out;
                printf("SMALL\n%s", out.c_str());
            }
        }
        if (!o.keep_going) break;
    }
    driver.hooks({});
    if (const std::string rest = o.durable || violations ? "" : driver.left_over(); !rest.empty()) {
        violations++;
        std::ofstream(o.out + "/violation-rest-" + std::to_string(o.seed) + ".txt") << "# after seed " << o.seed << ": " << rest << "\n";
        printf("VIOLATION\n# %s\n", rest.c_str());
    }
    if (const std::string wakes = o.durable ? "" : driver.wakes_missed(); !wakes.empty()) {
        violations++;
        std::ofstream(o.out + "/violation-wakes-" + std::to_string(o.seed) + ".txt") << "# after seed " << o.seed << ": " << wakes << "\n";
        printf("VIOLATION\n# %s\n", wakes.c_str());
    }
    if (o.durable) printf("%d of the histories met the end of the server\n", driver.crashes);
    if (driver.kept) printf("%lld replies were still held by clients with CLIENT TRACKING, and all of them right\n", driver.kept);
    if (driver.files) printf("%lld saved files were read, %lld of these saves were scheduled first\n", driver.files, driver.scheduled);
    if (driver.moved) printf("%lld times a connection went to another worker\n", driver.moved);
    if (driver.latest) printf("the longest time without a reply that was due, and no fault of the machine: %.1f ms\n", static_cast<double>(driver.latest) / 1e6);
    if (driver.unknown) printf("%lld times replies were late while a page of the program came from the disk\n", driver.unknown);
    if (driver.witnessed) printf("%lld times replies were late, and those of the witness as well\n", driver.witnessed);
    printf("%s: %lld histories, %lld commands, %lld without a legal order, %lld undecided, %lld show what the default order leaves open, %.1f s, %.0f histories/s, %.0f steps each\n",
           violations ? "FAIL" : "ok", histories, commands, violations, undecided, judge.lagged, elapsed(), static_cast<double>(histories) / elapsed(),
           static_cast<double>(steps) / static_cast<double>(std::max(1LL, histories)));
    return violations ? 1 : 0;
}
