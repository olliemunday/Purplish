#!/usr/bin/env python3
"""A "used" overlay for seed_test: valid files of the kinds kern/seed.cpp and net/prefs.cpp merge into, so that
every branch that rewrites an existing file runs.  seed_fixtures.py <dir> <variant> [keychain-2-debug.db]
variant "a": files that need changing (stale DNS, old network name, foreign SystemConfiguration on 4+, ...);
variant "b": files that are already right or must be left alone (ours, user's DNS, SetupDone, ...).
The other variants are "a" with one thing different:
  foreign  SystemConfiguration holds only another service      nosvc  it has no NetworkServices
  olddns   ours without PurplishDNS, DNS as this boot's        olddns2  the same, stale DNS
  mgtext   MobileGestalt cache as XML and as old-style text    array  every plist read has an array at the root
  empty    every plist read is an empty file"""
import datetime, os, plistlib, shutil, sqlite3, struct, sys

root, variant = sys.argv[1], sys.argv[2]
keychain = sys.argv[3] if len(sys.argv) > 3 else None
a = variant != "b"
B, X = plistlib.FMT_BINARY, plistlib.FMT_XML
OURS = "6F1C55A4-1D2B-4E3A-9C77-105E7A0E0E00"
OLD = datetime.datetime(2012, 3, 4, 5, 6, 7)


def path(rel):
    p = os.path.join(root, rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    return p


def put(rel, data, mode=None):
    with open(path(rel), "wb") as f:
        f.write(data)
    if mode is not None:
        os.chmod(path(rel), mode)


def pl(rel, v, fmt, mode=None):
    put(rel, plistlib.dumps(v, fmt=fmt), mode)


# Values of every type, to be carried through a rewrite unchanged.
keep = {"int": 5, "neg": -7, "big": 1 << 40, "huge": (1 << 63) - 1, "real": 1.5, "whole": 2.0, "yes": True, "no": False,
        "when": OLD, "blob": b"\x00\x01\xff", "none": b"", "text": "caf\u00e9 \u4e2d \U0001f600 <&>", "empty": "",
        "list": [1, [2, {"three": 3}], []], "dict": {}}

# The data ark (1.x - 3.x).
ark = dict(keep, **{"-SBLockdownEverRegisteredKey": not a})
if not a:
    ark["com.apple.mobile.lockdown_cache-ActivationState"] = "Activated"
    ark["-BrickState"] = False
pl("private/var/root/Library/Lockdown/data_ark.plist", ark, X, 0o600)
if not a:
    put("private/var/root/Library/Lockdown/device_private_key.pem", b"not ours\n")

prefs = "private/var/mobile/Library/Preferences/"
pl(prefs + "com.apple.locationd.plist",
   dict(keep, LocationServicesEnabled=False) if a else
   dict(keep, LocationServicesEnabled=False, CompassIgnoreCalibration=True, NmeaDeviceName="/dev/tty.purplish-gps"), B, 0o600)
pl(prefs + "com.apple.GEO.plist",
   dict(keep, GEOVoltaireSearchURL="http://gspa21.ls.apple.com/search.arpc" if a else "http://example.test/"), B)
pl(prefs + "com.apple.assistant.plist",
   dict(keep, **{"Accounts": {"AAAA": {"Hostname": "https://guzzoni.apple.com", "Authentication Disabled": False, "n": 1},
                              "BBBB": {}, "CCCC": "not a dict"}} if a else {"Accounts": {}}), B, 0o600)
pl(prefs + "com.apple.springboard.plist",
   dict(keep) if a else dict(keep, SBShowLegalTextOnLockScreen=True), B, 0o600)
pl(prefs + "com.apple.purplebuddy.plist", dict(keep, SetupDone=not a), B if a else X, 0o600)

# Wi-Fi.
net = {"SSID_STR": "ios-user", "SSID": b"ios-user", "BSSID": "0:26:8:5a:10:fe", "lastJoined": OLD, "RSSI": -30}
wifi = dict(keep, **{"List of known networks": [net, {"SSID_STR": "Home", "SSID": b"Home"}, "odd"] if a else []})
for sc in ("private/var/preferences/SystemConfiguration/", "private/var/root/Library/Preferences/SystemConfiguration/"):
    pl(sc + "com.apple.wifi.plist", wifi, X)
    dns = ["192.0.2.1"] if a else ["192.0.2.53"]
    if a:   # ours with stale DNS
        services = {OURS: {"DNS": {"ServerAddresses": dns, "extra": 1}, "PurplishDNS": dns, "UserDefinedName": "Wi-Fi"}}
    else:   # ours with the user's own DNS
        services = {OURS: {"DNS": {"ServerAddresses": dns}, "PurplishDNS": ["192.0.2.1"]}}
    pl(sc + "preferences.plist", dict(keep, Model="iPhone3,1", System={"ComputerName": "x"}, NetworkServices=services), X)

# GSCapabilities: u32 length + bplist.
caps = {"capabilities": {"cellular-data": not a, "telephony": not a, "wifi": True},
        "screen-dimensions": {"main-screen-width": 1 if a else 720, "main-screen-height": 2 if a else 1280,
                              "main-screen-scale": 2.0}, "keep": keep}
blob = plistlib.dumps(caps, fmt=B)
put("private/var/shm/GSCapabilities", struct.pack("<I", len(blob)) + blob)

# MobileGestalt's cache, both places.
mg = {"CacheData": b"\x01" * 64, "CacheVersion": "14G60", "CacheUUID": "0-1",
      "CacheExtra": {"97JDvERpVwO+GHtthIh7hA": "syscfg/RMd#/0x20" if a else "MN", "87sSAh2rboMI2TDvFBimkg": 1 if a else 2,
                     "a6vjPkzcRjrsXmniFsm0dg": not a, "scale": 2.0, "n": 1136, "ecid": (1 << 64) - 2, "k": keep}}
for rel in (prefs.replace("Preferences", "Caches") + "com.apple.MobileGestalt.plist",
            "private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/"
            "com.apple.MobileGestalt.plist"):
    pl(rel, mg, B)

pl("private/var/db/com.apple.xpc.launchd/disabled.plist",
   {"com.apple.other": True} if a else {"com.apple.fairplayd.H2": False}, X, 0o644)

# A trust store with the user's own root.
db = path("private/var/Keychains/TrustStore.sqlite3")
c = sqlite3.connect(db)
c.executescript("CREATE TABLE tsettings(sha1 BLOB NOT NULL DEFAULT '',subj BLOB NOT NULL DEFAULT '',tset BLOB,data BLOB,"
                "PRIMARY KEY(sha1));CREATE INDEX isubj ON tsettings(subj);")
c.execute("insert into tsettings values(?,?,?,?)", (b"u" * 20, b"mine", b"t", b"d"))
c.commit()
c.close()

if keychain:
    dst = path("private/var/Keychains/keychain-2-debug.db")
    shutil.copyfile(keychain, dst)
    if a:   # without the identity, so that it is added again
        c = sqlite3.connect(dst)
        c.execute("delete from cert")
        c.execute("delete from keys")
        c.commit()
        c.close()

sc_dirs = ("private/var/preferences/SystemConfiguration/", "private/var/root/Library/Preferences/SystemConfiguration/")
if variant in ("foreign", "nosvc", "olddns", "olddns2"):
    for sc in sc_dirs:
        dns = ["10.9.8.7", "10.9.8.8"] if variant == "olddns" else ["192.0.2.1"]
        d = dict(keep, Model="iPhone3,1", CurrentSet="/Sets/X", Sets={"X": {}})
        if variant == "foreign":
            d["NetworkServices"] = {"AAAA-BBBB": {"IPv4": {"ConfigMethod": "DHCP"}}}
        elif variant != "nosvc":
            d["NetworkServices"] = {OURS: {"DNS": {"ServerAddresses": dns}, "UserDefinedName": "Wi-Fi"}}
        pl(sc + "preferences.plist", d, X)

names = [prefs + "com.apple.%s.plist" % n for n in ("locationd", "GEO", "assistant", "springboard", "purplebuddy")]
names += ["private/var/root/Library/Lockdown/data_ark.plist"]
names += [sc + n for sc in sc_dirs for n in ("preferences.plist", "com.apple.wifi.plist")]
caches = [prefs.replace("Preferences", "Caches") + "com.apple.MobileGestalt.plist",
          "private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/"
          "com.apple.MobileGestalt.plist"]
if variant == "array":
    for n in names + caches:
        pl(n, [keep, "x"], B)
    blob = plistlib.dumps([1], fmt=B)
    put("private/var/shm/GSCapabilities", struct.pack("<I", len(blob)) + blob)
if variant == "empty":
    for n in names + caches + ["private/var/shm/GSCapabilities", "private/var/db/com.apple.xpc.launchd/disabled.plist",
                               "System/Library/CoreServices/SpringBoard.app/N90AP.plist",
                               "System/Library/CoreServices/SpringBoard.app/N41AP.plist"]:
        put(n, b"")
if variant == "mgtext":
    # XML first, old-style text second: CoreFoundation reads the second but cannot write it.
    pl(caches[0], {k: v for k, v in mg.items()}, X)
    put(caches[1], b'{ CacheData = <0101>; CacheVersion = "14G60"; CacheExtra = { "97JDvERpVwO+GHtthIh7hA" = "syscfg/RMd#/0x20"; }; }\n')

# Stale or wrong-sized files that are rewritten, and ones that are kept.
put("dev/disk0s1", b"x" * (100 if a else 8192))
put("System/Library/VideoDecoders/H264H1.videodecoder", b"stale", 0o700)
put("System/Library/MediaCapture/H1ISP.mediacapture", b"stale")
for hw in ("N90AP", "N94AP", "N88AP", "N41AP"):
    pl("System/Library/CoreServices/SpringBoard.app/%s.plist" % hw,
       {"capabilities": {"telephony": True, "display-mirroring": True} if a else {"telephony": False, "cellular-data": True}},
       B)
put("System/Library/CoreServices/SpringBoard.app/English.lproj/SpringBoard.strings", b"kept")

# Guest owner and mode, which a rewrite must not lose (com.purplish.attr, kern/gattr.h).
if len(sys.argv) > 4 or sys.platform == "darwin":
    import subprocess
    for d, _, files in os.walk(root):
        for n in files:
            if n.endswith((".plist", ".sqlite3", ".db", "GSCapabilities", ".videodecoder", ".mediacapture", "disk0s1")):
                subprocess.run(["xattr", "-wx", "com.purplish.attr", "01000000f5010000f501000080810000", os.path.join(d, n)],
                               check=True)
