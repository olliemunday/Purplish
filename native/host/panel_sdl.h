// The button bar under the picture (display_sdl.cpp): where its buttons lie, and drawing them. SDL thread only.
// Positions are surface pixels.
#pragma once
#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#include "plat/win/glyphs.h"
#endif

namespace host {

class Panel {
public:
    enum Item { None = -1, Left, Right, Auto, Pad, Home, Lock, VolDown, VolUp, Mute, Count };
    struct State {
        bool automatic = false, silent = false;
        double roll = 0, away = 0;   // the lean shown in the pad, -1..1
    };
    int hot = None, down = None;     // under the pointer; pressed

    static constexpr int kHeight = 56;   // at scale 1

    void layout(int out_w, int out_h, int height) {
        h_ = height, top_ = out_h - height, w_ = out_w;
        // Groups with a gap between them; smaller when the window is narrow.
        const float units = (int)Count + 2 * kGap, cell = std::min(height * 1.18f, (out_w - 8.0f) / units);
        float x = (out_w - cell * units) / 2;
        for (int i = 0; i < Count; i++) {
            if (i == Home || i == VolDown) x += cell * kGap;
            r_[i] = {x, (float)top_, cell, (float)height};
            x += cell;
        }
    }
    bool over(double x, double y) const { return h_ > 0 && y >= top_ && x >= 0 && x < w_; }
    int at(double x, double y) const {
        for (int i = 0; i < Count; i++)
            if (x >= r_[i].x && x < r_[i].x + r_[i].w && y >= r_[i].y && y < r_[i].y + r_[i].h) return i;
        return None;
    }
    const SDL_FRect& rect(int i) const { return r_[i]; }

    void draw(SDL_Renderer* r, const State& s) {
        SDL_SetRenderDrawColor(r, 30, 30, 34, 255);
        const SDL_FRect bar{0, (float)top_, (float)w_, (float)h_};
        SDL_RenderFillRect(r, &bar);
        static const char* names[Count] = {"Left", "Right", "Auto", "Tilt", "Home", "Lock", "Vol -", "Vol +", "Sound"};
        static const int icons[Count] = {0xE7AD, 0xE7AD, 0xE895, 0, 0xE80F, 0xE72E, 0xE993, 0xE995, 0xE767};
        for (int i = 0; i < Count; i++) {
            const SDL_FRect& b = r_[i];
            const bool lit = i == Auto && s.automatic, warn = i == Mute && s.silent;
            if (i == down || i == hot) {
                const SDL_FRect in{b.x + 2, b.y + 3, b.w - 4, b.h - 6};
                const Uint8 v = i == down ? 80 : 52;
                SDL_SetRenderDrawColor(r, v, v, v + 6, 255);
                SDL_RenderFillRect(r, &in);
            }
            const SDL_Color c = lit ? SDL_Color{120, 190, 255, 255} : warn ? SDL_Color{255, 140, 120, 255} : SDL_Color{232, 232, 236, 255};
            const float cx = b.x + b.w / 2;
            if (i == Pad) pad(r, cx, b.y + b.h * 0.36f, std::min(b.w, b.h) * 0.27f, s);
            else icon(r, warn ? 0xE74F : icons[i], cx, b.y + b.h * 0.36f, (int)(std::min(b.w, b.h) * 0.42f), c, i == Left);
            const char* name = i == Auto ? (s.automatic ? "Auto on" : "Auto off") : warn ? "Muted" : names[i];
            label(r, name, cx, b.y + b.h * 0.79f, std::min((int)(b.h * 0.21f), (int)(b.w * 0.24f)), c);
        }
    }
    void forget() {   // the renderer and its textures are gone, or about to be
        for (auto& [k, t] : text_) if (t) SDL_DestroyTexture(t);
        text_.clear();
    }

private:
    static constexpr float kGap = 0.35f;

    static void pad(SDL_Renderer* r, float cx, float cy, float rad, const State& s) {
        SDL_SetRenderDrawColor(r, 150, 150, 158, 255);
        SDL_FPoint p[33];
        for (int i = 0; i < 33; i++) p[i] = {cx + rad * std::cos(i * 6.2831853f / 32), cy + rad * std::sin(i * 6.2831853f / 32)};
        SDL_RenderLines(r, p, 33);
        const float d = std::max(4.0f, rad * 0.5f), x = cx + (float)std::clamp(s.roll, -1.0, 1.0) * rad, y = cy - (float)std::clamp(s.away, -1.0, 1.0) * rad;
        const SDL_FRect dot{x - d / 2, y - d / 2, d, d};
        SDL_SetRenderDrawColor(r, 120, 190, 255, 255);
        SDL_RenderFillRect(r, &dot);
    }
    void icon(SDL_Renderer* r, int code, float cx, float cy, int px, SDL_Color c, bool mirrored) {
#ifdef _WIN32
        const wchar_t text[2] = {(wchar_t)code, 0};
        put(r, glyphs(r, text, L"Segoe MDL2 Assets", px, false), cx, cy, c, mirrored);
#endif
    }
    void label(SDL_Renderer* r, const char* name, float cx, float cy, int px, SDL_Color c) {
#ifdef _WIN32
        put(r, glyphs(r, std::wstring(name, name + strlen(name)).c_str(), L"Segoe UI", std::max(px, 7), false), cx, cy, c, false);
#else
        SDL_SetRenderDrawColor(r, c.r, c.g, c.b, 255);
        SDL_RenderDebugText(r, cx - strlen(name) * 4, cy - 4, name);
#endif
    }
#ifdef _WIN32
    SDL_Texture* glyphs(SDL_Renderer* r, const wchar_t* text, const wchar_t* font, int px, bool bold) {
        const std::wstring key = std::wstring(text) + L"|" + std::to_wstring(px);
        if (auto it = text_.find(key); it != text_.end()) return it->second;
        if (text_.size() > 200) forget();   // a window dragged through many sizes
        std::vector<uint8_t> a;
        int w = 0, h = 0;
        SDL_Texture* t = nullptr;
        if (win::text_mask(text, font, px, bold, a, w, h)) {
            std::vector<uint32_t> argb(a.size());
            for (size_t i = 0; i < a.size(); i++) argb[i] = (uint32_t)a[i] << 24 | 0xffffff;
            t = SDL_CreateTexture(r, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, w, h);
            if (t) SDL_UpdateTexture(t, nullptr, argb.data(), w * 4), SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        }
        return text_[key] = t;
    }
#endif
    static void put(SDL_Renderer* r, SDL_Texture* t, float cx, float cy, SDL_Color c, bool mirrored) {
        if (!t) return;
        const SDL_FRect d{std::round(cx - t->w / 2.0f), std::round(cy - t->h / 2.0f), (float)t->w, (float)t->h};
        SDL_SetTextureColorMod(t, c.r, c.g, c.b);
        SDL_RenderTextureRotated(r, t, nullptr, &d, 0, nullptr, mirrored ? SDL_FLIP_HORIZONTAL : SDL_FLIP_NONE);
    }

    int top_ = 0, h_ = 0, w_ = 0;
    SDL_FRect r_[Count] = {};
    std::map<std::wstring, SDL_Texture*> text_;
};

}  // namespace host
