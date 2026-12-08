#pragma once
// Stand-in for Siri's server (iOS 5 / 6 assistantd). Apple's ACE host, guzzoni.apple.com, has been gone for
// years, so Siri opens but every request fails. The overlay points assistantd at http://guzzoni.apple.com:4443
// (kern/seed.cpp seed_assistant: "Server Override", "Authentication Disabled"), the guest's DNS answer for that
// host is rewritten to kAddr (net.cpp dns_reply), and connects to kAddr go to a small ACE server on 127.0.0.1
// (siri.mm). It speaks the ACE framing (an HTTP-ish "ACE /ace" request, then zlib streams of binary-plist
// chunks), creates and loads assistants, collects the speech packets, turns them into text on the host and
// answers with a few built-in replies.
//   PURPLISH_SIRI=0 (Mac: IOSUSER_SIRI=0)   off: the host stays NXDOMAIN, prefs untouched
//   PURPLISH_SIRI_LOG=1                     log every ACE object in and out
//   IOSUSER_SIRI_HEARD=<text>               test hook: use this text instead of recognizing the speech
#include <cstdint>
#include <string>

namespace net::siri {
constexpr uint32_t kAddr = 0xC6120051;   // 198.18.0.81 (RFC 2544 benchmark range, next to weather::kAddr)
bool enabled();
bool is_host(const std::string& name);    // lowercase dotted DNS name
// Port of the stand-in server on 127.0.0.1 (starts it on first use); 0 if none.
uint16_t port();
}  // namespace net::siri
