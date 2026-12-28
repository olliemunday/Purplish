#!/usr/bin/env python3
# Writes legal/idevice-crates.txt: the licences of the Rust crates inside StikJIT's prebuilt libidevice_ffi.a.
# Run again when external-sources/StikJIT/idevice/libidevice_ffi.a changes:
#   git clone https://github.com/jkcoxson/idevice <dir>, check out the commit whose Cargo.lock holds the library's
#   crate versions (this script stops if one is missing), then:
#   python3 -I tools/rust-licenses.py <idevice checkout> external-sources/StikJIT/idevice/libidevice_ffi.a legal/idevice-crates.txt
# Crates offered under Apache-2.0 are used under it (legal/Apache-2.0.txt) and listed; the others get their full text.
import json, os, re, subprocess, sys

repo, lib, out = sys.argv[1:4]
TARGET = ["--locked", "--manifest-path", os.path.join(repo, "Cargo.toml")]
tree = subprocess.run(["cargo", "tree", *TARGET, "-p", "idevice-ffi", "--features", "obfuscate", "--target", "aarch64-apple-ios",
                       "-e", "normal,no-proc-macro", "--prefix", "none", "--format", "{p}"],
                      check=True, capture_output=True, text=True).stdout
want = {tuple(l.split()[:2]) for l in tree.splitlines() if l.strip()}
want = {(n, v.lstrip("v")) for n, v in want}

# Every crate named by a source path in the library must be in the tree.
with open(lib, "rb") as f:
    seen = {m.decode() for m in re.findall(rb"registry/src/[^/\0]+/([A-Za-z0-9_.+-]+)/", f.read())}
missing = seen - {f"{n}-{v}" for n, v in want}
if missing:
    sys.exit(f"in the library but not in this checkout's Cargo.lock: {sorted(missing)}")

meta = json.loads(subprocess.run(["cargo", "metadata", *TARGET, "--format-version", "1", "--all-features"],
                                 check=True, capture_output=True, text=True).stdout)
pk = {(p["name"], p["version"]): p for p in meta["packages"]}
idevice_text = open(os.path.join(repo, "LICENSE.txt")).read().strip()

def apache(lic):   # a real choice: "A OR Apache-2.0"; "A AND ..." needs every text
    return " AND " not in lic and "Apache-2.0" in lic

listed, full = [], []
for key in sorted(want):
    p = pk[key]
    lic = p["license"] or "MIT"
    head = f"{p['name']} {p['version']}"
    if apache(lic):
        listed.append(f"{head}  ({', '.join(p['authors']) or p['repository'] or 'see crates.io'})")
        continue
    d = os.path.dirname(p["manifest_path"])
    texts = [open(os.path.join(d, f), errors="replace").read().strip()
             for f in sorted(os.listdir(d)) if re.match(r"(?i)(licen[cs]e|copying|notice)", f)]
    if not texts:   # jkcoxson's own crates ship none: idevice's licence, same author
        assert p["authors"] == ["Jackson Coxson"] or p["name"].startswith("idevice"), head
        texts = [idevice_text]
    elif not any(re.search(r"(?i)copyright", t) for t in texts) or p["name"] == "zmij":
        texts.insert(0, "Authors: " + ", ".join(p["authors"]))
    full.append(f"{'=' * 72}\n{head}\nLicence: {lic}\n{p['repository'] or ''}\n{'=' * 72}\n\n" + "\n\n".join(texts))

with open(out, "w") as f:
    f.write("Rust crates in libidevice_ffi.a (github.com/jkcoxson/idevice), which the built-in JIT helper links.\n\n"
            "USED UNDER THE APACHE LICENSE, VERSION 2.0 (Apache-2.0.txt)\n\n" + "\n".join(listed) +
            "\n\nUSED UNDER THEIR OWN LICENCES\n\n" + "\n\n\n".join(full) + "\n")
print(f"{out}: {len(listed)} under Apache-2.0, {len(full)} with their own text")
