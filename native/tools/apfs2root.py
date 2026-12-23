#!/usr/bin/env python3
"""APFS OS image (iOS 10.3+ arm64) -> rootfs + manifest, on macOS. ipsw2root reads HFS+ only.

    python3 -I apfs2root.py <file.ipsw> <os-image.dmg name in the ipsw> <outdir> <DeviceTree.<board>.im4p name>

The dmg must be unencrypted and the DeviceTree payload plain (14G60). Writes <outdir>/{rootfs,rootfs.manifest.tsv,
DeviceTree.bin}. The image is attached read-only twice: owners on for the manifest's modes and owners, then owners off
to read the root-only files.
"""
import os, plistlib, shutil, stat, subprocess, sys, tempfile, zipfile


def attach(dmg, owners):
    out = subprocess.run(["hdiutil", "attach", "-plist", "-readonly", "-nobrowse", "-owners", owners, dmg],
                         check=True, capture_output=True).stdout
    ents = plistlib.loads(out)["system-entities"]
    mount = next(e["mount-point"] for e in ents if "mount-point" in e)
    disk = min((e["dev-entry"] for e in ents), key=len)
    return mount, disk


def detach(disk):
    subprocess.run(["hdiutil", "detach", disk], check=True, capture_output=True)


def im4p_payload(d):
    """DER SEQUENCE { "IM4P", type, version, OCTET STRING payload, ... }."""
    def tlv(p):
        n, p2 = d[p + 1], p + 2
        if n & 0x80:
            k = n & 0x7f
            n, p2 = int.from_bytes(d[p2:p2 + k], "big"), p2 + k
        return d[p], p2, n
    _, p, _ = tlv(0)
    for _ in range(3):
        _, q, n = tlv(p)
        p = q + n
    tag, q, n = tlv(p)
    assert tag == 4, "no IM4P payload"
    return d[q:q + n]


def main():
    ipsw, dmg_name, out, dt_name = sys.argv[1:5]
    root = os.path.join(out, "rootfs")
    os.makedirs(root)
    z = zipfile.ZipFile(ipsw)
    dt = next(n for n in z.namelist() if n.endswith("/" + dt_name))
    with open(os.path.join(out, "DeviceTree.bin"), "wb") as f:
        f.write(im4p_payload(z.read(dt)))
    tmp = tempfile.mkdtemp(dir=out)
    dmg = z.extract(dmg_name, tmp)

    links, dirs, denied, man = {}, [], {}, open(os.path.join(out, "rootfs.manifest.tsv"), "w")

    def copy_file(src, dst, mode):
        shutil.copyfile(src, dst)
        os.chmod(dst, (mode & 0o7777) | 0o400)

    def walk(src, rel):
        try:
            with os.scandir(os.path.join(src, rel)) as it:
                entries = list(it)
        except PermissionError:
            denied[rel] = None
            return
        for e in entries:
            r = os.path.join(rel, e.name) if rel else e.name
            if r in (".fseventsd", ".Trashes", ".file", ".mb"):
                continue
            st, d = e.stat(follow_symlinks=False), os.path.join(root, r)
            man.write("%s\t%o\t%u\t%u\n" % (r, st.st_mode, st.st_uid, st.st_gid))
            if stat.S_ISDIR(st.st_mode):
                os.makedirs(d, exist_ok=True)
                dirs.append((d, st.st_mode & 0o7777))
                walk(src, r)
            elif stat.S_ISLNK(st.st_mode):
                os.symlink(os.readlink(e.path), d)
            elif stat.S_ISREG(st.st_mode):
                if st.st_nlink > 1 and st.st_ino in links:
                    os.link(links[st.st_ino], d)
                    continue
                try:
                    copy_file(e.path, d, st.st_mode)
                    links[st.st_ino] = d
                except PermissionError:
                    denied[r] = st.st_mode

    mount, disk = attach(dmg, "on")
    try:
        walk(mount, "")
    finally:
        detach(disk)
    mount, disk = attach(dmg, "off")
    try:
        for rel, mode in list(denied.items()):
            if mode is None:
                walk(mount, rel)   # a directory: its entries go in with the mounting user as owner
            else:
                copy_file(os.path.join(mount, rel), os.path.join(root, rel), mode)
    finally:
        detach(disk)
    for d, mode in reversed(dirs):
        os.chmod(d, mode | 0o700)
    shutil.rmtree(tmp)


if __name__ == "__main__":
    main()
