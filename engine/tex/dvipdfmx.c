/* The specials of a Unicode document as xdvipdfmx reads them (dvipdfmx.h): the ones the LaTeX drivers for XeTeX write (graphics and
 * colour from xetex.def, links, destinations, outlines and the document's information from hyperref's hxetex.def, the pictures,
 * shadings, patterns and transparency of pgf's pgfsys-dvipdfmx.def). Each is read into a DvSpecial; page.c carries it out with the
 * writer's operations. A special NuTeX does not carry out is a failure naming it; one that xdvipdfmx does not know (no handler takes it)
 * is nothing, as xdvipdfmx passes over it. Also the reading of the PDF objects in their text: the references to named objects resolved
 * (dvipdfmx_resolve), and the dictionaries and arrays that pdf:put adds to (dvipdfmx_dict_merge, dvipdfmx_array_append). */
#include "dvipdfmx.h"

#include "pdfout.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    const uint8_t *t;
    size_t n;
    size_t at;
} Rd;

static bool is_space(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == 0;
}

/* a byte that ends a PDF token */
static bool is_delimiter(uint8_t c) {
    return is_space(c) || c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{' || c == '}' ||
           c == '/' || c == '%';
}

static void skip_spaces(Rd *r) {
    while (r->at < r->n && is_space(r->t[r->at])) {
        r->at += 1;
    }
}

static bool at_end(Rd *r) {
    skip_spaces(r);
    return r->at >= r->n;
}

/* the word `w` at the reader, ended by a delimiter or the end (taken when it is there) */
static bool take_word(Rd *r, const char *w) {
    skip_spaces(r);
    size_t len = strlen(w);
    if (r->n - r->at < len || memcmp(r->t + r->at, w, len) != 0) {
        return false;
    }
    if (r->at + len < r->n && !is_delimiter(r->t[r->at + len])) {
        return false;
    }
    r->at += len;
    return true;
}

/* the bytes `p` at the reader, whatever follows (taken when they are there) */
static bool take_prefix(Rd *r, const char *p) {
    size_t len = strlen(p);
    if (r->n - r->at < len || memcmp(r->t + r->at, p, len) != 0) {
        return false;
    }
    r->at += len;
    return true;
}

/* A C identifier as xdvipdfmx's parse_c_ident reads one (a letter or _, then letters, digits and _), into `out` (at most cap - 1
 * bytes, NUL-terminated). False when there is none, or it is longer. */
static bool take_c_ident(Rd *r, char *out, size_t cap) {
    skip_spaces(r);
    size_t at = r->at;
    size_t len = 0;
    while (at < r->n) {
        uint8_t c = r->t[at];
        bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        bool digit = c >= '0' && c <= '9';
        if (!letter && !(digit && len > 0)) {
            break;
        }
        if (len + 1 >= cap) {
            return false;
        }
        out[len] = (char)c;
        len += 1;
        at += 1;
    }
    if (len == 0) {
        return false;
    }
    out[len] = 0;
    r->at = at;
    return true;
}

/* a byte of an identifier after an @ (xdvipdfmx's parse_ident) */
static bool is_ident_char(uint8_t c) {
    if (c <= ' ' || c >= 127) {
        return false;
    }
    return c != '%' && c != '(' && c != ')' && c != '/' && c != '<' && c != '>' && c != '[' && c != ']' && c != '{' && c != '}';
}

/* an @name (parse_opt_ident): the name without its @ to `name`; false when there is none */
static bool take_ident(Rd *r, StrBuf *name) {
    skip_spaces(r);
    if (r->at >= r->n || r->t[r->at] != '@') {
        return false;
    }
    size_t at = r->at + 1;
    size_t start = at;
    while (at < r->n && is_ident_char(r->t[at])) {
        at += 1;
    }
    if (at == start) {
        return false;
    }
    strbuf_append_bytes(name, r->t + start, at - start);
    r->at = at;
    return true;
}

/* a number as xdvipdfmx's parse_number reads it: a sign, digits, a point, digits */
static bool take_number(Rd *r, double *value) {
    skip_spaces(r);
    size_t at = r->at;
    double sign = 1.0;
    if (at < r->n && (r->t[at] == '-' || r->t[at] == '+')) {
        if (r->t[at] == '-') {
            sign = -1.0;
        }
        at += 1;
    }
    double v = 0.0;
    bool digits = false;
    while (at < r->n && r->t[at] >= '0' && r->t[at] <= '9') {
        v = v * 10.0 + (double)(r->t[at] - '0');
        digits = true;
        at += 1;
    }
    if (at < r->n && r->t[at] == '.') {
        at += 1;
        double scale = 0.1;
        while (at < r->n && r->t[at] >= '0' && r->t[at] <= '9') {
            v += scale * (double)(r->t[at] - '0');
            scale /= 10.0;
            digits = true;
            at += 1;
        }
    }
    if (!digits) {
        return false;
    }
    r->at = at;
    *value = sign * v;
    return true;
}

/* a dimension (a number and a unit, `true` allowed) in big points */
static bool take_dimension(Rd *r, double *bp) {
    double v = 0.0;
    if (!take_number(r, &v)) {
        return false;
    }
    skip_spaces(r);
    (void)take_prefix(r, "true");
    static const char *const unit[] = {"pt", "bp", "in", "cm", "mm", "pc", "dd", "cc", "sp"};
    static const double per[] = {72.0 / 72.27, 1.0, 72.0, 72.0 / 2.54, 72.0 / 25.4, 12.0 * 72.0 / 72.27, 1238.0 / 1157.0 * 72.0 / 72.27,
                                 12.0 * 1238.0 / 1157.0 * 72.0 / 72.27, 72.0 / 72.27 / 65536.0};
    for (size_t i = 0; i < sizeof unit / sizeof unit[0]; ++i) {
        if (take_prefix(r, unit[i])) {
            *bp = v * per[i];
            return true;
        }
    }
    return false;
}

static void fail(char *why, size_t why_len, const char *what) {
    snprintf(why, why_len, "%s", what);
}

static void fail_named(char *why, size_t why_len, const char *what, const uint8_t *t, size_t n) {
    size_t shown = n;
    if (shown > 40) {
        shown = 40;
    }
    snprintf(why, why_len, "%s `%.*s'", what, (int)shown, (const char *)t);
}

/* ---- PDF objects ---- */

static bool skip_object(Rd *r, int depth);

/* a literal string ( ... ) with its escapes and balanced parentheses; the bytes it stands for are appended to `bytes` (if any) */
static bool take_string(Rd *r, StrBuf *bytes) {
    if (r->at >= r->n || r->t[r->at] != '(') {
        return false;
    }
    r->at += 1;
    int open = 1;
    while (r->at < r->n) {
        uint8_t c = r->t[r->at];
        r->at += 1;
        if (c == '\\') {
            if (r->at >= r->n) {
                return false;
            }
            uint8_t e = r->t[r->at];
            r->at += 1;
            uint8_t out = e;
            bool emit = true;
            if (e == 'n') {
                out = '\n';
            } else if (e == 'r') {
                out = '\r';
            } else if (e == 't') {
                out = '\t';
            } else if (e == 'b') {
                out = '\b';
            } else if (e == 'f') {
                out = '\f';
            } else if (e >= '0' && e <= '7') {
                unsigned v = (unsigned)(e - '0');
                for (int k = 0; k < 2 && r->at < r->n && r->t[r->at] >= '0' && r->t[r->at] <= '7'; ++k) {
                    v = v * 8 + (unsigned)(r->t[r->at] - '0');
                    r->at += 1;
                }
                out = (uint8_t)(v & 0xff);
            } else if (e == '\n') {
                emit = false;
            } else if (e == '\r') {
                emit = false;
                if (r->at < r->n && r->t[r->at] == '\n') {
                    r->at += 1;
                }
            }
            if (emit && bytes != NULL) {
                strbuf_append(bytes, out);
            }
            continue;
        }
        if (c == '(') {
            open += 1;
        } else if (c == ')') {
            open -= 1;
            if (open == 0) {
                return true;
            }
        }
        if (bytes != NULL) {
            strbuf_append(bytes, c);
        }
    }
    return false;
}

static int hex_value(uint8_t c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* a hex string < ... >; its bytes appended to `bytes` (if any) */
static bool take_hex_string(Rd *r, StrBuf *bytes) {
    if (r->at >= r->n || r->t[r->at] != '<') {
        return false;
    }
    r->at += 1;
    int high = -1;
    while (r->at < r->n) {
        uint8_t c = r->t[r->at];
        r->at += 1;
        if (c == '>') {
            if (high >= 0 && bytes != NULL) {
                strbuf_append(bytes, (uint8_t)(high << 4));
            }
            return true;
        }
        if (is_space(c)) {
            continue;
        }
        int v = hex_value(c);
        if (v < 0) {
            return false;
        }
        if (high < 0) {
            high = v;
        } else {
            if (bytes != NULL) {
                strbuf_append(bytes, (uint8_t)(high << 4 | v));
            }
            high = -1;
        }
    }
    return false;
}

/* a string of either kind */
static bool take_any_string(Rd *r, StrBuf *bytes) {
    skip_spaces(r);
    if (r->at >= r->n) {
        return false;
    }
    if (r->t[r->at] == '(') {
        return take_string(r, bytes);
    }
    if (r->t[r->at] == '<' && !(r->at + 1 < r->n && r->t[r->at + 1] == '<')) {
        return take_hex_string(r, bytes);
    }
    return false;
}

/* a run of bytes up to a delimiter (a name's, a number's, a keyword's or a reference's) */
static void skip_regular(Rd *r) {
    while (r->at < r->n && !is_delimiter(r->t[r->at])) {
        r->at += 1;
    }
}

/* the entries of a dictionary or the elements of an array, up to the closing bytes `close` */
static bool skip_until(Rd *r, const char *close, int depth) {
    for (;;) {
        skip_spaces(r);
        if (r->at >= r->n) {
            return false;
        }
        if (take_prefix(r, close)) {
            return true;
        }
        if (!skip_object(r, depth + 1)) {
            return false;
        }
    }
}

static bool skip_object(Rd *r, int depth) {
    if (depth > 64) {
        return false;
    }
    skip_spaces(r);
    if (r->at >= r->n) {
        return false;
    }
    uint8_t c = r->t[r->at];
    if (c == '(') {
        return take_string(r, NULL);
    }
    if (c == '<') {
        if (r->at + 1 < r->n && r->t[r->at + 1] == '<') {
            r->at += 2;
            return skip_until(r, ">>", depth);
        }
        return take_hex_string(r, NULL);
    }
    if (c == '[') {
        r->at += 1;
        return skip_until(r, "]", depth);
    }
    if (c == '/') {
        r->at += 1;
        skip_regular(r);
        return true;
    }
    if (c == ')' || c == '>' || c == ']' || c == '{' || c == '}' || c == '%') {
        return false;
    }
    skip_regular(r);
    return true;
}

/* An unsigned integer token from position `at`: its end, or `at` when there is none. */
static size_t integer_end(const Rd *r, size_t at) {
    size_t end = at;
    while (end < r->n && r->t[end] >= '0' && r->t[end] <= '9') {
        end += 1;
    }
    if (end == at) {
        return at;
    }
    if (end < r->n && !is_delimiter(r->t[end])) {
        return at;
    }
    return end;
}

/* One object of a resolved text, a reference "N G R" whole (in a dictionary or an array too): the reader after it; its type. */
static bool skip_value(Rd *r, DvObjType *type, int depth);

static bool skip_values_until(Rd *r, const char *close, int depth) {
    for (;;) {
        skip_spaces(r);
        if (r->at >= r->n) {
            return false;
        }
        if (take_prefix(r, close)) {
            return true;
        }
        DvObjType ignored = DVOBJ_OTHER;
        if (!skip_value(r, &ignored, depth + 1)) {
            return false;
        }
    }
}

static bool skip_value(Rd *r, DvObjType *type, int depth) {
    if (depth > 64) {
        return false;
    }
    skip_spaces(r);
    if (r->at >= r->n) {
        return false;
    }
    uint8_t c = r->t[r->at];
    if (c == '<' && r->at + 1 < r->n && r->t[r->at + 1] == '<') {
        r->at += 2;
        *type = DVOBJ_DICT;
        return skip_values_until(r, ">>", depth);
    }
    if (c == '[') {
        r->at += 1;
        *type = DVOBJ_ARRAY;
        return skip_values_until(r, "]", depth);
    }
    *type = DVOBJ_OTHER;
    size_t first_end = integer_end(r, r->at);
    if (first_end > r->at) {
        /* N G R */
        Rd look = *r;
        look.at = first_end;
        skip_spaces(&look);
        size_t second_end = integer_end(&look, look.at);
        if (second_end > look.at) {
            look.at = second_end;
            skip_spaces(&look);
            if (look.at < look.n && look.t[look.at] == 'R' && (look.at + 1 >= look.n || is_delimiter(look.t[look.at + 1]))) {
                r->at = look.at + 1;
                *type = DVOBJ_REF;
                return true;
            }
        }
    }
    return skip_object(r, depth);
}

/* A dictionary << ... >>: its entries (the bytes between the brackets, trimmed) are appended to `entries`, but those whose key is
 * `drop` (with its value). */
static bool take_dictionary(Rd *r, StrBuf *entries, const char *drop) {
    skip_spaces(r);
    if (!take_prefix(r, "<<")) {
        return false;
    }
    bool first = true;
    for (;;) {
        skip_spaces(r);
        if (r->at >= r->n) {
            return false;
        }
        if (take_prefix(r, ">>")) {
            return true;
        }
        if (r->t[r->at] != '/') {
            return false;
        }
        size_t key = r->at;
        r->at += 1;
        skip_regular(r);
        size_t key_end = r->at;
        if (!skip_object(r, 1)) {
            return false;
        }
        size_t end = r->at;
        bool dropped = false;
        if (drop != NULL) {
            size_t len = strlen(drop);
            if (key_end - key == len && memcmp(r->t + key, drop, len) == 0) {
                dropped = true;
            }
        }
        if (!dropped) {
            if (!first) {
                strbuf_append(entries, ' ');
            }
            strbuf_append_bytes(entries, r->t + key, end - key);
            first = false;
        }
    }
}

/* The text of one object as it is written (a dictionary, an array or anything else), to `out`. */
static bool take_object_text(Rd *r, StrBuf *out) {
    skip_spaces(r);
    size_t start = r->at;
    if (!skip_object(r, 0)) {
        return false;
    }
    strbuf_append_bytes(out, r->t + start, r->at - start);
    return true;
}

/* ---- colours ---- */

/* The colours dvipsnam.def names, as xdvipdfmx knows them (spc_util.c, colordefs): cmyk, but for the last three, gray. */
typedef struct {
    const char *name;
    double v[4];
    int count;
} NamedColour;

static const NamedColour named_colours[] = {
    {"GreenYellow", {0.15, 0.00, 0.69, 0.00}, 4},    {"Yellow", {0.00, 0.00, 1.00, 0.00}, 4},
    {"Goldenrod", {0.00, 0.10, 0.84, 0.00}, 4},      {"Dandelion", {0.00, 0.29, 0.84, 0.00}, 4},
    {"Apricot", {0.00, 0.32, 0.52, 0.00}, 4},        {"Peach", {0.00, 0.50, 0.70, 0.00}, 4},
    {"Melon", {0.00, 0.46, 0.50, 0.00}, 4},          {"YellowOrange", {0.00, 0.42, 1.00, 0.00}, 4},
    {"Orange", {0.00, 0.61, 0.87, 0.00}, 4},         {"BurntOrange", {0.00, 0.51, 1.00, 0.00}, 4},
    {"Bittersweet", {0.00, 0.75, 1.00, 0.24}, 4},    {"RedOrange", {0.00, 0.77, 0.87, 0.00}, 4},
    {"Mahogany", {0.00, 0.85, 0.87, 0.35}, 4},       {"Maroon", {0.00, 0.87, 0.68, 0.32}, 4},
    {"BrickRed", {0.00, 0.89, 0.94, 0.28}, 4},       {"Red", {0.00, 1.00, 1.00, 0.00}, 4},
    {"OrangeRed", {0.00, 1.00, 0.50, 0.00}, 4},      {"RubineRed", {0.00, 1.00, 0.13, 0.00}, 4},
    {"WildStrawberry", {0.00, 0.96, 0.39, 0.00}, 4}, {"Salmon", {0.00, 0.53, 0.38, 0.00}, 4},
    {"CarnationPink", {0.00, 0.63, 0.00, 0.00}, 4},  {"Magenta", {0.00, 1.00, 0.00, 0.00}, 4},
    {"VioletRed", {0.00, 0.81, 0.00, 0.00}, 4},      {"Rhodamine", {0.00, 0.82, 0.00, 0.00}, 4},
    {"Mulberry", {0.34, 0.90, 0.00, 0.02}, 4},       {"RedViolet", {0.07, 0.90, 0.00, 0.34}, 4},
    {"Fuchsia", {0.47, 0.91, 0.00, 0.08}, 4},        {"Lavender", {0.00, 0.48, 0.00, 0.00}, 4},
    {"Thistle", {0.12, 0.59, 0.00, 0.00}, 4},        {"Orchid", {0.32, 0.64, 0.00, 0.00}, 4},
    {"DarkOrchid", {0.40, 0.80, 0.20, 0.00}, 4},     {"Purple", {0.45, 0.86, 0.00, 0.00}, 4},
    {"Plum", {0.50, 1.00, 0.00, 0.00}, 4},           {"Violet", {0.79, 0.88, 0.00, 0.00}, 4},
    {"RoyalPurple", {0.75, 0.90, 0.00, 0.00}, 4},    {"BlueViolet", {0.86, 0.91, 0.00, 0.04}, 4},
    {"Periwinkle", {0.57, 0.55, 0.00, 0.00}, 4},     {"CadetBlue", {0.62, 0.57, 0.23, 0.00}, 4},
    {"CornflowerBlue", {0.65, 0.13, 0.00, 0.00}, 4}, {"MidnightBlue", {0.98, 0.13, 0.00, 0.43}, 4},
    {"NavyBlue", {0.94, 0.54, 0.00, 0.00}, 4},       {"RoyalBlue", {1.00, 0.50, 0.00, 0.00}, 4},
    {"Blue", {1.00, 1.00, 0.00, 0.00}, 4},           {"Cerulean", {0.94, 0.11, 0.00, 0.00}, 4},
    {"Cyan", {1.00, 0.00, 0.00, 0.00}, 4},           {"ProcessBlue", {0.96, 0.00, 0.00, 0.00}, 4},
    {"SkyBlue", {0.62, 0.00, 0.12, 0.00}, 4},        {"Turquoise", {0.85, 0.00, 0.20, 0.00}, 4},
    {"TealBlue", {0.86, 0.00, 0.34, 0.02}, 4},       {"Aquamarine", {0.82, 0.00, 0.30, 0.00}, 4},
    {"BlueGreen", {0.85, 0.00, 0.33, 0.00}, 4},      {"Emerald", {1.00, 0.00, 0.50, 0.00}, 4},
    {"JungleGreen", {0.99, 0.00, 0.52, 0.00}, 4},    {"SeaGreen", {0.69, 0.00, 0.50, 0.00}, 4},
    {"Green", {1.00, 0.00, 1.00, 0.00}, 4},          {"ForestGreen", {0.91, 0.00, 0.88, 0.12}, 4},
    {"PineGreen", {0.92, 0.00, 0.59, 0.25}, 4},      {"LimeGreen", {0.50, 0.00, 1.00, 0.00}, 4},
    {"YellowGreen", {0.44, 0.00, 0.74, 0.00}, 4},    {"SpringGreen", {0.26, 0.00, 0.76, 0.00}, 4},
    {"OliveGreen", {0.64, 0.00, 0.95, 0.40}, 4},     {"RawSienna", {0.00, 0.72, 1.00, 0.45}, 4},
    {"Sepia", {0.00, 0.83, 1.00, 0.70}, 4},          {"Brown", {0.00, 0.81, 1.00, 0.60}, 4},
    {"Tan", {0.14, 0.42, 0.56, 0.00}, 4},            {"Gray", {0.5, 0.0, 0.0, 0.0}, 1},
    {"Black", {0.0, 0.0, 0.0, 0.0}, 1},              {"White", {1.0, 0.0, 0.0, 0.0}, 1},
};

/* The PDF operators of a colour of `count` components (1 gray, 3 rgb, 4 cmyk), as the fill colour (when `fill`) or the stroke colour:
 * each component rounded to three decimals and written with %g, as xdvipdfmx writes them (pdfcolor.c, pdf_color_to_string). */
static void put_colour(StrBuf *ops, const double *v, int count, bool fill) {
    char buf[64];
    for (int i = 0; i < count; ++i) {
        double rounded = floor(v[i] / 0.001 + 0.5) * 0.001;
        snprintf(buf, sizeof buf, "%g ", rounded);
        strbuf_append_text(ops, buf);
    }
    if (count == 1) {
        if (fill) {
            strbuf_append_text(ops, "g");
        } else {
            strbuf_append_text(ops, "G");
        }
    } else if (count == 3) {
        if (fill) {
            strbuf_append_text(ops, "rg");
        } else {
            strbuf_append_text(ops, "RG");
        }
    } else {
        if (fill) {
            strbuf_append_text(ops, "k");
        } else {
            strbuf_append_text(ops, "K");
        }
    }
}

/* A colour's components: *count of them (1, 3 or 4) in v. */
typedef struct {
    double v[4];
    int count;
} Colour;

static bool named_colour(const char *name, Colour *c) {
    for (size_t i = 0; i < sizeof named_colours / sizeof named_colours[0]; ++i) {
        if (strcmp(named_colours[i].name, name) == 0) {
            c->count = named_colours[i].count;
            for (int k = 0; k < 4; ++k) {
                c->v[k] = named_colours[i].v[k];
            }
            return true;
        }
    }
    return false;
}

/* `count` numbers into c (the components) */
static bool take_components(Rd *r, Colour *c, int count) {
    for (int i = 0; i < count; ++i) {
        if (!take_number(r, &c->v[i])) {
            return false;
        }
    }
    c->count = count;
    return true;
}

/* A colour as the color special writes it (spc_color.c, spc_util_read_colorspec): rgb, cmyk, gray or hsb and their numbers, or a
 * name of dvipsnam.def. */
static bool take_colour(Rd *r, Colour *c, char *why, size_t why_len) {
    char word[64];
    size_t start = r->at;
    if (!take_c_ident(r, word, sizeof word)) {
        skip_spaces(r);
        fail_named(why, why_len, "the colour of a color special", r->t + r->at, r->n - r->at);
        return false;
    }
    if (strcmp(word, "rgb") == 0) {
        if (!take_components(r, c, 3)) {
            fail(why, why_len, "a color special whose colour does not read");
            return false;
        }
        return true;
    }
    if (strcmp(word, "cmyk") == 0) {
        if (!take_components(r, c, 4)) {
            fail(why, why_len, "a color special whose colour does not read");
            return false;
        }
        return true;
    }
    if (strcmp(word, "gray") == 0) {
        if (!take_components(r, c, 1)) {
            fail(why, why_len, "a color special whose colour does not read");
            return false;
        }
        return true;
    }
    if (named_colour(word, c)) {
        return true;
    }
    fail_named(why, why_len, "the colour of a color special", r->t + start, r->n - start);
    return false;
}

/* A colour as the pdf: specials write it (spc_util.c, spc_read_color_pdf): 1, 3 or 4 numbers, in brackets or not, or a name of
 * dvipsnam.def. */
static bool take_pdf_colour(Rd *r, Colour *c, char *why, size_t why_len) {
    skip_spaces(r);
    if (r->at < r->n && (r->t[r->at] == '@' || r->t[r->at] == '/')) {
        fail_named(why, why_len, "a colour in a colour space of its own", r->t + r->at, r->n - r->at);
        return false;
    }
    bool bracket = take_prefix(r, "[");
    int count = 0;
    while (count < 4 && take_number(r, &c->v[count])) {
        count += 1;
    }
    if (count == 0) {
        char word[64];
        size_t start = r->at;
        if (!take_c_ident(r, word, sizeof word) || !named_colour(word, c)) {
            fail_named(why, why_len, "the colour", r->t + start, r->n - start);
            return false;
        }
    } else if (count == 2) {
        fail(why, why_len, "a colour of two components");
        return false;
    } else {
        c->count = count;
    }
    if (bracket) {
        skip_spaces(r);
        if (!take_prefix(r, "]")) {
            fail(why, why_len, "a colour whose brackets do not match");
            return false;
        }
    }
    return true;
}

/* The fill and stroke colours of pdf:bcolor and pdf:scolor: one colour for both, two (fill, then stroke), or `fill` and `stroke` each
 * followed by its colour (the other one stays the current colour: not implemented). */
static bool take_pdf_colours(Rd *r, StrBuf *ops, char *why, size_t why_len) {
    skip_spaces(r);
    if (r->at < r->n && (r->t[r->at] == 'f' || r->t[r->at] == 's')) {
        Rd look = *r;
        char word[16];
        if (take_c_ident(&look, word, sizeof word) && (strcmp(word, "fill") == 0 || strcmp(word, "stroke") == 0)) {
            fail(why, why_len, "a pdf:bcolor or pdf:scolor special with fill or stroke");
            return false;
        }
    }
    Colour fill;
    if (!take_pdf_colour(r, &fill, why, why_len)) {
        return false;
    }
    Colour stroke = fill;
    if (!at_end(r)) {
        if (!take_pdf_colour(r, &stroke, why, why_len)) {
            return false;
        }
    }
    if (!at_end(r)) {
        fail(why, why_len, "a colour special with more after its colours");
        return false;
    }
    put_colour(ops, fill.v, fill.count, true);
    strbuf_append(ops, ' ');
    put_colour(ops, stroke.v, stroke.count, false);
    return true;
}

static bool parse_color(Rd *r, DvSpecial *out, StrBuf *text, char *why, size_t why_len) {
    if (take_word(r, "push")) {
        out->kind = DV_COLOR_PUSH;
    } else if (take_word(r, "pop")) {
        out->kind = DV_COLOR_POP;
        if (!at_end(r)) {
            fail(why, why_len, "a color pop special with more after it");
            return false;
        }
        return true;
    } else {
        out->kind = DV_COLOR_SET;
    }
    Colour c;
    if (!take_colour(r, &c, why, why_len)) {
        return false;
    }
    if (!at_end(r)) {
        fail(why, why_len, "a color special with more after its colour");
        return false;
    }
    put_colour(text, c.v, c.count, true);
    strbuf_append(text, ' ');
    put_colour(text, c.v, c.count, false);
    return true;
}

/* ---- dimensions and transformations ---- */

static void matrix_identity(double m[6]) {
    m[0] = 1.0;
    m[1] = 0.0;
    m[2] = 0.0;
    m[3] = 1.0;
    m[4] = 0.0;
    m[5] = 0.0;
}

static void matrix_rotation(double m[6], double degrees) {
    double radians = degrees * 3.14159265358979323846 / 180.0;
    double c = cos(radians);
    double s = sin(radians);
    m[0] = c;
    m[1] = s;
    m[2] = -s;
    m[3] = c;
    m[4] = 0.0;
    m[5] = 0.0;
}

/* xdvipdfmx's read of dimensions and a transformation (spc_util.c, spc_read_dimtrns_pdfm and, with `options`, spc_util_read_blahblah):
 * width, height, depth, scale, xscale, yscale, rotate, bbox, matrix, clip, hide, and with `options` page. Up to what is not such a key
 * (a string, a dictionary or the end). The matrix goes to out->m (the given one, or scales and rotation). */
static bool take_dimtrns(Rd *r, DvSpecial *out, bool options, char *why, size_t why_len) {
    double xscale = 1.0;
    double yscale = 1.0;
    double rotate = 0.0;
    bool has_scale = false;
    bool has_xscale = false;
    bool has_yscale = false;
    bool has_matrix = false;
    double given[6];
    matrix_identity(given);
    for (;;) {
        skip_spaces(r);
        if (r->at >= r->n) {
            break;
        }
        Rd look = *r;
        char key[16];
        if (!take_c_ident(&look, key, sizeof key)) {
            break;
        }
        *r = look;
        double v = 0.0;
        if (strcmp(key, "width") == 0) {
            if (!take_dimension(r, &out->width_bp)) {
                fail(why, why_len, "a width that does not read");
                return false;
            }
            out->has_width = true;
        } else if (strcmp(key, "height") == 0) {
            if (!take_dimension(r, &out->height_bp)) {
                fail(why, why_len, "a height that does not read");
                return false;
            }
            out->has_height = true;
        } else if (strcmp(key, "depth") == 0) {
            if (!take_dimension(r, &out->depth_bp)) {
                fail(why, why_len, "a depth that does not read");
                return false;
            }
            out->has_depth = true;
        } else if (strcmp(key, "scale") == 0) {
            if (!take_number(r, &v)) {
                fail(why, why_len, "a scale that does not read");
                return false;
            }
            xscale = v;
            yscale = v;
            has_scale = true;
        } else if (strcmp(key, "xscale") == 0) {
            if (!take_number(r, &v)) {
                fail(why, why_len, "an xscale that does not read");
                return false;
            }
            xscale = v;
            has_xscale = true;
        } else if (strcmp(key, "yscale") == 0) {
            if (!take_number(r, &v)) {
                fail(why, why_len, "a yscale that does not read");
                return false;
            }
            yscale = v;
            has_yscale = true;
        } else if (strcmp(key, "rotate") == 0) {
            if (!take_number(r, &v)) {
                fail(why, why_len, "a rotate that does not read");
                return false;
            }
            rotate = v;
        } else if (strcmp(key, "bbox") == 0) {
            for (int i = 0; i < 4; ++i) {
                if (!take_number(r, &out->bbox[i])) {
                    fail(why, why_len, "a bbox that does not read");
                    return false;
                }
            }
            out->has_bbox = true;
        } else if (strcmp(key, "matrix") == 0) {
            for (int i = 0; i < 6; ++i) {
                if (!take_number(r, &given[i])) {
                    fail(why, why_len, "a matrix that does not read");
                    return false;
                }
            }
            has_matrix = true;
        } else if (strcmp(key, "clip") == 0) {
            if (!take_number(r, &v)) {
                fail(why, why_len, "a clip that does not read");
                return false;
            }
            out->clip = v != 0.0;
        } else if (strcmp(key, "hide") == 0) {
            out->hide = true;
        } else if (options && strcmp(key, "page") == 0) {
            if (!take_number(r, &v) || v < 0.0 || v > 1000000.0 || v != floor(v)) {
                fail(why, why_len, "a page that does not read");
                return false;
            }
            out->page = (long)v;
        } else {
            char message[96];
            snprintf(message, sizeof message, "the key `%s' of the dimensions or the transformation", key);
            fail(why, why_len, message);
            return false;
        }
    }
    if (has_scale && (has_xscale || has_yscale)) {
        fail(why, why_len, "a scale with an xscale or a yscale");
        return false;
    }
    if (has_xscale && out->has_width) {
        xscale = 1.0;                       /* (xdvipdfmx: "Can't supply both width and xscale. Ignore xscale.") */
    } else if (has_yscale && (out->has_height || out->has_depth)) {
        yscale = 1.0;
    }
    if (has_matrix) {
        for (int i = 0; i < 6; ++i) {
            out->m[i] = given[i];
        }
        return true;
    }
    double rot[6];
    matrix_rotation(rot, rotate);
    out->m[0] = xscale * rot[0];
    out->m[1] = xscale * rot[1];
    out->m[2] = yscale * rot[2];
    out->m[3] = yscale * rot[3];
    out->m[4] = 0.0;
    out->m[5] = 0.0;
    return true;
}

/* ---- the pdf: specials ---- */

/* the rest of the special, as it is, trimmed */
static void take_rest(Rd *r, StrBuf *text) {
    skip_spaces(r);
    size_t end = r->n;
    while (end > r->at && is_space(r->t[end - 1])) {
        end -= 1;
    }
    strbuf_append_bytes(text, r->t + r->at, end - r->at);
    r->at = r->n;
}

/* the destination array hyperref writes: [@thispage /XYZ @xpos @ypos null], /Fit, /FitB, /FitH @ypos, /FitBH @ypos, /FitV @xpos,
 * /FitBV @xpos */
static bool take_destination(Rd *r, int *kind, char *why, size_t why_len) {
    skip_spaces(r);
    if (!take_prefix(r, "[")) {
        fail(why, why_len, "a pdf:dest special without a destination array");
        return false;
    }
    if (!take_word(r, "@thispage")) {
        fail(why, why_len, "a pdf:dest special for another page than @thispage");
        return false;
    }
    skip_spaces(r);
    if (take_word(r, "/XYZ")) {
        *kind = DEST_XYZ;
        if (!take_word(r, "@xpos") || !take_word(r, "@ypos") || !take_word(r, "null")) {
            fail(why, why_len, "a pdf:dest special whose /XYZ is not @xpos @ypos null");
            return false;
        }
    } else if (take_word(r, "/FitH")) {
        *kind = DEST_FITH;
        if (!take_word(r, "@ypos")) {
            fail(why, why_len, "a pdf:dest special whose /FitH is not at @ypos");
            return false;
        }
    } else if (take_word(r, "/FitBH")) {
        *kind = DEST_FITBH;
        if (!take_word(r, "@ypos")) {
            fail(why, why_len, "a pdf:dest special whose /FitBH is not at @ypos");
            return false;
        }
    } else if (take_word(r, "/FitV")) {
        *kind = DEST_FITV;
        if (!take_word(r, "@xpos")) {
            fail(why, why_len, "a pdf:dest special whose /FitV is not at @xpos");
            return false;
        }
    } else if (take_word(r, "/FitBV")) {
        *kind = DEST_FITBV;
        if (!take_word(r, "@xpos")) {
            fail(why, why_len, "a pdf:dest special whose /FitBV is not at @xpos");
            return false;
        }
    } else if (take_word(r, "/FitB")) {
        *kind = DEST_FITB;
    } else if (take_word(r, "/Fit")) {
        *kind = DEST_FIT;
    } else {
        skip_spaces(r);
        fail_named(why, why_len, "the destination type of pdf:dest", r->t + r->at, r->n - r->at);
        return false;
    }
    skip_spaces(r);
    if (!take_prefix(r, "]") || !at_end(r)) {
        fail(why, why_len, "a pdf:dest special with more in its array or after it");
        return false;
    }
    return true;
}

/* An outline's dictionary: /Title (a string: its bytes to `title`) and /A (an action dictionary: as it is to `action`) or /Dest (a
 * name: made a GoTo action) */
static bool take_outline(Rd *r, StrBuf *title, StrBuf *action, char *why, size_t why_len) {
    skip_spaces(r);
    if (!take_prefix(r, "<<")) {
        fail(why, why_len, "a pdf:outline special without a dictionary");
        return false;
    }
    bool have_title = false;
    for (;;) {
        skip_spaces(r);
        if (r->at >= r->n) {
            fail(why, why_len, "a pdf:outline special whose dictionary does not end");
            return false;
        }
        if (take_prefix(r, ">>")) {
            break;
        }
        if (take_word(r, "/Title")) {
            if (!take_any_string(r, title)) {
                fail(why, why_len, "a pdf:outline special whose /Title is not a string");
                return false;
            }
            have_title = true;
        } else if (take_word(r, "/A")) {
            skip_spaces(r);
            size_t start = r->at;
            if (!skip_object(r, 1)) {
                fail(why, why_len, "a pdf:outline special whose /A does not read");
                return false;
            }
            strbuf_append_bytes(action, r->t + start, r->at - start);
        } else if (take_word(r, "/Dest")) {
            skip_spaces(r);
            size_t start = r->at;
            if (!skip_object(r, 1)) {
                fail(why, why_len, "a pdf:outline special whose /Dest does not read");
                return false;
            }
            strbuf_append_text(action, "<</S/GoTo/D ");
            strbuf_append_bytes(action, r->t + start, r->at - start);
            strbuf_append_text(action, ">>");
        } else {
            skip_spaces(r);
            fail_named(why, why_len, "the entry of a pdf:outline special", r->t + r->at, r->n - r->at);
            return false;
        }
    }
    if (!have_title || !at_end(r)) {
        fail(why, why_len, "a pdf:outline special without a /Title, or with more after its dictionary");
        return false;
    }
    return true;
}

static bool command_is(const char *command, const char *const *names) {
    for (size_t i = 0; names[i] != NULL; ++i) {
        if (strcmp(command, names[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool parse_image(Rd *r, DvSpecial *out, StrBuf *name, StrBuf *text, StrBuf *text2, char *why, size_t why_len) {
    out->kind = DV_IMAGE;
    (void)take_ident(r, name);
    if (!take_dimtrns(r, out, true, why, why_len)) {
        return false;
    }
    if (!take_any_string(r, text) || text->length == 0) {
        fail(why, why_len, "a pdf:image special whose file does not read");
        return false;
    }
    skip_spaces(r);
    if (r->at < r->n) {
        if (!take_dictionary(r, text2, NULL)) {
            fail(why, why_len, "a pdf:image special whose dictionary does not read");
            return false;
        }
    }
    if (!at_end(r)) {
        fail(why, why_len, "a pdf:image special with more after its dictionary");
        return false;
    }
    if (out->m[1] != 0.0 || out->m[2] != 0.0 || out->m[0] != 1.0 || out->m[3] != 1.0) {
        fail(why, why_len, "a pdf:image special with a scale, a rotation or a matrix");
        return false;
    }
    return true;
}

static bool parse_pdf(Rd *r, DvSpecial *out, StrBuf *name, StrBuf *text, StrBuf *text2, char *why, size_t why_len) {
    static const char *const annot[] = {"annotation", "annotate", "annot", "ann", NULL};
    static const char *const outline[] = {"outline", "out", NULL};
    static const char *const dest[] = {"destination", "dest", NULL};
    static const char *const object[] = {"object", "obj", NULL};
    static const char *const image[] = {"image", "img", "epdf", NULL};
    static const char *const bcolor[] = {"begincolor", "bcolor", "bc", "begingray", "bgray", "bg", NULL};
    static const char *const scolor[] = {"setcolor", "scolor", "sc", NULL};
    static const char *const ecolor[] = {"endcolor", "ecolor", "ec", "endgray", "egray", "eg", NULL};
    static const char *const bann[] = {"bannot", "beginann", "bann", NULL};
    static const char *const eann[] = {"eannot", "endann", "eann", NULL};
    static const char *const btrans[] = {"btrans", "begintransform", "begintrans", "bt", NULL};
    static const char *const etrans[] = {"etrans", "endtransform", "endtrans", "et", NULL};
    static const char *const bform[] = {"bform", "beginxobj", "bxobj", NULL};
    static const char *const eform[] = {"eform", "endxobj", "exobj", NULL};
    static const char *const uxobj[] = {"usexobj", "uxobj", NULL};
    static const char *const nothing[] = {"minorversion", "majorversion", "encrypt", "trailerid", NULL};
    static const char *const refused[] = {"article", "art", "bead", "thread", "bop", "eop", "link", "nolink", "bgcolor", "bgc", "bbc",
                                          "bbg", "tounicode", "names", "mapline", "mapfile", "pageresources", "xannot", "extendann",
                                          "xann", "bxgstate", "exgstate", NULL};
    char command[32];
    if (!take_c_ident(r, command, sizeof command)) {
        out->kind = DV_EMPTY;                   /* (xdvipdfmx: no command, "Not pdf: special???", and nothing done) */
        return true;
    }
    if (r->at < r->n && r->t[r->at] == ':') {
        /* pdfTeX's compatible forms pdf:direct: and pdf:page: (xdvipdfmx writes both as they are) */
        r->at += 1;
        if (strcmp(command, "direct") == 0 || strcmp(command, "page") == 0) {
            out->kind = DV_CODE;
            take_rest(r, text);
            return true;
        }
        out->kind = DV_EMPTY;
        return true;
    }
    if (strcmp(command, "literal") == 0) {
        out->kind = DV_LITERAL;
        for (;;) {
            if (take_word(r, "direct")) {
                out->kind = DV_CODE;
            } else if (take_word(r, "reverse")) {
                continue;                       /* (xdvipdfmx: "no longer supported", and ignored) */
            } else {
                break;
            }
        }
        take_rest(r, text);
        return true;
    }
    if (strcmp(command, "code") == 0) {
        out->kind = DV_CODE;
        take_rest(r, text);
        return true;
    }
    if (strcmp(command, "content") == 0) {
        out->kind = DV_CONTENT;
        take_rest(r, text);
        return true;
    }
    if (strcmp(command, "bcontent") == 0) {
        out->kind = DV_BCONTENT;
        return true;
    }
    if (strcmp(command, "econtent") == 0) {
        out->kind = DV_ECONTENT;
        return true;
    }
    if (command_is(command, btrans)) {
        out->kind = DV_BTRANS;
        if (!take_dimtrns(r, out, false, why, why_len)) {
            return false;
        }
        if (!at_end(r)) {
            skip_spaces(r);
            fail_named(why, why_len, "the transformation", r->t + r->at, r->n - r->at);
            return false;
        }
        return true;
    }
    if (command_is(command, etrans)) {
        out->kind = DV_ETRANS;
        return true;
    }
    if (command_is(command, bcolor)) {
        out->kind = DV_COLOR_PUSH;
        return take_pdf_colours(r, text, why, why_len);
    }
    if (command_is(command, scolor)) {
        out->kind = DV_COLOR_SET;
        return take_pdf_colours(r, text, why, why_len);
    }
    if (command_is(command, ecolor)) {
        out->kind = DV_COLOR_POP;
        return true;
    }
    if (command_is(command, dest)) {
        out->kind = DV_DEST;
        if (!take_any_string(r, text)) {
            fail(why, why_len, "a pdf:dest special without a name");
            return false;
        }
        return take_destination(r, &out->dest_kind, why, why_len);
    }
    if (command_is(command, bann)) {
        out->kind = DV_BANN;
        if (!take_dictionary(r, text, "/Type") || !at_end(r)) {
            fail(why, why_len, "a pdf:bann special whose dictionary does not read");
            return false;
        }
        return true;
    }
    if (command_is(command, eann)) {
        out->kind = DV_EANN;
        return true;
    }
    if (command_is(command, annot)) {
        out->kind = DV_ANN;
        (void)take_ident(r, name);
        if (!take_dimtrns(r, out, false, why, why_len)) {
            return false;
        }
        if (!take_object_text(r, text) || text->length < 2 || text->data[0] != '<' || text->data[1] != '<' || !at_end(r)) {
            fail(why, why_len, "a pdf:ann special whose dictionary does not read");
            return false;
        }
        return true;
    }
    if (command_is(command, outline)) {
        out->kind = DV_OUTLINE;
        out->closed = false;
        skip_spaces(r);
        if (take_prefix(r, "[")) {
            skip_spaces(r);
            if (take_prefix(r, "-")) {
                out->closed = true;
            }
            skip_spaces(r);
            if (!take_prefix(r, "]")) {
                fail(why, why_len, "a pdf:outline special whose [-] does not read");
                return false;
            }
        }
        double level = 0.0;
        if (!take_number(r, &level) || level < 1.0 || level > 1000.0 || level != floor(level)) {
            fail(why, why_len, "a pdf:outline special whose level does not read");
            return false;
        }
        out->level = (long)level;
        return take_outline(r, text, text2, why, why_len);
    }
    if (strcmp(command, "docinfo") == 0) {
        out->kind = DV_DOCINFO;
        if (!take_dictionary(r, text, NULL) || !at_end(r)) {
            fail(why, why_len, "a pdf:docinfo special whose dictionary does not read");
            return false;
        }
        return true;
    }
    if (strcmp(command, "docview") == 0) {
        out->kind = DV_CATALOG;
        if (!take_dictionary(r, text, NULL) || !at_end(r)) {
            fail(why, why_len, "a pdf:docview special whose dictionary does not read");
            return false;
        }
        return true;
    }
    if (command_is(command, object)) {
        out->kind = DV_OBJ;
        if (!take_ident(r, name)) {
            fail(why, why_len, "a pdf:obj special without a name");
            return false;
        }
        if (!take_object_text(r, text) || !at_end(r)) {
            fail(why, why_len, "a pdf:obj special whose object does not read");
            return false;
        }
        return true;
    }
    if (strcmp(command, "put") == 0) {
        out->kind = DV_PUT;
        if (!take_ident(r, name)) {
            fail(why, why_len, "a pdf:put special without a name");
            return false;
        }
        skip_spaces(r);
        size_t start = r->at;
        while (!at_end(r)) {
            if (!skip_object(r, 0)) {
                fail(why, why_len, "a pdf:put special whose objects do not read");
                return false;
            }
        }
        if (r->at == start) {
            fail(why, why_len, "a pdf:put special without an object");
            return false;
        }
        strbuf_append_bytes(text, r->t + start, r->at - start);
        return true;
    }
    if (strcmp(command, "close") == 0) {
        out->kind = DV_CLOSE;
        (void)take_ident(r, name);
        return true;
    }
    if (strcmp(command, "stream") == 0 || strcmp(command, "fstream") == 0) {
        if (strcmp(command, "stream") == 0) {
            out->kind = DV_STREAM;
        } else {
            out->kind = DV_FSTREAM;
        }
        if (!take_ident(r, name)) {
            fail(why, why_len, "a pdf:stream special without a name");
            return false;
        }
        if (!take_any_string(r, text)) {
            fail(why, why_len, "a pdf:stream special whose string does not read");
            return false;
        }
        skip_spaces(r);
        if (r->at < r->n) {
            if (!take_object_text(r, text2) || text2->length < 2 || text2->data[0] != '<' || text2->data[1] != '<') {
                fail(why, why_len, "a pdf:stream special whose dictionary does not read");
                return false;
            }
        }
        if (!at_end(r)) {
            fail(why, why_len, "a pdf:stream special with more after its dictionary");
            return false;
        }
        return true;
    }
    if (command_is(command, bform)) {
        out->kind = DV_BXOBJ;
        if (!take_ident(r, name)) {
            fail(why, why_len, "a pdf:bxobj special without a name");
            return false;
        }
        if (!take_dimtrns(r, out, false, why, why_len)) {
            return false;
        }
        if (!at_end(r)) {
            skip_spaces(r);
            fail_named(why, why_len, "the dimensions of pdf:bxobj", r->t + r->at, r->n - r->at);
            return false;
        }
        if (!out->has_bbox) {
            /* (xdvipdfmx: the box of the width, the height and the depth, from the reference point) */
            out->bbox[0] = 0.0;
            out->bbox[1] = -out->depth_bp;
            out->bbox[2] = out->width_bp;
            out->bbox[3] = out->height_bp;
        }
        if (out->bbox[2] - out->bbox[0] == 0.0 || out->bbox[3] - out->bbox[1] == 0.0) {
            out->kind = DV_EMPTY;               /* (xdvipdfmx: "Bounding box has a zero dimension.", and no form) */
            return true;
        }
        return true;
    }
    if (command_is(command, eform)) {
        out->kind = DV_EXOBJ;
        skip_spaces(r);
        if (r->at < r->n) {
            if (!take_object_text(r, text) || !at_end(r)) {
                fail(why, why_len, "a pdf:exobj special whose dictionary does not read");
                return false;
            }
            if (text->length < 2 || text->data[0] != '<' || text->data[1] != '<') {
                text->length = 0;               /* (xdvipdfmx drops an object that is not a dictionary) */
            }
        }
        return true;
    }
    if (command_is(command, uxobj)) {
        out->kind = DV_UXOBJ;
        if (!take_ident(r, name)) {
            fail(why, why_len, "a pdf:uxobj special without a name");
            return false;
        }
        if (!at_end(r)) {
            skip_spaces(r);
            fail_named(why, why_len, "the dimensions of pdf:uxobj", r->t + r->at, r->n - r->at);
            return false;
        }
        return true;
    }
    if (command_is(command, nothing)) {
        out->kind = DV_ACCEPTED;
        return true;
    }
    if (command_is(command, image)) {
        return parse_image(r, out, name, text, text2, why, why_len);
    }
    if (strcmp(command, "pagesize") == 0) {
        out->kind = DV_PAGESIZE;
        double w = -1.0;
        double h = -1.0;
        for (;;) {
            if (at_end(r)) {
                break;
            }
            if (take_word(r, "width")) {
                if (!take_dimension(r, &w)) {
                    fail(why, why_len, "a pdf:pagesize special whose width does not read");
                    return false;
                }
            } else if (take_word(r, "height")) {
                if (!take_dimension(r, &h)) {
                    fail(why, why_len, "a pdf:pagesize special whose height does not read");
                    return false;
                }
            } else {
                skip_spaces(r);
                fail_named(why, why_len, "the pdf:pagesize option", r->t + r->at, r->n - r->at);
                return false;
            }
        }
        if (w < 0.0 || h < 0.0) {
            fail(why, why_len, "a pdf:pagesize special without a width and a height");
            return false;
        }
        out->width_sp = (int32_t)lround(w * 72.27 / 72.0 * 65536.0);
        out->height_sp = (int32_t)lround(h * 72.27 / 72.0 * 65536.0);
        return true;
    }
    if (command_is(command, refused)) {
        char message[64];
        snprintf(message, sizeof message, "the special pdf:%s", command);
        fail(why, why_len, message);
        return false;
    }
    out->kind = DV_EMPTY;                       /* (a command xdvipdfmx does not know: it warns and does nothing) */
    return true;
}

bool dvipdfmx_parse(const uint8_t *t, size_t n, DvSpecial *out, StrBuf *name, StrBuf *text, StrBuf *text2, char *why, size_t why_len) {
    Rd r = {t, n, 0};
    memset(out, 0, sizeof *out);
    matrix_identity(out->m);
    if (at_end(&r)) {
        out->kind = DV_EMPTY;
        return true;
    }
    if (take_prefix(&r, "pdf:")) {
        return parse_pdf(&r, out, name, text, text2, why, why_len);
    }
    if (take_prefix(&r, "x:")) {
        if (take_word(&r, "gsave")) {
            out->kind = DV_GSAVE;
            return at_end(&r);
        }
        if (take_word(&r, "grestore")) {
            out->kind = DV_GRESTORE;
            return at_end(&r);
        }
        if (take_word(&r, "scale")) {
            out->kind = DV_CONCAT;
            double sx = 0.0;
            double sy = 0.0;
            if (!take_number(&r, &sx) || !take_number(&r, &sy) || !at_end(&r)) {
                fail(why, why_len, "an x:scale special that does not read");
                return false;
            }
            out->m[0] = sx;
            out->m[3] = sy;
            return true;
        }
        if (take_word(&r, "rotate")) {
            out->kind = DV_CONCAT;
            double degrees = 0.0;
            if (!take_number(&r, &degrees) || !at_end(&r)) {
                fail(why, why_len, "an x:rotate special that does not read");
                return false;
            }
            matrix_rotation(out->m, degrees);
            return true;
        }
        /* the commands xdvipdfmx warns of and passes over, those it carries out and NuTeX does not, and any other (no handler of
         * xdvipdfmx's: a warning, nothing done) */
        static const char *const passed[] = {"textcolor", "textcolorpush", "textcolorpop", "rulecolor", "rulecolorpush",
                                             "rulecolorpop", "shadow", "colorshadow", NULL};
        static const char *const refused[] = {"papersize", "backgroundcolor", "bscale", "escale", "fontmapline", "fontmapfile",
                                              "renderingmode", "initoverlay", "clipoverlay", NULL};
        char command[32];
        Rd look = r;
        if (!take_c_ident(&look, command, sizeof command)) {
            out->kind = DV_EMPTY;
            return true;
        }
        if (command_is(command, passed)) {
            out->kind = DV_EMPTY;
            return true;
        }
        if (command_is(command, refused)) {
            char message[64];
            snprintf(message, sizeof message, "the special x:%s", command);
            fail(why, why_len, message);
            return false;
        }
        out->kind = DV_EMPTY;
        return true;
    }
    if (take_prefix(&r, "dvipdfmx:")) {
        if (take_word(&r, "catch_phantom")) {
            /* (the link's rectangle taking in the moves inside it: NuTeX's link has pdfTeX's rectangle, DEVIATIONS.md) */
            out->kind = DV_ACCEPTED;
            return true;
        }
        if (take_prefix(&r, "config")) {
            skip_spaces(&r);
            if (take_word(&r, "C") || take_word(&r, "g")) {
                out->kind = DV_ACCEPTED;
                return true;
            }
        }
        fail_named(why, why_len, "the special", t, n);
        return false;
    }
    char word[32];
    Rd look = r;
    if (take_c_ident(&look, word, sizeof word)) {
        if (strcmp(word, "color") == 0) {
            r = look;
            return parse_color(&r, out, text, why, why_len);
        }
        if (strcmp(word, "background") == 0) {
            r = look;
            if (take_word(&r, "gray")) {
                double g = 0.0;
                if (take_number(&r, &g) && g == 1.0 && at_end(&r)) {
                    out->kind = DV_BACKGROUND_NONE;
                    return true;
                }
            }
            fail(why, why_len, "a page background colour (the background special)");
            return false;
        }
    }
    if (take_prefix(&r, "papersize")) {
        /* dvips's paper size, which xdvipdfmx reads as pdf:pagesize (its dvi.c, scan_special): "papersize = W , H" */
        skip_spaces(&r);
        if (!take_prefix(&r, "=")) {
            fail(why, why_len, "a papersize special without =");
            return false;
        }
        double w = 0.0;
        double h = 0.0;
        if (!take_dimension(&r, &w)) {
            fail(why, why_len, "a papersize special whose width does not read");
            return false;
        }
        skip_spaces(&r);
        (void)take_prefix(&r, ",");
        if (!take_dimension(&r, &h)) {
            fail(why, why_len, "a papersize special whose height does not read");
            return false;
        }
        out->kind = DV_PAGESIZE;
        out->width_sp = (int32_t)lround(w * 72.27 / 72.0 * 65536.0);
        out->height_sp = (int32_t)lround(h * 72.27 / 72.0 * 65536.0);
        return true;
    }
    /* dvips's header= (a PostScript prologue: xdvipdfmx keeps it for the PostScript it converts) and the specials xdvipdfmx simply
     * ignores (spc_misc.c) */
    if (take_prefix(&r, "header") || take_prefix(&r, "src:") || take_prefix(&r, "pos:") || take_prefix(&r, "om:")) {
        out->kind = DV_EMPTY;
        return true;
    }
    /* an EPS figure (graphicx's xetex and dvipdfmx drivers): xdvipdfmx converts it with Ghostscript; NuTeX has no PostScript
     * interpreter, so the error names the file and what the author can do instead */
    Rd eps = r;
    if (take_prefix(&eps, "PSfile=") || take_prefix(&eps, "psfile=")) {
        bool quoted = false;
        if (eps.at < eps.n && eps.t[eps.at] == '"') {
            quoted = true;
            eps.at += 1;
        }
        size_t start = eps.at;
        while (eps.at < eps.n) {
            uint8_t c = eps.t[eps.at];
            if (quoted && c == '"') {
                break;
            }
            if (!quoted && (c == ' ' || c == '\t')) {
                break;
            }
            eps.at += 1;
        }
        size_t name_len = eps.at - start;
        if (name_len > 80) {
            name_len = 80;
        }
        snprintf(why, why_len,
                 "an EPS figure, `%.*s' (NuTeX has no PostScript interpreter yet: export the figure as PDF, or convert it with "
                 "epstopdf)",
                 (int)name_len, (const char *)(eps.t + start));
        return false;
    }
    /* the families of specials xdvipdfmx carries out that NuTeX does not: PostScript (dvips's), tpic's drawing, HyperTeX, the rest of
     * spc_misc.c */
    static const char *const known[] = {"ps:", "PS:", "PSfile", "psfile", "PST:", "pst:", "\" ", "html:", "postscriptbox",
                                        "pdfcolorstackinit", "pdfcolorstack", "pdffontattr", "landscape", NULL};
    for (size_t i = 0; known[i] != NULL; ++i) {
        Rd probe = r;
        if (take_prefix(&probe, known[i])) {
            fail_named(why, why_len, "the special", t + r.at, n - r.at);
            return false;
        }
    }
    static const char *const tpic[] = {"pn", "pa", "fp", "ip", "da", "dt", "sp", "ar", "ia", "sh", "wh", "bk", "tx", NULL};
    look = r;
    if (take_c_ident(&look, word, sizeof word) && command_is(word, tpic)) {
        fail_named(why, why_len, "the tpic special", t + r.at, n - r.at);
        return false;
    }
    out->kind = DV_EMPTY;                       /* (no handler of xdvipdfmx takes it: it is passed over) */
    return true;
}

/* ---- references ---- */

bool dvipdfmx_resolve(const uint8_t *in, size_t n, StrBuf *out, const DvRefs *refs, char *why, size_t why_len) {
    size_t at = 0;
    while (at < n) {
        uint8_t c = in[at];
        if (c == '(') {
            /* (a string is copied as it is: an @ in it is a byte) */
            Rd r = {in, n, at};
            if (!take_string(&r, NULL)) {
                fail(why, why_len, "a string that does not end in a special");
                return false;
            }
            strbuf_append_bytes(out, in + at, r.at - at);
            at = r.at;
            continue;
        }
        if (c == '/') {
            /* (so is a name: pgf names its graphics states /pgf@ca0.5) */
            size_t start = at;
            at += 1;
            while (at < n && !is_delimiter(in[at])) {
                at += 1;
            }
            strbuf_append_bytes(out, in + start, at - start);
            continue;
        }
        if (c != '@') {
            strbuf_append(out, c);
            at += 1;
            continue;
        }
        size_t start = at;
        at += 1;
        while (at < n && is_ident_char(in[at])) {
            at += 1;
        }
        const uint8_t *name = in + start + 1;
        size_t len = at - start - 1;
        long obj = 0;
        if (len == 8 && memcmp(name, "thispage", 8) == 0) {
            if (refs->this_page <= 0) {
                fail(why, why_len, "@thispage outside a page (in a form)");
                return false;
            }
            obj = refs->this_page;
        } else if ((len == 8 && memcmp(name, "prevpage", 8) == 0) || (len == 8 && memcmp(name, "nextpage", 8) == 0)) {
            if (refs->page_number <= 0) {
                fail_named(why, why_len, "the reference outside a page", in + start, len + 1);
                return false;
            }
            long page = refs->page_number + 1;
            if (name[0] == 'p') {
                page = refs->page_number - 1;
            }
            if (page <= 0) {
                fail_named(why, why_len, "the reference on the first page", in + start, len + 1);
                return false;
            }
            obj = refs->page_obj(refs->ctx, page);
        } else if (len > 4 && memcmp(name, "page", 4) == 0 && name[4] >= '0' && name[4] <= '9') {
            long page = 0;
            for (size_t i = 4; i < len; ++i) {
                if (name[i] < '0' || name[i] > '9' || page > 1000000) {
                    fail_named(why, why_len, "the reference", in + start, len + 1);
                    return false;
                }
                page = page * 10 + (long)(name[i] - '0');
            }
            if (page <= 0) {
                fail_named(why, why_len, "the reference", in + start, len + 1);
                return false;
            }
            obj = refs->page_obj(refs->ctx, page);
        } else {
            static const char *const document[] = {"xpos", "ypos", "pages", "names", "resources", "catalog", "docinfo", NULL};
            for (size_t i = 0; document[i] != NULL; ++i) {
                if (len == strlen(document[i]) && memcmp(name, document[i], len) == 0) {
                    fail_named(why, why_len, "the reference", in + start, len + 1);
                    return false;
                }
            }
            if (len == 0) {
                fail(why, why_len, "an @ without a name");
                return false;
            }
            obj = refs->named(refs->ctx, name, len, why, why_len);
            if (obj <= 0) {
                return false;
            }
        }
        char buf[48];
        snprintf(buf, sizeof buf, "%ld 0 R", obj);
        strbuf_append_text(out, buf);
        if (at < n && !is_delimiter(in[at])) {
            strbuf_append(out, ' ');
        }
    }
    return true;
}

/* ---- dictionaries and arrays of resolved objects ---- */

bool dvipdfmx_object(const uint8_t *t, size_t n, DvObjType *type, size_t *end) {
    Rd r = {t, n, 0};
    if (!skip_value(&r, type, 0)) {
        return false;
    }
    *end = r.at;
    return true;
}

bool dvipdfmx_dict_next(const uint8_t *t, size_t n, size_t *pos, size_t *key_at, size_t *key_len, size_t *val_at, size_t *val_len) {
    Rd r = {t, n, *pos};
    if (*pos == 0) {
        skip_spaces(&r);
        if (!take_prefix(&r, "<<")) {
            return false;
        }
    }
    skip_spaces(&r);
    if (r.at >= r.n || take_prefix(&r, ">>")) {
        return false;
    }
    if (r.t[r.at] != '/') {
        return false;
    }
    *key_at = r.at;
    r.at += 1;
    skip_regular(&r);
    *key_len = r.at - *key_at;
    skip_spaces(&r);
    *val_at = r.at;
    DvObjType type = DVOBJ_OTHER;
    if (!skip_value(&r, &type, 1)) {
        return false;
    }
    *val_len = r.at - *val_at;
    *pos = r.at;
    return true;
}

bool dvipdfmx_dict_get(const uint8_t *t, size_t n, const char *key, size_t *at, size_t *len) {
    size_t pos = 0;
    size_t key_at = 0;
    size_t key_len = 0;
    size_t want = strlen(key);
    while (dvipdfmx_dict_next(t, n, &pos, &key_at, &key_len, at, len)) {
        if (key_len == want && memcmp(t + key_at, key, want) == 0) {
            return true;
        }
    }
    return false;
}

/* whether `t` is one whole dictionary (false: not one, or it does not read) */
static bool whole_dictionary(const uint8_t *t, size_t n) {
    Rd r = {t, n, 0};
    DvObjType type = DVOBJ_OTHER;
    if (!skip_value(&r, &type, 0) || type != DVOBJ_DICT) {
        return false;
    }
    return at_end(&r);
}

bool dvipdfmx_dict_merge(const uint8_t *old, size_t old_n, const uint8_t *add, size_t add_n, bool replace, StrBuf *out) {
    if (!whole_dictionary(old, old_n) || !whole_dictionary(add, add_n)) {
        return false;
    }
    strbuf_append_text(out, "<<");
    size_t pos = 0;
    size_t key_at = 0;
    size_t key_len = 0;
    size_t val_at = 0;
    size_t val_len = 0;
    while (dvipdfmx_dict_next(old, old_n, &pos, &key_at, &key_len, &val_at, &val_len)) {
        strbuf_append(out, ' ');
        strbuf_append_bytes(out, old + key_at, key_len);
        strbuf_append(out, ' ');
        size_t new_at = 0;
        size_t new_len = 0;
        char key[256];
        bool replaced = false;
        if (replace && key_len < sizeof key) {
            memcpy(key, old + key_at, key_len);
            key[key_len] = 0;
            replaced = dvipdfmx_dict_get(add, add_n, key, &new_at, &new_len);
        }
        if (replaced) {
            strbuf_append_bytes(out, add + new_at, new_len);
        } else {
            strbuf_append_bytes(out, old + val_at, val_len);
        }
    }
    pos = 0;
    while (dvipdfmx_dict_next(add, add_n, &pos, &key_at, &key_len, &val_at, &val_len)) {
        char key[256];
        if (key_len >= sizeof key) {
            return false;
        }
        memcpy(key, add + key_at, key_len);
        key[key_len] = 0;
        size_t old_at = 0;
        size_t old_len = 0;
        if (dvipdfmx_dict_get(old, old_n, key, &old_at, &old_len)) {
            continue;                           /* (replaced above, or kept) */
        }
        strbuf_append(out, ' ');
        strbuf_append_bytes(out, add + key_at, key_len);
        strbuf_append(out, ' ');
        strbuf_append_bytes(out, add + val_at, val_len);
    }
    strbuf_append_text(out, " >>");
    return true;
}

bool dvipdfmx_array_append(const uint8_t *old, size_t old_n, const uint8_t *add, size_t add_n, StrBuf *out) {
    Rd r = {old, old_n, 0};
    DvObjType type = DVOBJ_OTHER;
    if (!skip_value(&r, &type, 0) || type != DVOBJ_ARRAY || !at_end(&r)) {
        return false;
    }
    /* the array without its closing bracket */
    size_t close = r.at;
    while (close > 0 && old[close - 1] != ']') {
        close -= 1;
    }
    if (close == 0) {
        return false;
    }
    strbuf_append_bytes(out, old, close - 1);
    Rd a = {add, add_n, 0};
    while (!at_end(&a)) {
        size_t start = a.at;
        DvObjType ignored = DVOBJ_OTHER;
        if (!skip_value(&a, &ignored, 0)) {
            return false;
        }
        strbuf_append(out, ' ');
        strbuf_append_bytes(out, add + start, a.at - start);
    }
    strbuf_append_text(out, " ]");
    return true;
}
