/*
 * mini-glib's GRegex off Apple (on Apple it is NSRegularExpression, miniglib.m). Not a general engine: the
 * subset gles-host.c's patterns use, with ICU's meaning, and anything else is refused by g_regex_new:
 *
 *   literals; \t \n \r; an escaped punctuation character; \b; .; [...] and [^...] of single characters and
 *   escapes (no ranges); (?:...) with |; the greedy ? * +; ^ and $; (?m) at the start.
 *
 * It works on bytes; bytes from 0x80 up count as word characters (GLSL is ASCII outside comments).
 * Repeating a single character or class does not recurse, so a long line costs no stack.
 *
 * License: GPL-2.0-or-later, as the rest of gles/ (vendor/COPYING).
 */
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "glib.h"

namespace {

struct Node;
using Seq = std::vector<Node>;

struct Node {
    enum Kind { Set, Group, Bol, Eol, Boundary } kind = Set;
    bool set[256] = {};
    std::vector<Seq> alts;   // Group
    unsigned min = 1;
    bool many = false;       // * or +
    bool optional = false;   // ?
};

bool is_word(unsigned char c) { return c == '_' || c >= 0x80 || (c >= '0' && c <= '9') || (c | 0x20) - 'a' < 26u; }
bool is_term(unsigned char c) { return c == '\n' || c == '\r' || c == '\v' || c == '\f'; }

struct Parser {
    const char* p;
    const char* error = nullptr;

    bool fail(const char* why) {
        if (!error) error = why;
        return false;
    }
    bool escape(unsigned char& out) {
        unsigned char c = (unsigned char)*p;
        if (!c) return fail("pattern ends in a backslash");
        p++;
        if (c == 't') out = '\t';
        else if (c == 'n') out = '\n';
        else if (c == 'r') out = '\r';
        else if (is_word(c)) return fail("unsupported escape");
        else out = c;
        return true;
    }
    bool char_class(Node& n) {
        bool negate = *p == '^';
        if (negate) p++;
        bool first = true;
        while (*p && (*p != ']' || first)) {
            unsigned char c = (unsigned char)*p++;
            if (c == '\\') {
                if (!escape(c)) return false;
            } else if (c == '[' || (c == '-' && !first && *p != ']') || c == '&') {
                return fail("unsupported character class syntax");
            }
            n.set[c] = true;
            first = false;
        }
        if (*p != ']') return fail("unterminated class");
        p++;
        if (negate)
            for (bool& b : n.set) b = !b;
        return true;
    }
    bool alternatives(std::vector<Seq>& alts, int depth) {
        alts.emplace_back();
        while (*p) {
            if (*p == ')') return depth ? true : fail("unmatched )");
            if (*p == '|') {
                p++;
                alts.emplace_back();
                continue;
            }
            Node n;
            char c = *p++;
            if (c == '^') n.kind = Node::Bol;
            else if (c == '$') n.kind = Node::Eol;
            else if (c == '\\' && *p == 'b') {
                p++;
                n.kind = Node::Boundary;
            } else if (c == '\\') {
                unsigned char e;
                if (!escape(e)) return false;
                n.set[e] = true;
            } else if (c == '[') {
                if (!char_class(n)) return false;
            } else if (c == '.') {
                for (unsigned i = 0; i < 256; i++) n.set[i] = !is_term((unsigned char)i);
            } else if (c == '(') {
                if (strncmp(p, "?:", 2) != 0) return fail("only (?:...) groups");
                p += 2;
                n.kind = Node::Group;
                if (!alternatives(n.alts, depth + 1)) return false;
                if (*p != ')') return fail("unterminated group");
                p++;
            } else if (c == '*' || c == '+' || c == '?' || c == '{') {
                return fail("unsupported quantifier");
            } else {
                n.set[(unsigned char)c] = true;
            }
            if (*p == '*' || *p == '+' || *p == '?') {
                if (n.kind != Node::Set && !(n.kind == Node::Group && *p == '?')) return fail("unsupported repeat");
                if (*p == '?') n.optional = true, n.min = 0;
                else n.many = true, n.min = *p == '+' ? 1 : 0;
                p++;
                if (*p == '?' || *p == '+') return fail("unsupported lazy or possessive quantifier");
            }
            alts.back().push_back(std::move(n));
        }
        return depth ? fail("unterminated group") : true;
    }
};

// What follows the sequence being matched: the rest of each enclosing group's sequence.
struct Cont {
    const Seq* seq;
    size_t index;
    const Cont* next;
};

struct Matcher {
    const char* s;
    size_t len;
    bool multiline;
    size_t end = 0;

    bool at_bol(size_t i) const {
        if (i == 0) return true;
        if (!multiline || i >= len || !is_term((unsigned char)s[i - 1])) return false;
        return !(s[i - 1] == '\r' && s[i] == '\n');
    }
    bool at_eol(size_t i) const {
        if (i == len) return true;
        if (!is_term((unsigned char)s[i])) return false;
        if (s[i] == '\n' && i && s[i - 1] == '\r') return false;   // not inside CR LF
        return multiline || i + 1 == len || (i + 2 == len && s[i] == '\r' && s[i + 1] == '\n');
    }
    bool boundary(size_t i) const {
        bool a = i > 0 && is_word((unsigned char)s[i - 1]);
        bool b = i < len && is_word((unsigned char)s[i]);
        return a != b;
    }
    bool run(const Seq& seq, size_t k, size_t i, const Cont* cont) {
        if (k == seq.size()) {
            if (cont) return run(*cont->seq, cont->index, i, cont->next);
            end = i;
            return true;
        }
        const Node& n = seq[k];
        switch (n.kind) {
        case Node::Bol: return at_bol(i) && run(seq, k + 1, i, cont);
        case Node::Eol: return at_eol(i) && run(seq, k + 1, i, cont);
        case Node::Boundary: return boundary(i) && run(seq, k + 1, i, cont);
        case Node::Group: {
            Cont after{&seq, k + 1, cont};
            for (const Seq& alt : n.alts)
                if (run(alt, 0, i, &after)) return true;
            return n.optional && run(seq, k + 1, i, cont);
        }
        case Node::Set: break;
        }
        size_t most = n.many ? len - i : (i < len ? 1 : 0), count = 0;
        while (count < most && n.set[(unsigned char)s[i + count]]) count++;
        for (size_t c = count + 1; c-- > n.min;)
            if (run(seq, k + 1, i + c, cont)) return true;
        return false;
    }
    bool match_at(const std::vector<Seq>& alts, size_t i) {
        for (const Seq& alt : alts)
            if (run(alt, 0, i, nullptr)) return true;
        return false;
    }
};

}  // namespace

struct GRegex {
    std::vector<Seq> alts;
    bool multiline = false;
};

extern "C" {

GRegex* g_regex_new(const gchar* pattern, gint compile_options, gint match_options, GError** error) {
    (void)match_options;
    GRegex* r = new GRegex;
    r->multiline = compile_options & G_REGEX_MULTILINE;
    Parser parser{pattern};
    if (compile_options & (G_REGEX_CASELESS | G_REGEX_DOTALL)) parser.fail("unsupported compile option");
    if (strncmp(parser.p, "(?m)", 4) == 0) {
        r->multiline = true;
        parser.p += 4;
    }
    if (!parser.error) parser.alternatives(r->alts, 0);
    if (!parser.error) return r;
    fprintf(stderr, "[miniglib] bad regex '%s': %s\n", pattern, parser.error);
    if (error) {
        GError* e = g_new0(GError, 1);
        e->message = g_strdup_printf("g_regex_new: %s", parser.error);
        *error = e;
    }
    delete r;
    return nullptr;
}

void g_regex_unref(GRegex* r) { delete r; }

gchar* g_regex_replace_literal(const GRegex* r, const gchar* string, gssize string_len, gint start_position,
                               const gchar* replacement, gint match_options, GError** error) {
    (void)match_options;
    (void)error;
    size_t len = string_len < 0 ? strlen(string) : (size_t)string_len;
    Matcher m{string, len, r->multiline};
    size_t i = start_position > 0 ? (size_t)start_position : 0, copied = 0;
    std::string out;
    while (i <= len) {
        if (!m.match_at(r->alts, i)) {
            i++;
            continue;
        }
        out.append(string + copied, i - copied);
        out += replacement;
        copied = m.end;
        if (m.end == i) {   // an empty match: the character stays, the search moves past it
            if (i < len) out += string[i];
            copied = i + 1;
            i++;
        } else {
            i = m.end;
        }
    }
    if (copied < len) out.append(string + copied, len - copied);
    gchar* result = static_cast<gchar*>(g_malloc(out.size() + 1));
    memcpy(result, out.c_str(), out.size() + 1);
    return result;
}

gboolean g_regex_match_simple(const gchar* pattern, const gchar* string, gint compile_options, gint match_options) {
    GRegex* r = g_regex_new(pattern, compile_options, match_options, nullptr);
    if (!r) return FALSE;
    Matcher m{string, strlen(string), r->multiline};
    gboolean hit = FALSE;
    for (size_t i = 0; !hit && i <= m.len; i++) hit = m.match_at(r->alts, i);
    g_regex_unref(r);
    return hit;
}

}  // extern "C"
