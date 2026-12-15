/* The recorder's data (docs/tex-core-roadmap.md, section 5): the types of record.c and of the files split from it (rec_proj.c,
 * rec_pagerun.c, rec_span.c, rec_freeze.c, rec_box.c, rec_build.c; 5.70), shared with session.c, which saves a session to disk and loads it back
 * (5.44); at the end, what those files share with each other. Private to them. */
#ifndef NUTEX_TEX_RECORD_INT_H
#define NUTEX_TEX_RECORD_INT_H

#include "tex.h"
#include "record.h"
#include "rec_heap.h"
#include "store.h"

/* ---- data ---- */

enum { SRC_CMP_BLOCK = 256 };   /* bytes compared at a time when the common prefix and suffix of two sources are found */

typedef struct { Cell cell; Value old_v, new_v; uint32_t old_l, new_l; } WriteRec;
/* blind: the unit wrote the cell before reading its value, so the write happens whatever the value was; dropped: the cell came
 * back to this value and level from a save entry the segment pushed itself (a group it opened and closed), so it is not a write */
typedef struct { Cell cell; Value value; uint32_t level; bool blind; bool dropped; } LogOld;
/* A local assignment that saved the value a cell had at the start of the running segment, before anything read it: the save
 * entry (its index on the save stack), the read that the save noted (its position in Cur.reads) and the first write (its
 * position in Cur.wlog). If the segment pops that entry and restores it, the cell is as it was and nothing saw the old value.
 * compare: instead, e-TeX's test of an assignment found the value already there (rec_assign_test); save_index is then the boundary
 * of the group it was made in, and wlog_pos is not used. */
typedef struct { Cell cell; bool compare; bool resumed; size_t save_index, read_pos, wlog_pos; } SaveOnly;
/* A block of the root file that is the same in the old and the new source: an old unit that lies inside one is tried where the block
 * now is (5.20). */
typedef struct { size_t old_start, new_start, length; } SrcBlock;
/* The blocks of one file, in file order; the last one runs to the end of the file. */
typedef struct { const SrcBlock *b; size_t n; } BlockMap;
/* A file on disk that changed since the kept build (its content cell): the blocks of it that did not change, made the first time a
 * unit that began in it is looked at (5.31). */
typedef struct FileMap { uint32_t name; uint32_t old_blob, new_blob; bool made; SrcBlock *blocks; size_t nblocks, bcap; } FileMap;
typedef struct { bool is_new; uint32_t vfile; char *name; uint8_t *bytes; size_t n; PdfItem *item; } VOp;   /* item: a shipped page or document text (M8), instead of a file operation */
typedef struct { int file_off, term_off, parens, depth, group, errors; long align; } Scal;

/* F_ERRORS: the piece raised an error (5.21). F_TAINT: it can never be reused (it set the exit status, or `failed` without an error). */
enum { F_USES_LINE = 1, F_SAVE_LINE = 2, F_HISTORY = 4, F_FINAL = 16, F_ERRORS = 32, F_TAINT = 64, F_RESETS_ERRORS = 128, F_PAGE = 256, F_FIRED = 512 };

/* A line mark a piece made (5.27): its id, and its line counted from the line before the unit (Unit.line, Body.line0) when the line is
 * one of the file the unit began in, or else (absolute: a line of the root file met by a unit that began in a file it then left) the
 * number of the line itself, which a closer reads where it read it (closer_fits). */
typedef struct { uint32_t id; long offset; bool absolute; } LineMade;

/* A comparison of \ifnum, \ifdim or \ifodd whose operands came from cells it can work out again (5.38): the test ('<', '=', '>' or
 * 'o' for odd), whether the values are taken absolutely (\ifpdfabsnum, \ifpdfabsdim), its outcome, and each operand: a value
 * (CMP_SRC_NONE: its reads are reads of values, so it is the value it was whenever the piece is reused), a cell read as it is, or the
 * meaning of a parameterless macro of digits with its command. */
typedef struct { CmpSrcKind kind; Cell cell; int cmd; long value; } CmpOp;
typedef struct { char test; bool absolute; bool outcome; int nops; CmpOp op[2]; } CmpRec;

/* A parameterless macro M whose body one macro call C read to its end while it matched its parameters, `\expandafter C M` (5.51): the
 * piece's read of M's meaning is a READ_PROJ key, and the piece keeps what the call depended on. M's command and where its body begins
 * in its list (1, or 2 after a \protected mark); C's parameter text from after its \protected mark to its end_match, and whether C is
 * \long; the tokens the matching read before M's body (`pre`: what a chain of \expandafter put back, `\expandafter C\expandafter,M`)
 * and after it up to where the match ended (`post`); and for each of C's parameters what C's body
 * does with it: nothing (PARAM_UNUSED: no #k in the body), something (PARAM_TOKENS: the argument's tokens are kept), or (rule B) one
 * \ifx reads its only token and nothing else does (PARAM_IFX: the other token of that \ifx, which of the two the argument was, and the
 * outcome before any \unless; the argument's tokens are kept too, for paranoid mode). The tokens are in the body's pool (Body.ptok):
 * `ntok` of them from `base`, the parameter text, then pre, then post, then the arguments of PARAM_TOKENS and PARAM_IFX parameters in
 * order. */
enum { PARAM_UNUSED, PARAM_TOKENS, PARAM_IFX };
typedef struct {
    Cell cell;
    int cmd;
    uint32_t first;
    bool c_long;
    uint8_t nparams;
    uint8_t use[PROJ_PARAMS];
    bool ifx_first[PROJ_PARAMS];
    bool ifx_outcome[PROJ_PARAMS];
    Token ifx_other[PROJ_PARAMS];
    uint32_t narg[PROJ_PARAMS];
    uint32_t base, ntok;
    uint32_t nptext, npre, npost;
} ProjRec;

/* The fields are in an order that leaves no padding (5.78): a pointer or a size, then counts two by two. */
typedef struct Body {
    uint32_t refs, mark;
    uint16_t flags;
    bool has_dreport;                /* (below, with dreport) */
    bool fscan_any;                  /* (below, with fscan_reads) */
    int hist_floor;
    int in_history;
    uint32_t low;
    long line0;                      /* the first line of the unit (in the root file) when the body was recorded: a group boundary among its end
                                        entries opened in the root file holds a line of that placement, and moves with the unit (relocate) */
    Scal in, out;
    uint64_t *reads;                 /* sorted: cell << 1, plus 1 for a read of the level; a pooled array (ReadArr), maybe shared */
    WriteRec *writes;
    uint32_t nreads, nwrites;
    SaveEntry *sstart, *send;
    uint32_t nstart, nend;
    uint8_t *tr;                     /* what the body printed (the TR_ codes below), laid out on replay from the columns found */
    size_t ntr;
    VOp *vops;
    /* G (a page piece, F_PAGE): the nodes the piece's typesetting predecessor appended to the outer list, in order, with NULL for the call
     * of the page builder that follows them (one call per piece). */
    Node **script;
    long *sline;                     /* for each call of the page builder (NULL in the script): the line of the root file it was made on, from the unit's first line */
    uint32_t nvops, nscript;
    /* A run's piece (5.66) placed after the `nadmit` typesetting pieces before it in its unit, with some of its calls made before some of
     * them: for each entry of the script, how many of those pieces had been applied when it was made (from 0 to nadmit, in order). A
     * replay that runs the script again makes each call in its place among them (run_sched). NULL, 0: every call in place. */
    uint32_t *cslot;
    LineMade *made;                  /* the line marks the piece made, in order: replayed only where each still names the line it would read */
    uint32_t nadmit, nmade;
    CmpRec *cmps;                    /* the comparisons whose operands it reads as READ_CMP keys (5.38), in order */
    ProjRec *projs;                  /* the macro bodies read whole by one call's matching, as READ_PROJ keys (5.51), in order, and */
    uint32_t ncmp, nproj;
    Token *ptok;                     /* the pool of their tokens */
    /* the piece printed the warnings of the end of the job about named destinations referred to and never made (has_dreport): the
     * names, as pdf_missing_dest_names lays them out. They are a function of every page shipped, which no read records: the replay of
     * the final unit makes the list again and compares (replay_unit). */
    uint8_t *dreport;
    size_t ndreport;
    /* Whether the reads hold a FILE cell (its value, or a content cell for its length alone, READ_FSIZE): worked out the first time a
     * build looks for the readers of a file that changed (body_reads_files), and kept (fscan_any) with the reads it was worked out from
     * (fscan_reads, fscan_n), so that a body with other reads works it out again. A function of the reads alone, never saved. */
    uint32_t nptok, fscan_n;
    const uint64_t *fscan_reads;
    /* A filter of the cells it reads (with any flag) and writes (5.68): a word for each cell picked by a hash, with four bits of the hash
     * set in it, so that the test of a span against D (span_d_test) looks up the few cells of D in it instead of reading every key;
     * where a cell's bits are all set, the reads and writes themselves are searched. Made with the body (body_filter_make) when it has at
     * least CFILTER_MIN reads and writes, kept with the arrays it was made from (cfilter_reads, cfilter_writes and their counts): a
     * body with other arrays, or none, is tested key by key. A function of the reads and writes alone, never saved. */
    struct BodyFilter {
        const uint64_t *reads;
        const WriteRec *writes;
        uint32_t nwords, nreads, nwrites;
        uint64_t words[];
    } *cfilter;
} Body;

enum { SHOWN_MAX = 4 };     /* lines shown by the context of an error that a unit keeps apart (Cur.shown_birth) */

/* One placement of a body in a timeline. The same body may be shared by the old and the new
 * timeline; everything that depends on where it sits is here. */
typedef struct Ov { uint32_t index, level; Value value; } Ov;
/* A cell a placement of a level-2 span finds and leaves at other values than the span's own first old and last new ones (Unit.span_adj):
 * the value and level where the placement begins and where it ends. */
typedef struct SpanAdj { Cell cell; uint32_t start_l, end_l; Value start_v, end_v; } SpanAdj;
enum { SPAN_ADJ_MAX = 64 };

/* The input stack below the file a checkpoint is taken in (roadmap 5.31). A checkpoint may be taken inside a file read by \input: the
 * file is the top level, and below it are the root file, the files that input it and the token lists (LaTeX's \input is a macro) that
 * are still to be read when it ends. Units that begin in such a file share one frame while none of them ends the file. Nothing a unit
 * does above the frame can look into it (the context of an error stops at the innermost file), except the capacities: how deep the
 * input stack is, how many macro parameters and tokens it holds. A unit that leaves the file it began in (it reads to the file's end,
 * or \endinput) reads the frame: it is replayed only when the levels it read are as they were (Unit.closer, closer_fits). A unit
 * that opens a file and ends at its first line is replayed the same way, the stack it leaves made again from the frame of the unit
 * after it (Unit.opens, 5.57); any other unit that ends in another file is never replayed. Shared and immutable; `places` serve to order old units against
 * the position of a new checkpoint (unit_order). */
typedef struct { uint32_t name; size_t pos; } FramePlace;      /* a file level: its name (Rec.fnames) and the start of its next line */

/* One level below the top, as it is (what a unit that leaves its file reads of it, and what the context of an error shows of it). */
typedef struct {
    int kind;                        /* LV_FILE or LV_TOKENS */
    /* LV_TOKENS: the whole list and the place in it; a macro call's name and arguments */
    int token_type;
    NameId macro_name;
    size_t index, count;
    Token *tokens;
    int param_count;
    size_t *arg_lengths;             /* param_count of them; the arguments back to back in `args` */
    Token *args;
    /* LV_FILE: the current line in the buffer, the place in the file (Rec.fnames) */
    uint32_t name;
    uint32_t serial;                 /* InputLevel.serial in the build that made the frame */
    size_t position;
    long line_number, loc, limit;
    int state;
    bool eof_seen;
    uint8_t *line;                   /* limit + 1 bytes */
} FrameLevel;

typedef struct Frame {
    uint32_t refs;
    size_t depth;                    /* levels of the input stack, the file the units begin in on top */
    long params;                     /* macro parameters held below (TeX's param_ptr) */
    size_t tokens;                   /* tokens of the token lists below still to be read (they count against main memory) */
    uint32_t nplaces;                /* the file levels below the top, the root file first */
    FramePlace *places;
    uint32_t anchor;                 /* the name of the file on top */
    FrameLevel *lv;                  /* the depth - 1 levels below the top, the root file first */
} Frame;

/* The conditional stack at a checkpoint or at the end of a unit (roadmap 5.49): TeX's cond_ptr list, the outermost first, and the
 * if_limit, cur_if and if_line of the innermost conditional. Shared and immutable. */
typedef struct Conds {
    uint32_t refs;
    size_t length;
    CondEntry *entries;              /* length of them */
    int if_limit, cur_if;
    long if_line;
} Conds;

/* The input stack at a loop checkpoint (5.93, rec_loop.c): a checkpoint between two commands of the outer vertical list where the
 * innermost file is not at a line end, and the levels above it are token lists still to be read (the iterations of a macro loop that
 * typesets paragraphs: a bibliography's entries). It keeps that file's line as it stands in the buffer and every token level above
 * it, bottom first: the level's kind, its whole list and its macro's arguments as indexes of the token-list table (held by the
 * recorder: toktab_rec_retain), the place in the list, the macro's name, and what sync.c reads of it (5.91). Shared and immutable.
 * `one`: the level held its tokens in InputLevel.one (at most two), as a level put back is made again (rec_proj.c looks at that). */
typedef struct {
    int token_type;
    NameId macro_name;
    uint32_t list;                   /* the whole list: an index of the table (0: no tokens) */
    uint32_t index, count;
    uint32_t param_count;
    uint32_t *args;                  /* param_count indexes of the table (0: an empty argument) */
    uint32_t sync_col;
    bool interchar_char;
    bool one;
} LoopLevel;

typedef struct Loop {
    uint32_t refs, mark;             /* mark: for rec_count_holders, which counts a loop stack its holders share once */
    long loc, limit;                 /* the innermost file's line: where it is read to, its last byte */
    int state;                       /* the tokenizer's state in it */
    uint8_t *line;                   /* limit + 1 bytes (NULL when limit < 0) */
    uint32_t sync_file_at, sync_cs_at;   /* TexState's columns (5.91) */
    uint32_t nlv;
    LoopLevel *lv;
} Loop;

/* A unit is a sequence of pieces in the order they ran (5.18): typesetting pieces (T) and page pieces (G, F_PAGE), cut where the page builder
 * is entered and where it, and the output routine it started, are done. A unit that never entered the page builder is one T piece. */
typedef struct {
    Body *body;
    uint32_t nov;                   /* writes whose old value in this timeline is not the body's (see replay): ov[0 .. nov) */
    uint32_t nnv;                   /* appends to virtual files whose value in this timeline is not the body's new value (rec_fold):
                                       ov[nov .. nov + nnv) */
    Ov *ov;                         /* one array, each part in write order; only the first part's values hold tokens */
    long *sl;                       /* the lines of the group boundaries among the body's start entries, as they
                                        are in this timeline: an entry's line belongs to where it was opened */
} Piece;

/* The pieces of a unit shared with its copies in another timeline (a level-1 span replayed, 5.54): how many units have them, and a mark for
 * rec_count_holders, which counts their holders once. The last unit to go frees them. */
typedef struct PieceShare { uint32_t refs, mark; } PieceShare;

typedef struct {
    Piece *pc;
    uint32_t np, pcap;
    PieceShare *share;               /* NULL: the pieces are this unit's alone */
    size_t src_start, src_end;       /* the bytes of the file the unit began in (the root file, or the top file of `frame`) */
    long line;                       /* line number of that file at the start */
    Frame *frame;                    /* NULL: the unit begins in the root file, with nothing else on the input stack (5.31) */
    bool moves;                      /* the unit left the file it began in, or began in an included file and is the final one: never replayed */
    /* The unit begins in a file just opened, whose first line TeX read when it opened it and which no token has come from yet (5.31):
     * that line is the bytes before src_start, and its buffer ends at fresh_limit with fresh_char there (the end-of-line character
     * the file was opened with, or the last character of the line when there was none). */
    bool fresh;
    long fresh_limit;
    uint8_t fresh_char;
    /* A unit that left its file ended on a file level of its frame (it read its file to the end, then the levels between): it is replayed
     * where the levels it read are as they were (closer_fits). end_depth: the input stack's depth at its end; end_line: the line number
     * of that file then; src_end is a place in that file. A closer may end at a loop checkpoint over that file (5.94): loop_end is
     * then set, loop_keep counts the token levels of its frame above that file it kept, and the next unit begins on its Loop. */
    bool closer;
    size_t end_depth;
    long end_line;
    /* The unit read a line of the file it ends in past src_end, then gave it back (a token read ahead at the start of that line, read
     * again by the next unit: mouth_read_ahead_back, 5.57): it depends on the bytes before ahead_end, the ones the tokenizer looked at
     * to make that token (5.74), which is 0 when it did not. A place in the file it ends in: the one it began in, or for a closer the
     * one it ended on. */
    size_t ahead_end;
    bool gives_back;            /* it ends where it gave the line back: the next unit begins with that line read again (TexState.ahead_back) */
    Token ahead_tok;            /* the token it gave back (with gives_back), which paranoid mode compares (paranoid_ahead) */
    /* An opener (5.57): the unit opened a file and ended before its first line, on levels it left in place of those it began on: the
     * opens_base levels at the bottom of the input stack were there when it began (the last of them may have moved, and the levels
     * above the file it began in are gone when it left that file), the levels between them and the file are token lists it pushed.
     * The frame of the next unit holds all of them as they were: a replay pops down to them, puts the last back where it stood, pushes
     * the token lists again and opens the file (opener_land). */
    bool opens;
    size_t opens_base;
    size_t log_start;                /* length of the transcript at the start */
    Scal start;                      /* the actual state at the start (a rewind restores it) */
    int history;
    bool failed;                     /* s->failed at the start (a rewind restores it) */
    bool refused;                   /* the unit entered the page builder but is kept as one piece (the last unit, or one with an error) */
    struct BoxSet *boxes;           /* the records of the boxes it made (5.41), shared with the units replayed from it; NULL: none */
    /* The unit looked at a conditional open where it began, or ended with another conditional stack (5.49): it is replayed only where
     * the stack is cond_in, and a replay leaves cond_out. Both NULL when it did neither (a unit that does not look below the
     * conditionals it opens itself ends on the stack it began on, whatever that is). */
    bool cond_reads;
    Conds *cond_in;
    Conds *cond_out;
    /* A level-2 span (5.85): this unit stands for a run of units of a timeline far from where the author works, kept as one step
     * (Span, below) with no pieces (np is 0). src_start, line, log_start, start, history and failed are those of the run's first
     * unit; src_end, ahead_end, gives_back and ahead_tok those of its last. span_sl: the lines of the group boundaries among the
     * span's start entries as this placement found them (span->n_in_bounds of them), or NULL: those of the span itself. */
    struct Span *span;
    long *span_sl;
    /* The cells this placement of the span begins or ends at other values than the span's own (it was replayed where they were in
     * D, cells its pieces write before any reads them: SpanAdj), each once, at most SPAN_ADJ_MAX; NULL when none. It holds the token
     * lists of their values. */
    struct SpanAdj *span_adj;
    uint32_t nadj;
    /* (5.93) The loop stack the unit began on (NULL: it began at a line end), and how many of its token levels were still there, the
     * same levels, where it ended (loop_keep); whether it ended on a loop stack (the next unit's); whether it showed the context of
     * an error while it began on one, which shows the part of the lists already read: it is then replayed only where the stack is
     * the same in full (loop_same), not only alike. */
    Loop *loop;
    uint32_t loop_keep;
    bool loop_end;
    bool loop_ctx;
} Unit;

/* ---- spans (5.54, 5.85, 5.92) ----
 *
 * A span stands for a run of consecutive plain units of a timeline: what undoing all of them does and what applying all of them does,
 * each in one step, made from their placements (each piece's body and what the placement keeps: Piece.ov, nv, sl). For every cell
 * they write, the value and level it had before the first write (the placement's old value: an override where the placement has
 * one) and after the last (the placement's new value: an append's own where it has one); cells that end as they began are left out.
 * The save stack: the lowest depth any of the pieces reaches, and the entries above it where the run begins (the start entries, with
 * the lines the placements give their group boundaries) and where it ends (the end entries moved to the units' lines). The output
 * operations in order. The transcript, as what the pieces printed (their bodies' TR_ codes: a level-1 span lays out its units' own,
 * a level-2 span keeps them, `tr`), laid out where the span is applied from the columns found there, as its units replayed one by one
 * lay out theirs; the state where the run begins and ends (scalars, history, failed; the columns are where it was made), the
 * line of its first unit and the lines to the unit after it, and the line marks its pieces made with the numbers they name. The run
 * may be replayed on other lines than it was made on (5.56): its end entries and line marks move with it, as they move with each unit
 * replayed alone, unless a piece reads the line number or the lines of the save stack.
 *
 * Only plain units go into a span: units that stay in the file they began in (the root file, or a file read by \input whose levels
 * below are the units' frame), begin on a line already read, open no file, never look at the conditionals (level 1: may, and may
 * begin and end on loop stacks, 5.93, span_unit_plain), and whose pieces raise no error, are not final or tainted, print no line mark and no report of missing destinations, and write no LINE or FILE cell.
 * A span is immutable once made, and shared by the copies a reuse puts in later timelines (refs).
 *
 * Its children, the units it stands for, are in one of three places (`kids`):
 *   - SPAN_HOT: units of the timeline it is attached to (level 1, Rec.spans and Rec.tail_spans, 5.54), made the first time a rewind
 *     passes over them (span_build). It holds no holders of token lists and borrows its output operations' names, bytes and items
 *     and its input set (the bodies' reads and writes) from the units, which live as long as it is attached to them. `built` false:
 *     planned, made when the rewind reaches its last unit; `ok` false: built, but the units cannot be summarised, kept as such so
 *     that it is not tried again. Level-1 spans of the root file alone.
 *   - SPAN_NONE: dropped (level 2, made by the idle pass between builds, 5.85, rec_freeze.c): the span stands in the timeline as one
 *     unit (Unit.span) with no pieces. It holds its own values (holders, copies of the output operations, the items held) and its
 *     input set (every cell any of its pieces read with any flag or wrote, sorted, kept as delta varints), in one allocation.
 *   - SPAN_FAR: as SPAN_NONE, and its units are a record of the far store (5.92, `far`: session.c span_children_encode, written by
 *     the idle pass when it makes the span). The span holds what the record refers to and does not hold itself: one holder of each
 *     token list its units' values and entries name (`toks`), and the items, which are its own output operations' items. The boxes
 *     they name are in the record, interned again when it is read back (a box is a value by its structure). Where the
 *     span cannot be reused, or an edit falls inside it, its units are read back and take its place in the kept timeline
 *     (span_descend): they are tried one by one, as units that never left. A record that cannot be read back, or whose units do not
 *     compose into the span, breaks the store: the build goes on executing them, and the session is dropped after it (5.87).
 * Level-1 spans are never saved in a session: a rewind makes them again. */
enum { SPAN_UNITS_DEFAULT = 32, SPAN_UNITS_MAX = 4096 };   /* units in a level-1 span, unless NUTEX_SPAN_UNITS says otherwise */
enum { SPAN_HOT = 0, SPAN_FAR = 1, SPAN_NONE = 2 };
/* A line mark a span's pieces made: the number it names, from the span's first line (`absolute`: as it is, a line of another file). */
typedef struct { uint32_t id; Value value; bool absolute; } SpanMark;
typedef struct Span {
    uint32_t refs, mark;                /* mark: for rec_count_holders, which counts a span its copies share once */
    uint8_t level;                      /* 1: made by a rewind over hot units; 2: made by the idle pass, standing as one unit */
    uint8_t kids;                       /* SPAN_HOT, SPAN_FAR or SPAN_NONE */
    bool built, ok;                     /* (level 1) made, and summarised */
    bool owned;                         /* its values, entries, output operations and items are its own (level 2) */
    bool packed;                        /* the arrays and bytes below are inside this structure's own allocation (span_pack, 5.86) */
    bool uses_line;                     /* a piece reads the line number (F_USES_LINE): not replayed on other lines */
    bool save_line;                     /* a piece reads the lines of the save stack (F_SAVE_LINE): not replayed on other lines */
    /* For a replay with D non-empty (5.60): the macros the pieces read whole (READ_PROJ) before any piece writes them, each once, whose
     * bodies' control sequences are looked up where the span is tried; `pcells`: the control sequences of the bodies of those a piece
     * reads whole after a piece before it wrote them (the body that piece left), encoded as `cells` is, none of which may be in D;
     * `d_blind`: such a value is no macro, and the span is replayed only where D is empty. */
    bool d_blind;
    uint8_t *pcells;
    size_t npcells_bytes;
    uint32_t npcells;
    bool reads_files;                   /* (owned input set) a cell of it is a FILE or LINE cell */
    /* (5.93) the lowest token levels of the loop stack its first unit began on that stay through all its units (the least of their
     * Unit.loop_keep): where the first began on a loop stack the span is tried as that unit would be, reading what all its units read
     * (span_loop_fits), and it lands on the stack its last unit left (loop_land). A level-2 span's unit holds it too (Unit.loop_keep). */
    uint32_t loop_keep;
    /* (level 1, borrowed from its units, 5.49) where units of it look at the conditionals open where they begin: the stack the first of
     * them began on, which the span is replayed only on, and the one the last left, which it leaves; NULL: none looks */
    Conds *cond_in, *cond_out;
    uint32_t nunits, npieces, pages;    /* the units it stands for, their pieces and the pages they shipped */
    WriteRec *w;                        /* old_v, old_l: before the first unit; new_v, new_l: after the last */
    uint32_t nw;
    uint32_t n_in, n_out;
    uint32_t n_in_bounds;               /* the group boundaries among s_in */
    size_t low;
    SaveEntry *s_in, *s_out;            /* s_in as the placements found them; s_out relative to `line` */
    VOp *vops;                          /* in order (level 1: the bodies' own names, bytes and items) */
    uint32_t nvops;
    SpanMark *marks;
    uint32_t nmarks;
    uint32_t npmacros;
    Cell *pmacros;
    uint8_t *tr;                        /* (level 2) the transcript of its pieces, their bodies' TR_ codes in order (no line mark) */
    size_t ntr;
    Scal in, out;
    int hist_in, hist_out;
    bool failed_in, failed_out;
    int max_print_line;
    long line;                          /* the first unit's line where it was made: s_out and marks are relative to it */
    long end_lines;                     /* lines from the first unit's line to the line of the unit after the run */
    uint8_t *cells;                     /* (level 2) the input set, sorted and unique, each the difference from the one before as a varint */
    size_t ncells_bytes;
    uint32_t ncells;
    /* (level 2) for each cell of the input set, in its order, what the pieces do with it (CM_ bits): whether one writes it, and how
     * they read it before the first write (all their reads when none writes it): a cell of D does not refuse the span where each of
     * those reads holds there (span_d_test), as it does for each piece replayed alone */
    uint8_t *cmask;
    /* (SPAN_FAR) the record of its units, and the token lists (not the boxes) they name, each held once, sorted (allocations of
     * their own, outside the packed block) */
    StoreRef far;
    uint32_t *toks;
    uint32_t ntoks;
} Span;

/* A level-1 span attached to a timeline: the units [first, first + sp->nunits). */
typedef struct { size_t first; Span *sp; } SpanAt;

typedef struct { Cell cell; uint32_t used; Value ov; uint32_t ol; } DEnt;   /* used: 0 empty, 1 live, 2 deleted */
/* bucket: how many live cells fall into each of D_BUCKETS buckets (the top bits of the hash), so that the many lookups of cells that are
 * not in D (every read of every piece tested) are answered by one load. */
enum { D_BUCKET_BITS = 12, D_BUCKETS = 1 << D_BUCKET_BITS };
typedef struct { DEnt *e; size_t cap, count, tomb; uint32_t *bucket; } DSet;

typedef struct {
    long units_total, units_executed, units_replayed, units_fastfinished, units_undone;
    long openers_replayed;                  /* openers replayed, their input stack made again (5.57) */
    long par_checkpoints;                   /* checkpoints taken inside the outer paragraph (5.89) */
    long loop_checkpoints;                  /* checkpoints taken inside token-list loops (5.93) */
    long units_split, units_g_replayed, units_g_live, units_g_conflicts, split_refused, pieces_replayed;
    long units_g_fired;                      /* page phases run live that started the output routine */
    long page_runs;                          /* runs of page pieces recorded (5.66): one piece for the page phases of a unit run live */
    long passes;
    long reuse_rejected, d_peak, d_final, paranoid_checks, first_unit, files_changed;
    long line_marks_moved;                  /* line marks of the build's source that the edit moved or removed (5.27) */
    long boxes_recorded, boxes_tried, boxes_applied;    /* box records made, tested in executed units, applied (5.41) */
    /* level-1 spans (5.54): built (and of those, refused), units undone and replayed through one */
    long l1_built, l1_refused, l1_units_undone, l1_units_replayed;
    long l1_loops;                          /* (of those replayed) spans that begin or end on a loop stack (5.93) */
    /* level-2 spans (5.85): reused whole, refused (their units executed again), undone in one step, skipped by the old timeline,
     * checked (paranoid) against the units executed in their place */
    long l2_reused, l2_refused, l2_undone, l2_skipped, l2_checked;
    long l2_reused_in_files;           /* (of l2_reused: spans of a file read by \input, 5.86) */
    /* (5.92) level-2 spans whose units were read back from the far store and took their place, the units, and the time it took;
     * records that could not be read back or did not compose into their span */
    long l2_descended, l2_descended_units, l2_far_refused;
    double t_descend;
    /* spans replayed (level 1) or reused (level 2) where a cell of D is one their pieces write before they read it */
    long l1_dwritten, l2_dwritten;
    long shell_runs;                        /* shell commands run (shell.c), and the time they took */
    double t_shell;
    long shell_reused;                      /* commands of re-executed units whose earlier run was taken (shell.c, memo_find) */
    double t_total, t_locate, t_rewind, t_run, t_execute, t_reuse, t_finish, t_commit;
    double t_g_live, t_g_output;             /* inside t_reuse: page phases run live, and the output routines they ran */
    double t_lazy;                          /* the time a lazy build spent in the hook (5.84; in t_total and t_run) */
    bool cold, unchanged, committed, interrupted;
    bool source_ranged;                     /* the main file's change was located from the client's edit range (buffers.h), not by comparing it whole */
    PdfStats pdf;
} Stats;

/* A set of cells (open addressing; the key is the cell plus one). */
typedef struct { uint64_t *k; size_t cap, count; } CSet;


/* Root line → id of its line mark (open addressing; the key is the line plus one, 0 an empty slot). */
typedef struct { long *key; uint32_t *id; size_t cap, count; } LineIndex;


/* The pieces of a unit (5.18). One raw record (reads, first writes, save-stack captures, effects, transcript) is kept for the unit;
 * the running segment, a T segment or a G segment, starts where the previous one ended. A segment that ends becomes a piece (a Body)
 * at once, because the values its writes ended with are the values now. If the unit turns out to be one that is kept whole (the last
 * unit, an error), the whole unit's body is made from the raw record instead and the pieces are dropped. */
typedef struct { bool g; size_t r, w, v, log, tr, s0, m, cm, pj; Scal start; int hist0; bool failed0; } Seg;
typedef struct { bool line, saveline, hist, errors, resets, fired; } UFlags;

/* ---- box records (5.41) ----
 *
 * A box made by \hbox, \vbox or \vtop with a list of its own (begin_box, after its group began, to package, before box_end) is cut
 * out of the typesetting piece it stands in when the recorder is open outside a page piece and the box is at most BOX_CUT_DEPTH lists
 * deep: its interior is one or more pieces of its own (boxes inside it are cut too). When it ends, a record of it is kept with its unit
 * (Unit.boxes) if its pieces printed nothing, wrote no file and have no flag but those body_apply replays, no conditional that began
 * before it ended inside it, the scanner is as it was, it popped no file and no template, it read no file but the innermost one and
 * that one not to its end, and its pieces read and wrote at least BOX_KEEP_MIN cells. A box that keeps no record, with none kept or
 * applied inside it, takes its cut back (box_reopen): its pieces and the piece before it are dropped and the segment that was running
 * where it began runs on, so that small boxes do not multiply a unit's pieces. Since 5.46 the pieces at a cut are made only when they
 * are needed (cut_make), and a box that keeps no record forgets a cut that was never made (cut_merge), so that small boxes cost
 * nothing in a cold build either. The record holds the pieces (by place in the
 * unit), the first writes each logged in the raw record, the input it read (the lowest level it found and read, the levels above it
 * that it popped, how far it read each, the bytes of the file it read and where it left it) and the levels it left, and the box.
 *
 * In a warm build, inside a unit that is executed and has an old unit at its place (Rec.twin), the box with the same ordinal is tested
 * before its list is begun: the same kind of box and spec, the scanner as it was, the input stack holding what the box read, the
 * scalars and the save stack as its first piece found them, the line marks its pieces made still naming their lines, and every cell
 * its pieces read (before a piece of the box wrote it) with the value the old timeline had there: the last write of the old unit's
 * pieces before the box, else D's old value, else this timeline's value where the unit began. A piece that looked at line numbers
 * runs again when the unit moved. When everything holds, the pieces are applied (a copy of a body whose writes begin from other
 * values), their first writes and reads join the raw record, the input stack is put where the box left it, and the box is the old
 * one (nodes are immutable once shared); the unit keeps the record and those of the boxes inside it for the next build. Paranoid
 * mode applies nothing: it executes the box and compares each piece as it is made, and the box, the input and the pieces at its end,
 * with the record that would have been applied. Fault `boxread`: the reads are not tested.
 *
 * What a box record keeps of the input stack: */
enum { BOX_CUT_DEPTH = 6, BOX_STACK_MAX = 8, BOX_KEEP_MIN = 256, BOX_PEEK = 3 };

/* The slots of push_read_once: 4096 keys of the running segment. */
enum { READ_ONCE_BITS = 12, READ_ONCE_SLOTS = 1 << READ_ONCE_BITS };

/* A token level: its list (a reference; NULL for a level of at most two tokens held in `one`), its length, the place where the box
 * found it (or, for a level the box left, where it stands), how far the box read it, and a macro call's name and arguments. */
typedef struct {
    int token_type;
    NameId macro_name;
    TokList *list;
    Token one[2];
    size_t count, index, end;
    int param_count;
    size_t *arg_lengths;
    Token *args;
    uint32_t sync_col;               /* InputLevel.sync_col (a token put back keeps its column, 5.91) */
} BoxLevel;

/* The innermost file, when the box read it: where it stood (the rest of its current line, the place in the file, the line number,
 * the tokenizer's state), the bytes of the file the box read past that line, and where it left it. */
typedef struct {
    long loc, limit, line_number;   /* (line numbers count from the unit's first line when rel_lines) */
    bool rel_lines;                  /* the file is the one the unit began in */
    int state;
    size_t position;
    bool same_line;                  /* it ended on the line it began on: it read only part of the line */
    bool peek_to_limit;              /* what it may have looked at of the line reaches its end */
    size_t nrest;
    uint8_t *rest;                   /* what it may have looked at of the line from loc: to its end, or (same_line) to a few bytes
                                        after where it left it (the character that ended a control word, a ^^ form) */
    uint8_t *bytes;                  /* the file's bytes [position, end_position) */
    size_t end_position;
    long end_loc, end_limit, end_line_number;
    int end_state;
    uint8_t *end_line;               /* the buffer at the end: end_limit + 1 bytes */
} BoxFile;

/* A first write of the raw record, without its value (an applied box gives it the value the cell has then). */
typedef struct { Cell cell; bool blind, dropped; } BoxRaw;

/* Cells with a value and a level (open addressing; the key is the cell plus one). */
typedef struct { uint64_t *k; Value *v; uint32_t *l; size_t cap, count; } VMap;

/* The cells of a run of page pieces (5.66), by what the run did with them: open addressing, and an entry counts only when its `gen` is
 * the table's, so that a new run empties the table by moving `gen` on (a run of a few cells after one that fired the output routine
 * does not clear the large table that one left). RUN_WROTE keeps the value and level the cell had before the run's first write,
 * RUN_OLD those the old pieces the run stands for left. */
enum { RUN_READ = 1, RUN_WROTE = 2, RUN_OLD = 4, RUN_OLD_VALUE = 8 };
typedef struct {
    Cell *k;
    uint32_t *gen;
    uint8_t *what;
    Value *first_v, *old_v;
    uint32_t *first_l, *old_l;
    size_t cap, count;
    uint32_t g;
} RunMap;

/* A run of page pieces (5.66): the page pieces of one replayed unit that run on the live page builder, recorded as one page piece.
 * In the old unit they alternate with typesetting pieces (T G T G T G T: a paragraph's \parskip, what \everypar does, its lines);
 * those that are applied while the run is open are admitted (run_admits) only where they commute with it: they read no cell the run
 * or the old pieces it stands for wrote, write no cell the run read or wrote, leave the save stack, the scalars and the transcript
 * alone, and the run has printed nothing. The run's piece is then placed after them: the unit's pieces are T T T G. A run ends at the
 * unit's end, before a typesetting piece it does not admit, and after the output routine fires. The page builder keeps the page in
 * its copy between the calls of a run (page_defer, page.c) and stores it once, when the run ends. A run never spans units: a rewind
 * lands where a unit begins, and the state there must be the one TeX has there. */
typedef struct {
    bool open;
    bool solo;                  /* it ends after its one page piece (one that fired, or one whose old piece leaves save entries) */
    double t_start;
    Conds *before;              /* the conditional stack where it began (a page piece that looks at it sends the unit to be executed) */
    size_t save_length;         /* the save stack where it began, which it and the pieces it admits leave as it is */
    Scal scal;                  /* the scalars, the history and the transcript's length where it began */
    int history;
    size_t log_length;
    uint32_t *olds;             /* the old unit's page pieces it stands for, by number */
    uint32_t nolds, olds_cap;
    uint32_t nadmit;            /* the typesetting pieces right before its piece: those before the first old piece it ran, then those
                                   it admitted */
    uint32_t *slots;            /* for each entry of its script (Cur.script), how many of them had been applied when it was made */
    size_t slots_cap;
    RunMap map;                 /* the cells it read and wrote, those the old pieces wrote, and the page cell it keeps */
    uint64_t old_bits[16];      /* a bit for each of the last (by a hash of the cell): a piece's reads look in the map only where the
                                   cell's bit is set or the run wrote it (Region.wstamp) */
    size_t nr, nw;              /* how much of Cur.reads and Cur.wlog is in the map */
    uint32_t serial;            /* the serial of its segment (TexState.rec_serial), whose write stamps are its writes */
} PageRun;

/* The flags of a key in a record of reads (Body.reads), above every key of a value or level read (the cell shifted left by one, and
 * bit 0): a read of a meaning's kind (rec_note_kind_read), a read that is the operand of a comparison (5.38), a read of a meaning's
 * kind in skipped conditional text (rec_note_skip_read, 5.45), a read of a macro body that one call's matching read whole (5.51), a
 * read of whether a disk file exists and of its length alone, of the content cell of its path (rec_note_file_size_read, 5.60). A key
 * has at most one of them; session.c refuses any other. */
#define READ_KIND ((uint64_t)1 << 40)
#define READ_CMP ((uint64_t)1 << 41)
#define READ_SKIP ((uint64_t)1 << 42)
#define READ_PROJ ((uint64_t)1 << 43)
#define READ_FSIZE ((uint64_t)1 << 44)
#define READ_FLAGS (READ_KIND | READ_CMP | READ_SKIP | READ_PROJ | READ_FSIZE)

/* Whether a body's transcript can be laid out (record.c; a loaded session's are checked with it, session.c). */
bool rec_transcript_well_formed(const uint8_t *tr, size_t n);
bool rec_transcript_lay(const TexState *s, StrBuf *out, int *file_off, int *term_off, const uint8_t *tr, size_t n);
bool span_tr_has_mark(const uint8_t *tr, size_t n);
void span_adj_release(TexState *s, const struct SpanAdj *adj, uint32_t nadj);
void span_adj_count(TexState *s, const struct SpanAdj *adj, uint32_t nadj, uint32_t *seen);
Value rec_fold(Rec *R, const Body *b, uint32_t w_index, Value from);

/* For the tests of box records in the unit being executed (5.41), kept up to date as it runs: what the old unit's pieces before
 * `np` wrote (the last value of each cell), and the first entry of each cell among the raw record's first `nw` writes. */
typedef struct { VMap prefix, start; uint32_t np; size_t nw; } BoxOld;

/* The line the innermost file stands on, where a box begins: counted from the unit's first line when the file is the one the unit
 * began in (`rel`), else as it is (0 when no file is open). A box that reads only token lists still depends on it: a group opened
 * inside it keeps the line (its save entry), and so do \inputlineno and a paragraph's first line. Lines added in the unit above the
 * box move it without changing anything the box reads (roadmap 5.42). */
typedef struct { bool rel; long line; } BoxLine;

typedef struct {
    uint32_t ordinal;                /* the how-manieth box cut out of its unit */
    uint32_t inner;                  /* boxes cut out inside it (ordinals ordinal + 1 .. ordinal + inner) */
    uint32_t piece0, npieces;        /* its pieces in the unit */
    uint32_t *raw_start;             /* npieces + 1 offsets into raw */
    BoxRaw *raw;
    int group;
    long spec_code, dimen;
    size_t above;                    /* levels it found there and read: the lowest one read (orig[0]) and those popped above it */
    BoxLevel *orig;
    bool file;                       /* orig[0] is the innermost file (bf), not a token level */
    BoxFile bf;
    BoxLevel *left;                  /* the levels it left above them, bottom first */
    size_t nleft;
    Node *box;
    BoxLine at;                      /* the line of the innermost file where it began (box_line_here) */
    uint32_t sync_cs_at;             /* TexState.sync_cs_at where it began: the column of what macros make in it (5.91) */
    uint32_t end_cs_at;              /* TexState.sync_cs_at where it ended, put back when it is applied */
} BoxMemo;

typedef struct BoxSet { uint32_t refs; BoxMemo *m; uint32_t n, cap; } BoxSet;

/* A box being recorded: where it began. */
typedef struct {
    size_t nest_len;                 /* the nest's length inside the box */
    size_t depth, low;               /* the input stack's depth at the start; the levels found there that are still there */
    size_t *index;                   /* the place of every token level found there (depth entries) */
    long file_slot;                  /* the innermost file level, or -1 */
    long f_loc, f_limit, f_line_number;
    int f_state;
    size_t f_position;
    uint8_t *f_rest;
    size_t pop0;                     /* its first entry of Cur.popped */
    uint32_t piece0;
    size_t cond_length, saved_cond_low;
    unsigned long cond_read_count;   /* TexState.cond_read_count where it began (5.49) */
    int if_limit, cur_if;
    long if_line;
    int group;
    long spec_code, dimen;
    uint32_t ordinal;
    bool ok;
    const BoxMemo *expect;           /* paranoid mode: the record that would have been applied */
    /* The segment that was running where the box began (its start, its flags and history floor, and whether it became a piece): a box
     * that leaves no record takes its cut back (box_reopen), so that small boxes do not multiply a unit's pieces. */
    Seg pre_seg;
    UFlags pre_f;
    int pre_floor;
    bool pre_made;
    /* What box_reopen needs to go on with that segment's save-only reads (5.45): its serial (the stamps of the cells it read and
     * wrote), the serial era it was in, its save-only reads still pending, and where the box's writes begin in Cur.wlog. */
    uint32_t pre_serial, pre_era;
    SaveOnly *pre_sonly;
    size_t pre_nsonly, box_w0;
    bool pinned;                     /* a record was kept or applied inside it: its pieces stay as they are */
    BoxLine at;                      /* the line of the innermost file where it began */
    uint32_t sync_cs_at;             /* TexState.sync_cs_at where it began (5.91) */
    /* A cut not made yet (5.46): the segment that was running where the box began did not become a piece there. `pre` holds what of
     * that piece was made from the state there (piece_head), `cut` is the segment that began there; the rest of the piece is made
     * from the raw record when the cut is made (cut_make), or the cut is forgotten when the box keeps no record (cut_merge). Until
     * then piece0 and pre_made mean nothing. */
    bool virt;
    Body *pre;
    Seg cut;
    Body *shadow;                    /* paranoid mode: the reads and writes of the piece made at the cut, compared when it is made */
} BoxMark;

/* A level that a box being recorded found there, as it was popped: content from the start of the list, and for which boxes (bits of
 * the marks' positions) it was one they found there. */
typedef struct { BoxLevel lv; size_t slot; bool file; uint32_t mask; } BoxPopped;

typedef struct {
    bool open;
    bool in_g, had_g, gonly;
    Seg seg;                     /* the running segment */
    UFlags segf; int segfloor;   /* what it looked at, when it has ended */
    UFlags uf; int ufloor;       /* the same for the whole unit (the segments that have ended) */
    Body **pieces; size_t npieces, piececap;
    Node **script; long *sline; size_t nscript, scriptcap;      /* the script of the running G segment */
    uint64_t *reads; size_t nreads, rcap;
    /* Reads noted at most once in a segment that no stamp keeps from repeating (kind reads and level reads): for each slot, a key and
     * where it was pushed (push_read_once). A slot is trusted only while `reads` still holds that key there, in the running segment. */
    uint64_t once_key[READ_ONCE_SLOTS];
    size_t once_pos[READ_ONCE_SLOTS];
    LogOld *wlog; size_t nw, wcap;
    SaveOnly *sonly; size_t nsonly, sonlycap;                   /* the running segment's save-only reads whose save entry or group is still
                                                                   there, by save index (equal ones in the order they came) */
    SaveEntry *cap; size_t ncap, capcap;                        /* save entries popped from below the unit's start (the whole unit) */
    size_t low;
    SaveEntry *scap; size_t nscap, scapcap;                     /* the same for the running segment */
    size_t slow;
    size_t s0, log_start, src_start;
    long line;
    long unit_line;              /* the first line of the unit the record belongs to (for a page piece run alone, the unit it is part of) */
    Frame *frame;                /* the frame the unit began in (a reference of its own; NULL: the root file alone) */
    Loop *loop;                  /* the loop stack it began on (5.93; a reference of its own; NULL: a line end) */
    bool loop_ctx;               /* it showed the context of an error while it began on a loop stack (Unit.loop_ctx) */
    uint32_t loop_keep;          /* where it ends on a loop stack: Unit.loop_keep, set by the checkpoint before the unit ends */
    Conds *conds;                /* the conditional stack it began on (a reference of its own; 5.49) */
    size_t anchor;               /* the file level the unit began on: its index on the input stack and its serial */
    uint32_t anchor_serial;
    bool fresh;                  /* it began before the first line of a file just opened (Unit.fresh) */
    long fresh_limit;
    uint8_t fresh_char;
    size_t ahead_end;            /* the end of the bytes of a line read ahead and given back (Unit.ahead_end; 0: none), */
    size_t back_at;              /* where the last line given back begins (Unit.gives_back when the unit ends there); 0: none, */
    uint32_t ahead_serial;       /* the file both are places in (InputLevel.serial), */
    Token ahead_tok;             /* and the token given back there (Unit.ahead_tok) */
    /* The lines of file levels the context of an error showed in this unit (rec_line_shown, 5.74): the level (InputLevel.birth) and
     * the end of the line it held, up to SHOWN_MAX of them; past that, every line counts as shown (shown_overflow). */
    uint32_t nshown;
    bool shown_overflow;
    uint64_t shown_birth[SHOWN_MAX];
    size_t shown_position[SHOWN_MAX];
    uint64_t births0;            /* TexState.level_births where it began: the levels pushed later are its own (Unit.opens) */
    Scal start;
    int history;
    bool failed;
    VOp *vops; size_t nv, vcap;
    uint8_t *tr; size_t ntr, trcap;      /* what the unit printed (TR_ codes), from its start */
    int tr_dest;                         /* the destination of the characters that follow in tr (-1: not said yet in this segment) */
    LineMade *made; size_t nmade, madecap;   /* the line marks the unit made, from its start (5.27) */
    CmpRec *cmps; size_t ncmp, cmpcap;       /* the comparisons whose operands it reads as READ_CMP keys, from its start (5.38) */
    ProjRec *projs; size_t nproj, projcap;   /* the macro bodies read whole by one call's matching (READ_PROJ keys), from its start, */
    Token *ptok; size_t nptok, ptokcap;      /* and the pool of their tokens (5.51) */
    bool has_dreport;                        /* the unit printed the end of the job's destination warnings: Body.dreport, for its next body */
    uint8_t *dreport; size_t ndreport, dreportcap;
    /* box records (5.41): the boxes being recorded, the levels they found there that have been popped, the records made so far */
    BoxMark marks[BOX_STACK_MAX];
    uint32_t nmarks;
    BoxPopped *popped; size_t npopped, poppedcap;
    BoxSet *boxes;
    uint32_t box_ordinal;
    bool had_box;
    size_t *pw0, *pw1; size_t pwcap;       /* for each piece made so far: the part of wlog its segment logged */
    BoxOld bold;
    /* paranoid mode: the pieces of the old unit compared with the pieces of this one as they are made */
    bool para_alive, para_ok;
    uint32_t para_idx;
    CSet para_seen;
} Cur;


/* The sizes of the append-only tables of a state fresh from the format (5.44): a saved session holds what came after them. */
typedef struct { size_t names, glue, blobs, vchains, fonts, fid, fcs, hyph, ident; } BaseCounts;

/* A set of the keys of reads (Body.reads) kept as bits (5.68), from which they come out in order without a sort: a key is a plane
 * (its flag above bit 40 and the cell's region) and a slot in it (the cell's index shifted by one, and the level bit), and a plane is
 * three levels of bits: one per slot (l0), one per word of l0 that is not zero (l1) and one per word of l1 that is not zero (l2).
 * Empty between uses: taking the keys out clears what they set. */
enum { KEY_SLOT_BITS = 25, KEY_PLANES = 1 << 13 };
typedef struct {
    uint64_t *l0, *l1, *l2;
    size_t nl0;                 /* words of l0, a power of two (l1 and l2 hold one bit for each word of the level below) */
    bool touched;               /* a key has been put in it since it was last emptied */
} KeyPlane;
typedef struct {
    KeyPlane *planes;           /* KEY_PLANES of them, made at the first use */
    uint16_t *touched;          /* the planes with a key, in the order they got their first */
    size_t ntouched;
} KeyBits;

typedef struct BibState BibState;
typedef struct IdxState IdxState;

/* A body's reads live in a ReadArr (5.78): `keys` is what Body.reads points at. Bodies with the same reads share one array: a made
 * array is pooled (rec_reads_pool) by its keys, compared in full, and counted by the bodies that hold it. Two bodies in three of a
 * long document read what another one read, word for word. Immutable once pooled. `room`: the keys it has room for. */
typedef struct ReadArr {
    uint32_t refs;
    uint32_t n;
    uint32_t room;
    bool pooled;
    uint64_t hash;
    uint64_t keys[];
} ReadArr;
/* The pool: open addressing with linear probing over the arrays' hashes, at most half full; removal shifts back. */
typedef struct { ReadArr **slot; size_t cap, count; } ReadPool;

struct Rec {
    CoreConfig cfg;
    char *input, *log_path, *jobname, *output_dir;
    bool paranoid, check_refs;
    /* NUTEX_COMMIT_FAILED: a build that fails is committed as a good one is, its files written as pdfTeX writes them (the PDF, the
     * log, a partial .aux), for the tests that compare a document with errors with the oracle; never set otherwise (build_failed) */
    bool commit_failed;
    TexState *s;
    size_t header_len;
    /* committed */
    uint8_t *source; size_t source_len;
    uint64_t source_version;        /* the version of the client's buffer (buffers.h) that `source` is, or 0: read from disk, or loaded */
    Unit *units; size_t nunits, ucap;
    /* the units of the timeline that kept builds replaced since the last reply, freed after it (5.64): records like those of the
     * timeline, which no build reads; session_free_replaced frees them */
    Unit *replaced; size_t nreplaced, replaced_cap;
    Value *fcommit; size_t nfcommit;
    bool outputs_changed;       /* the last pass wrote a file that differs from what the build saw before it: another pass (session_build_settled) */
    bool disk_current;          /* the files the build sees (the disk, and what the build in progress staged: stage.h) are the kept
                                 * timeline's: not after a pass that was abandoned, nor after a failed build of a pass that was kept */
    int committed_history, committed_status;
    bool bib_failed;            /* BibTeX or Biber failed after the last pass of the build in progress, whose status says so only when the
                                 * pass had no error: under --draft such a build fails (rec_build.c, build_failed) */
    char *transcript;           /* the transcript of the last build: LOG for one that ended well, LOG.failed for one that failed, or for
                                 * a build that found nothing changed, disk_transcript (NULL: stdout, nowhere, or the build wrote none:
                                 * interrupted) */
    char *disk_transcript;      /* where the last build that ended well put its transcript (NULL: stdout or nowhere) */
    char **written; size_t nwritten;    /* the files the last build that ended well left beside its PDF: those its last pass wrote, and
                                         * those it kept because each pass after the one that wrote them read them (write_outputs) */
    /* (--stats, one-shot builds) the files that were there when the build in progress began and that every pass of it read and none wrote
     * (write_outputs, inputs_follow): those of them a build that knew them as its own would keep. A one-shot build in a new directory,
     * started from files put there first, so says which of them a served build keeps (the fuzzers' cold runs). */
    char **kept_inputs; size_t nkept_inputs;
    /* the outputs of the build in progress (stage.h), committed when it ends well (build_end) */
    struct {
        bool on;                /* a pass of the build has written its outputs (write_outputs) */
        uint8_t *log;           /* the transcript of that pass (a copy of the log buffer) */
        size_t log_length;
        char **written;         /* the files it left beside its PDF: written by it, or kept because it read them (write_outputs) */
        size_t nwritten;
        bool kept;              /* a pass of the build was kept: the timeline is not the last good build's */
        bool disk_current;      /* disk_current when the build began: what is on disk then */
        bool pdf_ship;          /* that pass shipped pages and its PDF can be written (no fatal error of the PDF writer, which ends the
                                 * pass: pdf_output_failed, decided when the pass ends) */
        bool pdf_written;       /* (commit_failed) the pass stopped by a fatal error wrote its PDF, from its own state, as pdfTeX does */
    } out;
    BibState *bib;              /* BibTeX's last run in this session (bibbuild.c, 5.72): its inputs and outputs, to skip a run that would
                                 * make the same files */
    IdxState *idx;              /* nuindex's last runs in this session (idxbuild.c): their inputs and outputs, to skip a run that
                                 * would make the same files */
    /* the build in progress */
    uint8_t *newsrc;
    bool warm;
    size_t k, j;
    size_t old_suffix_start, new_suffix_start;
    SrcBlock *blocks; size_t nblocks, bcap;     /* the parts of the root file the edit left alone, the common suffix last */
    Unit *ntail; size_t nn, ncap;
    DSet d;
    struct { Cell cell; size_t until; } *fexp; size_t nfexp;    /* FILE cells in D, and the last old unit that reads each */
    SaveEntry *shadow; size_t nshadow, shcap, eqp;
    bool finished;
    long para_j;
    double deadline;                 /* build timeout: absolute time in ms (0: none) */
    long timeout_ms;
    bool interrupt_input, interrupted;
    bool wants_unicode;             /* the last build was abandoned because an 8-bit build opened a Unicode package (session_wants_unicode) */
    bool stopped;                    /* the build in progress jumped out (a fatal error or an interruption): it is abandoned (5.21) */
    /* A fatal error jumped out of a page piece run alone, after it printed a context it could not show (the hundredth error in an
     * output routine): the build is abandoned without writing anything and made again with no page piece run alone. */
    bool redo_without_live_pages, no_live_pages;
    const CSet *d_exempt;            /* paranoid: cells the pieces of the unit being executed wrote so far: not read from D by the test of the next piece */
    MatchBuf proj_in, proj_args;     /* scratch of the matching that tests a READ_PROJ key, and of the one that checks a new record (5.51) */
    uint32_t piece_k;                /* the piece of the old unit that a replay is about to test */
    struct DJ { Cell cell; bool had; Value ov; uint32_t ol; } *dj; size_t ndj, djcap; bool dj_on;   /* journal of changes to D while a unit is replayed, to take them back */
    uint32_t mark_tick;
    /* line marks (5.27): the id of each root line a mark was made for, in the source being built; ids handed out so far (ids start
     * at 1); ids whose line was gone when a build was kept, to be handed out again; the LINE cells of the kept build */
    LineIndex lines;
    uint32_t nline_ids;
    uint32_t *line_file; size_t line_file_cap;     /* id → the file (fnames) of the line it names; set when the id is handed out */
    uint32_t sync_fname;                            /* rec_sync_id: the file (fnames) of the last line it was asked for (5.90) */
    /* checkpoints inside included files (5.31): the names of files levels were read from (append-only; 0 is the root file), the frame of
     * the input stack as it is now (and the serial of its top file), and the files on disk that changed since the kept build */
    char **fnames; size_t nfnames, fnames_cap;
    Frame *live;
    Conds *live_conds;               /* the conditional stack at the last checkpoint (5.49; NULL: none taken yet in this build) */
    uint32_t live_serial;
    bool live_ok;                    /* the levels below the top file can be a frame (no \read line, no \scantokens text) */
    /* (5.93) the loop stack where the build is, at a checkpoint (NULL: a line end): the one the checkpoint took, or after a replay the
     * one it landed on; and the last answer of loop_order: at checkpoint loop_serial, old unit loop_hit is alike the build's stack */
    Loop *live_loop;
    uint64_t loop_serial;
    bool loop_hit_valid;
    uint64_t loop_hit_serial;
    size_t loop_hit;
    struct FileMap *fmaps; size_t nfmaps, fmaps_cap;
    SrcBlock same_block;             /* the map of a file that did not change */
    CSet locate_reads_seen;
    uint32_t *line_free; size_t nline_free, line_free_cap;
    Value *line_commit; size_t nline_commit;
    Cur cur;
    /* Segment serials (5.45): the highest one handed out, so that a segment that goes on after a box's cut is taken back can have its
     * own serial again without a later segment getting one that stamps already hold; the era counts the times the serials wrapped
     * around (every stamp cleared). */
    uint32_t serial_top, serial_era;
    long twin;                       /* the old unit at the place of the unit being executed (5.41), or -1 */
    /* the last answer of sibling_order (rec_build.c): old unit sib_j against the top file of the live frame whose serial is
     * sib_serial; valid within one build (serials restart at every build, build_reset) */
    /* the last answer of loop_deeper_order (rec_build.c, 5.93): old loop unit deep_j against the file deep_next read at level
     * deep_i + 1 from the place it began at (deep_loop: its loop stack, which no other unit has: a level-2 span read back moves the
     * indexes); reset with sib_valid */
    bool deep_valid;
    size_t deep_j;
    const Loop *deep_loop;
    uint32_t deep_i, deep_next;
    int deep_order;
    bool sib_valid;
    size_t sib_j;
    uint32_t sib_serial;
    int sib_order;
    Stats st;
    /* saved sessions (5.44, session.c): a build was kept since the session was loaded or last saved; the process writing the last
     * save in the background (0: none) */
    bool session_dirty;
    long save_child;
    bool session_loaded;             /* the session was loaded from its file when the process began (stats) */
    double session_load_ms;
    /* the repack (5.87, session.c): between builds, once the freeze pass is done, the state is encoded as a session by a child process
     * into an unlinked file and loaded back in place of the live one, which malloc's freed pages had spread out */
    struct {
        long child;                  /* the process encoding it (0: none) */
        int fd;                      /* the file it writes (valid while `open`) */
        bool open;
        uint64_t serial, epoch;      /* Rec.timeline_serial and store_epoch() when it began: the load needs both unchanged */
        size_t rss_after;            /* bytes resident after the last repack loaded and the quiet work after it (0: none yet) */
        bool measure_owed;           /* a repack was loaded: rss_after is taken once the quiet work after it is done */
        long count, discarded;       /* repacks loaded; begun and not loaded (the timeline or the store moved on, a build began) */
        double ms_load;              /* the last load, the state let go of included */
    } rp;
    BaseCounts base;                 /* the counts of the tables after the format was loaded (rec_base_counts) */
    /* level-1 spans (5.54): those of the kept timeline (by first unit, disjoint), those the build in progress replayed (their first
     * unit in ntail), the units one is made of (NUTEX_SPAN_UNITS), NUTEX_CHECK_SPANS (every level-1 span replayed is compared with
     * its units replayed one by one) */
    SpanAt *spans; size_t nspans;
    SpanAt *tail_spans; size_t ntail_spans, tail_spans_cap;
    uint32_t span_units;
    bool check_spans;
    PageRun prun;                    /* the run of page pieces of the unit being replayed (5.66) */
    bool no_page_runs;               /* every page piece run alone is its own run (NUTEX_CHECK_PAGE_RUNS, for the comparison) */
    struct RunView *run_held;        /* NUTEX_CHECK_PAGE_RUNS: the state the unit replayed piece by piece left, while it is replayed
                                        with runs (its values are holders, rec_count_holders) */
    Unit *run_pieces_held;           /* and the pieces of that replay, kept for the comparison of their reads */
    bool check_page_runs;            /* NUTEX_CHECK_PAGE_RUNS: every unit replayed with runs is compared with it replayed without */
    /* the scratch map of the composition of a span: allocated for span_map_cap entries, of which the first span_map_used are in use
     * (a power of two) */
    uint64_t *span_key; uint32_t *span_slot; size_t span_map_cap, span_map_used;
    /* the reads of a piece put in order (body_reads), and the cells of its first writes (writes_first) (5.68): empty between uses */
    KeyBits ksort, kseen;
    Cell *dcells; size_t dcells_cap;     /* scratch of span_d_test: the cells of D (5.68) */
    ReadPool rpool;                      /* the bodies' read arrays, shared by content (5.78) */
    size_t trim_owed;                    /* bodies freed since malloc's free pages were last given back (heap_give_back, 5.78) */
    /* Between builds the state is the kept timeline's at its end, unless `positioned`: an abandoned warm build (5.21, 5.84) undid its
     * own units and left the state where old unit at_k begins. The next build goes from there to the unit it begins at (forward by
     * applying, back by undoing), and anything that needs the end (a saved session, an unchanged build writing its files again)
     * applies the rest first (rec_state_to_end). kept_pages: the pages of the kept timeline, when the state is not at its end. */
    bool positioned;
    size_t at_k;
    long kept_pages;
    /* level-2 spans (5.85, rec_freeze.c): the configuration (NUTEX_FREEZE_WINDOW, _PAGES, _EAGER), the page the last warm build
     * began executing on, and the pass that freezes the kept timeline between builds a slice at a time, from its end back: the
     * timeline it was planned for (`serial`, Rec.timeline_serial when planned), the units not looked at yet (those before `cursor`),
     * and the pages shipped before each unit. Process state between builds, never an input of a unit and never saved. */
    struct {
        bool on;
        bool eager;                     /* freeze everything at once after every kept build (tests, the fuzzer) */
        long window;                    /* pages kept hot on each side of the last edit and of the pages shown */
        long spacing;                   /* pages a level-2 span holds, at least */
        long edit_page;                 /* the page the last warm build began executing on (0: none, a cold build) */
        uint64_t serial;
        bool planned;
        size_t cursor;
        long *pages;                    /* pages[i]: pages shipped before unit i (nunits + 1 of them) */
        size_t pages_cap;
        long view_first, view_last;     /* the pages shown when the pass was planned */
        double ms;                      /* time spent freezing (statistics) */
        long segments;                  /* segments made (statistics) */
        long in_files;                  /* segments made of units of a file read by \input (statistics) */
        long from_l1;                   /* segments composed with level-1 spans as steps (statistics, 5.92) */
        long far_written;               /* segments whose units were written to the far store, and the bytes (statistics, 5.92) */
        uint64_t far_bytes;
        StoreRef last_far;              /* the record of the last span written (the fault spanfar) */
        bool census_owed;               /* NUTEX_MEMSTATS: the census is printed when the pass planned last is done */
        /* After a build or a pass that freed much (malloc's free pages given back, rec_heap_give_back), the pass gives back the room
         * the timeline's arrays no longer use and the pages of the cell arrays that hold nothing (5.86), a slice at a time: the region,
         * the array of it and the element it goes on from. */
        bool give_owed;
        int give_region, give_array;
        size_t give_at;
        size_t far_at;                  /* the far pass (5.87): the index of the document's item list it goes on from */
    } fz;
    uint64_t timeline_serial;           /* moves on whenever the kept timeline changes (a build is kept, a session loaded, a freeze) */
    long para_span;                     /* paranoid mode: the span unit whose reuse is checked against the units executed in its place */
    struct SpanCheck *span_check;
    /* lazy reflow (5.84, rec_build.c lazy_point): the first pass of a warm build pauses at the first unit boundary after the page
     * `target` was shipped, and the hook (the serve loop's) answers the client there; from then on the build watches for input at its
     * unit boundaries until it ends. Process state of the build in progress, never saved and never an input of a unit. */
    struct {
        LazyHook hook;
        void *context;
        long target;                    /* pages shipped at which the first pass pauses (0: it does not) */
        bool later_pass;                /* session_build_settled runs a pass after the first: no pause */
        bool settled;                   /* session_build_settled runs the build: a pass that wrote a changed file is followed by
                                         * another, and the first may pause at its end (lazy_end_point) */
        bool paused;                    /* the build in progress paused: it hands waiting input to the hook at its unit boundaries */
        bool input_seen;                /* rec_poll found input waiting inside a unit: the next boundary hands it to the hook */
        bool discarded;                 /* the hook discarded the build in progress (it is abandoned, 5.21) */
        double last_poll;               /* when the boundaries last looked at the input (ms) */
    } lazy;
};

/* record.c, for session.c */
bool rec_fault_session_reads(void);
void rec_shadow_drop(Rec *R);
void rec_units_free(Rec *R, Unit *u, size_t n);
Frame *rec_frame_retain(Frame *f);
void rec_frame_release(Frame *f);
void rec_conds_release(Conds *c);
BoxSet *rec_boxset_retain(BoxSet *b);
void rec_boxset_release(BoxSet *b);
void rec_body_release(Rec *R, Body *b);
void rec_state_attach(Rec *R);
TexState *rec_format_state(const Rec *R);
void rec_lines_loaded(Rec *R);
/* (rec_build.c) The session lets go of its timeline and state (the far store's broken, or a repack, 5.87). */
void rec_let_go(Rec *R);
/* session.c */
void rec_base_counts(Rec *R);
/* The list of the files the last build wrote (R->written) into the cache directory, for a later process (session_outputs_adopt). */
void session_outputs_record(Rec *R);
/* The other arrays of a body (writes, save entries, transcript, file operations, line marks, comparisons; 5.78): an empty one is
 * rec_no_elements, shared and never written or freed, so that the bodies that have none (most have no line mark, comparison, file
 * operation or transcript) take no allocation of malloc's smallest size for each. body_array_free frees any other. */
extern uint64_t rec_no_elements[1];
static inline void *body_array(size_t n, size_t size) {
    if (n == 0) {
        return rec_no_elements;
    }
    return rheap_alloc(n * size);
}
static inline void *body_array_zeroed(size_t n, size_t size) {
    if (n == 0) {
        return rec_no_elements;
    }
    return rheap_zalloc(n * size);
}
static inline void body_array_free(void *p) {
    if (p != (void *)rec_no_elements) {
        rheap_free(p);
    }
}

/* record.c: the read arrays of bodies (5.78). rec_reads_alloc: a new array with room for n keys, held once, not pooled (its keys are
 * filled in, then it is pooled); rec_reads_pool: b->reads, from rec_reads_alloc and holding b->nreads keys, is replaced by the pooled
 * array with the same keys (its own, if none); rec_reads_retain, rec_reads_release: holders of an array (the last frees it). */
uint64_t *rec_reads_alloc(size_t n);
void rec_reads_pool(Rec *R, Body *b);
uint64_t *rec_reads_retain(uint64_t *keys);
void rec_reads_release(Rec *R, uint64_t *keys);
/* rec_mem.c: the memory census (NUTEX_MEMSTATS=1, 5.78) */
void rec_memory_census(const Rec *R, FILE *out, const char *tag);


/* ---- shared by the files of the recorder (record.c, rec_*.c; roadmap 5.70) ---- */

/* NUTEX_FAULT=name[,name...] breaks one part of the tracking on purpose, so that the fuzzer and
 * paranoid mode can be shown to notice (tests/test_core.py, docs/tex-core-roadmap.md appendix A). Test aid only. */
enum { FAULT_READS = 1, FAULT_LEVELREADS = 2, FAULT_SAVEREAD = 4, FAULT_DLIVE = 8, FAULT_DSKIP = 16,
       FAULT_LINES = 64, FAULT_COLS = 128, FAULT_SSTART = 256, FAULT_ALIGN = 1024, FAULT_HOLDERS = 2048, FAULT_GORDER = 4096, FAULT_GPAGEREAD = 8192, FAULT_GTOUCH = 16384, FAULT_GSTATE = 32768,
       FAULT_ERRCOUNT = 65536, FAULT_VAPPEND = 131072, FAULT_LINEMARK = 262144, FAULT_SAVEONLY = 524288,
       FAULT_KINDREAD = 1048576, FAULT_ASSIGNTEST = 2097152, FAULT_NAMEFETCH = 4194304, FAULT_DESTSEEN = 8388608,
       FAULT_DESTREPORT = 16777216, FAULT_OBJFOLD = 33554432, FAULT_CMPREAD = 67108864, FAULT_BOXREAD = 134217728,
       FAULT_ONCESTALE = 268435456, FAULT_BOXLINE = 536870912, FAULT_LINKPEND = 1073741824 };

#define FAULT_SESSIONREAD ((uint64_t)1 << 31)   /* a loaded session's bodies keep half their reads (session.c, 5.44) */
#define FAULT_SONLYBOX ((uint64_t)1 << 32)
#define FAULT_SKIPREAD ((uint64_t)1 << 33)
#define FAULT_ANNOTPEND ((uint64_t)1 << 34)
#define FAULT_PRINTMARK ((uint64_t)1 << 35)
#define FAULT_CONDFRAME ((uint64_t)1 << 36)     /* the conditional stack a unit looked at is not compared (5.49) */
#define FAULT_PROJARGS ((uint64_t)1 << 37)
#define FAULT_PROJIFX ((uint64_t)1 << 38)
/* spans (5.54, 5.85): the undo of a span leaves one cell at its new value: the wrong checkpoint restored (spanold), or every cell at its
 * new level (spanlevel), or pushes one entry of the save stack fewer (spansave); a span replayed leaves out its last output operation
 * (spanitem), or lays out its transcript from the columns it began at where it was made, not from those it finds (spancols) */
#define FAULT_SPANOLD ((uint64_t)1 << 39)
#define FAULT_SPANLEVEL ((uint64_t)1 << 40)
#define FAULT_SPANSAVE ((uint64_t)1 << 41)
#define FAULT_SPANITEM ((uint64_t)1 << 42)
#define FAULT_SPANCOLS ((uint64_t)1 << 43)
#define FAULT_PAGEKEEP ((uint64_t)1 << 44)    /* the page builder takes the copy of the page it kept whatever the page cell holds (5.55) */
/* a span replayed on other lines than its units' (5.56) is applied as if it had not moved: its units, the input's line, its end entries
 * and line marks keep the old lines (spanshift) */
#define FAULT_SPANSHIFT ((uint64_t)1 << 45)
#define FAULT_OPENLINE ((uint64_t)1 << 46)      /* a replayed opener does not put back the rest of the line it opened its file from (5.53) */
/* a level-1 span tried with D non-empty (5.60) leaves the reads of values of its last unit out of the cells it tests against D
 * (spandread) */
#define FAULT_SPANDREAD ((uint64_t)1 << 47)
/* a segment that takes the first token from a disk file it opened with \input keeps only the read of the file's length (fileread,
 * 5.60) */
#define FAULT_FILEREAD ((uint64_t)1 << 48)
/* a READ_FSIZE key passes in D whatever the length (filesize, 5.60) */
#define FAULT_FILESIZE ((uint64_t)1 << 49)
/* an opener is replayed whatever the first line of the file it opens, when only the file's length is the same (openfirst, 5.60) */
#define FAULT_OPENFIRST ((uint64_t)1 << 50)
/* the search for the old units that read a file that changed (5.65) passes over a body whose only reads of files are of their lengths
 * (READ_FSIZE), such as an \input (fsizescan) */
#define FAULT_FSIZESCAN ((uint64_t)1 << 51)
/* a run of page pieces (5.66) admits a typesetting piece whatever it reads (pagerun) */
#define FAULT_PAGERUN ((uint64_t)1 << 52)
/* a run's piece placed after typesetting pieces is run again after them unchecked (pagereorder) */
#define FAULT_PAGEREORDER ((uint64_t)1 << 53)
/* the reads of a piece put in order through bits (5.68) lose one key of each region (keybits) */
#define FAULT_KEYBITS ((uint64_t)1 << 54)
/* the first writes of a piece found through bits (5.68) leave one cell marked, so that a later piece loses its write of it (seenwrite) */
#define FAULT_SEENWRITE ((uint64_t)1 << 55)
/* the filter of a body's cells (5.68) holds none of them (dfilter) */
#define FAULT_DFILTER ((uint64_t)1 << 56)
/* a line given back keeps as read ahead the bytes before the token it gave back alone, not the token (peekshort, 5.74) */
#define FAULT_PEEKSHORT ((uint64_t)1 << 57)
#define FAULT_LINESEEN ((uint64_t)1 << 58)
/* the client's edit range (5.82) claims one byte more of the main file's start unchanged than it is (editrange) */
#define FAULT_EDITRANGE ((uint64_t)1 << 59)
/* a paused build that is discarded (5.84) leaves its last unit's writes in the state (lazyundo) */
#define FAULT_LAZYUNDO ((uint64_t)1 << 60)
/* a paused build writes its transcript where the last complete build's is (lazywrite) */
#define FAULT_LAZYWRITE ((uint64_t)1 << 61)
/* a level-2 span reused although a cell of its input set is in D (spaninput, 5.85) */
#define FAULT_SPANINPUT ((uint64_t)1 << 62)
/* a level-2 span of a file read by \input (5.86) is made without its frame, as if its units began in the root file: the search for the
 * edit takes its place in its file for a place in the root file (spanframe; bit 5 had no fault) */
#define FAULT_SPANFRAME ((uint64_t)1 << 5)
/* a warm build that begins inside the outer paragraph (5.89) puts \prevgraf back one more than it was (dispgraf; bit 9 had no fault) */
#define FAULT_DISPGRAF ((uint64_t)1 << 9)
#define FAULT(bit) (fault_mask & (bit))
/* The second word of faults (the first is full). The line id a unit takes for cursor sync (5.90) is noted as made for its absolute line
 * and not relative to the unit's first line: every unit below a line added above runs again (syncabs). */
#define FAULT2_SYNCABS ((uint64_t)1 << 0)
/* A saved session leaves out the columns of the boxes and the glyph codes of the pages (5.91): a restart answers lines only (colsave). */
#define FAULT2_COLSAVE ((uint64_t)1 << 1)
/* A build that finds nothing changed and writes nothing names no transcript, so it answers `diags none`: after a discarded paused build
 * (5.84) the client keeps the discarded build's partial diagnostics (keptdiags). */
#define FAULT2_KEPTDIAGS ((uint64_t)1 << 2)
/* A box record is applied where the column of the control sequence that makes it is another (5.91): its glyphs' columns are stale
 * (boxcol). */
#define FAULT2_BOXCOL ((uint64_t)1 << 3)
/* A level-2 span composed from level-1 spans (5.92) leaves out the first write of the first of them (spancompose): paranoid mode's
 * comparison with the span composed from the units' pieces notices. */
#define FAULT2_SPANCOMPOSE ((uint64_t)1 << 4)
/* The units of a level-2 span written to the far store (5.92) are not the span's: a write of a piece of the last unit holds another
 * level (spanchild). Their composition when they are read back must notice. */
#define FAULT2_SPANCHILD ((uint64_t)1 << 5)
/* A level-2 span's record in the far store is the one of the span made before it (spanfar): an intact record of other units. Their
 * composition when they are read back must notice. */
#define FAULT2_SPANFAR ((uint64_t)1 << 6)
/* A span tried with D non-empty takes a read of the value of a cell of D before the pieces write it to hold without comparing the value
 * with the old timeline's (spandheld): it is replayed where its units would read another value. */
#define FAULT2_SPANDHELD ((uint64_t)1 << 7)
/* A span replayed where it appends to a virtual file whose content cell is in D leaves the file holding the span's own last value,
 * as if the appends were absolute (spandfold): NUTEX_CHECK_SPANS and paranoid mode, which compare it with its units, notice. */
#define FAULT2_SPANDFOLD ((uint64_t)1 << 8)
/* The copies of a level-1 span's units replayed where it writes cells of D, and the units of a level-2 span read back where its
 * placement keeps cells, keep the placements they had (spandadj): NUTEX_CHECK_SPANS, which compares them with the units replayed one
 * by one, notices. */
#define FAULT2_SPANDADJ ((uint64_t)1 << 9)
/* A span tried with D non-empty does not look up the names in the bodies of the macros its pieces read whole after a piece before wrote
 * them (Span.pcells, spanpcells): a reader placed where the macro had another body, whose \ifx then looks at a name D holds, is
 * replayed with the outcome of the old body: the transcript differs from a cold build's, and NUTEX_CHECK_SPANS finds a span replayed
 * where its units would not be (test_core_incremental, make fuzz-core-fault-dspan-pcells). */
#define FAULT2_SPANPCELLS ((uint64_t)1 << 10)
/* Loop checkpoints (5.93): a unit that showed the context of an error on its loop stack is replayed where the stack is only alike, with
 * the read parts of the old lists in its transcript (loopctx); the rest of the lists is not compared, only its length (looptail); a
 * replay leaves the levels it kept where they were, not moved on by what the old unit read (loopkeep). The warm builds of the loop
 * tests and the fuzzer's --loops differ from cold ones. A level-1 span that begins on a loop stack is tried as its first unit alone
 * would be, comparing what that unit read and not what all its units read (loopspan): NUTEX_CHECK_SPANS finds a span replayed where
 * its units would not be. */
#define FAULT2_LOOPCTX ((uint64_t)1 << 11)
#define FAULT2_LOOPTAIL ((uint64_t)1 << 12)
#define FAULT2_LOOPKEEP ((uint64_t)1 << 13)
#define FAULT2_LOOPSPAN ((uint64_t)1 << 14)
#define FAULT2(bit) (fault_mask2 & (bit))

/* The codes of what a body printed (record.c, "the transcript as printed"). */
enum { TR_ESC = 0xFF, TR_DEST = 1, TR_LN = 2, TR_NL = 3, TR_GAP = 4, TR_MARK = 5, TR_UNCOUNTED = 6 };

/* Whether the cell's value now is another than the old timeline's where the piece is tested (D, or for a box its own old values). */
typedef struct {
    Rec *R;
    const BoxOld *box;                          /* NULL: the test of a piece of an old unit at its place (D) */
    const VMap *earlier;                        /* with a box: what its earlier pieces wrote, the values they write again here */
} ProjWhere;

/* The first line of a file just opened, in its buffer, when a replay begins there (fresh_now); mouth_seek leaves it read. */
typedef struct { bool kept; uint8_t *line; long loc, limit; int state; } FreshLine;


/* record.c */
void cset_add(CSet *c, Cell cell);
extern uint64_t fault_mask;
extern uint64_t fault_mask2;
extern bool trace_on;
void fault_parse(void);
Frame *frame_retain(Frame *f);
void frame_release(Frame *f);
Conds *conds_retain(Conds *c);
void conds_release(Conds *c);
void conds_set(TexState *s, const Conds *c);
bool conds_match(const Conds *c, const TexState *s);
bool conds_same(const Conds *a, const Conds *b);
Conds *conds_now(Rec *R);
void rec_retain_entry(TexState *s, const SaveEntry *e);
void rec_release_entry(TexState *s, const SaveEntry *e);
__attribute__((noinline)) void cell_raw_holders(TexState *s, Cell cell, Value value, Value old_value);
void save_truncate(TexState *s, size_t length);
void save_push_raw(TexState *s, const SaveEntry *e);
bool entry_equal(const SaveEntry *a, const SaveEntry *b, bool lines);
void paranoid_internal(const char *what);
void body_filter_make(Body *b);
bool body_filter_valid(const Body *b);
bool body_holds_cell(const Body *b, Cell cell);
/* What pieces do with a cell (Span.cmask, body_cell_mask): write it; read its value (or compare it), its level, its kind (READ_KIND),
 * its kind in skipped text (READ_SKIP), the length of the file it holds (READ_FSIZE); or read it so that a span refuses it in D (a macro
 * body read whole, READ_PROJ, or a virtual file's content). */
enum { CM_WRITE = 1, CM_VALUE = 2, CM_LEVEL = 4, CM_KIND = 8, CM_SKIP = 16, CM_FSIZE = 32, CM_REFUSE = 64 };
void sort_cell_accesses(uint64_t *keys, size_t n);
uint8_t read_key_mask(uint64_t key);
uint8_t body_cell_mask(const Body *b, Cell cell, bool values);
bool body_writes_cell(const Body *b, Cell cell);
void d_put(Rec *R, Cell cell, Value ov, uint32_t ol);
void d_del(Rec *R, Cell cell);
void body_release(Rec *R, Body *b);
void push_read(Rec *R, uint64_t key);
long file_size_of(TexState *s, Value content);
bool meaning_kind_plain(Value meaning);
bool meaning_kind_skip(Value meaning);
void cell_unread(TexState *s, Cell cell);
void tr_dest(Cur *c, int dest);
void line_index_clear(LineIndex *x);
long line_key(uint32_t file, long line);
bool line_index_put(LineIndex *x, long line_key_value, uint32_t id);
void line_index_rebuild(Rec *R);
void line_free_rebuild(Rec *R);
void count_body(Rec *R, const Body *b, uint32_t *seen);
UFlags flags_take(TexState *s);
void flags_put(TexState *s, UFlags f);
UFlags flags_or(UFlags a, UFlags b);
void seg_begin(Rec *R, bool g);
void seg_end(Rec *R);
bool fresh_now(const TexState *s);
void unit_begin(Rec *R, size_t pos, long line);
bool outer_par_at_boundary(const TexState *s, const InputLevel *l);
void outer_par_store(TexState *s, const InputLevel *l);
void outer_par_lift(TexState *s);
uint32_t rec_line_id_find(const Rec *R, uint32_t file, long line);
void line_index_remove(LineIndex *x, long line_key_value, uint32_t id);
void unit_begin_g(Rec *R, size_t pos, long line, long unit_line);
void body_made(Body *b, const LineMade *made, size_t n);
void body_projs(Body *b, const ProjRec *projs, size_t n, const Token *pool);
bool seg_keepable(Rec *R);
size_t seg_size_now(Rec *R, uint64_t **reads, size_t *nreads);
Seg seg_here(Rec *R, bool g);
Body *piece_head(Rec *R);
void piece_fill(Rec *R, Body *b, const Seg *sg, const Seg *end, const VMap *at_end);
Body *make_piece(Rec *R);
Body *make_piece_read(Rec *R, uint64_t *reads, size_t nreads);
bool piece_empty(const Body *b);
void piece_push(Cur *c, Body *b, size_t w0, size_t w1);
void piece_para(Rec *R, const Body *b);
void piece_done(Rec *R, Body *b);
Unit unit_finalize(Rec *R, size_t src_end, bool final, bool moves);
void ntail_push(Rec *R, Unit u);
void ntail_reserve(Rec *R, size_t n);
void vfile_pop(TexState *s);
void body_undo(Rec *R, const Unit *u);
void body_apply(Rec *R, const Body *b, long unit_line, Piece *placement);
void shadow_truncate(Rec *R, size_t length);
void shadow_push(Rec *R, const SaveEntry *e);
void eq_extend(Rec *R, size_t changed_from);
bool stack_in_sync(const Rec *R);
void d_after_live(Rec *R, const Body *b);
void skip_cells(Rec *R, const Piece *p);
void d_skip_write(Rec *R, Cell cell, Value old_timeline, uint32_t level);
void skip_old(Rec *R, size_t j);
bool back_fits(const Rec *R, size_t j);
const Frame *opener_frame(const Rec *R, size_t j);
size_t unit_anchor_index(const Unit *u);
bool reusable(Rec *R, size_t j, bool fast);
void trace_cell(TexState *s, const char *before, Cell cell, const char *after);
const char *read_fails(Rec *R, const Body *b, uint32_t i);
bool projs_hold(const ProjWhere *w, const Body *b, const CSet *earlier);
void mouth_seek(TexState *s, size_t position, long line_number);
FreshLine fresh_keep(const TexState *s);
void fresh_free(FreshLine *f);
void unit_takeback(Rec *R, const Unit *u, uint32_t kdone, size_t pos, long line, const FreshLine *fresh);
bool replay_unit(Rec *R, size_t j, bool fast, bool held);
bool replay(Rec *R, size_t j, bool fast);
void paranoid_fail(Rec *R, size_t j, const char *what);
void body_compare(Rec *R, size_t j, const Body *a, const Body *b, long unit_line, bool check_reads);
void expire_files(Rec *R);
void finish_unit(Rec *R, size_t pos, bool final, bool moves);

/* rec_proj.c */
void proj_push(Cur *c, const ProjRec *r, const Token *pool);
bool proj_equal(const ProjRec *a, const Token *pa, const ProjRec *b, const Token *pb, bool exact);
bool proj_holds(Rec *R, const ProjRec *p, const Token *pool, const CSet *banned, const CSet *earlier);
bool proj_needs_test(const ProjWhere *w, const ProjRec *p);

/* rec_pagerun.c */
void run_map_free(RunMap *m);
void run_open(Rec *R, const Unit *nt, long end_line, bool solo);
bool run_step(Rec *R, const Body *old_g, uint32_t k, uint32_t q0, uint32_t q1, bool last, long end_line, long unit_line);
bool run_admits(Rec *R, const Body *b);
void unit_room(Unit *nt);
void run_rebase(Rec *R);
void run_close(Rec *R, const Unit *u, Unit *nt);
uint32_t run_block_owner(const Unit *u, uint32_t k);
bool run_sched(Rec *R, const Unit *u, uint32_t g);
bool run_stepped(Rec *R, const Unit *u, Unit *nt, bool fired);
void run_check_count(Rec *R, uint32_t *seen, uint32_t tick);
bool run_check_wanted(const Rec *R, size_t j);
bool replay_compared(Rec *R, size_t j, bool fast);

/* rec_span.c: spans (5.54, 5.85, 5.92) */
bool entry_same(const SaveEntry *x, const SaveEntry *y);
void vop_back(TexState *s, const VOp *v);
void vop_forward(TexState *s, const VOp *v);
bool span_body_plain(const Body *b);
bool span_unit_plain(const Unit *u, int level);
Span *span_retain(Span *sp);
void span_release(Rec *R, Span *sp);
size_t span_bytes(const Span *sp);
Span *span_pack(Span *sp);
/* A level-2 span of units [a, b) of the kept timeline, made between builds (NULL, with the reason, when they cannot be summarised). */
Span *span_compose(Rec *R, size_t a, size_t b, const char **why);
/* The units [a, b) of the kept timeline become one unit standing for level-2 span `sp`; returns the frame it keeps (statistics). */
void span_install(Rec *R, size_t a, size_t b, Span *sp);
/* The units [a, b) of the kept timeline written to the far store as span sp's children (before span_install frees them): sp becomes
 * SPAN_FAR, holding what the record names. False (said under trace) when they cannot be: it stays SPAN_NONE. */
bool span_put_children(Rec *R, size_t a, size_t b, Span *sp);
/* Old unit j of the kept timeline stands for a SPAN_FAR span: its units are read back and take its place (5.92). False when they
 * cannot be (said; the store is then broken): unit j stays, and its units are executed. */
bool span_descend(Rec *R, size_t j);
/* The far records of the spans of the timelines moved to the store's new file (compaction); false when the store is broken. */
bool spans_far_move(Rec *R);
/* session.c: a level-2 span's units as a far record (5.92): their bodies, placements, box records and the nodes and token lists they
 * hold, the items being the span's own output operations' items, by place, and the `nboxes` boxes of the table their values and
 * entries name (`boxes`: their indices), each with its index. NULL (with why) when they hold what the record cannot.
 * span_children_decode: the units read back, as they were where the span was made, holding what units hold, their boxes interned
 * again and their values naming them where they are now; NULL (with why, nothing held) when the record is not a well-formed record of
 * units of this state and span. */
uint8_t *span_children_encode(Rec *R, const Unit *units, size_t n, const Span *sp, const uint32_t *boxes, uint32_t nboxes,
                              size_t *length, const char **why);
Unit *span_children_decode(Rec *R, const Span *sp, Frame *frame, const uint8_t *data, size_t length, size_t *n, size_t *src_start,
                           const char **why);
/* record.c: the holders a body read back takes (those a recorded body holds: its writes' values and its save entries) */
void rec_body_take_holders(Rec *R, const Body *b);
void span_unit_undo(Rec *R, const Unit *u);
void span_unit_apply(Rec *R, const Unit *u);
void span_skip(Rec *R, size_t j);
/* The fast finish or a replay at old unit R->j: the span there (a unit standing for one, or a level-1 span beginning there) replayed
 * in one step, when it fits. */
bool span_forward(Rec *R, BlockMap map, const SrcBlock *blk);
/* Paranoid mode at old unit R->j, which stands for a level-2 span: where the span would be reused, its units are executed instead and
 * compared where they end (span_paranoid_point); false where it would not. */
bool span_paranoid_try(Rec *R, BlockMap map, const SrcBlock *blk);
void span_paranoid_point(Rec *R);
void span_paranoid_drop(Rec *R);
bool span_reads_cell(const Span *sp, Cell cell);
bool span_reads_region(const Span *sp, CellRegion region, void (*each)(void *context, Cell cell), void *context);
void span_count_all(Rec *R, uint32_t *seen, uint32_t tick);
bool cells_decode_next(const uint8_t *p, size_t n, size_t *at, Cell *cell);
uint8_t *cells_encode(const Cell *cells, size_t n, size_t *bytes);
void rewind_units(Rec *R);
/* rec_build.c: the state is brought to the end of the kept timeline when an abandoned build left it before (Rec.positioned) */
void rec_state_to_end(Rec *R);
Unit unit_plain_copy(const Unit *u);
void unit_plain_free(Unit *u);
DEnt *d_snapshot(const Rec *R, size_t *n);
void d_reset_to(Rec *R, const DEnt *e, size_t n);
bool d_snapshot_same(const DEnt *x, size_t nx, const DEnt *y, size_t ny);
void spans_commit(Rec *R);
void spans_abandon(Rec *R);
void spans_free(Rec *R);

/* rec_freeze.c: the idle pass (5.85) */
void freeze_config(Rec *R);
bool rec_heap_give_back(Rec *R);      /* (rec_build.c: malloc_trim once enough bodies were freed, 5.78) */
void freeze_free(Rec *R);

/* rec_box.c */
void vmap_free(VMap *m);
bool vmap_get(const VMap *m, Cell cell, Value *v, uint32_t *l);
void vmap_put(VMap *m, Cell cell, Value v, uint32_t l, bool keep);
BoxSet *boxset_retain(BoxSet *b);
void boxset_release(BoxSet *b);
void box_popped_clear(Cur *c);
void box_marks_clear(TexState *s, Cur *c);
void box_old_value(Rec *R, const BoxOld *o, Cell cell, Value *v, uint32_t *l);
void box_piece_check(Rec *R, const Body *b);
void cuts_make(Rec *R);

/* rec_loop.c: loop checkpoints (5.93) */
enum { LOOP_COPY_MAX = 8192 };       /* tokens of a loop stack that are not a list the table holds already (arguments, lists put back) */
Loop *loop_retain(Loop *l);
void loop_release(TexState *s, Loop *l);
size_t loop_file_base(const TexState *s);
bool loop_stack_possible(TexState *s, size_t *base);
Loop *loop_take(Rec *R, size_t base);
uint32_t loop_keep_now(const Rec *R, size_t base);
bool loop_fits_old(TexState *s, const Loop *old, uint32_t keep, const Loop *old_end, const Loop *live);
bool loop_same(TexState *s, const Loop *a, const Loop *b);
bool loop_kept_fit(const TexState *s, size_t base, uint32_t keep, const Loop *dest);
Loop *loop_compose(Rec *R, const Loop *live, const Loop *old_start, uint32_t keep, const Loop *old_end);
void loop_put(Rec *R, const Loop *l, size_t position, long line_number);
void loop_land(Rec *R, const Loop *old_start, uint32_t keep, const Loop *old_end, size_t position, long line_number);
void loop_count(TexState *s, Loop *l, uint32_t *seen, uint32_t tick);
bool loop_well_formed(const TexState *s, const Loop *l);
const Loop *loop_next_old(const Rec *R, size_t j);
void loop_file_place(const TexState *s, size_t *position, long *line_number);
void loop_live_set(Rec *R, Loop *l);

/* rec_build.c */
const SrcBlock *block_at(BlockMap m, size_t pos);
bool unit_in_block(const Rec *R, size_t j, BlockMap m, const SrcBlock *b);
uint32_t fname_id(Rec *R, const char *name);
bool live_frame_update(Rec *R);
bool frame_level_equal(const FrameLevel *a, const FrameLevel *b);
BlockMap file_map(Rec *R, uint32_t name);
/* bibbuild.c (5.72): BibTeX after a kept pass; returns 1 when it failed (an error of BibTeX's, or a .bcf asking for Biber), else 0 */
int bib_after_pass(Rec *R);
void bib_build_begin(Rec *R);   /* a build (all its passes) begins: the Biber error is printed once in it */
/* A build ends: `good`, its files were committed, and the last runs of BibTeX and Biber are the ones to compare with; else the runs
 * of the last good build, whose files are still on disk, are those again (stage.h) */
void bib_build_end(Rec *R, bool good);
void bib_state_free(BibState *state);
/* idxbuild.c: nuindex after a kept pass, on every index the pass wrote whose output the document reads; returns 1 when one
 * failed (a fatal error of nuindex's, or two sort locales), 4 when a style of the TeX tree could not be fetched, else 0 */
int idx_after_pass(Rec *R);
/* A build ends: `good`, its files were committed, and the last runs are the ones to compare with; else the runs of the last good
 * build, whose files are still on disk, are those again */
void idx_build_end(Rec *R, bool good);
/* Whether `path` is an output of nuindex's last runs (a file of the build's that a pass does not write itself) */
bool idx_output(const Rec *R, const char *path);
void idx_state_free(IdxState *state);
/* rec_build.c: whether a unit of the kept timeline reads the disk file s->fpaths[id] (its FILE content cell) */
bool rec_timeline_reads_fpath(Rec *R, size_t id);
__attribute__((noinline)) void state_attach(Rec *R);
void units_free(Rec *R, Unit *u, size_t n);

/* small functions of record.c used on the hot paths of the other files (roadmap 5.70) */

static inline bool cset_has(const CSet *c, Cell cell) {
    if (!c->count) return false;
    size_t mask = c->cap - 1, i = (cell * 2654435761u) & mask;
    while (c->k[i]) { if (c->k[i] == (uint64_t)cell + 1) return true; i = (i + 1) & mask; }
    return false;
}

static inline uint32_t val_tok(const TexState *s, Cell cell, Value value) {
    return s->regions[CELL_REGION(cell)].holds_toks ? cell_tok_index(cell, value) : 0;
}

static inline uint32_t entry_tok(const TexState *s, const SaveEntry *e) {
    return e->kind == SAVE_RESTORE ? val_tok(s, e->cell, e->value) : 0;
}

static inline Scal scal_now(const TexState *s) {
    Scal c = {.file_off = s->file_offset, .term_off = s->term_offset, .parens = s->open_parens, .depth = s->group_depth,
              .group = s->cur_group, .errors = s->error_count, .align = s->align_state};
    return c;
}

static inline uint32_t level_peek(const TexState *s, Cell cell) {
    const Region *r = &s->regions[CELL_REGION(cell)];
    size_t i = CELL_INDEX(cell);
    return i < r->size ? r->level[i] : 0;
}

/* Sets a cell to (value, level) with the holder counts kept, outside any log. Undoing and applying the write logs of the units
 * after an edit is this, once per write: the common case (a region that holds no token lists, or the same value again) is the
 * two stores. */
static inline void cell_raw_set(TexState *s, Cell cell, Value value, uint32_t level) {
    Region *r = &s->regions[CELL_REGION(cell)];
    size_t i = CELL_INDEX(cell);
    if (i >= r->size) {
        region_grow(r, i + 1);
    }
    if (r->holds_toks && r->data[i] != value) {
        cell_raw_holders(s, cell, value, r->data[i]);
    }
    r->data[i] = value;
    r->level[i] = level;
}

static inline uint64_t cfilter_hash(Cell cell) {
    uint64_t h = ((uint64_t)cell + 0x9E3779B97F4A7C15ull) * 0xBF58476D1CE4E5B9ull;
    h ^= h >> 31;
    h *= 0x94D049BB133111EBull;
    h ^= h >> 29;
    return h;
}

/* The four bits of `h` set in its word. */
static inline uint64_t cfilter_bits(uint64_t h) {
    uint64_t bits = (uint64_t)1 << (h & 63);
    bits |= (uint64_t)1 << ((h >> 6) & 63);
    bits |= (uint64_t)1 << ((h >> 12) & 63);
    bits |= (uint64_t)1 << ((h >> 18) & 63);
    return bits;
}

static inline size_t cfilter_word(uint64_t h, uint32_t nwords) {
    return (size_t)((h >> 32) & (uint64_t)(nwords - 1));
}

/* Whether the filter lets `cell` through (it always does a cell the body reads or writes). */
static inline bool body_filter_passes(const Body *b, Cell cell) {
    uint64_t h = cfilter_hash(cell);
    uint64_t bits = cfilter_bits(h);
    return (b->cfilter->words[cfilter_word(h, b->cfilter->nwords)] & bits) == bits;
}

static inline uint32_t d_bucket(Cell cell) {
    return (uint32_t)((cell * 2654435761u) >> (32 - D_BUCKET_BITS));
}

static inline DEnt *d_find(DSet *d, Cell cell) {
    if (!d->cap) return NULL;
    if (d->count == 0) {
        return NULL;            /* nothing live (the usual state while the rest of a document is finished): no probe */
    }
    if (d->bucket[d_bucket(cell)] == 0) {
        return NULL;
    }
    size_t mask = d->cap - 1, i = (cell * 2654435761u) & mask;
    while (d->e[i].used) {
        if (d->e[i].used == 1 && d->e[i].cell == cell) return &d->e[i];
        i = (i + 1) & mask;
    }
    return NULL;
}

static inline bool scal_equal(const Scal *a, const Scal *b) {
    return a->file_off == b->file_off && a->term_off == b->term_off && a->parens == b->parens && a->depth == b->depth && a->group == b->group && a->align == b->align;
}

/* An end entry of a body as it stands when the body's unit begins on line `unit_line` of the root file: a group boundary opened in the root
 * file holds the line it was opened on, which moves with the unit (the unit is the same bytes, so the group was opened at the same distance
 * from its first line). Other entries are as recorded. */
static inline SaveEntry relocate(const Body *b, const SaveEntry *e, long unit_line) {
    SaveEntry moved = *e;
    if (e->kind == SAVE_BOUNDARY && e->level == SAVE_LINE_UNIT) {
        long delta = unit_line - b->line0;
        moved.value = e->value + delta;
    }
    return moved;
}

/* The value write `w_index` of piece p's body left in p's timeline. */
static inline Value placement_new(const Piece *p, uint32_t w_index) {
    for (uint32_t i = 0; i < p->nnv; ++i) {
        const Ov *o = &p->ov[(size_t)p->nov + i];
        if (o->index == w_index) {
            return o->value;
        }
    }
    return p->body->writes[w_index].new_v;
}

static inline void scal_set(TexState *s, const Scal *c) {
    s->file_offset = c->file_off; s->term_offset = c->term_off; s->open_parens = c->parens;
    s->group_depth = c->depth; s->cur_group = c->group; s->align_state = c->align;
    s->error_count = c->errors;
}

#endif
