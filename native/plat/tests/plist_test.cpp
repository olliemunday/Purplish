// plat/plist.h. On the Mac this builds twice (plist_test.cmake): plist_test over CoreFoundation and
// plist_test_portable over plat/linux/plist.cpp; Linux has the portable one. Both must pass.
//   plist_test                      built-in cases
//   plist_test tree DIR LIST        every plist under DIR: round trips; one line of hashes per file in LIST
//   plist_test emit DIR OUT         writes each file's binary form to OUT/<hash of path>
//   plist_test check DIR OUT        reads what another build emitted and compares it with its own parse of DIR
//   plist_test fuzz DIR ROUNDS      damaged copies of the plists under DIR (run this on Linux, under ASan)
#include "plat/crypto.h"
#include "plat/plist.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__APPLE__) && !defined(PLIST_TEST_PORTABLE)
constexpr bool kCF = true;
#else
constexpr bool kCF = false;
#endif

namespace pl = plat::plist;
namespace fs = std::filesystem;
using pl::Format;
using pl::Value;

static int g_checks, g_fail;
static void check(bool ok, const std::string& what) {
    g_checks++;
    if (!ok && g_fail++ < 30) printf("FAIL %s\n", what.c_str());
}

static std::string hex(const void* p, size_t n) {
    std::string s;
    for (size_t i = 0; i < n; i++) { const uint8_t c = ((const uint8_t*)p)[i]; s += "0123456789abcdef"[c >> 4]; s += "0123456789abcdef"[c & 15]; }
    return s;
}
static std::string sha(const std::string& s) {
    uint8_t h[32];
    plat::crypto::sha256(s.data(), s.size(), h);
    return hex(h, 16);
}

// Short readable form, for expectations.
static std::string show(const Value& v) {
    char b[64];
    switch (v.type) {
    case Value::Type::Null: return "N";
    case Value::Type::Bool: return v.b ? "T" : "F";
    case Value::Type::Integer: return "I" + std::to_string(v.i);
    case Value::Type::Real: snprintf(b, sizeof b, std::isnan(v.r) ? "Rnan" : "R%.17g", v.r); return b;
    case Value::Type::Date: snprintf(b, sizeof b, "D%.17g", v.r); return b;
    case Value::Type::String: return "'" + v.s + "'";
    case Value::Type::Data: return "X" + hex(v.s.data(), v.s.size());
    case Value::Type::Uid: return "U" + std::to_string(v.i);
    case Value::Type::Array: { std::string s = "["; for (auto& c : v.a) s += show(c) + ","; return s + "]"; }
    case Value::Type::Dict: { std::string s = "{"; for (auto& [k, c] : v.d) s += k + "=" + show(c) + ","; return s + "}"; }
    }
    return "?";
}

// Exact content, for comparing backends: doubles as bits.
static void dump(const Value& v, std::string& o) {
    o += (char)('0' + (int)v.type);
    auto bits = [&](double r) {
        uint64_t u = 0x7ff8000000000000ull;
        if (!std::isnan(r)) memcpy(&u, &r, 8);
        o += std::to_string(u);
    };
    switch (v.type) {
    case Value::Type::Bool: o += v.b ? '1' : '0'; break;
    case Value::Type::Integer: case Value::Type::Uid: o += std::to_string(v.i); break;
    case Value::Type::Real: case Value::Type::Date: bits(v.r); break;
    case Value::Type::String: case Value::Type::Data: o += std::to_string(v.s.size()) + ":" + v.s; break;
    case Value::Type::Array: o += std::to_string(v.a.size()) + "["; for (auto& c : v.a) dump(c, o); break;
    case Value::Type::Dict: o += std::to_string(v.d.size()) + "{"; for (auto& [k, c] : v.d) { o += std::to_string(k.size()) + ":" + k; dump(c, o); } break;
    default: break;
    }
    o += ';';
}
static std::string dumped(const Value& v) { std::string o; dump(v, o); return o; }

// What XML keeps of a value: dates in whole seconds, and no negative zero.
static Value xml_view(Value v) {
    if (v.type == Value::Type::Date) v.r = std::floor(v.r);
    if ((v.type == Value::Type::Date || v.type == Value::Type::Real) && v.r == 0) v.r = 0;
    for (auto& c : v.a) c = xml_view(std::move(c));
    for (auto& [k, c] : v.d) c = xml_view(std::move(c));
    return v;
}

static const std::string kHead = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n";

static void writes(const Value& v, const std::string& body, const char* name) {
    std::string out, err;
    const bool ok = pl::write(v, Format::Xml, &out, &err);
    check(ok && out == kHead + body + "</plist>\n", std::string("xml ") + name + ": " + (ok ? out.substr(std::min(out.size(), kHead.size())) : err));
}

static void parses(const std::string& in, const char* want, const char* name = nullptr) {
    Value v;
    std::string err;
    const bool ok = pl::parse(in.data(), in.size(), &v, &err);
    const std::string got = ok ? show(v) : "ERR";
    check(got == want, "parse " + (name ? std::string(name) : in) + " -> " + got + " (want " + want + ") " + err);
    if (!ok) check(!err.empty(), "error message for " + in);
}

static void xml_writer() {
    Value d = Value::dict();
    for (const char* k : {"b", "a", "B", "A", "aa", "a b", "_", "1", "10", "2", "\xc3\xa9", "e", "z", "\xee\x80\x80", "\xf0\x9f\x98\x80", "\xef\xbc\xa1", "<&>", "", "CF$x"})
        d.set(k, false);
    std::string body = "<dict>\n";
    for (const char* k : {"", "1", "10", "2", "&lt;&amp;&gt;", "A", "B", "CF$x", "_", "a", "a b", "aa", "b", "e", "z", "\xc3\xa9", "\xf0\x9f\x98\x80", "\xee\x80\x80", "\xef\xbc\xa1"})
        body += std::string("\t<key>") + k + "</key>\n\t<false/>\n";
    writes(d, body + "</dict>\n", "key order");

    const struct { double r; const char* s; } reals[] = {
        {0.1, "0.10000000000000001"}, {1.0, "1"}, {-0.0, "0.0"}, {0.0, "0.0"}, {1e100, "1e+100"}, {1e-7, "9.9999999999999995e-08"},
        {3.14159265358979, "3.14159265358979"}, {100.0, "100"}, {(double)INFINITY, "+infinity"}, {-(double)INFINITY, "-infinity"}, {(double)NAN, "nan"},
        {9223372036854775808.0, "9.2233720368547758e+18"}, {-2.5, "-2.5"}, {1e16, "10000000000000000"}, {1e17, "1e+17"}, {5e-324, "4.9406564584124654e-324"}};
    for (auto& t : reals) writes(Value(t.r), std::string("<real>") + t.s + "</real>\n", "real");

    const struct { double t; const char* s; } dates[] = {
        {0, "2001-01-01T00:00:00Z"}, {-1, "2000-12-31T23:59:59Z"}, {0.5, "2001-01-01T00:00:00Z"}, {-0.5, "2000-12-31T23:59:59Z"},
        {-1.25, "2000-12-31T23:59:58Z"}, {-1956614400, "1939-01-01T00:00:00Z"}, {-63114076800.0, "0000-12-30T00:00:00Z"},
        {63113904000.0, "4001-01-01T00:00:00Z"}, {1e12, "33689-09-27T01:46:40Z"}, {-1e12, "-29688-04-06T22:13:20Z"},
        {700000000.75, "2023-03-08T20:26:40Z"}, {-63150000000.0, "-001-11-10T05:20:00Z"}};
    for (auto& t : dates) writes(Value::date(t.t), std::string("<date>") + t.s + "</date>\n", "date");

    for (int64_t i : {(int64_t)0, (int64_t)-1, INT64_MIN, INT64_MAX}) writes(Value(i), "<integer>" + std::to_string(i) + "</integer>\n", "int");
    writes(Value("a<b>&c\"d'e\r\n\tf\x01g\x7fh]]>"), "<string>a&lt;b&gt;&amp;c\"d'e\r\n\tf\x01g\x7fh]]&gt;</string>\n", "escapes");
    writes(Value("h\xc3\xa9 \xf0\x9f\x98\x80 \xef\xbf\xbe \xe2\x80\xa8"), "<string>h\xc3\xa9 \xf0\x9f\x98\x80 \xef\xbf\xbe \xe2\x80\xa8</string>\n", "unicode");
    writes(Value(""), "<string></string>\n", "empty string");
    writes(Value::data(nullptr, 0), "<data>\n</data>\n", "empty data");
    writes(Value::array(), "<array/>\n", "empty array");
    writes(Value::dict(), "<dict/>\n", "empty dict");
    writes(Value::uid(7), "<dict>\n\t<key>CF$UID</key>\n\t<integer>7</integer>\n</dict>\n", "uid");
    writes(Value::uid(UINT32_MAX), "<dict>\n\t<key>CF$UID</key>\n\t<integer>4294967295</integer>\n</dict>\n", "uid max");
    Value arr = Value::array();
    arr.a = {Value(true), Value::data("\0\1", 2), Value::data(nullptr, 0)};
    writes(arr, "<array>\n\t<true/>\n\t<data>\n\tAAE=\n\t</data>\n\t<data>\n\t</data>\n</array>\n", "data in array");

    // Data wrapping at every depth up to 11 (the line width shrinks by 8 a level and stops at depth 8).
    uint8_t bytes[200];
    for (int i = 0; i < 200; i++) bytes[i] = (uint8_t)i;
    std::string all;
    Value v = Value::data(bytes, sizeof bytes);
    for (int depth = 0; depth < 12; depth++) {
        std::string out;
        check(pl::write(v, Format::Xml, &out), "write data");
        all += out;
        Value outer = Value::array();
        outer.a = {std::move(v)};
        v = std::move(outer);
    }
    check(sha(all) == "9ad71c07224f04e6dbc9d7c2ddeb8e4a", "data wrapping " + sha(all));

    std::string out;
    check(!pl::write(Value(), Format::Xml, &out) && !pl::write(Value(), Format::Binary, &out), "null unwritable");
    check(!pl::write(Value(std::string("a\0b", 3)), Format::Xml, &out), "NUL unwritable in XML");
    check(!pl::write(Value("\xff"), Format::Xml, &out) && !pl::write(Value("\xff"), Format::Binary, &out), "bad UTF-8 unwritable");
    check(!pl::write(Value::uid(1ull << 32), Format::Xml, &out) && !pl::write(Value::uid(1ull << 32), Format::Binary, &out), "wide UID unwritable");
}

static void xml_reader() {
    const struct { const char *in, *want; } t[] = {
        {"<date>2001-01-01T00:00:00Z</date>", "D0"}, {"<date>junk</date>", "ERR"}, {"<date>2001-01-01T00:00:00.5Z</date>", "ERR"},
        {"<date>2001-01-01T00:00:00</date>", "ERR"}, {"<date>2001-01-01T00:00:00+01:00</date>", "ERR"}, {"<date>2001-1-1T0:0:0Z</date>", "ERR"},
        {"<date>-0001-01-01T00:00:00Z</date>", "D-63177062400"}, {"<date></date>", "ERR"}, {"<date>2001-13-45T99:99:99Z</date>", "D35700039"},
        {"<date> 2001-01-01T00:00:00Z </date>", "ERR"}, {"<date>2001-00-00T00:00:00Z</date>", "D-86400"}, {"<date>1900-01-01T00:00:00Z</date>", "D-3187296000"},
        {"<date>4001-01-01T00:00:00Z</date>", "D63113904000"}, {"<date>20010-01-01T00:00:00Z</date>", "D568309132800"},
        {"<real>+infinity</real>", "Rinf"}, {"<real>INF</real>", "Rinf"}, {"<real>Infinity</real>", "Rinf"}, {"<real>-inf</real>", "R-inf"},
        {"<real>-infinity</real>", "R-inf"}, {"<real>NaN</real>", "Rnan"}, {"<real>+nan</real>", "ERR"}, {"<real>abc</real>", "ERR"},
        {"<real></real>", "ERR"}, {"<real> 1.5 </real>", "ERR"}, {"<real>1.5x</real>", "ERR"}, {"<real>1.5e</real>", "ERR"}, {"<real>0x10</real>", "ERR"},
        {"<real>1.</real>", "R1"}, {"<real>+1.5</real>", "R1.5"}, {"<real>.5</real>", "R0.5"}, {"<real>1e5</real>", "R100000"},
        {"<real>1e999</real>", "Rinf"}, {"<real/>", "ERR"}, {"<integer>18446744073709551615</integer>", "I-1"},
        {"<integer>18446744073709551616</integer>", "ERR"}, {"<integer>9223372036854775808</integer>", "I-9223372036854775808"},
        {"<integer>-9223372036854775809</integer>", "ERR"}, {"<integer>0x1F</integer>", "I31"}, {"<integer>-0x1F</integer>", "I-31"},
        {"<integer> 12 </integer>", "ERR"}, {"<integer>12 </integer>", "ERR"}, {"<integer> -12</integer>", "I-12"}, {"<integer>- 12</integer>", "I-12"},
        {"<integer>+12</integer>", "I12"}, {"<integer>012</integer>", "I12"}, {"<integer>\n5</integer>", "I5"}, {"<integer></integer>", "ERR"},
        {"<integer>-</integer>", "ERR"}, {"<integer>0x</integer>", "ERR"}, {"<integer>12abc</integer>", "ERR"}, {"<integer/>", "ERR"},
        {"<data/>", "ERR"}, {"<data></data>", "X"}, {"<data> A A E C </data>", "X000102"}, {"<data>AAEC!!</data>", "X000102"},
        {"<data>AAE</data>", "X"}, {"<data>AA==AAEC</data>", "X00000102"}, {"<data>A===</data>", "X00"}, {"<data>AAAAAA=</data>", "X000000"},
        {"<data>=AAA</data>", "X000000"}, {"<true></true>", "T"}, {"<true> </true>", "ERR"}, {"<true>x</true>", "ERR"}, {"<true/>", "T"},
        {"<true />", "T"}, {"<false/>", "F"}, {"<string/>", "''"}, {"<array/>", "[]"}, {"<dict/>", "{}"}, {"<dict></dict>", "{}"}, {"<array></array>", "[]"},
        {"<dict><key>CF$UID</key><integer>5</integer></dict>", "U5"}, {"<dict><key>CF$UID</key><string>5</string></dict>", "{CF$UID='5',}"},
        {"<dict><key>CF$UID</key><integer>-1</integer></dict>", "U4294967295"}, {"<dict><key>CF$UID</key><integer>4294967296</integer></dict>", "U0"},
        {"<dict><key>CF$UID</key><integer>5</integer><key>x</key><integer>1</integer></dict>", "{CF$UID=I5,x=I1,}"},
        {"<dict><key>a</key><integer>1</integer><key>a</key><integer>2</integer></dict>", "{a=I2,}"}, {"<dict><key>a</key></dict>", "ERR"},
        {"<dict><integer>1</integer></dict>", "ERR"}, {"<dict><key>a</key><key>b</key><true/></dict>", "ERR"}, {"<dict><key/><true/></dict>", "{=T,}"},
        {"<dict><key>a&amp;b</key><true/></dict>", "{a&b=T,}"}, {"<dict> <key>a</key> <!--x--> <true/> </dict>", "{a=T,}"},
        {"<dict><key><![CDATA[c]]></key><true/></dict>", "{c=T,}"}, {"<key>k</key>", "'k'"}, {"<array><key>k</key></array>", "['k',]"},
        {"<string>&#65;&#x41;</string>", "'AA'"}, {"<string>&#X41;</string>", "ERR"}, {"<string>&apos;&quot;&gt;&lt;&amp;</string>", "''\"><&'"},
        {"<string>&#x20AC;&#x1F600;</string>", "'\xe2\x82\xac\xf0\x9f\x98\x80'"}, {"<string>&bogus;</string>", "ERR"}, {"<string>a & b</string>", "ERR"},
        {"<string>a > b</string>", "'a > b'"}, {"<string>&#</string>", "ERR"}, {"<string>&#x110000;</string>", "ERR"}, {"<string>&#xD800;</string>", "ERR"},
        {"<string><![CDATA[x<y]]>z</string>", "'x<yz'"}, {"<string>a<!--c-->b</string>", "ERR"}, {"<string> a\r\n </string>", "' a\r\n '"},
        {"<string><b></b></string>", "ERR"}, {"<string attr=\"1\">a</string>", "'a'"}, {"<string >a</string >", "'a'"}, {"<STRING>a</STRING>", "ERR"},
        {"<foo/>", "ERR"}, {"<nil/>", "ERR"}, {"<string>a</string><string>b</string>", "ERR"}, {"", "ERR"}, {"<array><string>a</array>", "ERR"},
        {"<array><!-- c --><true/><?pi?></array>", "[T,]"}, {"<array>junk<true/></array>", "ERR"}, {"<true></false>", "ERR"}, {"<array></dict>", "ERR"},
        {"<?pi x?><true/>", "T"}, {"<!DOCTYPE x><true/>", "ERR"},
    };
    for (auto& c : t) parses(std::string("<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\">") + c.in + "</plist>", c.want, c.in);

    parses("<string>a</string>", "'a'");
    parses("<plist><string>a</string></plist>", "'a'");
    parses("<plist><string>a</string>", "ERR");
    parses("<plist><string>a</string></plist>junk", "'a'");
    parses("<plist><string>a</string></plist><plist/>", "'a'");
    parses(" \n<?xml version=\"1.0\"?><plist><string>a</string></plist>", "'a'");
    parses("\xef\xbb\xbf<?xml version=\"1.0\"?><plist><string>a</string></plist>", "'a'");
    for (int big = 0; big < 2; big++) {   // UTF-16 with a byte order mark
        std::string u = big ? "\xfe\xff" : "\xff\xfe";
        for (char c : std::string("<?xml version=\"1.0\" encoding=\"UTF-16\"?><plist><string>a</string></plist>")) {
            if (big) u += '\0';
            u += c;
            if (!big) u += '\0';
        }
        parses(u, "'a'", "utf16");
    }
    parses("<?xml version=\"1.0\" encoding=\"ISO-8859-1\"?><plist><string>\xe9</string></plist>", "'\xc3\xa9'", "latin1");
    parses("<plist><string>\xff\xfe</string></plist>", "ERR", "bad utf8");
    check([] { Value v; const char s[] = "<plist><string>a\0b</string></plist>"; return pl::parse(s, sizeof s - 1, &v) && v.s == std::string("a\0b", 3); }(), "raw NUL");
    parses("<!-- x --><plist><string>a</string></plist>", "'a'");
    parses("<!DOCTYPE plist [<!ENTITY x \"y\">]><plist><string>a</string></plist>", "ERR");
    parses("<plist></plist>", "ERR");
    parses("<plist/>", "ERR");
    parses("{\"a\":1}", "ERR");
    parses("<", "ERR");

    // Old-style text, as CoreFoundation reads it.
    const struct { const char *in, *want; } old[] = {
        {"{a = 1;}", "{a='1',}"}, {"\"k\" = \"v\";", "{k='v',}"}, {"k = v;", "{k='v',}"}, {"hello", "'hello'"}, {"\"hello\"", "'hello'"},
        {"   ", "{}"}, {"/* c */", "{}"}, {"// c\n", "{}"}, {"/* abc", "{}"}, {"{}", "{}"}, {"()", "[]"}, {"(a, b)", "['a','b',]"},
        {"(a, b,)", "['a','b',]"}, {"(,a)", "ERR"}, {"(a b)", "ERR"}, {"{\"k\";}", "{k='k',}"}, {"\"k\";", "{k='k',}"}, {"{a = 1; a = 2;}", "{a='2',}"},
        {"{a = 1}", "ERR"}, {"a = 1", "ERR"}, {"\"a\" = \"1\"; \"b\" = \"2\"", "ERR"}, {"{'a' = 'b c';}", "{a='b c',}"},
        {"a_$+-/:.B9 = x;", "ERR"}, {"a_$-/:.B9 = x;", "{a_$-/:.B9='x',}"}, {"a@b = x;", "ERR"}, {"a,b = x;", "ERR"}, {"a\\b = x;", "ERR"},
        {"-1.5", "'-1.5'"}, {"\"\\n\\t\\r\\\"\\\\\\a\\b\\f\\v\"", "'\n\t\r\"\\\a\b\f\v'"}, {"\"\\q\\'\\/\"", "'q'/'"},
        {"\"\\U00e9\\u0041\"", "'\xc3\xa9u0041'"}, {"\"\\U00e\"", "'\x0e'"}, {"\"\\Ud83d\\Ude00\"", "'\xf0\x9f\x98\x80'"},
        {"\"\\101\\7\"", "'A\x07'"}, {"\"a\\\nb\"", "'a\nb'"}, {"\"a\nb\"", "'a\nb'"}, {"\"abc", "ERR"}, {"{a = 1;", "ERR"}, {"(a", "ERR"},
        {"<0a0b>", "X0a0b"}, {"<0A 0b>", "X0a0b"}, {"<0a0>", "ERR"}, {"<zz>", "ERR"}, {"<>", "X"}, {"{a=b;} x", "ERR"}, {"(a) (b)", "ERR"},
        {"a = b; }", "{a='b',}"}, {"{a=b;};", "ERR"}, {"= x;", "ERR"}, {"\"\" = \"\";", "{='',}"}, {"{(a) = 1;}", "ERR"},
        {"{a = {b = (c, <00>);};}", "{a={b=['c',X00,],},}"}, {"\xc3\xa9 = x;", "ERR"}, {"\"\xc3\xa9\" = \xc3\xa9;", "ERR"}, {"a = ;", "ERR"},
        {"; ", "ERR"}, {"a;b;", "{a='a',b='b',}"}, {"a = b c;", "ERR"}, {"\"a\" \"b\";", "ERR"}, {"\xef\xbb\xbf" "a = b;", "{a='b',}"},
        {"a/b = c//d;", "{a/b='c//d',}"}, {"a = b/*c*/;", "ERR"}, {"<*I5>", "ERR"}, {"<*BY>", "ERR"}, {"{a = <*R1.5>;}", "ERR"},
    };
    for (auto& c : old) parses(c.in, c.want);
    {
        std::string u = "\xff\xfe";
        for (char c : std::string("/* x */\n\"NO_SERVICE\" = \"No Service\";\n")) { u += c; u += '\0'; }
        parses(u, "{NO_SERVICE='No Service',}", "UTF-16 strings file");
    }
    if (!kCF) {
        parses("\"\\200\"", "ERR", "high octal");
        parses(std::string(100000, '(') + std::string(100000, ')'), "ERR", "deep old-style");
    }
    Value v;
    check(!pl::parse(nullptr, 0, &v) && !pl::parse("", 0, &v), "empty input");
}

// A bplist00 from encoded objects; object 0 is the root. Offsets are 4 bytes, references 2.
static std::string bplist(const std::vector<std::string>& objs) {
    std::string o = "bplist00";
    std::vector<size_t> off;
    for (auto& s : objs) { off.push_back(o.size()); o += s; }
    const size_t table = o.size();
    auto be = [&](uint64_t v, int n) { while (n--) o += (char)(v >> (8 * n)); };
    for (size_t p : off) be(p, 4);
    o.append(6, '\0');
    o += '\4';
    o += '\2';
    be(objs.size(), 8);
    be(0, 8);
    be(table, 8);
    return o;
}
static std::string B(std::initializer_list<int> bytes) { std::string s; for (int b : bytes) s += (char)b; return s; }
static std::string ref(int n) { return B({n >> 8, n & 255}); }

static void binary_reader() {
    const std::string t = B({9}), one = B({0x10, 1}), two = B({0x10, 2}), a = B({0x51, 'a'});
    const struct { const char* name; std::vector<std::string> objs; const char* want; } cases[] = {
        {"date4", {B({0x32, 0x3f, 0xc0, 0, 0})}, "ERR"},
        {"fill", {B({0x0f})}, "ERR"},
        {"url", {B({0x0c})}, "ERR"},
        {"null", {B({0})}, "N"},
        {"null in array", {B({0xa1}) + ref(1), B({0})}, "[N,]"},
        {"set", {B({0xc1}) + ref(1), t}, "ERR"},
        {"ordset", {B({0xb1}) + ref(1), t}, "ERR"},
        {"int key", {B({0xd1}) + ref(1) + ref(2), B({0x10, 5}), t}, "ERR"},
        {"duplicate key", {B({0xd2}) + ref(1) + ref(1) + ref(2) + ref(3), a, one, two}, "{a=I1,}"},
        {"uid1", {B({0x80, 5})}, "U5"},
        {"uid4", {B({0x83, 255, 255, 255, 255})}, "U4294967295"},
        {"uid5", {B({0x84, 1, 0, 0, 0, 0})}, "ERR"},
        {"uid8", {B({0x87, 0, 0, 0, 0, 0, 0, 0, 5})}, "U5"},
        {"int1", {B({0x10, 255})}, "I255"},
        {"int4", {B({0x12, 255, 255, 255, 255})}, "I4294967295"},
        {"int8", {B({0x13, 255, 255, 255, 255, 255, 255, 255, 255})}, "I-1"},
        {"int16", {B({0x14, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 7})}, "I7"},
        {"real4", {B({0x22, 0x3f, 0xc0, 0, 0})}, "R1.5"},
        {"lone surrogate", {B({0x61, 0xd8, 0x00})}, kCF ? "''" : "'\xef\xbf\xbd'"},
        {"high byte in ascii", {B({0x52, 0xc3, 0xa9})}, "'\xc3\x83\xc2\xa9'"},
        {"ref past end", {B({0xa1}) + ref(5)}, "ERR"},
        {"self reference", {B({0xa1}) + ref(0)}, "ERR"},
        {"truncated string", {B({0x5f, 0x10, 200, 'a'})}, "ERR"},
        {"huge count", {B({0xaf, 0x13, 255, 255, 255, 255, 255, 255, 255, 255})}, "ERR"},
    };
    for (auto& c : cases) parses(bplist(c.objs), c.want, c.name);
    parses("bplist00", kCF ? "'bplist00'" : "ERR");   // CoreFoundation takes the lone header for old-style text
    parses("bplist00" + std::string(40, '\0'), "ERR", "zero trailer");

    // Dates keep their exact double, including out of 32-bit range and between -1 and 0.
    for (double d : {0.0, -0.5, -1.25, 0.5, -978307200.5, -63114076800.0, 63113904000.0, 3e9, 700000000.75}) {
        std::string out;
        Value v;
        check(pl::write(Value::date(d), Format::Binary, &out) && pl::parse(out.data(), out.size(), &v) && v.type == Value::Type::Date && v.r == d, "date " + std::to_string(d));
    }
}

static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd() { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)(g_rng >> 16); }

// One rnd() per statement: compilers order the operands of an expression differently.
static uint32_t below(uint32_t n) { return rnd() % n; }

static std::string random_string(size_t max) {
    static const char* alpha[] = {"a", "b", "Z", "0", " ", "&", "<", ">", "\"", "'", "\t", "\n", "\r", "\x01", "\x7f", "$", "_", ".", "\xc2\x85", "\xc3\xa9", "e\xcc\x81",
                                  "\xe2\x82\xac", "\xed\x9f\xbf", "\xee\x80\x80", "\xef\xbc\xa1", "\xef\xbf\xbd", "\xf0\x9f\x98\x80", "\xf4\x8f\xbf\xbd"};
    std::string s;
    for (size_t i = below((uint32_t)max + 1); i--;) s += alpha[below(sizeof alpha / sizeof *alpha)];
    return s;
}

// A small count most of the time, a large one now and then.
static uint32_t count(uint32_t small, uint32_t large) {
    const uint32_t limit = below(8) ? small : large;
    return below(limit);
}

static Value random_value(int depth) {
    switch (below(depth < 4 ? 9 : 7)) {
    case 0: return Value((bool)below(2));
    case 1: {
        const uint64_t high = rnd(), low = rnd();
        const uint32_t shift = below(64), negate = below(2);
        const uint64_t r = (high << 32 | low) >> shift;
        return Value((int64_t)(negate ? 0 - r : r));
    }
    case 2: {
        const int32_t m = (int32_t)rnd();
        const int e = (int)below(40) - 20;
        return Value(m / 1024.0 * std::pow(10.0, e));
    }
    case 3: {
        const int32_t t = (int32_t)rnd();
        const uint32_t scale = below(30), quarter = below(4);
        return Value::date(t * (double)(1 + scale) + quarter / 4.0);
    }
    case 4: return Value(random_string(below(8) ? 12 : 300));
    case 5: {
        std::string b(count(40, 600), '\0');
        for (auto& c : b) c = (char)rnd();
        return Value::data(b.data(), b.size());
    }
    case 6: {
        const uint32_t u = rnd(), shift = below(32);
        return Value::uid(u >> shift);
    }
    case 7: {
        Value v = Value::array();
        for (size_t i = count(5, 40); i--;) v.a.push_back(random_value(depth + 1));
        return v;
    }
    default: {
        Value v = Value::dict();
        for (size_t i = count(6, 40); i--;) {
            const std::string key = random_string(5);
            v.set(key, random_value(depth + 1));
        }
        return v;
    }
    }
}

static void round_trips() {
    std::string xml_all, content_all;
    for (int i = 0; i < 2000; i++) {
        const Value v = random_value(0);
        std::string x, b, err;
        Value fx, fb;
        const bool wx = pl::write(v, Format::Xml, &x, &err), wb = pl::write(v, Format::Binary, &b, &err);
        check(wx && wb, "write tree " + std::to_string(i) + " " + err);
        if (!wx || !wb) continue;
        check(pl::parse(b.data(), b.size(), &fb, &err) && fb == v, "binary round trip " + std::to_string(i) + " " + err);
        check(pl::parse(x.data(), x.size(), &fx, &err) && dumped(fx) == dumped(xml_view(v)), "xml round trip " + std::to_string(i) + " " + err);
        xml_all += x;
        content_all += dumped(fx) + dumped(fb);
    }
    // CoreFoundation's output for the same trees.
    printf("random trees: xml %s content %s\n", sha(xml_all).c_str(), sha(content_all).c_str());
    check(sha(xml_all) == "456df1e3941c7b664c3c2847d60af98e", "random XML bytes");
    check(sha(content_all) == "3f74b26dae29dbcef9882d97bbae8621", "random content");
}

static void hostile() {
    Value v;
    std::string deep = "<plist>";
    for (int i = 0; i < 200000; i++) deep += "<array>";
    for (int i = 0; i < 200000; i++) deep += "</array>";
    if (!kCF) {   // CoreFoundation recurses on its own; not fed to it
        parses(deep + "</plist>", "ERR", "deep XML");
        std::vector<std::string> objs;
        for (int i = 0; i < 60000; i++) objs.push_back(B({0xa1}) + ref(i + 1));
        objs.push_back(B({9}));
        parses(bplist(objs), "ERR", "deep binary");
        objs.clear();
        for (int i = 0; i < 60; i++) objs.push_back(B({0xa2}) + ref(i + 1) + ref(i + 1));
        objs.push_back(B({9}));
        parses(bplist(objs), "ERR", "exponential sharing");
    }
    Value nest = Value::array();
    for (int i = 0; i < 600; i++) { Value outer = Value::array(); outer.a.push_back(std::move(nest)); nest = std::move(outer); }
    std::string out, err;
    check(!pl::write(nest, Format::Xml, &out, &err) && !pl::write(nest, Format::Binary, &out, &err), "too deep to write");

#ifndef __APPLE__   // damaged input: not on the Mac
    // Every truncation and every single byte change of a small plist: any answer, no crash.
    Value d;
    d.set("k", Value::uid(3));
    d.set("when", Value::date(1));
    d.set("s", "\xe2\x82\xac text & more <>");
    d.set("list", random_value(3));
    for (Format f : {Format::Xml, Format::Binary}) {
        pl::write(d, f, &out);
        for (size_t n = 0; n < out.size(); n++) {
            const std::string cut = out.substr(0, n);
            pl::parse(cut.data(), cut.size(), &v);
        }
        for (size_t n = 0; n < out.size(); n++)
            for (int c : {0, 1, 0x3c, 0x26, 0x3e, 0x10, 0x5f, 0x7f, 0x80, 0xaf, 0xdf, 0xff}) {   // 3c 26 3e: < & >
                std::string bad = out;
                bad[n] = (char)c;
                if (pl::parse(bad.data(), bad.size(), &v)) { std::string o; pl::write(v, Format::Xml, &o); pl::write(v, Format::Binary, &o); }
            }
    }
#endif
}

static void files() {
    const char* t = getenv("TMPDIR");
    std::string tmpl = std::string(t && *t ? t : "/tmp") + "/plist_test.XXXXXX";
    char* dir = &tmpl[0];
    if (!mkdtemp(dir)) { check(false, "mkdtemp"); return; }
    const std::string path = std::string(dir) + "/a.plist";
    Value v, back;
    v.set("a", 1);
    std::string err;
    for (Format f : {Format::Xml, Format::Binary}) {
        check(pl::write_file(path, v, f, &err) && pl::read_file(path, &back, &err) && back == v, "file round trip " + err);
        chmod(path.c_str(), 0600);
        struct stat st;
        check(pl::write_file(path, v, f, &err) && !stat(path.c_str(), &st) && (st.st_mode & 0777) == 0600, "mode kept");
    }
    check(!pl::write_file(path, Value(), Format::Xml, &err) && pl::read_file(path, &back) && back == v, "failed write leaves the file");
    check(!pl::write_file(std::string(dir) + "/no/such.plist", v, Format::Xml, &err) && !err.empty(), "write into a missing dir");
    check(!pl::read_file(std::string(dir) + "/absent", &back, &err) && !err.empty(), "read a missing file");
    check(std::distance(fs::directory_iterator(dir), fs::directory_iterator()) == 1, "no temporary file left");
    fs::remove_all(dir);
}

// ---- a whole tree of files ----

static bool slurp(const std::string& path, std::string& out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    out.clear();
    char chunk[65536];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, f)) > 0) out.append(chunk, n);
    fclose(f);
    return true;
}

static bool looks_like_plist(const std::string& s) {
    if (s.rfind("bplist0", 0) == 0) return true;
    std::string head = s.substr(0, 4096);
    if (head.size() > 2 && ((uint8_t)head[0] == 0xFF || (uint8_t)head[0] == 0xFE)) head.erase(std::remove(head.begin(), head.end(), '\0'), head.end());
    const size_t a = head.find_first_not_of(" \t\r\n\xef\xbb\xbf\xff\xfe");
    if (a == std::string::npos || head[a] != '<') return false;
    return head.find("<plist") != std::string::npos || head.find("<!DOCTYPE plist") != std::string::npos;
}

// Plist files under root (by content, or any non-empty *.plist / *.strings), sorted. named counts the old-style ones.
static std::vector<std::string> plists(const std::string& root, size_t* named) {
    std::vector<std::string> r;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        if (it->is_symlink(ec) || !it->is_regular_file(ec)) continue;
        std::string bytes;
        if (!slurp(it->path().string(), bytes)) continue;
        const std::string rel = it->path().string().substr(root.size() + 1);
        const bool name = it->path().extension() == ".plist" || it->path().extension() == ".strings";
        if (looks_like_plist(bytes)) r.push_back(rel);
        else if (name && !bytes.empty()) { r.push_back(rel); if (named) ++*named; }   // old-style text
    }
    std::sort(r.begin(), r.end());
    return r;
}

static int tree(const std::string& root, const char* list) {
    size_t other = 0, bad = 0, xml = 0, bin = 0, nodates = 0, xml_unwritable = 0, rt_bad = 0;
    const auto files = plists(root, &other);
    FILE* f = fopen(list, "wb");
    if (!f) return 2;
    for (const std::string& rel : files) {
        std::string bytes, err, x, b;
        Value v, fx, fb;
        slurp(root + "/" + rel, bytes);
        (bytes.rfind("bplist0", 0) == 0 ? bin : xml)++;
        if (!pl::parse(bytes.data(), bytes.size(), &v, &err)) {
            bad++;
            fprintf(f, "%s PARSE-ERROR\n", rel.c_str());
            printf("parse error: %s: %s\n", rel.c_str(), err.c_str());
            continue;
        }
        const std::string content = dumped(v);
        std::string xh = "-", bh = "-";
        if (pl::write(v, Format::Binary, &b, &err)) {
            if (!pl::parse(b.data(), b.size(), &fb, &err) || dumped(fb) != content) { rt_bad++; printf("binary round trip: %s\n", rel.c_str()); }
        } else { rt_bad++; printf("binary write: %s: %s\n", rel.c_str(), err.c_str()); }
        if (pl::write(v, Format::Xml, &x, &err)) {
            xh = sha(x);
            if (!pl::parse(x.data(), x.size(), &fx, &err) || dumped(fx) != dumped(xml_view(v))) { rt_bad++; printf("xml round trip: %s: %s\n", rel.c_str(), err.c_str()); }
            else if (dumped(fx) != content) nodates++;
        } else { xml_unwritable++; printf("not writable as XML: %s: %s\n", rel.c_str(), err.c_str()); }
        fprintf(f, "%s %s %s\n", rel.c_str(), sha(content).c_str(), xh.c_str());
    }
    fclose(f);
    printf("%zu plists (%zu xml, %zu binary); parse errors %zu; round-trip failures %zu; not writable as XML %zu; "
           "XML drops date fractions in %zu; old-style text %zu\n",
           files.size(), xml - other, bin, bad, rt_bad, xml_unwritable, nodates, other);
    return bad || rt_bad;
}

static int emit_or_check(const std::string& root, const std::string& dir, bool emit) {
    size_t n = 0, bad = 0;
    for (const std::string& rel : plists(root, nullptr)) {
        std::string bytes, b, err;
        Value v, other;
        slurp(root + "/" + rel, bytes);
        if (!pl::parse(bytes.data(), bytes.size(), &v)) continue;
        const std::string path = dir + "/" + sha(rel);
        n++;
        if (emit) {
            if (!pl::write_file(path, v, Format::Binary, &err)) { bad++; printf("%s: %s\n", rel.c_str(), err.c_str()); }
        } else if (!pl::read_file(path, &other, &err) || dumped(other) != dumped(v)) {
            bad++;
            printf("differs: %s %s\n", rel.c_str(), err.c_str());
        }
    }
    printf("%s %zu binary files, %zu bad\n", emit ? "wrote" : "read", n, bad);
    return bad != 0;
}

static int fuzz(const std::string& root, long rounds) {
    std::vector<std::string> seeds;
    for (const std::string& rel : plists(root, nullptr)) {
        std::string bytes;
        slurp(root + "/" + rel, bytes);
        if (bytes.size() < 20000) seeds.push_back(std::move(bytes));
    }
    if (seeds.empty()) return 2;
    long parsed = 0;
    for (long i = 0; i < rounds; i++) {
        std::string s = seeds[rnd() % seeds.size()];
        for (int k = 1 + rnd() % 8; k-- && !s.empty();) {
            const size_t at = rnd() % s.size(), len = 1 + rnd() % 32;
            switch (rnd() % 6) {
            case 0: s.resize(at); break;
            case 1: s[at] = (char)rnd(); break;
            case 2: s[at] ^= (char)(1 << (rnd() % 8)); break;
            case 3: s.insert(at, s.substr(rnd() % s.size(), len)); break;
            case 4: s.erase(at, len); break;
            default: if (s.size() > 32) s[s.size() - 1 - rnd() % 32] = (char)rnd(); break;   // the trailer
            }
        }
        Value v;
        if (!pl::parse(s.data(), s.size(), &v)) continue;
        parsed++;
        std::string o;
        pl::write(v, Format::Xml, &o);
        pl::write(v, Format::Binary, &o);
    }
    printf("fuzz: %ld inputs from %zu files, %ld still parsed, no crash\n", rounds, seeds.size(), parsed);
    return 0;
}

int main(int argc, char** argv) {
    printf("backend: %s\n", kCF ? "CoreFoundation" : "portable");
    if (argc > 3 && !strcmp(argv[1], "tree")) return tree(argv[2], argv[3]);
    if (argc > 3 && !strcmp(argv[1], "emit")) return emit_or_check(argv[2], argv[3], true);
    if (argc > 3 && !strcmp(argv[1], "check")) return emit_or_check(argv[2], argv[3], false);
    if (argc > 3 && !strcmp(argv[1], "fuzz")) return fuzz(argv[2], atol(argv[3]));
    xml_writer();
    xml_reader();
    binary_reader();
    round_trips();
    hostile();
    files();
    printf("plist_test: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
