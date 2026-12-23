#pragma once
// Stand-in for Nullriver's AppTapp repository, the default source of Installer.app (AppTapp Installer 2.x, the
// iPhone OS 1.0.x package manager that Settings > Jailbreak installs on 1.x). Installer reads its sources with
// -[NSDictionary dictionaryWithContentsOfURL:] (GET http://iphone.nullriver.com/, a plist) and the trust list with
// -[NSArray arrayWithContentsOfURL:] (GET /trusted.plist), then downloads package zips. The host has been dead
// since 2008, so the guest's DNS answer for it is rewritten to kAddr (net.cpp dns_reply) and connects to kAddr:80
// go to a small HTTP server on 127.0.0.1 (apptapp.mm). Its repository lists:
//   the catalog                  2007 packages that run on 1.0, built into the binary (apptapp_catalog.inc, made by
//                                tools/apptapp from the Internet Archive): each zip is fetched on first download from
//                                the Wayback Machine or the Google Code Archive, checked by size and SHA-256 and kept in
//                                <dir>/cache (PURPLISH_APPTAPP_CATALOG=0: leave the catalog out)
//   <dir>/Installer-2.63.zip     Installer itself (the jailbreak's download), listed as package "Installer"
//   <dir>/<name>.zip + <name>.plist   any other package: the plist is the package's dict as Nullriver's 2007
//                                     package doc gives it (bundleIdentifier, name, version, scripts, ...);
//                                     location and size are filled in from the zip
// Plist format (Nullriver's draft doc, iphone.nullriver.com/beta, Oct 2007): { info = {name, maintainer, contact,
// url, category, description}; packages = ( {bundleIdentifier, name, version, location, size, ...}, ... ) }.
//   PURPLISH_APPTAPP=0 (Mac: IOSUSER_APPTAPP=0)  off: the host stays dead
//   PURPLISH_APPTAPP_DIR=<dir>                    repository folder (host apps set it; CLI default:
//                                                 ~/Library/Application Support/Purplish/apptapp; off Apple
//                                                 $XDG_DATA_HOME or ~/.local/share, then /Purplish/apptapp)
//   PURPLISH_APPTAPP_PORT=<n>                     use a server already listening on 127.0.0.1:<n>
#include <cstdint>
#include <string>

namespace net::apptapp {
constexpr uint32_t kAddr = 0xC6120052;   // 198.18.0.82 (RFC 2544 benchmark range, next to siri::kAddr)
bool is_host(const std::string& name);    // lowercase dotted DNS name
bool enabled();
// Port of the stand-in server on 127.0.0.1 (starts it on first use); 0 if none.
uint16_t port();
// Repository folder; host apps call it before iOS starts (overrides PURPLISH_APPTAPP_DIR).
void set_dir(const std::string& dir);
}  // namespace net::apptapp
