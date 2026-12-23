#include "jb_boot.h"

namespace jb {

Outcome apply(const Files& f) {
    Outcome out;
    if (!f.installer) ipsw::repair_setuid_marks(f.bootstrap, f.overlay);
    // Overlays jailbroken before the toolchain links existed get them too.
    else if (ipsw::overlay_jailbroken(f.overlay)) ipsw::install_toolchain_links(f.overlay);
    if (f.install) {
        ipsw::JailbreakResult r;
        if (f.installer) r = ipsw::install_installer(f.bootstrap, f.overlay);
        else {
            ipsw::JailbreakOptions o;
            o.tarball = f.bootstrap;
            o.rootfs = f.rootfs;
            o.overlay = f.overlay;
            r = ipsw::install_bootstrap(o);
        }
        out.ok = r.ok;
        out.error = r.error;
        out.files = r.files;
    }
    // iOS 8 and 9: the boot job and uicache, again on every start.
    out.boot_job = seed_boot(f.overlay, f.rootfs, f.syslogd_wrap, f.uicache);
    return out;
}

}  // namespace jb
