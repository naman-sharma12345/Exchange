// kx-supervisor - the init system of a KernelX instance.
//
//   kx-supervisor [--manifest kernelx.manifest] [--instance main] [--data data/main]
//                 [--bin DIR] [--only engine,services] [--quiet]
//
// * Every process group (engine, services, agents...) lives in its own Job Object with its own
//   limits: per-process commit cap, CPU rate cap, kill-on-close. Closing the supervisor (even
//   by TerminateProcess) closes the job handles, and the kernel kills every child: no orphans.
// * Process exits arrive as job notifications on one I/O completion port: no polling thread
//   per child, no WaitForMultipleObjects 64-handle limit.
// * Restarts use exponential backoff; a crash loop (8 starts in 60 s) parks the process in
//   'failed' until someone starts it again.
// * Engines are failover-aware: when the primary dies its hot standby promotes itself; the
//   supervisor waits until the registry shows the promotion, then starts a fresh standby.
// * A shared page "<inst>.supervisor" exposes the process table, job accounting and an event
//   log, plus a command mailbox (kill / stop / start / restart / kill-group) - the gateway's
//   chaos buttons and kxctl post into it.
// * Each child's stdout/stderr goes to <data>/logs/<name>.log; crashes leave minidumps in
//   <data>/dumps (each process installs the handler itself).

#include "kx/ipc/layout.hpp"
#include "kx/ipc/services.hpp"
#include "kx/win/clock.hpp"
#include "kx/win/crash.hpp"
#include "kx/win/iocp.hpp"
#include "kx/win/job.hpp"
#include "kx/win/process.hpp"
#include "kx/win/shared_section.hpp"
#include "kx/win/shutdown.hpp"
#include "kx/win/sync.hpp"
#include "kx/win/win.hpp"

#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace kx;
using ipc::ProcState;
using schema::u32;
using schema::u64;

namespace {

constexpr u64 kMs = 1'000'000ULL;
constexpr u64 kSec = 1'000'000'000ULL;

enum class Restart { Always, OnFailure, Never };

struct ProcSpec {
    std::string name;
    std::string group;
    std::string engine_role;  // "primary" / "replica" for engines, empty otherwise
    std::string exe;
    std::vector<std::string> args;
    Restart restart{Restart::Always};
};

struct GroupSpec {
    std::string name;
    u64 memory{0};
    u32 cpu{0};
};

struct Manifest {
    std::string instance{"main"};
    std::string data;
    std::vector<GroupSpec> groups;
    std::vector<ProcSpec> procs;
};

u64 parse_size(const std::string& v) {
    if (v.empty()) {
        return 0;
    }
    u64 mult = 1;
    std::string n = v;
    const char last = static_cast<char>(std::toupper(static_cast<unsigned char>(v.back())));
    if (last == 'K' || last == 'M' || last == 'G') {
        mult = last == 'K' ? 1024ULL : last == 'M' ? 1024ULL * 1024 : 1024ULL * 1024 * 1024;
        n.pop_back();
    }
    return std::stoull(n) * mult;
}

Manifest parse_manifest(std::istream& in) {
    Manifest m;
    std::string line;
    int lineno = 0;
    while (std::getline(in, line)) {
        ++lineno;
        if (auto h = line.find('#'); h != std::string::npos) {
            line.resize(h);
        }
        std::istringstream ss(line);
        std::vector<std::string> tok;
        for (std::string t; ss >> t;) {
            tok.push_back(t);
        }
        if (tok.empty()) {
            continue;
        }
        auto kv = [](const std::string& t) -> std::optional<std::pair<std::string, std::string>> {
            const auto eq = t.find('=');
            if (eq == std::string::npos || t.starts_with("--")) {
                return std::nullopt;
            }
            return std::make_pair(t.substr(0, eq), t.substr(eq + 1));
        };
        if (tok[0] == "instance" && tok.size() == 2) {
            m.instance = tok[1];
        } else if (tok[0] == "data" && tok.size() == 2) {
            m.data = tok[1];
        } else if (tok[0] == "group" && tok.size() >= 2) {
            GroupSpec g;
            g.name = tok[1];
            for (std::size_t i = 2; i < tok.size(); ++i) {
                if (auto p = kv(tok[i])) {
                    if (p->first == "memory") {
                        g.memory = parse_size(p->second);
                    } else if (p->first == "cpu") {
                        g.cpu = static_cast<u32>(std::stoul(p->second));
                    }
                }
            }
            m.groups.push_back(g);
        } else if (tok[0] == "process" && tok.size() >= 3) {
            ProcSpec p;
            p.name = tok[1];
            p.group = "default";
            std::size_t i = 2;
            for (; i < tok.size(); ++i) {
                auto pr = kv(tok[i]);
                if (!pr) {
                    break;
                }
                if (pr->first == "group") {
                    p.group = pr->second;
                } else if (pr->first == "engine") {
                    p.engine_role = pr->second;
                } else if (pr->first == "restart") {
                    p.restart = pr->second == "never" ? Restart::Never
                                : pr->second == "on-failure" ? Restart::OnFailure
                                                             : Restart::Always;
                }
            }
            if (i >= tok.size()) {
                throw std::runtime_error("manifest line " + std::to_string(lineno) + ": missing executable");
            }
            p.exe = tok[i++];
            p.args.assign(tok.begin() + static_cast<std::ptrdiff_t>(i), tok.end());
            m.procs.push_back(p);
        } else {
            throw std::runtime_error("manifest line " + std::to_string(lineno) + ": cannot parse '" + line + "'");
        }
    }
    return m;
}

constexpr const char* kDefaultManifest = R"(# KernelX default manifest
#   group   <name> memory=<per-process commit cap> cpu=<hard CPU rate cap, % of the machine>
#   process <name> group=<job> [engine=primary|replica] [restart=always|on-failure|never] <exe> <args...>
# Every command also gets --instance and --data (and engines --role) from the supervisor.
group engine   memory=0     cpu=0
group services memory=1G    cpu=0
group agents   memory=256M  cpu=50

process engine-a group=engine engine=primary kx-engine --durability os --checkpoint-every 200000 --quiet
process engine-b group=engine engine=replica kx-engine --durability os --quiet
process candles  group=services kx-candles
process gateway  group=services kx-gateway --port 8080
process mm-1     group=agents kx-agent --name mm-1 --strategy mm --symbols KXOS,KXOS.B,NQSYN --rate 10
process mm-2     group=agents kx-agent --name mm-2 --strategy mm --symbols BTCUSDT,ETHUSDT --rate 10 --spread-bps 4
process noise-1  group=agents kx-agent --name noise-1 --strategy noise --rate 25
process noise-2  group=agents kx-agent --name noise-2 --strategy noise --rate 25
process momentum group=agents kx-agent --name momentum --strategy momentum --rate 5
process sniper   group=agents kx-agent --name sniper --strategy sniper --symbols KXOS,KXOS.B
)";

std::string describe_exit(u32 code) {
    char hex[16];
    std::snprintf(hex, sizeof(hex), "0x%08X", code);
    switch (code) {
        case 0: return "exited cleanly";
        case 0xDEAD: return "killed (chaos command)";
        case 0xC0000005: return std::string("crashed: access violation (") + hex + ")";
        case 0xC00000FD: return std::string("crashed: stack overflow (") + hex + ")";
        case 0xC0000409: return std::string("crashed: fail-fast / stack buffer overrun (") + hex + ")";
        case 0xC0000017: return std::string("crashed: out of memory (") + hex + ")";
        case 0xC000013A: return "stopped by Ctrl+C";
        case 3: return "terminated (std::terminate / abort)";
        default:
            if (code >= 0xC0000000) {
                return std::string("crashed (") + hex + ")";
            }
            return "exited with code " + std::to_string(code);
    }
}

class Supervisor {
public:
    Supervisor(Manifest m, fs::path bin, fs::path data, bool quiet, std::vector<std::string> only)
        : m_(std::move(m)), bin_(std::move(bin)), data_(std::move(data)), quiet_(quiet), only_(std::move(only)) {
        fs::create_directories(data_ / "logs");
        fs::create_directories(data_ / "dumps");
        port_ = win::CompletionPort::create(1);
        for (std::size_t gi = 0; gi < m_.groups.size(); ++gi) {
            add_group(m_.groups[gi]);
        }
        for (const ProcSpec& p : m_.procs) {
            if (!only_.empty() && std::find(only_.begin(), only_.end(), p.group) == only_.end()) {
                continue;
            }
            if (group_index(p.group) < 0) {
                add_group(GroupSpec{p.group, 0, 0});
            }
            if (procs_.size() >= ipc::kMaxProcs) {
                break;
            }
            Proc pr;
            pr.spec = p;
            pr.want = true;
            pr.state = ProcState::Waiting;
            procs_.push_back(std::move(pr));
        }
        section_ = win::SharedSection::create_or_open(ipc::section_name(m_.instance, "supervisor"),
                                                      sizeof(ipc::SupervisorSection));
        sec_ = section_.as<ipc::SupervisorSection>();
        if (section_.created() || sec_->magic != ipc::kSupervisorMagic) {
            new (sec_) ipc::SupervisorSection{};
            sec_->magic = ipc::kSupervisorMagic;
        }
        for (auto& c : sec_->commands) {
            c.state.store(0);
        }
        sec_->supervisor_pid.store(win::current_pid());
        cmd_event_ = win::Event::create(win::ResetMode::Auto, false, ipc::supervisor_event_name(m_.instance));
        st_.pid = win::current_pid();
        st_.started_ns = win::wall_clock_ns();
        event(~0u, 0, "supervisor up: " + std::to_string(procs_.size()) + " processes in " +
                          std::to_string(groups_.size()) + " job objects, instance '" + m_.instance + "'");
    }

    int run() {
        auto& stop = win::ShutdownSignal::instance();
        while (!stop.requested()) {
            // Job notifications (process exits, memory-limit hits) arrive on the port.
            OVERLAPPED_ENTRY entries[32];
            const std::size_t n = port_.get_many(entries, 100);
            for (std::size_t i = 0; i < n; ++i) {
                on_job_message(static_cast<std::size_t>(entries[i].lpCompletionKey),
                               entries[i].dwNumberOfBytesTransferred,
                               static_cast<u32>(reinterpret_cast<std::uintptr_t>(entries[i].lpOverlapped)));
            }
            commands();
            tick();
            publish();
        }
        shutdown();
        return 0;
    }

private:
    struct Proc {
        ProcSpec spec;
        win::Process proc;
        bool running{false};
        bool want{true};
        bool restart_after_stop{false};
        ProcState state{ProcState::Stopped};
        std::string role;
        u32 restarts{0};
        u32 failures{0};
        u32 last_exit{0};
        u64 started_ns{0};
        u64 started_wall{0};
        u64 next_start_ns{0};
        u64 stop_deadline_ns{0};
        std::deque<u64> recent;
    };
    struct Group {
        GroupSpec spec;
        win::JobObject job;
        u32 mem_hits{0};
    };

    void add_group(const GroupSpec& g) {
        Group gr;
        gr.spec = g;
        gr.job = win::JobObject::create();
        win::JobLimits lim;
        lim.kill_on_close = true;
        lim.die_on_unhandled_exception = true;
        if (g.memory > 0) {
            lim.process_memory = static_cast<std::size_t>(g.memory);
        }
        if (g.cpu > 0) {
            lim.cpu_rate_percent = g.cpu;
        }
        gr.job.set_limits(lim);
        gr.job.associate_completion_port(port_, groups_.size());
        groups_.push_back(std::move(gr));
    }

    int group_index(const std::string& name) const {
        for (std::size_t i = 0; i < groups_.size(); ++i) {
            if (groups_[i].spec.name == name) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    Proc* by_pid(u32 pid) {
        for (Proc& p : procs_) {
            if (p.running && p.proc.pid() == pid) {
                return &p;
            }
        }
        return nullptr;
    }
    Proc* by_name(std::string_view name) {
        for (Proc& p : procs_) {
            if (p.spec.name == name) {
                return &p;
            }
        }
        return nullptr;
    }
    u32 index_of(const Proc& p) const { return static_cast<u32>(&p - procs_.data()); }

    void event(u32 proc, u32 kind, const std::string& text) {
        ipc::SupEvent& e = st_.events[st_.event_count % ipc::kSupEvents];
        e.wall_ns = win::wall_clock_ns();
        e.proc = proc;
        e.kind = kind;
        std::memset(e.text, 0, sizeof(e.text));
        std::memcpy(e.text, text.data(), std::min(text.size(), sizeof(e.text) - 1));
        ++st_.event_count;
        if (!quiet_) {
            SYSTEMTIME t{};
            ::GetLocalTime(&t);
            std::printf("%02u:%02u:%02u.%03u [supervisor] %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                        text.c_str());
            std::fflush(stdout);
        }
    }

    // ---- registry (engine state), opened lazily
    const ipc::RegistryHeader* registry() {
        if (!reg_) {
            try {
                reg_ = win::SharedSection::open(ipc::section_name(m_.instance, "registry"));
            } catch (...) {
                return nullptr;
            }
        }
        const auto* r = reg_.as<ipc::RegistryHeader>();
        return r->magic == ipc::kRegistryMagic ? r : nullptr;
    }
    bool engine_running(u32* pid = nullptr) {
        const ipc::RegistryHeader* r = registry();
        if (r == nullptr || r->engine_state.load() != 2) {
            return false;
        }
        const u32 epid = r->engine_pid.load();
        if (pid != nullptr) {
            *pid = epid;
        }
        // The registry may name a dead process (primary crashed, standby not promoted yet).
        for (Proc& p : procs_) {
            if (p.running && p.proc.pid() == epid) {
                return true;
            }
        }
        // Unsupervised engine (started by hand): trust the heartbeat.
        return win::wall_clock_ns() - r->heartbeat_ns.load() < 2 * kSec;
    }

    Proc* sibling_engine(const Proc& p) {
        for (Proc& q : procs_) {
            if (&q != &p && !q.spec.engine_role.empty()) {
                return &q;
            }
        }
        return nullptr;
    }

    // Decides whether a waiting process may start now, and with which role.
    bool ready_to_start(Proc& p, std::string& role) {
        if (!p.spec.engine_role.empty()) {
            Proc* sib = sibling_engine(p);
            if (sib == nullptr || !sib->running) {
                role = "primary";  // nobody else can serve: become the primary
                return true;
            }
            // The sibling is alive: it is (or is becoming) the primary. Start a standby only once
            // the registry shows it serving - never two promotions at once.
            u32 epid = 0;
            if (engine_running(&epid) && epid == sib->proc.pid()) {
                role = "replica";
                return true;
            }
            return false;
        }
        return engine_running();
    }

    void start(Proc& p, const std::string& role) {
        win::SpawnOptions o;
        o.executable = (bin_ / (p.spec.exe + ".exe")).string();
        if (!fs::exists(o.executable)) {
            o.executable = (bin_ / p.spec.exe).string();
        }
        o.args = p.spec.args;
        o.args.insert(o.args.end(), {"--instance", m_.instance, "--data", data_.string()});
        if (!role.empty()) {
            o.args.insert(o.args.end(), {"--role", role});
        }
        o.output_file = (data_ / "logs" / (p.spec.name + ".log")).string();
        const int gi = group_index(p.spec.group);
        o.job = gi >= 0 ? &groups_[static_cast<std::size_t>(gi)].job : nullptr;
        const u64 now = win::now_ns();
        try {
            p.proc = win::Process::spawn(o);
        } catch (const std::exception& e) {
            p.state = ProcState::Failed;
            event(index_of(p), 3, p.spec.name + ": cannot start: " + e.what());
            return;
        }
        p.running = true;
        p.role = role;
        p.state = ProcState::Running;
        p.started_ns = now;
        p.started_wall = win::wall_clock_ns();
        p.recent.push_back(now);
        while (!p.recent.empty() && now - p.recent.front() > 60 * kSec) {
            p.recent.pop_front();
        }
        event(index_of(p), 1,
              p.spec.name + " started, pid " + std::to_string(p.proc.pid()) + (role.empty() ? "" : " as " + role) +
                  " in job '" + p.spec.group + "'");
    }

    void on_job_message(std::size_t group, u32 msg, u32 pid) {
        ++st_.iocp_messages;
        const auto m = static_cast<win::JobMessage>(msg);
        if (m == win::JobMessage::ExitProcess || m == win::JobMessage::AbnormalExitProcess) {
            if (Proc* p = by_pid(pid)) {
                exited(*p);
            }
        } else if (m == win::JobMessage::ProcessMemoryLimit || m == win::JobMessage::JobMemoryLimit) {
            if (group < groups_.size()) {
                ++groups_[group].mem_hits;
            }
            Proc* p = by_pid(pid);
            event(p ? index_of(*p) : ~0u, 4,
                  (p ? p->spec.name : "pid " + std::to_string(pid)) + " hit the job's memory limit (" +
                      std::to_string((group < groups_.size() ? groups_[group].spec.memory : 0) >> 20) +
                      " MiB): allocation refused by the kernel");
        }
    }

    void exited(Proc& p) {
        p.proc.wait(1'000);
        const u32 code = p.proc.exit_code().value_or(0);
        p.running = false;
        p.last_exit = code;
        const u64 now = win::now_ns();
        const bool crash = code != 0 && code != 0xC000013A;
        event(index_of(p), crash ? 3u : 2u, p.spec.name + " (pid " + std::to_string(p.proc.pid()) + ") " + describe_exit(code));
        const bool stopping = win::ShutdownSignal::instance().requested();
        if (stopping || !p.want) {
            p.state = ProcState::Stopped;
            if (p.restart_after_stop && !stopping) {
                p.restart_after_stop = false;
                p.want = true;
                p.state = ProcState::Waiting;
            }
            return;
        }
        if (p.spec.restart == Restart::Never || (p.spec.restart == Restart::OnFailure && code == 0)) {
            p.state = ProcState::Stopped;
            return;
        }
        if (p.recent.size() >= 8 && now - p.recent.front() < 60 * kSec) {
            p.state = ProcState::Failed;
            event(index_of(p), 3, p.spec.name + ": crash loop (8 starts in 60 s) - giving up until started again");
            return;
        }
        p.failures = now - p.started_ns > 10 * kSec ? 0 : p.failures + 1;
        const u64 delay = std::min<u64>(30 * kSec, (200 * kMs) << std::min<u32>(p.failures, 8));
        p.next_start_ns = now + delay;
        p.state = ProcState::Backoff;
        ++p.restarts;
    }

    void tick() {
        const u64 now = win::now_ns();
        // Failover detection: the registry names a different supervised engine than before.
        if (const ipc::RegistryHeader* r = registry()) {
            const u32 epid = r->engine_pid.load();
            if (epid != last_engine_pid_ && r->engine_state.load() == 2) {
                for (Proc& p : procs_) {
                    if (p.running && p.proc.pid() == epid && !p.spec.engine_role.empty()) {
                        if (last_engine_pid_ != 0 && p.role == "replica") {
                            event(index_of(p), 5, "failover: " + p.spec.name + " (pid " + std::to_string(epid) +
                                                      ") promoted itself to primary, epoch " +
                                                      std::to_string(r->engine_epoch.load()));
                        }
                        p.role = "primary";
                    }
                }
                last_engine_pid_ = epid;
            }
        }
        for (Proc& p : procs_) {
            // Safety net: job messages are not guaranteed (the port can drop them under load).
            if (p.running && p.proc.wait(0)) {
                exited(p);
            }
            if (p.running && p.stop_deadline_ns != 0 && now > p.stop_deadline_ns) {
                event(index_of(p), 6, p.spec.name + " did not stop within 10 s: terminating");
                p.proc.terminate(1);
                p.stop_deadline_ns = 0;
            }
            if (!p.running && p.state == ProcState::Backoff && now >= p.next_start_ns) {
                p.state = ProcState::Waiting;
            }
            if (!p.running && p.state == ProcState::Waiting && p.want) {
                std::string role;
                if (ready_to_start(p, role)) {
                    start(p, role);
                }
            }
        }
    }

    void commands() {
        for (auto& c : sec_->commands) {
            if (c.state.load(std::memory_order_acquire) != 2) {
                continue;
            }
            const auto op = static_cast<ipc::SupCommandOp>(c.op);
            const std::string target(c.target, strnlen(c.target, sizeof(c.target)));
            c.result = execute(op, target) ? 0 : 1;
            c.state.store(3, std::memory_order_release);
        }
    }

    bool execute(ipc::SupCommandOp op, const std::string& target) {
        if (op == ipc::SupCommandOp::KillGroup) {
            const int gi = group_index(target);
            if (gi < 0) {
                return false;
            }
            event(~0u, 6, "command: kill every process in job '" + target + "' (TerminateJobObject)");
            groups_[static_cast<std::size_t>(gi)].job.terminate(0xDEAD);
            return true;
        }
        Proc* p = by_name(target);
        if (p == nullptr && target == "engine") {
            // "engine" = whichever engine is primary right now.
            u32 epid = 0;
            if (engine_running(&epid)) {
                p = by_pid(epid);
            }
        }
        if (p == nullptr) {
            return false;
        }
        switch (op) {
            case ipc::SupCommandOp::Kill:
                if (p->running) {
                    event(index_of(*p), 6, "command: kill " + p->spec.name + " (TerminateProcess, no warning)");
                    p->proc.terminate(0xDEAD);
                }
                return true;
            case ipc::SupCommandOp::Stop:
                p->want = false;
                if (p->running) {
                    event(index_of(*p), 6, "command: stop " + p->spec.name + " (graceful)");
                    win::ShutdownSignal::request_stop(p->proc.pid());
                    p->stop_deadline_ns = win::now_ns() + 10 * kSec;
                } else {
                    p->state = ProcState::Stopped;
                }
                return true;
            case ipc::SupCommandOp::Start:
                p->want = true;
                p->failures = 0;
                p->recent.clear();
                if (!p->running) {
                    event(index_of(*p), 6, "command: start " + p->spec.name);
                    p->state = ProcState::Waiting;
                }
                return true;
            case ipc::SupCommandOp::Restart:
                if (p->running) {
                    event(index_of(*p), 6, "command: restart " + p->spec.name);
                    p->want = false;
                    p->restart_after_stop = true;
                    win::ShutdownSignal::request_stop(p->proc.pid());
                    p->stop_deadline_ns = win::now_ns() + 10 * kSec;
                } else {
                    p->want = true;
                    p->state = ProcState::Waiting;
                }
                return true;
            default:
                return false;
        }
    }

    void publish() {
        const u64 now = win::now_ns();
        if (now - last_pub_ < 250 * kMs) {
            return;
        }
        last_pub_ = now;
        // Thread counts for every process in one Toolhelp snapshot.
        std::map<u32, u32> threads;
        if (HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            for (BOOL ok = ::Process32FirstW(snap, &pe); ok; ok = ::Process32NextW(snap, &pe)) {
                threads[pe.th32ProcessID] = pe.cntThreads;
            }
            ::CloseHandle(snap);
        }
        st_.proc_count = static_cast<u32>(procs_.size());
        for (std::size_t i = 0; i < procs_.size(); ++i) {
            Proc& p = procs_[i];
            ipc::SupProc& s = st_.procs[i];
            std::memset(&s, 0, sizeof(s));
            std::memcpy(s.name, p.spec.name.data(), std::min(p.spec.name.size(), sizeof(s.name) - 1));
            std::memcpy(s.group, p.spec.group.data(), std::min(p.spec.group.size(), sizeof(s.group) - 1));
            std::memcpy(s.role, p.role.data(), std::min(p.role.size(), sizeof(s.role) - 1));
            s.state = static_cast<u32>(p.state);
            s.restarts = p.restarts;
            s.last_exit_code = p.last_exit;
            s.next_start_ns = p.next_start_ns;
            if (!p.running) {
                continue;
            }
            s.pid = p.proc.pid();
            s.started_ns = p.started_wall;
            HANDLE h = p.proc.native();
            FILETIME c{}, e{}, k{}, u{};
            if (::GetProcessTimes(h, &c, &e, &k, &u)) {
                s.cpu_kernel_ns = ((static_cast<u64>(k.dwHighDateTime) << 32) | k.dwLowDateTime) * 100;
                s.cpu_user_ns = ((static_cast<u64>(u.dwHighDateTime) << 32) | u.dwLowDateTime) * 100;
            }
            PROCESS_MEMORY_COUNTERS_EX mc{};
            if (::GetProcessMemoryInfo(h, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mc), sizeof(mc))) {
                s.working_set = mc.WorkingSetSize;
                s.private_bytes = mc.PrivateUsage;
                s.page_faults = mc.PageFaultCount;
            }
            DWORD hc = 0;
            if (::GetProcessHandleCount(h, &hc)) {
                s.handles = hc;
            }
            IO_COUNTERS io{};
            if (::GetProcessIoCounters(h, &io)) {
                s.io_read_bytes = io.ReadTransferCount;
                s.io_write_bytes = io.WriteTransferCount;
            }
            s.threads = threads.contains(s.pid) ? threads[s.pid] : 0;
        }
        st_.group_count = static_cast<u32>(std::min<std::size_t>(groups_.size(), ipc::kMaxGroups));
        for (std::size_t i = 0; i < st_.group_count; ++i) {
            Group& g = groups_[i];
            ipc::SupGroup& s = st_.groups[i];
            std::memset(&s, 0, sizeof(s));
            std::memcpy(s.name, g.spec.name.data(), std::min(g.spec.name.size(), sizeof(s.name) - 1));
            s.memory_limit = g.spec.memory;
            s.cpu_rate_percent = g.spec.cpu;
            try {
                const win::JobAccounting a = g.job.accounting();
                s.active_processes = a.active_processes;
                s.total_processes = a.total_processes;
                s.terminated_processes = a.total_terminated_processes;
                s.cpu_user_ns = a.user_time_100ns * 100;
                s.cpu_kernel_ns = a.kernel_time_100ns * 100;
                s.peak_process_memory = a.peak_process_memory;
                s.peak_job_memory = a.peak_job_memory;
            } catch (...) {
            }
            s.memory_limit_hits = g.mem_hits;
        }
        if (now - last_dump_scan_ > 5 * kSec) {
            last_dump_scan_ = now;
            u64 dumps = 0;
            std::error_code ec;
            for (const auto& e : fs::directory_iterator(data_ / "dumps", ec)) {
                dumps += e.path().extension() == ".dmp" ? 1 : 0;
            }
            st_.dumps = dumps;
        }
        st_.heartbeat_ns = win::wall_clock_ns();
        sec_->status.write(st_);
    }

    void shutdown() {
        event(~0u, 0, "shutting down: agents and services first, engines last");
        auto stop_where = [&](bool engines) {
            for (Proc& p : procs_) {
                p.want = false;
                if (p.running && (p.spec.engine_role.empty() != engines)) {
                    win::ShutdownSignal::request_stop(p.proc.pid());
                }
            }
            const u64 deadline = win::now_ns() + 10 * kSec;
            for (Proc& p : procs_) {
                if (p.running && (p.spec.engine_role.empty() != engines)) {
                    const u64 now = win::now_ns();
                    const auto left = static_cast<u32>(now < deadline ? (deadline - now) / kMs : 0);
                    if (!p.proc.wait(left)) {
                        p.proc.terminate(1);
                        p.proc.wait(2'000);
                    }
                    exited(p);
                }
            }
        };
        stop_where(false);
        // Replica first: with the primary gone it would try to promote.
        for (Proc& p : procs_) {
            if (p.running && p.role == "replica") {
                win::ShutdownSignal::request_stop(p.proc.pid());
                p.want = false;
                if (!p.proc.wait(5'000)) {
                    p.proc.terminate(1);
                }
                exited(p);
            }
        }
        stop_where(true);
        publish();
        sec_->supervisor_pid.store(0);
    }

    Manifest m_;
    fs::path bin_;
    fs::path data_;
    bool quiet_;
    std::vector<std::string> only_;
    win::CompletionPort port_;
    std::vector<Group> groups_;
    std::vector<Proc> procs_;
    win::SharedSection section_;
    ipc::SupervisorSection* sec_{nullptr};
    win::Event cmd_event_;
    win::SharedSection reg_;
    ipc::SupervisorStatus st_{};
    u32 last_engine_pid_{0};
    u64 last_pub_{0};
    u64 last_dump_scan_{0};
};

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    for (std::string t; std::getline(ss, t, ',');) {
        if (!t.empty()) {
            out.push_back(t);
        }
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        std::optional<fs::path> manifest_path;
        std::optional<std::string> instance;
        std::optional<fs::path> data;
        fs::path bin = fs::path(win::current_executable_path()).parent_path();
        bool quiet = false;
        std::vector<std::string> only;
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            auto next = [&]() -> std::string {
                if (i + 1 >= argc) {
                    throw std::runtime_error(a + " needs a value");
                }
                return argv[++i];
            };
            if (a == "--manifest") {
                manifest_path = next();
            } else if (a == "--instance") {
                instance = next();
            } else if (a == "--data") {
                data = next();
            } else if (a == "--bin") {
                bin = next();
            } else if (a == "--only") {
                only = split(next());
            } else if (a == "--quiet") {
                quiet = true;
            } else if (a == "--print-default-manifest") {
                std::fputs(kDefaultManifest, stdout);
                return 0;
            } else {
                throw std::runtime_error("unknown option " + a);
            }
        }
        Manifest m;
        if (manifest_path) {
            std::ifstream in(*manifest_path);
            if (!in) {
                throw std::runtime_error("cannot open manifest " + manifest_path->string());
            }
            m = parse_manifest(in);
        } else {
            std::istringstream in(kDefaultManifest);
            m = parse_manifest(in);
        }
        if (instance) {
            m.instance = *instance;
        }
        const fs::path d = data ? *data : (!m.data.empty() ? fs::path(m.data) : fs::path("data") / m.instance);
        win::ShutdownSignal::instance();
        win::install_crash_handler(d / "dumps", "kx-supervisor");
        Supervisor s(std::move(m), bin, fs::absolute(d), quiet, only);
        return s.run();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "kx-supervisor: %s\n", e.what());
        return 1;
    }
}
