#include "kern/bootstrap.h"

#include <cstdio>
#include <cstring>

#include "kern/ipc/mig.h"
#include "kern/kernel.h"

namespace kern {

using namespace ipc;

namespace {

constexpr int32_t kBootstrapUnknownService = 1102;
constexpr int32_t kBootstrapNotPrivileged = 1100;

struct BootstrapObj : KObject {
    Bootstrap* b;
    explicit BootstrapObj(Bootstrap* x) : b(x) {}
    const char* kind() const override { return "bootstrap"; }
    void handle(Kernel&, Task& s, std::unique_ptr<Message> m) override { b->handle(s, std::move(m)); }
};

// name_t is c_string[128] laid out inline (fixed 128 bytes) after the NDR.
std::string name_at(const Message& m, uint32_t off) {
    std::string s;
    for (uint32_t i = 0; i < 128 && off + i < m.data.size(); i++) {
        char c = (char)m.data[off + i];
        if (!c) break;
        s.push_back(c);
    }
    return s;
}

void hexdump(const Message& m) {
    for (size_t i = 24; i < m.data.size() && i < 24 + 192; i += 4) fprintf(stderr, "%s%08x", (i - 24) % 32 ? " " : "\n    ", m.u32(i));
    fprintf(stderr, "\n");
}

}  // namespace

Bootstrap::Bootstrap(Kernel& k) : k_(k) { port_ = k.ipc.new_port("bootstrap", std::make_shared<BootstrapObj>(this)); }

void Bootstrap::handle(Task& sender, std::unique_ptr<Message> mp) {
    Message& m = *mp;
    Req q(m);
    std::unique_ptr<Message> rep;
    auto send_right = [](const PortRef& p) { p->srights++; return Right{p, PORT_SEND}; };
    switch (m.id) {
    case 404: {  // look_up2(name, target_pid, flags) -> send right
        std::string name = name_at(m, q.args_off());
        auto it = services.find(name);
        bool found = it != services.end() && !it->second.port->dead;
        fprintf(stderr, "[bootstrap] look_up(\"%s\") from pid %d -> %s\n", name.c_str(), sender.pid, found ? "found" : "unknown");
        if (!found) { rep = Reply::error(m, kBootstrapUnknownService); break; }
        Reply r(m); r.port(send_right(it->second.port));
        rep = r.build();
        break;
    }
    case 402: {  // check_in(name) -> receive right
        std::string name = name_at(m, q.args_off());
        Service& s = services[name];
        fprintf(stderr, "[bootstrap] check_in(\"%s\") from pid %d\n", name.c_str(), sender.pid);
        if (s.checked_in && s.port && !s.port->dead) { rep = Reply::error(m, kBootstrapNotPrivileged); break; }
        if (!s.port || s.port->dead) s.port = k_.ipc.new_port(name.c_str());
        s.checked_in = true;
        s.pid = sender.pid;
        Reply r(m); r.port(Right{s.port, PORT_RECEIVE});
        rep = r.build();
        break;
    }
    case 403: {  // register(name, send right)
        std::string name = name_at(m, q.args_off());
        Desc* d = q.desc(0);
        fprintf(stderr, "[bootstrap] register(\"%s\") from pid %d\n", name.c_str(), sender.pid);
        if (d && d->right.port) {
            Service& s = services[name];
            s.port = std::move(d->right.port);  // the stand-in keeps this send right (counted in srights)
            d->right = Right{};
            s.checked_in = true;
            s.pid = sender.pid;
        }
        rep = Reply::error(m, 0);
        break;
    }
    case 406: {  // parent -> send right to our own port (no parent namespace)
        Reply r(m); r.port(send_right(port_));
        rep = r.build();
        break;
    }
    case 416: {  // swap_integer(inkey, outkey, inval u64) -> outval u64
        uint32_t inkey = q.arg(0), outkey = q.arg(1);
        uint64_t out = 0;
        int32_t kr = 0;
        switch (outkey) {
        case 0: break;
        case 4: out = 1; break;          // VPROC_GSK_MGR_PID: launchd
        case 5: out = 1; break;          // VPROC_GSK_IS_MANAGED
        case 3: out = 0; break;          // VPROC_GSK_MGR_UID
        default: kr = 1;
        }
        fprintf(stderr, "[bootstrap] swap_integer(in %u, out %u) -> %llu (kr %d)\n", inkey, outkey, (unsigned long long)out, kr);
        if (kr) { rep = Reply::error(m, kr); break; }
        Reply r(m); r.ndr(); r.u32(0); r.u64(out);
        rep = r.build();
        break;
    }
    case 420: {  // swap_complex(inkey, outkey, inval OOL) -> outval OOL (packed launch_data)
        uint32_t inkey = q.arg(0), outkey = q.arg(1);
        fprintf(stderr, "[bootstrap] swap_complex(in %u, out %u)\n", inkey, outkey);
        if (outkey != 12) { rep = Reply::error(m, 1); break; }  // only VPROC_GSK_ALLJOBS
        // launch_data_pack of an empty LAUNCH_DATA_DICTIONARY: one 24-byte record {type, ptr, count}.
        std::vector<uint8_t> packed(24, 0);
        uint64_t type = 1;  // LAUNCH_DATA_DICTIONARY
        memcpy(packed.data(), &type, 8);
        Reply r(m); r.ool(std::move(packed)); r.ndr(); r.u32(24);
        rep = r.build();
        break;
    }
    case 417: {  // log(pri, err, message): launchd forwarding its log to its parent bootstrap (us)
        uint32_t pri = m.u32(32), len = m.u32(44);
        std::string msg;
        for (uint32_t i = 0; i < len && 48 + i < m.data.size() && m.data[48 + i]; i++) msg.push_back((char)m.data[48 + i]);
        fprintf(stderr, "[launchd log] pid %d pri %u: %s\n", sender.pid, pri, msg.c_str());
        rep = Reply::error(m, 0);
        break;
    }
    default:
        fprintf(stderr, "[bootstrap] UNIMPLEMENTED id %d size %zu from pid %d -> MIG_BAD_ID; body:", m.id, m.data.size(), sender.pid);
        hexdump(m);
        rep = Reply::error(m, MIG_BAD_ID);
    }
    if (rep && rep->dest) k_.ipc.deliver(std::move(rep));
    k_.ipc.destroy_message(std::move(mp));
}

}  // namespace kern
