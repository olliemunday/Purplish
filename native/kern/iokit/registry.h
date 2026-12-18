// IOKit stand-in: an I/O Registry built from the device's flattened DeviceTree plus a few
// synthesized services, and the iokit MIG server (subsystem 2800) behind the io main port.
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "kern/ipc/ipc.h"

namespace kern {
class Kernel;
struct Task;
}

namespace kern::iokit {

// OSObject-like property values.
struct Value {
    enum Kind { Dict, Array, String, Data, Number, Bool } kind = String;
    std::vector<std::pair<std::string, std::shared_ptr<Value>>> dict;
    std::vector<std::shared_ptr<Value>> array;
    std::string str;            // String, or Data bytes
    uint64_t num = 0;
    int bits = 32;
    bool b = false;
    static std::shared_ptr<Value> s(const std::string& v) { auto x = std::make_shared<Value>(); x->kind = String; x->str = v; return x; }
    static std::shared_ptr<Value> d(const std::string& v) { auto x = std::make_shared<Value>(); x->kind = Data; x->str = v; return x; }
    static std::shared_ptr<Value> n(uint64_t v, int bits = 32) { auto x = std::make_shared<Value>(); x->kind = Number; x->num = v; x->bits = bits; return x; }
    static std::shared_ptr<Value> boolean(bool v) { auto x = std::make_shared<Value>(); x->kind = Bool; x->b = v; return x; }
    const Value* get(const std::string& k) const;
};
using ValueRef = std::shared_ptr<Value>;

// Host battery for the PMU's IOPMPowerSource (iPhone app: UIDevice). Any thread, before or after the
// registry exists: load_device_tree seeds the entry from the latest value; later calls update its
// properties and send kIOPMMessageBatteryStatusHasChanged to IOGeneralInterest clients.
// percent 0..100; charging: on external power and not full; external: on external power.
void set_host_battery(int percent, bool charging, bool external);

std::string serialize_xml(const Value& v);        // OSSerialize XML (what IOCFUnserialize reads)
ValueRef parse_xml(const std::string& text);      // IOCFSerialize XML (matching dicts, set_properties); also OSSerializeBinary (0xd3 signature)
std::string serialize_bin(const Value& v);        // OSSerializeBinary (iOS 8+ *_bin routines)

struct Entry {
    std::string name;             // IOService plane name
    std::string dt_name;          // IODeviceTree plane name (empty: not in that plane)
    std::string location;
    std::vector<std::string> classes;   // most derived first
    Value props = dict_value();   // a Dict, even when empty (IORegistryEntryCreateCFProperties
                                  // callers CFDictionaryGetValue it: a String here hit CF's HALT in configd)
    static Value dict_value() { Value v; v.kind = Value::Dict; return v; }
    Entry* parent = nullptr;
    std::vector<std::unique_ptr<Entry>> children;
    ipc::PortRef port;            // kobject port (created on first use)
    uint64_t id = 0;
    std::string user_client;      // class of the user client opened by service_open_extended
    std::vector<std::string> hidden_from;   // executable file names that matching never shows it to (register_service)
    void set(const std::string& k, ValueRef v);
    bool conforms(const std::string& cls) const;
};

struct Iter;
struct Conn;

class Registry {
public:
    static std::unique_ptr<Registry> create(Kernel& k);
    explicit Registry(Kernel& k);
    ipc::PortRef main_port() const { return main_; }

    Entry* root() { return root_.get(); }
    Entry* lookup_path(const std::string& path);
    std::string path_of(Entry* e, const std::string& plane);
    std::vector<Entry*> match(const Value& matching);
    ipc::PortRef port_of(Entry* e);

    void handle(Task& sender, std::unique_ptr<ipc::Message> m, Entry* target, Iter* it, Conn* conn);
    // Adds the flattened DeviceTree (decrypted DeviceTree.bin payload) under the platform entry,
    // or a minimal synthesized tree when `path` is empty/unreadable. Then fills IODTNVRAM.
    void load_device_tree(const std::string& path);
    // Copies the latest host battery state into the power source entry; notify: also message the
    // interest clients. Takes Ipc::mu (do not hold it).
    void apply_battery(bool notify);
    // messageClients(msg_type, arg, n) to e's IOGeneralInterest clients: n == 0 sends a zero argument word,
    // else n bytes of argument data (at most 64). Ipc::mu held. Returns how many clients were sent to.
    size_t message_interest_held(Entry* e, uint32_t msg_type, const void* arg, size_t n);

private:
    // io_service_add_interest_notification registration (IOServiceMessageUserNotification).
    struct Interest {
        Entry* e;
        std::string type;              // IOGeneralInterest, ...
        ipc::PortRef wake;             // we hold one send right
        ipc::PortRef obj;              // the notification object (msgh_local_port)
        std::vector<uint8_t> ref;      // io_async_ref_t (32 bytes) or io_async_ref64_t (64: client64)
    };
    std::vector<Interest> interests_;  // Ipc::mu
    Entry* battery_ = nullptr;
    void walk(Entry* e, std::vector<Entry*>& out);
    Kernel& k_;
    std::unique_ptr<Entry> root_;
    Entry* dt_root_ = nullptr;
    ipc::PortRef main_;
    uint64_t next_id_ = 0x100000100;
};

// Touch ID: a fingerprint match unlocks the passcode keybag, as the Secure Enclave does on a device
// (AppleKeyStore then reports extended lock state 7, "identity match reported by the keybag", to SpringBoard).
// No-op unless a passcode is set and the device is locked. Call without Ipc::mu held. True if it unlocked.
bool aks_biometric_unlock();
// iOS restart (and Erase iPhone, which replaces the overlay): the keybag state is reloaded from the overlay.
void aks_reboot();

}  // namespace kern::iokit
