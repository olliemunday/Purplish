#pragma once
#include <cstdint>
#include <vector>

namespace win {
// `text` in white on nothing: w*h coverage bytes. False: nothing was drawn.
bool text_mask(const wchar_t* text, const wchar_t* font, int px, bool bold, std::vector<uint8_t>& alpha, int& w, int& h);
}
