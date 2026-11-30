// Host-side stand-in for launchd's bootstrap port until the real launchd runs. Serves the
// launchd "job" MIG subsystem (requests 400..., replies +100) as a kernel object.
#pragma once
#include <map>
#include <memory>
#include <string>

#include "kern/ipc/ipc.h"

namespace kern {

class Kernel;

class Bootstrap {
public:
    explicit Bootstrap(Kernel& k);
    ipc::PortRef port() const { return port_; }
    void handle(Task& sender, std::unique_ptr<ipc::Message> m);

    struct Service {
        ipc::PortRef port;
        bool checked_in = false;   // receive right handed to a guest
        int pid = 0;
    };
    std::map<std::string, Service> services;

private:
    Kernel& k_;
    ipc::PortRef port_;
};

}  // namespace kern
