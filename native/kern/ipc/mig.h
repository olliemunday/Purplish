// Helpers for host-side MIG servers: request field access and reply building (32-bit layouts,
// #pragma pack(4) like MIG's generated code).
#pragma once
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "kern/ipc/ipc.h"

namespace kern::ipc {

// Body of a request: for simple messages args start at 32 (after NDR); for complex ones the
// descriptors come first (28 + 12*n), then NDR, then args. `arg(i)` reads the i-th 32-bit
// word after the NDR.
struct Req {
    Message& m;
    explicit Req(Message& msg) : m(msg) {}
    uint32_t ndesc() const { return m.complex() ? m.u32(24) : 0; }
    uint32_t args_off() const { return m.complex() ? 28 + 12 * ndesc() + 8 : 32; }
    uint32_t arg(int i) const { return m.u32(args_off() + 4 * i); }
    uint64_t arg64(int i) const { return (uint64_t)arg(i) | ((uint64_t)arg(i + 1) << 32); }
    // MIG c_string[*:N] inline: {offset, count, chars[count rounded to 4]} starting at word `i`.
    // Returns the string and sets `next` to the word index after it.
    std::string cstr(int i, int* next = nullptr) const {
        uint32_t cnt = arg(i + 1);
        uint32_t off = args_off() + 4 * (i + 2);
        std::string s;
        for (uint32_t j = 0; j < cnt && off + j < m.data.size(); j++) {
            char c = (char)m.data[off + j];
            if (!c) break;
            s.push_back(c);
        }
        if (next) *next = i + 2 + (int)((cnt + 3) / 4);
        return s;
    }
    Desc* desc(int i) { return i < (int)m.descs.size() ? &m.descs[i] : nullptr; }
};

class Reply {
public:
    explicit Reply(Message& req) : id_(req.id + 100) { dest_ = std::move(req.reply); }
    Reply(Right dest, int32_t id) : id_(id) { dest_ = std::move(dest); }

    // Descriptors (must be added before body words).
    void port(Right r) {
        Desc d; d.type = 0; d.ports_type = r.type ? r.type : PORT_SEND; d.right = std::move(r); descs_.push_back(std::move(d));
    }
    void ool(std::vector<uint8_t> bytes) {
        Desc d; d.type = 1; d.ool = std::move(bytes); descs_.push_back(std::move(d));
    }
    void ool_ports(std::vector<Right> ports, uint8_t type) {
        Desc d; d.type = 2; d.ports = std::move(ports); d.ports_type = type; descs_.push_back(std::move(d));
    }
    void ndr() { u32(0); u32(1); }
    void u32(uint32_t v) { size_t o = body_.size(); body_.resize(o + 4); memcpy(&body_[o], &v, 4); }
    void u64(uint64_t v) { u32((uint32_t)v); u32((uint32_t)(v >> 32)); }
    void bytes(const void* p, size_t n) { size_t o = body_.size(); body_.resize(o + ((n + 3) & ~size_t(3)), 0); memcpy(&body_[o], p, n); }
    // c_string[*:N] out: offset, count, chars (count includes NUL, padded to 4).
    void cstr(const std::string& s) { u32(0); u32((uint32_t)s.size() + 1); bytes(s.c_str(), s.size() + 1); }

    std::unique_ptr<Message> build() {
        auto m = std::make_unique<Message>();
        m->id = id_;
        m->dest = std::move(dest_);
        size_t hdr = 24 + (descs_.empty() ? 0 : 4 + 12 * descs_.size());
        m->data.assign(hdr, 0);
        if (!descs_.empty()) {
            m->bits = 0x80000000u;
            uint32_t n = (uint32_t)descs_.size();
            memcpy(&m->data[24], &n, 4);
            for (size_t i = 0; i < descs_.size(); i++) {
                descs_[i].off = (uint32_t)(28 + 12 * i);
                m->data[descs_[i].off + 11] = descs_[i].type;
                if (descs_[i].type == 1) m->data[descs_[i].off + 9] = 1;  // copy = MACH_MSG_VIRTUAL_COPY
            }
            m->descs = std::move(descs_);
        }
        m->data.insert(m->data.end(), body_.begin(), body_.end());
        return m;
    }

    // Simple reply: NDR + RetCode (+ whatever was appended after).
    static std::unique_ptr<Message> error(Message& req, int32_t kr) {
        Reply r(req); r.ndr(); r.u32((uint32_t)kr); return r.build();
    }

private:
    int32_t id_;
    Right dest_;
    std::vector<Desc> descs_;
    std::vector<uint8_t> body_;
};

}  // namespace kern::ipc
