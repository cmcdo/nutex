/* The outlines of Type 1 glyphs (t1outline.h).
 *
 * A charstring is run as in the Adobe Type 1 Font Format (chapter 6), with what FreeType does where the book leaves it open,
 * since the PDF renderers the output is compared with (mupdf, and pdf.js for the client) agree with it:
 *   - hsbw and sbw put the current point at the side bearing; the width is the glyph's advance;
 *   - the moves start a new subpath (closing the one before), lines and curves add to it, closepath closes it, and endchar
 *     closes the last one; a closepath leaves the current point where it is;
 *   - hints (hstem, vstem, hstem3, vstem3, dotsection) are read and ignored;
 *   - callsubr and return run subroutines; div divides (the result may be a fraction);
 *   - callothersubr: 1 starts flex, 2 adds a flex point (the current point), 0 ends it with the two curves through the seven
 *     points (the first is the reference point, which is not drawn); 3 is hint replacement, whose argument `pop` gives back;
 *     any other only hands its arguments back to `pop`. setcurrentpoint after a flex is ignored (the flex has already put the
 *     current point at its end, as FreeType does); elsewhere it sets the current point;
 *   - seac draws the base glyph at the origin and the accent at (adx + sbx - asb, ady), sbx being the composite's own side
 *     bearing (FreeType's reading of the book), each with its own hsbw; the composite's width is the advance.
 * The font file is untrusted input: the stack, the subroutine depth, the bytes run and the commands made are bounded, and a
 * charstring that breaks a rule is an error naming the file and the glyph. */
#include "t1outline.h"
#include "tex.h"
#include "xalloc.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    OUTLINE_STACK_MAX = 64,         /* numbers on the charstring stack (the book's limit is 24) */
    OUTLINE_PS_MAX = 64,            /* numbers handed back to `pop` */
    OUTLINE_DEPTH_MAX = 32,         /* subroutines nested (the book's limit is 10) */
    OUTLINE_BYTES_MAX = 1000000,    /* charstring bytes run for one glyph: subroutines that call each other without end stop here */
    OUTLINE_CMDS_MAX = 100000,      /* path commands of one glyph */
    OUTLINE_FLEX_POINTS = 7
};

typedef struct {
    const T1Program *program;
    const char *file_name;
    const char *glyph_name;         /* the glyph asked for, for the messages */
    char *error;
    size_t error_cap;
    T1Path *path;
    size_t first_cmd;               /* where this glyph's commands start in the path */
    double stack[OUTLINE_STACK_MAX];
    int top;
    double ps[OUTLINE_PS_MAX];      /* what `pop` gives back, the next at the top */
    int ps_top;
    double x, y;                    /* the current point, in the glyph's units */
    double offset_x, offset_y;      /* where the charstring being run has its origin (an accent of seac is moved) */
    bool open;                      /* a subpath is open */
    bool flex;                      /* between callothersubr 1 and 0 */
    double flex_start_x, flex_start_y;  /* the current point when the flex began: where its curves start */
    double flex_points[OUTLINE_FLEX_POINTS][2];
    int nflex;
    bool after_flex;                /* the last othersubr was the end of a flex: setcurrentpoint is ignored */
    bool have_width;
    double side_bearing_x;          /* the hsbw or sbw of the charstring run at the top (the composite's, for seac) */
    double advance;
    bool ended;                     /* endchar or seac */
    long bytes_left;
} Outline;

static bool outline_fail(Outline *o, const char *format, ...) __attribute__((format(printf, 2, 3)));
static bool outline_fail(Outline *o, const char *format, ...) {
    char message[200];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof message, format, args);
    va_end(args);
    snprintf(o->error, o->error_cap, "font file %s, glyph %s: %s", o->file_name, o->glyph_name, message);
    return false;
}

static void path_grow(T1Path *path, size_t cmds, size_t coords) {
    if (path->ncmds + cmds > path->cmds_cap) {
        size_t wanted = path->cmds_cap * 2;
        if (wanted < path->ncmds + cmds) {
            wanted = path->ncmds + cmds + 256;
        }
        path->cmds = xrealloc(path->cmds, wanted);
        path->cmds_cap = wanted;
    }
    if (path->ncoords + coords > path->coords_cap) {
        size_t wanted = path->coords_cap * 2;
        if (wanted < path->ncoords + coords) {
            wanted = path->ncoords + coords + 1024;
        }
        path->coords = xrealloc(path->coords, wanted * sizeof *path->coords);
        path->coords_cap = wanted;
    }
}

static bool path_command(Outline *o, int command, const double *points, size_t count) {
    T1Path *path = o->path;
    if (path->ncmds - o->first_cmd >= OUTLINE_CMDS_MAX) {
        return outline_fail(o, "more than %d path commands", OUTLINE_CMDS_MAX);
    }
    path_grow(path, 1, count);
    path->cmds[path->ncmds] = (uint8_t)command;
    path->ncmds += 1;
    for (size_t i = 0; i < count; ++i) {
        path->coords[path->ncoords] = (float)points[i];
        path->ncoords += 1;
    }
    return true;
}

static bool close_subpath(Outline *o) {
    if (!o->open) {
        return true;
    }
    o->open = false;
    return path_command(o, T1_PATH_CLOSE, NULL, 0);
}

/* A line or a curve begins at the current point: a subpath is opened there if none is. */
static bool ensure_open(Outline *o) {
    if (o->open) {
        return true;
    }
    double at[2] = { o->x, o->y };
    if (!path_command(o, T1_PATH_MOVE, at, 2)) {
        return false;
    }
    o->open = true;
    return true;
}

static bool move_by(Outline *o, double dx, double dy) {
    o->x += dx;
    o->y += dy;
    if (o->flex) {
        return true;                /* a flex point: the moves of a flex only place the points (callothersubr 2) */
    }
    return close_subpath(o);
}

static bool line_by(Outline *o, double dx, double dy) {
    if (!ensure_open(o)) {
        return false;
    }
    o->x += dx;
    o->y += dy;
    double at[2] = { o->x, o->y };
    return path_command(o, T1_PATH_LINE, at, 2);
}

static bool curve_by(Outline *o, double dx1, double dy1, double dx2, double dy2, double dx3, double dy3) {
    if (!ensure_open(o)) {
        return false;
    }
    double points[6];
    points[0] = o->x + dx1;
    points[1] = o->y + dy1;
    points[2] = points[0] + dx2;
    points[3] = points[1] + dy2;
    points[4] = points[2] + dx3;
    points[5] = points[3] + dy3;
    o->x = points[4];
    o->y = points[5];
    return path_command(o, T1_PATH_CURVE, points, 6);
}

static bool need(Outline *o, int count, const char *operator_name) {
    if (o->top < count) {
        return outline_fail(o, "%s needs %d numbers and the stack has %d", operator_name, count, o->top);
    }
    return true;
}

static bool push(Outline *o, double value) {
    if (o->top >= OUTLINE_STACK_MAX) {
        return outline_fail(o, "the charstring stack overflows");
    }
    o->stack[o->top] = value;
    o->top += 1;
    return true;
}

static bool run_charstring(Outline *o, const T1Charstring *cs, int depth);

/* The base or the accent of a seac: the glyph of the standard encoding's `code`, run with its origin at (dx, dy). */
static bool seac_part(Outline *o, long code, double dx, double dy) {
    const char *name = t1_standard_glyph_name((int)code);
    if (name == NULL) {
        return outline_fail(o, "seac names the character %ld, which has no standard glyph", code);
    }
    const T1Charstring *part = t1_program_glyph(o->program, name);
    if (part == NULL) {
        return outline_fail(o, "seac names the glyph %s, which the font does not have", name);
    }
    o->top = 0;
    o->ps_top = 0;
    o->x = dx;
    o->y = dy;
    o->offset_x = dx;
    o->offset_y = dy;
    o->flex = false;
    o->ended = false;
    if (!run_charstring(o, part, 1)) {
        return false;
    }
    return close_subpath(o);
}

static bool seac(Outline *o, int depth) {
    if (!need(o, 5, "seac")) {
        return false;
    }
    if (depth > 0 || o->offset_x != 0.0 || o->offset_y != 0.0) {
        return outline_fail(o, "seac inside a subroutine or an accented glyph");
    }
    double asb = o->stack[o->top - 5];
    double adx = o->stack[o->top - 4];
    double ady = o->stack[o->top - 3];
    long base = (long)o->stack[o->top - 2];
    long accent = (long)o->stack[o->top - 1];
    double composite_side_bearing = o->side_bearing_x;
    double advance = o->advance;
    if (!close_subpath(o)) {
        return false;
    }
    if (!seac_part(o, base, 0.0, 0.0)) {
        return false;
    }
    if (!seac_part(o, accent, adx + composite_side_bearing - asb, ady)) {
        return false;
    }
    o->advance = advance;
    o->ended = true;
    return true;
}

static bool callothersubr(Outline *o) {
    if (!need(o, 2, "callothersubr")) {
        return false;
    }
    long procedure = (long)o->stack[o->top - 1];
    long count = (long)o->stack[o->top - 2];
    if (count < 0 || count > o->top - 2) {
        return outline_fail(o, "callothersubr with %ld arguments and %d numbers on the stack", count, o->top - 2);
    }
    int first = o->top - 2 - (int)count;
    o->ps_top = 0;
    o->after_flex = false;
    if (procedure == 1) {
        o->flex = true;
        o->nflex = 0;
        o->flex_start_x = o->x;
        o->flex_start_y = o->y;
    } else if (procedure == 2) {
        if (!o->flex) {
            return outline_fail(o, "a flex point (othersubr 2) outside a flex");
        }
        if (o->nflex >= OUTLINE_FLEX_POINTS) {
            return outline_fail(o, "a flex with more than %d points", OUTLINE_FLEX_POINTS);
        }
        o->flex_points[o->nflex][0] = o->x;
        o->flex_points[o->nflex][1] = o->y;
        o->nflex += 1;
    } else if (procedure == 0) {
        if (!o->flex || o->nflex != OUTLINE_FLEX_POINTS || count != 3) {
            return outline_fail(o, "the end of a flex (othersubr 0) with %d points and %ld arguments", o->nflex, count);
        }
        o->flex = false;
        /* the curves start where the current point was when the flex began */
        double end_x = o->flex_points[6][0];
        double end_y = o->flex_points[6][1];
        o->x = o->flex_start_x;
        o->y = o->flex_start_y;
        for (int c = 0; c < 2; ++c) {
            const double *p1 = o->flex_points[1 + 3 * c];
            const double *p2 = o->flex_points[2 + 3 * c];
            const double *p3 = o->flex_points[3 + 3 * c];
            if (!curve_by(o, p1[0] - o->x, p1[1] - o->y, p2[0] - p1[0], p2[1] - p1[1], p3[0] - p2[0], p3[1] - p2[1])) {
                return false;
            }
        }
        o->x = end_x;
        o->y = end_y;
        /* `pop pop` gives back the end point (x first) */
        o->ps[0] = o->stack[first + 2];
        o->ps[1] = o->stack[first + 1];
        o->ps_top = 2;
        o->after_flex = true;
    } else {
        /* 3 (hint replacement) and any other: the arguments go back to `pop`, the first argument first */
        for (long k = count - 1; k >= 0; --k) {
            o->ps[o->ps_top] = o->stack[first + (int)k];
            o->ps_top += 1;
        }
    }
    o->top = first;
    return true;
}

static bool escape_operator(Outline *o, int e, int depth) {
    switch (e) {
    case 0:                         /* dotsection */
    case 1:                         /* vstem3 */
    case 2:                         /* hstem3 */
        o->top = 0;
        return true;
    case 6:                         /* seac */
        return seac(o, depth);
    case 7: {                       /* sbw: sbx sby wx wy */
        if (!need(o, 4, "sbw")) {
            return false;
        }
        double sbx = o->stack[o->top - 4];
        double sby = o->stack[o->top - 3];
        o->x = o->offset_x + sbx;
        o->y = o->offset_y + sby;
        if (!o->have_width) {
            o->have_width = true;
            o->side_bearing_x = sbx;
            o->advance = o->stack[o->top - 2];
        }
        o->top = 0;
        return true;
    }
    case 12: {                      /* div */
        if (!need(o, 2, "div")) {
            return false;
        }
        double divisor = o->stack[o->top - 1];
        double dividend = o->stack[o->top - 2];
        if (divisor == 0.0) {
            return outline_fail(o, "div by zero");
        }
        o->top -= 2;
        return push(o, dividend / divisor);
    }
    case 16:                        /* callothersubr */
        return callothersubr(o);
    case 17:                        /* pop */
        if (o->ps_top < 1) {
            return outline_fail(o, "pop with nothing handed back by callothersubr");
        }
        o->ps_top -= 1;
        return push(o, o->ps[o->ps_top]);
    case 33:                        /* setcurrentpoint */
        if (!need(o, 2, "setcurrentpoint")) {
            return false;
        }
        if (!o->after_flex) {
            o->x = o->offset_x + o->stack[o->top - 2];
            o->y = o->offset_y + o->stack[o->top - 1];
        }
        o->after_flex = false;
        o->top = 0;
        return true;
    default:
        return outline_fail(o, "unknown charstring command 12 %d", e);
    }
}

static bool run_charstring(Outline *o, const T1Charstring *cs, int depth) {
    if (depth > OUTLINE_DEPTH_MAX) {
        return outline_fail(o, "subroutines nested more than %d deep", OUTLINE_DEPTH_MAX);
    }
    o->bytes_left -= (long)cs->length;
    if (o->bytes_left < 0) {
        return outline_fail(o, "the subroutines call each other so often that running them takes too long");
    }
    const uint8_t *code = cs->code;
    size_t n = cs->length;
    size_t i = 0;
    while (i < n && !o->ended) {
        int b = code[i];
        i += 1;
        if (b >= 32) {
            long value = 0;
            if (b <= 246) {
                value = b - 139;
            } else if (b <= 254) {
                if (i >= n) {
                    return outline_fail(o, "a charstring ends inside a number");
                }
                if (b <= 250) {
                    value = (b - 247) * 256 + code[i] + 108;
                } else {
                    value = -(b - 251) * 256 - code[i] - 108;
                }
                i += 1;
            } else {
                if (n - i < 4) {
                    return outline_fail(o, "a charstring ends inside a number");
                }
                uint32_t raw = (uint32_t)code[i] << 24 | (uint32_t)code[i + 1] << 16 | (uint32_t)code[i + 2] << 8 | (uint32_t)code[i + 3];
                value = (long)(int32_t)raw;
                i += 4;
            }
            if (!push(o, (double)value)) {
                return false;
            }
            continue;
        }
        bool ok = true;
        const double *a = o->stack;
        int t = o->top;
        switch (b) {
        case 1:                     /* hstem */
        case 3:                     /* vstem */
            o->top = 0;
            break;
        case 4:                     /* vmoveto */
            if (!need(o, 1, "vmoveto")) {
                return false;
            }
            ok = move_by(o, 0.0, a[t - 1]);
            o->top = 0;
            break;
        case 5:                     /* rlineto */
            if (!need(o, 2, "rlineto")) {
                return false;
            }
            ok = line_by(o, a[t - 2], a[t - 1]);
            o->top = 0;
            break;
        case 6:                     /* hlineto */
            if (!need(o, 1, "hlineto")) {
                return false;
            }
            ok = line_by(o, a[t - 1], 0.0);
            o->top = 0;
            break;
        case 7:                     /* vlineto */
            if (!need(o, 1, "vlineto")) {
                return false;
            }
            ok = line_by(o, 0.0, a[t - 1]);
            o->top = 0;
            break;
        case 8:                     /* rrcurveto */
            if (!need(o, 6, "rrcurveto")) {
                return false;
            }
            ok = curve_by(o, a[t - 6], a[t - 5], a[t - 4], a[t - 3], a[t - 2], a[t - 1]);
            o->top = 0;
            break;
        case 9:                     /* closepath */
            ok = close_subpath(o);
            o->top = 0;
            break;
        case 10: {                  /* callsubr */
            if (!need(o, 1, "callsubr")) {
                return false;
            }
            o->top -= 1;
            double number = o->stack[o->top];
            if (number < 0 || number >= (double)o->program->subr_count) {
                return outline_fail(o, "subroutine %g is not in the font (/Subrs has %zu)", number, o->program->subr_count);
            }
            const T1Charstring *subr = &o->program->subrs[(size_t)number];
            if (subr->code == NULL) {
                return outline_fail(o, "subroutine %g is not defined", number);
            }
            ok = run_charstring(o, subr, depth + 1);
            break;
        }
        case 11:                    /* return */
            return true;
        case 12:                    /* escape */
            if (i >= n) {
                return outline_fail(o, "a charstring ends after an escape");
            }
            ok = escape_operator(o, code[i], depth);
            i += 1;
            break;
        case 13: {                  /* hsbw: sbx wx */
            if (!need(o, 2, "hsbw")) {
                return false;
            }
            double sbx = a[t - 2];
            o->x = o->offset_x + sbx;
            o->y = o->offset_y;
            if (!o->have_width) {
                o->have_width = true;
                o->side_bearing_x = sbx;
                o->advance = a[t - 1];
            }
            o->top = 0;
            break;
        }
        case 14:                    /* endchar */
            ok = close_subpath(o);
            o->ended = true;
            o->top = 0;
            break;
        case 21:                    /* rmoveto */
            if (!need(o, 2, "rmoveto")) {
                return false;
            }
            ok = move_by(o, a[t - 2], a[t - 1]);
            o->top = 0;
            break;
        case 22:                    /* hmoveto */
            if (!need(o, 1, "hmoveto")) {
                return false;
            }
            ok = move_by(o, a[t - 1], 0.0);
            o->top = 0;
            break;
        case 30:                    /* vhcurveto: dy1 dx2 dy2 dx3 */
            if (!need(o, 4, "vhcurveto")) {
                return false;
            }
            ok = curve_by(o, 0.0, a[t - 4], a[t - 3], a[t - 2], a[t - 1], 0.0);
            o->top = 0;
            break;
        case 31:                    /* hvcurveto: dx1 dx2 dy2 dy3 */
            if (!need(o, 4, "hvcurveto")) {
                return false;
            }
            ok = curve_by(o, a[t - 4], 0.0, a[t - 3], a[t - 2], 0.0, a[t - 1]);
            o->top = 0;
            break;
        default:
            return outline_fail(o, "unknown charstring command %d", b);
        }
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool t1_glyph_outline(const T1Program *program, const T1Charstring *glyph, const char *file_name, T1Path *path, double *advance,
                      char *error, size_t error_cap) {
    Outline o;
    memset(&o, 0, sizeof o);
    o.program = program;
    o.file_name = file_name;
    o.glyph_name = glyph->name;
    if (o.glyph_name == NULL) {
        o.glyph_name = "?";
    }
    o.error = error;
    o.error_cap = error_cap;
    o.path = path;
    o.first_cmd = path->ncmds;
    o.bytes_left = OUTLINE_BYTES_MAX;
    size_t saved_cmds = path->ncmds;
    size_t saved_coords = path->ncoords;
    bool ok = run_charstring(&o, glyph, 0);
    if (ok) {
        ok = close_subpath(&o);
    }
    if (ok && o.flex) {
        ok = outline_fail(&o, "a flex that is not ended");
    }
    if (!ok) {
        path->ncmds = saved_cmds;
        path->ncoords = saved_coords;
        return false;
    }
    *advance = o.advance;
    return true;
}

void t1_path_free(T1Path *path) {
    free(path->cmds);
    free(path->coords);
    memset(path, 0, sizeof *path);
}
