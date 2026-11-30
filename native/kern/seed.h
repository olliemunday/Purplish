#pragma once
#include <string>

namespace kern {

// Writes host-side guest state into the overlay at startup (each item only when absent):
// the fake disk nodes /dev/{r,}disk0s{1,2} and the guest time zone (follows the host's).
void seed_overlay(const std::string& root, const std::string& overlay);

}  // namespace kern
