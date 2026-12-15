/* The encodings of the fonts of included PDF figures, as xpdf reads them for pdfTeX (figfont.h). */
#include "figfont.h"
#include "t1subset.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

/* ---- xpdf's base encodings (FontEncodingTables.cc) ---- */

static const char *const win_ansi_names[256] = {
    [32] = "space", [33] = "exclam", [34] = "quotedbl", [35] = "numbersign", [36] = "dollar", [37] = "percent",
    [38] = "ampersand", [39] = "quotesingle", [40] = "parenleft", [41] = "parenright", [42] = "asterisk", [43] = "plus",
    [44] = "comma", [45] = "hyphen", [46] = "period", [47] = "slash", [48] = "zero", [49] = "one", [50] = "two", [51] = "three",
    [52] = "four", [53] = "five", [54] = "six", [55] = "seven", [56] = "eight", [57] = "nine", [58] = "colon", [59] = "semicolon",
    [60] = "less", [61] = "equal", [62] = "greater", [63] = "question", [64] = "at", [65] = "A", [66] = "B", [67] = "C", [68] = "D",
    [69] = "E", [70] = "F", [71] = "G", [72] = "H", [73] = "I", [74] = "J", [75] = "K", [76] = "L", [77] = "M", [78] = "N", [79] = "O",
    [80] = "P", [81] = "Q", [82] = "R", [83] = "S", [84] = "T", [85] = "U", [86] = "V", [87] = "W", [88] = "X", [89] = "Y", [90] = "Z",
    [91] = "bracketleft", [92] = "backslash", [93] = "bracketright", [94] = "asciicircum", [95] = "underscore", [96] = "grave",
    [97] = "a", [98] = "b", [99] = "c", [100] = "d", [101] = "e", [102] = "f", [103] = "g", [104] = "h", [105] = "i", [106] = "j",
    [107] = "k", [108] = "l", [109] = "m", [110] = "n", [111] = "o", [112] = "p", [113] = "q", [114] = "r", [115] = "s", [116] = "t",
    [117] = "u", [118] = "v", [119] = "w", [120] = "x", [121] = "y", [122] = "z", [123] = "braceleft", [124] = "bar",
    [125] = "braceright", [126] = "asciitilde", [127] = "bullet", [128] = "Euro", [129] = "bullet", [130] = "quotesinglbase",
    [131] = "florin", [132] = "quotedblbase", [133] = "ellipsis", [134] = "dagger", [135] = "daggerdbl", [136] = "circumflex",
    [137] = "perthousand", [138] = "Scaron", [139] = "guilsinglleft", [140] = "OE", [141] = "bullet", [142] = "Zcaron",
    [143] = "bullet", [144] = "bullet", [145] = "quoteleft", [146] = "quoteright", [147] = "quotedblleft", [148] = "quotedblright",
    [149] = "bullet", [150] = "endash", [151] = "emdash", [152] = "tilde", [153] = "trademark", [154] = "scaron",
    [155] = "guilsinglright", [156] = "oe", [157] = "bullet", [158] = "zcaron", [159] = "Ydieresis", [160] = "space",
    [161] = "exclamdown", [162] = "cent", [163] = "sterling", [164] = "currency", [165] = "yen", [166] = "brokenbar",
    [167] = "section", [168] = "dieresis", [169] = "copyright", [170] = "ordfeminine", [171] = "guillemotleft", [172] = "logicalnot",
    [173] = "hyphen", [174] = "registered", [175] = "macron", [176] = "degree", [177] = "plusminus", [178] = "twosuperior",
    [179] = "threesuperior", [180] = "acute", [181] = "mu", [182] = "paragraph", [183] = "periodcentered", [184] = "cedilla",
    [185] = "onesuperior", [186] = "ordmasculine", [187] = "guillemotright", [188] = "onequarter", [189] = "onehalf",
    [190] = "threequarters", [191] = "questiondown", [192] = "Agrave", [193] = "Aacute", [194] = "Acircumflex", [195] = "Atilde",
    [196] = "Adieresis", [197] = "Aring", [198] = "AE", [199] = "Ccedilla", [200] = "Egrave", [201] = "Eacute", [202] = "Ecircumflex",
    [203] = "Edieresis", [204] = "Igrave", [205] = "Iacute", [206] = "Icircumflex", [207] = "Idieresis", [208] = "Eth",
    [209] = "Ntilde", [210] = "Ograve", [211] = "Oacute", [212] = "Ocircumflex", [213] = "Otilde", [214] = "Odieresis",
    [215] = "multiply", [216] = "Oslash", [217] = "Ugrave", [218] = "Uacute", [219] = "Ucircumflex", [220] = "Udieresis",
    [221] = "Yacute", [222] = "Thorn", [223] = "germandbls", [224] = "agrave", [225] = "aacute", [226] = "acircumflex",
    [227] = "atilde", [228] = "adieresis", [229] = "aring", [230] = "ae", [231] = "ccedilla", [232] = "egrave", [233] = "eacute",
    [234] = "ecircumflex", [235] = "edieresis", [236] = "igrave", [237] = "iacute", [238] = "icircumflex", [239] = "idieresis",
    [240] = "eth", [241] = "ntilde", [242] = "ograve", [243] = "oacute", [244] = "ocircumflex", [245] = "otilde", [246] = "odieresis",
    [247] = "divide", [248] = "oslash", [249] = "ugrave", [250] = "uacute", [251] = "ucircumflex", [252] = "udieresis",
    [253] = "yacute", [254] = "thorn", [255] = "ydieresis",
};

static const char *const mac_roman_names[256] = {
    [32] = "space", [33] = "exclam", [34] = "quotedbl", [35] = "numbersign", [36] = "dollar", [37] = "percent",
    [38] = "ampersand", [39] = "quotesingle", [40] = "parenleft", [41] = "parenright", [42] = "asterisk", [43] = "plus",
    [44] = "comma", [45] = "hyphen", [46] = "period", [47] = "slash", [48] = "zero", [49] = "one", [50] = "two", [51] = "three",
    [52] = "four", [53] = "five", [54] = "six", [55] = "seven", [56] = "eight", [57] = "nine", [58] = "colon", [59] = "semicolon",
    [60] = "less", [61] = "equal", [62] = "greater", [63] = "question", [64] = "at", [65] = "A", [66] = "B", [67] = "C", [68] = "D",
    [69] = "E", [70] = "F", [71] = "G", [72] = "H", [73] = "I", [74] = "J", [75] = "K", [76] = "L", [77] = "M", [78] = "N", [79] = "O",
    [80] = "P", [81] = "Q", [82] = "R", [83] = "S", [84] = "T", [85] = "U", [86] = "V", [87] = "W", [88] = "X", [89] = "Y", [90] = "Z",
    [91] = "bracketleft", [92] = "backslash", [93] = "bracketright", [94] = "asciicircum", [95] = "underscore", [96] = "grave",
    [97] = "a", [98] = "b", [99] = "c", [100] = "d", [101] = "e", [102] = "f", [103] = "g", [104] = "h", [105] = "i", [106] = "j",
    [107] = "k", [108] = "l", [109] = "m", [110] = "n", [111] = "o", [112] = "p", [113] = "q", [114] = "r", [115] = "s", [116] = "t",
    [117] = "u", [118] = "v", [119] = "w", [120] = "x", [121] = "y", [122] = "z", [123] = "braceleft", [124] = "bar",
    [125] = "braceright", [126] = "asciitilde", [128] = "Adieresis", [129] = "Aring", [130] = "Ccedilla", [131] = "Eacute",
    [132] = "Ntilde", [133] = "Odieresis", [134] = "Udieresis", [135] = "aacute", [136] = "agrave", [137] = "acircumflex",
    [138] = "adieresis", [139] = "atilde", [140] = "aring", [141] = "ccedilla", [142] = "eacute", [143] = "egrave",
    [144] = "ecircumflex", [145] = "edieresis", [146] = "iacute", [147] = "igrave", [148] = "icircumflex", [149] = "idieresis",
    [150] = "ntilde", [151] = "oacute", [152] = "ograve", [153] = "ocircumflex", [154] = "odieresis", [155] = "otilde",
    [156] = "uacute", [157] = "ugrave", [158] = "ucircumflex", [159] = "udieresis", [160] = "dagger", [161] = "degree",
    [162] = "cent", [163] = "sterling", [164] = "section", [165] = "bullet", [166] = "paragraph", [167] = "germandbls",
    [168] = "registered", [169] = "copyright", [170] = "trademark", [171] = "acute", [172] = "dieresis", [173] = "notequal",
    [174] = "AE", [175] = "Oslash", [176] = "infinity", [177] = "plusminus", [178] = "lessequal", [179] = "greaterequal",
    [180] = "yen", [181] = "mu", [182] = "partialdiff", [183] = "summation", [184] = "product", [185] = "pi", [186] = "integral",
    [187] = "ordfeminine", [188] = "ordmasculine", [189] = "Omega", [190] = "ae", [191] = "oslash", [192] = "questiondown",
    [193] = "exclamdown", [194] = "logicalnot", [195] = "radical", [196] = "florin", [197] = "approxequal", [198] = "Delta",
    [199] = "guillemotleft", [200] = "guillemotright", [201] = "ellipsis", [202] = "space", [203] = "Agrave", [204] = "Atilde",
    [205] = "Otilde", [206] = "OE", [207] = "oe", [208] = "endash", [209] = "emdash", [210] = "quotedblleft",
    [211] = "quotedblright", [212] = "quoteleft", [213] = "quoteright", [214] = "divide", [215] = "lozenge", [216] = "ydieresis",
    [217] = "Ydieresis", [218] = "fraction", [219] = "currency", [220] = "guilsinglleft", [221] = "guilsinglright", [222] = "fi",
    [223] = "fl", [224] = "daggerdbl", [225] = "periodcentered", [226] = "quotesinglbase", [227] = "quotedblbase",
    [228] = "perthousand", [229] = "Acircumflex", [230] = "Ecircumflex", [231] = "Aacute", [232] = "Edieresis", [233] = "Egrave",
    [234] = "Iacute", [235] = "Icircumflex", [236] = "Idieresis", [237] = "Igrave", [238] = "Oacute", [239] = "Ocircumflex",
    [240] = "apple", [241] = "Ograve", [242] = "Uacute", [243] = "Ucircumflex", [244] = "Ugrave", [245] = "dotlessi",
    [246] = "circumflex", [247] = "tilde", [248] = "macron", [249] = "breve", [250] = "dotaccent", [251] = "ring",
    [252] = "cedilla", [253] = "hungarumlaut", [254] = "ogonek", [255] = "caron",
};

const char *figfont_base_name(FigBase base, int code) {
    if (code < 0 || code > 255) {
        return NULL;
    }
    switch (base) {
    case FIG_BASE_STANDARD:
        return t1_standard_glyph_name(code);
    case FIG_BASE_WINANSI:
        return win_ansi_names[code];
    case FIG_BASE_MACROMAN:
        return mac_roman_names[code];
    }
    return NULL;
}

void figfont_names_free(char *names[256]) {
    for (int c = 0; c < 256; ++c) {
        free(names[c]);
        names[c] = NULL;
    }
}

static char *copy_bytes(const char *data, size_t length) {
    char *out = xmalloc(length + 1);
    memcpy(out, data, length);
    out[length] = 0;
    return out;
}

/* ---- FoFiType1: the /Encoding of a Type 1 program's clear text ---- */

/* xpdf's getNextLine: the start of the line after the one at `at`, or `length` when there is none. */
static size_t next_line_start(const uint8_t *data, size_t length, size_t at) {
    while (at < length && data[at] != '\n' && data[at] != '\r') {
        at += 1;
    }
    if (at < length && data[at] == '\r') {
        at += 1;
    }
    if (at < length && data[at] == '\n') {
        at += 1;
    }
    return at;
}

static bool line_starts(const uint8_t *data, size_t length, size_t at, const char *prefix) {
    size_t n = strlen(prefix);
    if (length - at < n) {
        return false;
    }
    return memcmp(data + at, prefix, n) == 0;
}

/* The "dup <code> /<name> put" entries of the encoding array, as FoFiType1::parse reads them: line by line (at most 300), several
 * entries on a line, a line ending inside an entry joined to the next, up to a line whose second word is "def". */
static void type1_encoding_entries(const uint8_t *data, size_t length, size_t at, char *names[256]) {
    char buf[256];
    buf[0] = 0;
    bool continue_line = false;
    size_t line = next_line_start(data, length, at);
    for (int j = 0; j < 300 && line < length; ++j) {
        size_t line1 = next_line_start(data, length, line);
        if (line1 >= length) {
            break;                                      /* (xpdf stops when there is no line after this one) */
        }
        size_t n = line1 - line;
        if (n > 255) {
            n = 255;
        }
        if (continue_line) {
            continue_line = false;
            size_t have = strlen(buf);
            if (have + n + 1 > sizeof buf) {
                break;
            }
            memcpy(buf + have, data + line, n);
            buf[have + n] = 0;
        } else {
            memcpy(buf, data + line, n);
            buf[n] = 0;
        }
        char *p = buf;
        while (*p == ' ' || *p == '\t') {
            p += 1;
        }
        if (strncmp(p, "dup", 3) == 0) {
            for (;;) {
                p += 3;
                while (*p == ' ' || *p == '\t') {
                    p += 1;
                }
                int base = 10;
                if (*p == '8' && p[1] == '#') {
                    base = 8;
                    p += 2;
                } else if (*p >= '0' && *p <= '9') {
                    base = 10;
                } else if (*p == '\n' || *p == '\r') {
                    continue_line = true;
                    break;
                } else {
                    break;
                }
                long code = 0;
                while (*p >= '0' && *p < '0' + base && *p <= '9') {
                    if (code < 100000) {
                        code = code * base + (*p - '0');
                    }
                    p += 1;
                }
                while (*p == ' ' || *p == '\t') {
                    p += 1;
                }
                if (*p == '\n' || *p == '\r') {
                    continue_line = true;
                    break;
                }
                if (*p != '/') {
                    break;
                }
                p += 1;
                char *end = p;
                while (*end != 0 && *end != ' ' && *end != '\t' && *end != '\n' && *end != '\r') {
                    end += 1;
                }
                if (code >= 0 && code < 256) {
                    free(names[code]);
                    names[code] = copy_bytes(p, (size_t)(end - p));
                }
                p = end;
                while (*p == ' ' || *p == '\t') {
                    p += 1;
                }
                if (*p == '\n' || *p == '\r') {
                    break;
                }
                if (strncmp(p, "put", 3) != 0) {
                    break;
                }
                p += 3;
                while (*p == ' ' || *p == '\t') {
                    p += 1;
                }
                if (strncmp(p, "dup", 3) != 0) {
                    break;
                }
            }
        } else {
            /* (strtok(buf, " \t") then strtok(NULL, " \t\n\r") == "def") */
            char *q = buf;
            while (*q == ' ' || *q == '\t') {
                q += 1;
            }
            if (*q != 0) {
                while (*q != 0 && *q != ' ' && *q != '\t') {
                    q += 1;
                }
                while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') {
                    q += 1;
                }
                char *word = q;
                while (*q != 0 && *q != ' ' && *q != '\t' && *q != '\n' && *q != '\r') {
                    q += 1;
                }
                if (q - word == 3 && strncmp(word, "def", 3) == 0) {
                    break;
                }
            }
        }
        line = line1;
    }
}

bool figfont_type1_encoding(const uint8_t *program, size_t length, char *names[256]) {
    for (int c = 0; c < 256; ++c) {
        names[c] = NULL;
    }
    size_t line = 0;
    for (int i = 1; i <= 100 && line < length; ++i) {
        if (line_starts(program, length, line, "/Encoding StandardEncoding def")) {
            for (int c = 0; c < 256; ++c) {
                const char *name = t1_standard_glyph_name(c);
                if (name != NULL) {
                    names[c] = copy_bytes(name, strlen(name));
                }
            }
            return true;
        }
        if (line_starts(program, length, line, "/Encoding 256 array")) {
            type1_encoding_entries(program, length, line, names);
            return true;
        }
        line = next_line_start(program, length, line);
    }
    return false;
}

/* ---- FoFiType1C: the encoding of a CFF program ---- */

static const char *const cff_standard_strings[391] = {
    ".notdef", "space", "exclam", "quotedbl", "numbersign", "dollar", "percent", "ampersand", "quoteright", "parenleft",
    "parenright", "asterisk", "plus", "comma", "hyphen", "period", "slash", "zero", "one", "two", "three", "four", "five",
    "six", "seven", "eight", "nine", "colon", "semicolon", "less", "equal", "greater", "question", "at", "A", "B", "C", "D",
    "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z", "bracketleft",
    "backslash", "bracketright", "asciicircum", "underscore", "quoteleft", "a", "b", "c", "d", "e", "f", "g", "h", "i", "j",
    "k", "l", "m", "n", "o", "p", "q", "r", "s", "t", "u", "v", "w", "x", "y", "z", "braceleft", "bar", "braceright",
    "asciitilde", "exclamdown", "cent", "sterling", "fraction", "yen", "florin", "section", "currency", "quotesingle",
    "quotedblleft", "guillemotleft", "guilsinglleft", "guilsinglright", "fi", "fl", "endash", "dagger", "daggerdbl",
    "periodcentered", "paragraph", "bullet", "quotesinglbase", "quotedblbase", "quotedblright", "guillemotright", "ellipsis",
    "perthousand", "questiondown", "grave", "acute", "circumflex", "tilde", "macron", "breve", "dotaccent", "dieresis", "ring",
    "cedilla", "hungarumlaut", "ogonek", "caron", "emdash", "AE", "ordfeminine", "Lslash", "Oslash", "OE", "ordmasculine", "ae",
    "dotlessi", "lslash", "oslash", "oe", "germandbls", "onesuperior", "logicalnot", "mu", "trademark", "Eth", "onehalf",
    "plusminus", "Thorn", "onequarter", "divide", "brokenbar", "degree", "thorn", "threequarters", "twosuperior", "registered",
    "minus", "eth", "multiply", "threesuperior", "copyright", "Aacute", "Acircumflex", "Adieresis", "Agrave", "Aring", "Atilde",
    "Ccedilla", "Eacute", "Ecircumflex", "Edieresis", "Egrave", "Iacute", "Icircumflex", "Idieresis", "Igrave", "Ntilde",
    "Oacute", "Ocircumflex", "Odieresis", "Ograve", "Otilde", "Scaron", "Uacute", "Ucircumflex", "Udieresis", "Ugrave",
    "Yacute", "Ydieresis", "Zcaron", "aacute", "acircumflex", "adieresis", "agrave", "aring", "atilde", "ccedilla", "eacute",
    "ecircumflex", "edieresis", "egrave", "iacute", "icircumflex", "idieresis", "igrave", "ntilde", "oacute", "ocircumflex",
    "odieresis", "ograve", "otilde", "scaron", "uacute", "ucircumflex", "udieresis", "ugrave", "yacute", "ydieresis", "zcaron",
    "exclamsmall", "Hungarumlautsmall", "dollaroldstyle", "dollarsuperior", "ampersandsmall", "Acutesmall", "parenleftsuperior",
    "parenrightsuperior", "twodotenleader", "onedotenleader", "zerooldstyle", "oneoldstyle", "twooldstyle", "threeoldstyle",
    "fouroldstyle", "fiveoldstyle", "sixoldstyle", "sevenoldstyle", "eightoldstyle", "nineoldstyle", "commasuperior",
    "threequartersemdash", "periodsuperior", "questionsmall", "asuperior", "bsuperior", "centsuperior", "dsuperior",
    "esuperior", "isuperior", "lsuperior", "msuperior", "nsuperior", "osuperior", "rsuperior", "ssuperior", "tsuperior", "ff",
    "ffi", "ffl", "parenleftinferior", "parenrightinferior", "Circumflexsmall", "hyphensuperior", "Gravesmall", "Asmall",
    "Bsmall", "Csmall", "Dsmall", "Esmall", "Fsmall", "Gsmall", "Hsmall", "Ismall", "Jsmall", "Ksmall", "Lsmall", "Msmall",
    "Nsmall", "Osmall", "Psmall", "Qsmall", "Rsmall", "Ssmall", "Tsmall", "Usmall", "Vsmall", "Wsmall", "Xsmall", "Ysmall",
    "Zsmall", "colonmonetary", "onefitted", "rupiah", "Tildesmall", "exclamdownsmall", "centoldstyle", "Lslashsmall",
    "Scaronsmall", "Zcaronsmall", "Dieresissmall", "Brevesmall", "Caronsmall", "Dotaccentsmall", "Macronsmall", "figuredash",
    "hypheninferior", "Ogoneksmall", "Ringsmall", "Cedillasmall", "questiondownsmall", "oneeighth", "threeeighths",
    "fiveeighths", "seveneighths", "onethird", "twothirds", "zerosuperior", "foursuperior", "fivesuperior", "sixsuperior",
    "sevensuperior", "eightsuperior", "ninesuperior", "zeroinferior", "oneinferior", "twoinferior", "threeinferior",
    "fourinferior", "fiveinferior", "sixinferior", "seveninferior", "eightinferior", "nineinferior", "centinferior",
    "dollarinferior", "periodinferior", "commainferior", "Agravesmall", "Aacutesmall", "Acircumflexsmall", "Atildesmall",
    "Adieresissmall", "Aringsmall", "AEsmall", "Ccedillasmall", "Egravesmall", "Eacutesmall", "Ecircumflexsmall",
    "Edieresissmall", "Igravesmall", "Iacutesmall", "Icircumflexsmall", "Idieresissmall", "Ethsmall", "Ntildesmall",
    "Ogravesmall", "Oacutesmall", "Ocircumflexsmall", "Otildesmall", "Odieresissmall", "OEsmall", "Oslashsmall", "Ugravesmall",
    "Uacutesmall", "Ucircumflexsmall", "Udieresissmall", "Yacutesmall", "Thornsmall", "Ydieresissmall", "001.000", "001.001",
    "001.002", "001.003", "Black", "Bold", "Book", "Light", "Medium", "Regular", "Roman", "Semibold",
};

typedef struct {
    const uint8_t *data;
    size_t length;
    bool ok;
} Cff;

typedef struct {
    size_t pos;                     /* where the INDEX starts */
    size_t count;
    size_t off_size;
    size_t start;                   /* the byte before the first object (offsets count from 1) */
    size_t end;                     /* the byte after the INDEX */
} CffIndex;

static unsigned cff_u8(Cff *c, size_t pos) {
    if (pos >= c->length) {
        c->ok = false;
        return 0;
    }
    return c->data[pos];
}

static unsigned cff_u16(Cff *c, size_t pos) {
    unsigned high = cff_u8(c, pos);
    unsigned low = cff_u8(c, pos + 1);
    return high << 8 | low;
}

static size_t cff_offset(Cff *c, size_t pos, size_t size) {
    size_t value = 0;
    for (size_t k = 0; k < size; ++k) {
        value = value << 8 | cff_u8(c, pos + k);
    }
    return value;
}

/* xpdf's getIndex */
static void cff_index(Cff *c, size_t pos, CffIndex *index) {
    index->pos = pos;
    index->count = cff_u16(c, pos);
    if (index->count == 0) {
        index->off_size = 0;
        index->start = pos + 2;
        index->end = pos + 2;
        return;
    }
    index->off_size = cff_u8(c, pos + 2);
    if (index->off_size < 1 || index->off_size > 4) {
        c->ok = false;
        index->start = pos;
        index->end = pos;
        return;
    }
    index->start = pos + 3 + (index->count + 1) * index->off_size - 1;
    if (index->start >= c->length) {
        c->ok = false;
        index->end = index->start;
        return;
    }
    index->end = index->start + cff_offset(c, pos + 3 + index->count * index->off_size, index->off_size);
    if (index->end < index->start || index->end > c->length) {
        c->ok = false;
    }
}

/* xpdf's getIndexVal: object i of the INDEX at [*pos, *pos + *length) */
static void cff_index_item(Cff *c, const CffIndex *index, size_t i, size_t *pos, size_t *length) {
    *pos = 0;
    *length = 0;
    if (i >= index->count) {
        c->ok = false;
        return;
    }
    size_t pos0 = index->start + cff_offset(c, index->pos + 3 + i * index->off_size, index->off_size);
    size_t pos1 = index->start + cff_offset(c, index->pos + 3 + (i + 1) * index->off_size, index->off_size);
    if (pos0 < index->start || pos0 > index->end || pos1 <= index->start || pos1 > index->end || pos1 < pos0) {
        c->ok = false;
        return;
    }
    *pos = pos0;
    *length = pos1 - pos0;
}

/* The entries of the Top DICT that the encoding needs; -1 for an offset the DICT does not give. */
typedef struct {
    long charset;
    long encoding;
    long charstrings;
    int first_op;
} CffTop;

static void cff_top_dict(Cff *c, size_t pos, size_t end, CffTop *top) {
    top->charset = 0;
    top->encoding = 0;
    top->charstrings = 0;
    top->first_op = -1;
    long operands[48];
    int count = 0;
    while (pos < end && c->ok) {
        unsigned b0 = cff_u8(c, pos);
        if (b0 == 28) {
            long value = (long)(int16_t)cff_u16(c, pos + 1);
            pos += 3;
            if (count < 48) {
                operands[count] = value;
                count += 1;
            }
        } else if (b0 == 29) {
            long value = (long)(int32_t)(uint32_t)cff_offset(c, pos + 1, 4);
            pos += 5;
            if (count < 48) {
                operands[count] = value;
                count += 1;
            }
        } else if (b0 == 30) {
            pos += 1;
            bool done = false;
            while (!done && pos < end && c->ok) {
                unsigned byte = cff_u8(c, pos);
                pos += 1;
                if ((byte & 0x0f) == 0x0f || (byte >> 4) == 0x0f) {
                    done = true;
                }
            }
            if (count < 48) {
                operands[count] = 0;
                count += 1;
            }
        } else if (b0 >= 32 && b0 <= 246) {
            if (count < 48) {
                operands[count] = (long)b0 - 139;
                count += 1;
            }
            pos += 1;
        } else if (b0 >= 247 && b0 <= 250) {
            long value = ((long)b0 - 247) * 256 + (long)cff_u8(c, pos + 1) + 108;
            pos += 2;
            if (count < 48) {
                operands[count] = value;
                count += 1;
            }
        } else if (b0 >= 251 && b0 <= 254) {
            long value = -((long)b0 - 251) * 256 - (long)cff_u8(c, pos + 1) - 108;
            pos += 2;
            if (count < 48) {
                operands[count] = value;
                count += 1;
            }
        } else {
            int op = (int)b0;
            pos += 1;
            if (b0 == 12) {
                op = 0x0c00 | (int)cff_u8(c, pos);
                pos += 1;
            }
            if (top->first_op < 0) {
                top->first_op = op;
            }
            if (count >= 1) {
                if (op == 15) {
                    top->charset = operands[0];
                } else if (op == 16) {
                    top->encoding = operands[0];
                } else if (op == 17) {
                    top->charstrings = operands[0];
                }
            }
            count = 0;
        }
    }
}

/* xpdf's getString: a standard string, or one of the font's String INDEX (at most 255 bytes, up to a NUL) */
static char *cff_string(Cff *c, const CffIndex *strings, long sid) {
    if (sid < 0) {
        return copy_bytes("", 0);
    }
    if (sid < 391) {
        return copy_bytes(cff_standard_strings[sid], strlen(cff_standard_strings[sid]));
    }
    size_t pos = 0;
    size_t length = 0;
    cff_index_item(c, strings, (size_t)(sid - 391), &pos, &length);
    if (!c->ok) {
        return copy_bytes("", 0);
    }
    if (length > 255) {
        length = 255;
    }
    const uint8_t *nul = memchr(c->data + pos, 0, length);
    if (nul != NULL) {
        length = (size_t)(nul - (c->data + pos));
    }
    return copy_bytes((const char *)c->data + pos, length);
}

FigCff figfont_cff_encoding(const uint8_t *cff, size_t length, char *names[256]) {
    for (int k = 0; k < 256; ++k) {
        names[k] = NULL;
    }
    Cff c = {cff, length, true};
    /* (some programs put a byte of white space before the header) */
    if (c.length > 0 && c.data[0] != 1) {
        c.data += 1;
        c.length -= 1;
    }
    CffIndex name_index;
    CffIndex top_index;
    CffIndex string_index;
    cff_index(&c, cff_u8(&c, 2), &name_index);
    if (!c.ok) {
        return FIG_CFF_BAD;
    }
    cff_index(&c, name_index.end, &top_index);
    if (!c.ok) {
        return FIG_CFF_BAD;
    }
    cff_index(&c, top_index.end, &string_index);
    if (!c.ok) {
        return FIG_CFF_BAD;
    }
    size_t top_pos = 0;
    size_t top_length = 0;
    cff_index_item(&c, &top_index, 0, &top_pos, &top_length);
    if (!c.ok) {
        return FIG_CFF_BAD;
    }
    CffTop top;
    cff_top_dict(&c, top_pos, top_pos + top_length, &top);
    if (!c.ok || top.charstrings <= 0) {
        return FIG_CFF_BAD;
    }
    if (top.first_op == 0x0c1e || top.first_op == 0x0c14) {
        return FIG_CFF_BAD;                 /* (a CID-keyed or synthetic font: xpdf builds no 8-bit encoding) */
    }
    CffIndex charstrings;
    cff_index(&c, (size_t)top.charstrings, &charstrings);
    if (!c.ok) {
        return FIG_CFF_BAD;
    }
    size_t glyph_count = charstrings.count;
    if (top.charset == 1 || top.charset == 2 || top.encoding == 1) {
        return FIG_CFF_UNSUPPORTED;
    }
    /* the SID of each glyph */
    size_t charset_length = glyph_count;
    long *charset = xcalloc(glyph_count + 1, sizeof *charset);
    if (top.charset == 0) {
        charset_length = 229;               /* (ISOAdobe: glyph i has SID i) */
        if (glyph_count < charset_length) {
            free(charset);
            charset = xcalloc(charset_length + 1, sizeof *charset);
        }
        for (size_t i = 0; i < charset_length; ++i) {
            charset[i] = (long)i;
        }
    } else {
        size_t pos = (size_t)top.charset;
        unsigned format = cff_u8(&c, pos);
        pos += 1;
        if (format == 0) {
            for (size_t i = 1; i < glyph_count && c.ok; ++i) {
                charset[i] = (long)cff_u16(&c, pos);
                pos += 2;
            }
        } else if (format == 1 || format == 2) {
            size_t i = 1;
            while (i < glyph_count && c.ok) {
                long first = (long)cff_u16(&c, pos);
                pos += 2;
                size_t left = 0;
                if (format == 1) {
                    left = cff_u8(&c, pos);
                    pos += 1;
                } else {
                    left = cff_u16(&c, pos);
                    pos += 2;
                }
                for (size_t j = 0; j <= left && i < glyph_count && c.ok; ++j) {
                    charset[i] = first;
                    first += 1;
                    i += 1;
                }
            }
        }
        if (!c.ok) {
            free(charset);
            return FIG_CFF_BAD;
        }
    }
    if (top.encoding == 0) {
        free(charset);
        for (int k = 0; k < 256; ++k) {
            const char *name = t1_standard_glyph_name(k);
            if (name != NULL) {
                names[k] = copy_bytes(name, strlen(name));
            }
        }
        return FIG_CFF_OK;
    }
    size_t pos = (size_t)top.encoding;
    unsigned format = cff_u8(&c, pos);
    pos += 1;
    if ((format & 0x7f) == 0) {
        size_t codes = 1 + (size_t)cff_u8(&c, pos);
        pos += 1;
        if (codes > glyph_count) {
            codes = glyph_count;
        }
        for (size_t i = 1; i < codes && i < charset_length && c.ok; ++i) {
            unsigned code = cff_u8(&c, pos);
            pos += 1;
            if (!c.ok) {
                break;
            }
            free(names[code]);
            names[code] = cff_string(&c, &string_index, charset[i]);
        }
    } else if ((format & 0x7f) == 1) {
        unsigned ranges = cff_u8(&c, pos);
        pos += 1;
        size_t codes = 1;
        for (unsigned i = 0; i < ranges && c.ok; ++i) {
            unsigned code = cff_u8(&c, pos);
            unsigned left = cff_u8(&c, pos + 1);
            pos += 2;
            for (unsigned j = 0; j <= left && codes < glyph_count && codes < charset_length && c.ok; ++j) {
                if (code < 256) {
                    free(names[code]);
                    names[code] = cff_string(&c, &string_index, charset[codes]);
                }
                codes += 1;
                code += 1;
            }
        }
    }
    if (c.ok && (format & 0x80) != 0) {
        unsigned supplements = cff_u8(&c, pos);
        pos += 1;
        for (unsigned i = 0; i < supplements && c.ok; ++i) {
            unsigned code = cff_u8(&c, pos);
            long sid = (long)cff_u16(&c, pos + 1);
            pos += 3;
            if (!c.ok) {
                break;
            }
            free(names[code]);
            names[code] = cff_string(&c, &string_index, sid);
        }
    }
    free(charset);
    if (!c.ok) {
        figfont_names_free(names);
        return FIG_CFF_BAD;
    }
    return FIG_CFF_OK;
}
