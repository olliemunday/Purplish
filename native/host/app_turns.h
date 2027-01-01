// Which way up the app in front wants the device, from its Info.plist (host/display.h appInFront).
#pragma once
#include <optional>
#include <string>

#include "plat/plist.h"

namespace host {

// Quarter turns of the device as the window keeps them: 0 upright, 1 its top to the left (home button right),
// -1 its top to the right, 2 upside down.
struct AppTurns {
    enum : unsigned { Upright = 1, TopLeft = 2, TopRight = 4, UpsideDown = 8 };
    unsigned can = 0;      // 0: the app does not say
    int first = 0;         // the one it starts in, when `can` is not 0
    bool operator==(const AppTurns& o) const { return can == o.can && first == o.first; }
};

inline AppTurns home_screen_turns() { return {AppTurns::Upright, 0}; }

// "UIInterfaceOrientationLandscapeRight" has the home button on the right. Old apps also wrote just
// "Landscape" (either way); anything else is no orientation.
inline AppTurns turns_of(const std::string& name) {
    const std::string p = "UIInterfaceOrientation";
    const std::string s = name.rfind(p, 0) == 0 ? name.substr(p.size()) : name;
    if (s == "Portrait") return {AppTurns::Upright, 0};
    if (s == "PortraitUpsideDown") return {AppTurns::UpsideDown, 2};
    if (s == "LandscapeRight") return {AppTurns::TopLeft, 1};
    if (s == "LandscapeLeft") return {AppTurns::TopRight, -1};
    if (s == "Landscape") return {AppTurns::TopLeft | AppTurns::TopRight, 1};
    return {};
}

inline AppTurns turns_of(const plat::plist::Value& info) {
    using V = plat::plist::Value;
    auto read = [&](const char* key) {
        AppTurns t;
        auto add = [&](const V& v) {
            const AppTurns one = v.is(V::Type::String) ? turns_of(v.s) : AppTurns{};
            if (!one.can) return;
            if (!t.can) t.first = one.first;
            t.can |= one.can;
        };
        for (const std::string& k : {std::string(key) + "~iphone", std::string(key)}) {
            const V* v = info.get(k);
            if (!v || t.can) continue;
            if (v->is(V::Type::Array)) for (const V& e : v->a) add(e);
            else add(*v);
        }
        return t;
    };
    AppTurns all = read("UISupportedInterfaceOrientations");
    const AppTurns start = read("UIInterfaceOrientation");
    if (!all.can) return start;
    if (start.can & all.can) all.first = start.first;
    return all;
}

// How to hold the device for an app that has just come to the front. Nothing: as it is (the app turns itself, or
// does not say).
inline std::optional<int> turn_for(const AppTurns& t) {
    const bool tall = t.can & (AppTurns::Upright | AppTurns::UpsideDown), wide = t.can & (AppTurns::TopLeft | AppTurns::TopRight);
    if (tall == wide) return std::nullopt;
    return t.first;
}

}  // namespace host
