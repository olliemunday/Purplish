// The store's generated artwork without CoreGraphics (included by store_server.cpp off Apple hosts).
// Same functions and sizes as the CoreGraphics ones; the pixels differ and there is no text (no font here).
// PNG in and out is done with zlib; a JPEG screenshot is passed through as fetched.

struct Img {
    int w = 0, h = 0;
    std::vector<uint8_t> px;   // RGBA, straight alpha, top row first
    Img() = default;
    Img(int w_, int h_) : w(w_), h(h_), px((size_t)w_ * h_ * 4, 0) {}
    uint8_t* at(int x, int y) { return &px[((size_t)y * w + x) * 4]; }
    const uint8_t* at(int x, int y) const { return &px[((size_t)y * w + x) * 4]; }
};

constexpr uint32_t kMaxSide = 2048;

uint32_t be32(const std::string& d, size_t i) {
    return (uint32_t)(uint8_t)d[i] << 24 | (uint32_t)(uint8_t)d[i + 1] << 16 | (uint32_t)(uint8_t)d[i + 2] << 8 | (uint8_t)d[i + 3];
}

// 8-bit, not interlaced, any colour type; CgBI (Xcode-crushed: raw deflate, BGRA premultiplied) too. Empty if not that.
Img png_decode(const std::string& d) {
    if (d.size() < 8 || memcmp(d.data(), "\x89PNG", 4) != 0) return {};
    uint32_t w = 0, h = 0;
    int type = -1;
    bool cgbi = false;
    std::string idat, plte, trns;
    for (size_t i = 8; i + 12 <= d.size();) {
        uint32_t n = be32(d, i);
        if (n > d.size() - i - 12) break;
        const std::string t = d.substr(i + 4, 4);
        if (t == "CgBI") cgbi = true;
        else if (t == "IHDR") {
            if (n < 13) return {};
            w = be32(d, i + 8), h = be32(d, i + 12);
            if (d[i + 16] != 8 || d[i + 20] != 0) return {};
            type = (uint8_t)d[i + 17];
        } else if (t == "PLTE") plte.assign(d, i + 8, n);
        else if (t == "tRNS") trns.assign(d, i + 8, n);
        else if (t == "IDAT") idat.append(d, i + 8, n);
        i += 12 + (size_t)n;
    }
    const int bpp = type == 0 || type == 3 ? 1 : type == 2 ? 3 : type == 4 ? 2 : type == 6 ? 4 : 0;
    if (!bpp || !w || !h || w > kMaxSide || h > kMaxSide) return {};
    const size_t stride = (size_t)w * bpp;
    std::vector<uint8_t> raw((stride + 1) * h), flat(stride * h);
    z_stream z = {};
    if ((cgbi ? inflateInit2(&z, -15) : inflateInit(&z)) != Z_OK) return {};
    z.next_in = (Bytef*)idat.data(); z.avail_in = (uInt)idat.size();
    z.next_out = raw.data(); z.avail_out = (uInt)raw.size();
    const int zr = inflate(&z, Z_FINISH);
    const size_t got = z.total_out;
    inflateEnd(&z);
    if (zr != Z_STREAM_END || got != raw.size()) return {};
    for (uint32_t y = 0; y < h; y++) {   // PNG unfilter
        const uint8_t* src = &raw[y * (stride + 1)];
        uint8_t* row = &flat[y * stride];
        const uint8_t* up = y ? row - stride : nullptr;
        for (size_t x = 0; x < stride; x++) {
            int a = x >= (size_t)bpp ? row[x - bpp] : 0, b = up ? up[x] : 0, c = x >= (size_t)bpp && up ? up[x - bpp] : 0, v = src[1 + x];
            switch (src[0]) {
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) / 2; break;
            case 4: { int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
                      v += pa <= pb && pa <= pc ? a : pb <= pc ? b : c; break; }
            }
            row[x] = (uint8_t)v;
        }
    }
    Img img((int)w, (int)h);
    for (size_t i = 0; i < (size_t)w * h; i++) {
        const uint8_t* s = &flat[i * bpp];
        uint8_t* o = &img.px[i * 4];
        if (type == 0 || type == 4) { o[0] = o[1] = o[2] = s[0]; o[3] = type == 4 ? s[1] : 255; }
        else if (type == 2) { memcpy(o, s, 3); o[3] = 255; }
        else if (type == 3) {
            if ((size_t)s[0] * 3 + 3 <= plte.size()) memcpy(o, plte.data() + s[0] * 3, 3);
            o[3] = s[0] < trns.size() ? (uint8_t)trns[s[0]] : 255;
        } else memcpy(o, s, 4);
        if (cgbi && type == 6) {
            std::swap(o[0], o[2]);
            if (o[3] && o[3] < 255) for (int k = 0; k < 3; k++) o[k] = (uint8_t)std::min(255, (o[k] * 255 + o[3] / 2) / o[3]);
        }
    }
    return img;
}

std::string png_encode(const Img& img) {
    if (!img.w || !img.h) return "";
    auto put32 = [](std::string& s, uint32_t v) { for (int i = 3; i >= 0; i--) s += (char)(v >> (i * 8)); };
    std::string out("\x89PNG\r\n\x1a\n", 8);
    auto chunk = [&](const char* type, const std::string& body) {
        put32(out, (uint32_t)body.size());
        std::string td = type + body;
        out += td;
        put32(out, (uint32_t)crc32(0, (const Bytef*)td.data(), (uInt)td.size()));
    };
    std::string hdr;
    put32(hdr, (uint32_t)img.w); put32(hdr, (uint32_t)img.h);
    hdr += std::string("\x08\x06\x00\x00\x00", 5);
    std::string raw;
    for (int y = 0; y < img.h; y++) { raw += '\0'; raw.append((const char*)img.at(0, y), (size_t)img.w * 4); }
    uLongf n = compressBound((uLong)raw.size());
    std::string z(n, '\0');
    if (compress2((Bytef*)&z[0], &n, (const Bytef*)raw.data(), (uLong)raw.size(), 6) != Z_OK) return "";
    z.resize(n);
    chunk("IHDR", hdr); chunk("IDAT", z); chunk("IEND", "");
    return out;
}

// Source over.
void blend(uint8_t* d, unsigned rgb, double a) {
    if (a <= 0) return;
    const double da = d[3] / 255.0, oa = a + da * (1 - a);
    const int s[3] = {(int)(rgb >> 16 & 255), (int)(rgb >> 8 & 255), (int)(rgb & 255)};
    for (int k = 0; k < 3; k++) d[k] = (uint8_t)lround((s[k] * a + d[k] * da * (1 - a)) / oa);
    d[3] = (uint8_t)lround(oa * 255);
}
void gradient(Img& img, unsigned top, unsigned bottom) {
    for (int y = 0; y < img.h; y++) {
        const double t = (y + 0.5) / img.h;
        unsigned c = 0;
        for (int s = 16; s >= 0; s -= 8) c |= (unsigned)lround((top >> s & 255) * (1 - t) + (bottom >> s & 255) * t) << s;
        for (int x = 0; x < img.w; x++) blend(img.at(x, y), c, 1);
    }
}
// Coverage (0..1) of the pixel centred on (px, py) by a rounded rectangle.
double rounded_cover(double px, double py, double x, double y, double w, double h, double r) {
    const double dx = std::max(std::max(x + r - px, px - (x + w - r)), 0.0), dy = std::max(std::max(y + r - py, py - (y + h - r)), 0.0);
    const double inside = std::min(std::min(px - x, x + w - px), std::min(py - y, y + h - py));
    const double d = dx > 0 && dy > 0 ? r - sqrt(dx * dx + dy * dy) : inside;
    return std::min(1.0, std::max(0.0, d + 0.5));
}
void fill_rounded(Img& img, double x, double y, double w, double h, double r, unsigned rgb, double a) {
    for (int j = std::max(0, (int)y); j < std::min(img.h, (int)(y + h) + 1); j++)
        for (int i = std::max(0, (int)x); i < std::min(img.w, (int)(x + w) + 1); i++)
            blend(img.at(i, j), rgb, a * rounded_cover(i + 0.5, j + 0.5, x, y, w, h, r));
}
void fill_ellipse(Img& img, double cx, double cy, double rx, double ry, unsigned rgb, double a) {
    for (int j = 0; j < img.h; j++)
        for (int i = 0; i < img.w; i++) {
            const double u = (i + 0.5 - cx) / rx, v = (j + 0.5 - cy) / ry, k = sqrt(u * u + v * v);
            blend(img.at(i, j), rgb, a * std::min(1.0, std::max(0.0, (1 - k) * std::min(rx, ry) + 0.5)));
        }
}
void clip_rounded(Img& img, double r) {
    for (int j = 0; j < img.h; j++)
        for (int i = 0; i < img.w; i++) {
            uint8_t* p = img.at(i, j);
            p[3] = (uint8_t)lround(p[3] * rounded_cover(i + 0.5, j + 0.5, 0, 0, img.w, img.h, r));
        }
}
// Area sampling down, bilinear up, on premultiplied values.
Img scaled(const Img& src, int w, int h) {
    Img out(w, h);
    const double kx = (double)src.w / w, ky = (double)src.h / h;
    const int nx = std::min(8, std::max(1, (int)ceil(kx))), ny = std::min(8, std::max(1, (int)ceil(ky)));
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double sum[4] = {0, 0, 0, 0};
            for (int j = 0; j < ny; j++)
                for (int i = 0; i < nx; i++) {
                    const double fx = std::max(0.0, (x + (i + 0.5) / nx) * kx - 0.5), fy = std::max(0.0, (y + (j + 0.5) / ny) * ky - 0.5);
                    const int x0 = std::min((int)fx, src.w - 1), y0 = std::min((int)fy, src.h - 1);
                    const int x1 = std::min(x0 + 1, src.w - 1), y1 = std::min(y0 + 1, src.h - 1);
                    const double ax = std::min(1.0, fx - x0), ay = std::min(1.0, fy - y0);
                    auto add = [&](int px, int py, double weight) {
                        const uint8_t* s = src.at(px, py);
                        for (int k = 0; k < 3; k++) sum[k] += s[k] * (s[3] / 255.0) * weight;
                        sum[3] += s[3] * weight;
                    };
                    add(x0, y0, (1 - ax) * (1 - ay)); add(x1, y0, ax * (1 - ay)); add(x0, y1, (1 - ax) * ay); add(x1, y1, ax * ay);
                }
            uint8_t* d = out.at(x, y);
            const double n = nx * ny, a = sum[3] / n;
            for (int k = 0; k < 3; k++) d[k] = a > 0 ? (uint8_t)std::min(255.0, sum[k] / n * 255 / a + 0.5) : 0;
            d[3] = (uint8_t)std::min(255.0, a + 0.5);
        }
    return out;
}
void draw(Img& dst, const Img& src, int x, int y, double r) {
    for (int j = 0; j < src.h; j++)
        for (int i = 0; i < src.w; i++) {
            if (x + i < 0 || y + j < 0 || x + i >= dst.w || y + j >= dst.h) continue;
            const uint8_t* s = src.at(i, j);
            blend(dst.at(x + i, y + j), (unsigned)s[0] << 16 | (unsigned)s[1] << 8 | s[2],
                  s[3] / 255.0 * rounded_cover(i + 0.5, j + 0.5, 0, 0, src.w, src.h, r));
        }
}

std::string mask_icon(const std::string& png_in, int size) {
    const Img src = png_decode(png_in);
    if (!src.w) return png_in;
    Img out = scaled(src, size, size);
    clip_rounded(out, size * 10.0 / 57.0);
    return png_encode(out);
}

Img icon_img(const App& a, int size) {
    Img img(size, size);
    gradient(img, a.c2, a.c1);
    fill_ellipse(img, size * 0.5, -size * 0.05, size, size * 0.55, 0xffffff, 0.18);   // iOS 6 gloss
    clip_rounded(img, size * 0.175);
    return img;
}
std::string icon_png(const App& a, int size) { return png_encode(icon_img(a, size)); }

std::string period_shot_png(const Shot& sh) {
    std::string raw;
    if (!web_url(sh.url) || ipsw::http_fetch(sh.url, &raw, "PurplishStore/1.0") != 200 || raw.empty()) return "";
    if (raw.compare(0, 2, "\xff\xd8") == 0) return raw;   // JPEG: the web view shows it as it is (not turned or scaled)
    Img img = png_decode(raw);
    if (!img.w) return "";
    if (img.w > img.h) {   // turned a quarter anticlockwise, as the store shows landscape shots
        Img t(img.h, img.w);
        for (int y = 0; y < t.h; y++)
            for (int x = 0; x < t.w; x++) memcpy(t.at(x, y), img.at(img.w - 1 - y, x), 4);
        img = std::move(t);
    }
    if (img.w > 640) img = scaled(img, 640, std::max(1, (int)lround(img.h * 640.0 / img.w)));
    return png_encode(img);
}

std::string shot_png(const App& a, int) {
    Img img(640, 920);
    gradient(img, a.c1, a.c2);
    for (int i = 0; i < 4; i++) fill_rounded(img, 40, 130 + i * 160, 560, 130, 16, 0xffffff, 0.12);   // content cards
    return png_encode(img);
}
std::string banner_png(const App& a, int n, const std::vector<uint8_t>* own_icon) {
    Img img(640, 270);
    gradient(img, a.c1, a.c2);
    for (int i = 0; i < 5; i++)   // light rays
        fill_ellipse(img, 500 + i * 30 - (n % 64) * 15, 210 - i * 20, 180, 180, 0xffffff, 0.05 + 0.02 * i);
    Img ic = own_icon ? png_decode(std::string(own_icon->begin(), own_icon->end())) : Img();
    if (!ic.w) ic = icon_img(a, 150);
    fill_rounded(img, 440, 64, 150, 150, 26, 0x000000, 0.3);   // its shadow
    draw(img, scaled(ic, 150, 150), 440, 60, 26);
    return png_encode(img);
}

// Tab bar glyphs: the shapes of the CoreGraphics ones in a 60 unit box (y down), sampled 4x4 a pixel.
struct Pt { double x, y; };
bool in_polygon(Pt p, const std::vector<Pt>& v) {
    bool in = false;
    for (size_t i = 0, j = v.size() - 1; i < v.size(); j = i++)
        if ((v[i].y > p.y) != (v[j].y > p.y) && p.x < (v[j].x - v[i].x) * (p.y - v[i].y) / (v[j].y - v[i].y) + v[i].x) in = !in;
    return in;
}
bool in_beam(Pt p, Pt apex, Pt c, double rx, double ry, double rot) {
    const double co = cos(rot), si = sin(rot), dx = p.x - c.x, dy = p.y - c.y;
    const double u = (dx * co + dy * si) / rx, v = (-dx * si + dy * co) / ry;
    if (u * u + v * v <= 1) return true;
    auto turn = [&](double x, double y) { return Pt{c.x + x * co - y * si, c.y + x * si + y * co}; };
    return in_polygon(p, {apex, turn(-rx * 0.42, ry * 0.2), turn(rx * 0.42, ry * 0.2)});
}
bool in_glyph(const std::string& name, Pt p) {
    const double cx = p.x - 30, cy = p.y - 30;
    if (name == "featured") {
        auto front = [](Pt q) { return in_beam(q, {35, 55}, {17, 14}, 15, 7, -0.18); };
        if (front(p)) return true;
        for (int i = 0; i < 8; i++)   // a thin gap where the front beam crosses the back one
            if (front({p.x + 1.5 * cos(i * M_PI / 4), p.y + 1.5 * sin(i * M_PI / 4)})) return false;
        return in_beam(p, {26, 55}, {44, 22}, 13, 6, -0.12);
    }
    if (name == "charts") {
        std::vector<Pt> v;
        for (int i = 0; i < 10; i++) {
            const double a = -M_PI / 2 + i * M_PI / 5, r = i % 2 ? 11.5 : 28;
            v.push_back({30 + r * cos(a), 32 + r * sin(a)});
        }
        return in_polygon(p, v);
    }
    if (name == "genius") {
        if (cx * cx + cy * cy <= 49) return true;
        for (int i = 0; i < 3; i++) {
            const double a = i * M_PI / 3, u = cx * cos(a) + cy * sin(a), v = -cx * sin(a) + cy * cos(a);
            const double k = sqrt(u * u / 729 + v * v / 100), g = sqrt(u * u / (729.0 * 729) + v * v / (100.0 * 100)) / std::max(k, 1e-6);
            if (fabs(k - 1) <= 2.5 * g) return true;
        }
        return false;
    }
    if (name == "search") {
        if (fabs(hypot(p.x - 24, p.y - 22) - 16) <= 3) return true;
        const double t = std::min(1.0, std::max(0.0, ((p.x - 37) * 14 + (p.y - 36) * 15) / (14.0 * 14 + 15 * 15)));
        return hypot(p.x - 37 - t * 14, p.y - 36 - t * 15) <= 4.5;
    }
    return fabs(hypot(cx, cy) - 25) <= 2.5 || (p.x >= 25 && p.x <= 35 && p.y >= 14 && p.y <= 31) ||
           in_polygon(p, {{15, 29}, {45, 29}, {30, 46}});   // updates
}

std::string tab_png(const std::string& name, const std::string& v) {
    const std::string dir = system_tab_dir();
    const char* f = name == "featured" ? "Featured" : name == "charts" ? "TopApps" : name == "search" ? "Search"
                  : name == "updates" ? "Updates" : nullptr;
    if (f && !dir.empty()) {   // Apple's art from an older firmware, as a plain PNG
        std::string d;
        const std::string file = (v == "m" || v == "ms" ? "MoreList" : "") + std::string(f) + (v == "s" || v == "ms" ? "Selected" : "");
        if (read_file(dir + "/" + file + ".png", &d))
            if (const Img img = png_decode(d); img.w) return png_encode(img);
    }
    struct Stop { double at; unsigned rgb; };
    std::vector<Stop> st;
    if (v == "s") st = {{0, 0xd1e6f4}, {0.25, 0xb7cff2}, {0.45, 0x9dc0ee}, {0.6, 0x84b5ec}, {0.72, 0x57a3e9}, {0.85, 0x329de9}, {1, 0x38aff0}};
    else if (v == "m") st = {{0, 0x343434}, {1, 0x343434}};
    else if (v == "ms") st = {{0, 0xffffff}, {1, 0xffffff}};
    else st = {{0, 0xababab}, {0.5, 0x929292}, {1, 0x6c6c6c}};
    const int px = v == "m" || v == "ms" ? 24 : 30;
    Img img(px, px);
    for (int y = 0; y < px; y++) {
        const double at = std::min(1.0, std::max(0.0, ((y + 0.5) * 60 / px - 2) / 56));
        size_t i = 1;
        while (i + 1 < st.size() && at > st[i].at) i++;
        const double t = std::min(1.0, std::max(0.0, (at - st[i - 1].at) / (st[i].at - st[i - 1].at)));
        unsigned c = 0;
        for (int s = 16; s >= 0; s -= 8) c |= (unsigned)lround((st[i - 1].rgb >> s & 255) * (1 - t) + (st[i].rgb >> s & 255) * t) << s;
        for (int x = 0; x < px; x++) {
            int hits = 0;
            for (int k = 0; k < 16; k++) hits += in_glyph(name, {(x + (k % 4 + 0.5) / 4) * 60 / px, (y + (k / 4 + 0.5) / 4) * 60 / px});
            blend(img.at(x, y), c, hits / 16.0);
        }
    }
    return png_encode(img);
}
