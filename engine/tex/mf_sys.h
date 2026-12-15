/* Between METAFONT as tools/web2c.py writes it (mf_web.c, from engine/web/mf.web and mf-nutex.ch) and the code that runs it
 * (mf.c): the system-dependent functions the change file calls, Pascal's write statements, and what mf_web.c defines.
 * Nothing outside mf.c and mf_web.c includes this header; the rest of NuTeX uses mf.h. */
#ifndef NUTEX_TEX_MF_SYS_H
#define NUTEX_TEX_MF_SYS_H

#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>

#include "xalloc.h"

/* A Pascal file of METAFONT: the terminal, an input file, the transcript, the TFM, GF or base file. */
typedef struct MfFile *mffile;

/* METAFONT compiled for Knuth's trap test (build/mftrap) or for NuTeX (mf-nutex.ch): MF_TL(k, t) is the trap test's value k of
 * a capacity or TeX Live's t, mfsys_trap whether the trap test's settings apply. */
#ifdef MF_TRAP
#define MF_TL(k, t) (k)
#define mfsys_trap true
#else
#define MF_TL(k, t) (t)
#define mfsys_trap false
#endif
/* Where mfsys_jump goes: 1 is end_of_MF, 2 is final_end. */
extern jmp_buf mfsys_jmp;

/* mode: 0 a text file to read, 1 a text file to write, 2 a byte file to write, 3 a word file to read, 4 one to write. The name
 * is name_of_file[1..len]. A file that cannot be opened is not open (mfsys_is_open). */
mffile mfsys_open(const unsigned char *name, int32_t len, int32_t mode);
bool mfsys_is_open(mffile f);
void mfsys_close(mffile f);
/* the terminal: 0 for input, 1 for output */
mffile mfsys_open_terminal(int32_t out);
/* Pascal's file buffer of a file being read: eof, eoln, f^ (a character, or the word's parts) and get */
bool mfsys_eof(mffile f);
bool mfsys_eoln(mffile f);
int32_t mfsys_cur(mffile f);
void mfsys_get(mffile f);
int32_t mfsys_read_int(mffile f);
/* the current word of a base file: 0 its first integer, 1 its second, 2 to 5 the bytes of a four_quarters packed in them */
int32_t mfsys_word(mffile f, int32_t k);
void mfsys_put_word(mffile f, int32_t a, int32_t b);
void mfsys_put_byte(mffile f, int32_t b);
_Noreturn void mfsys_jump(int32_t where);
/* 0 minutes since midnight, 1 day, 2 month, 3 year */
int32_t mfsys_date(int32_t which);
int32_t mfsys_pool_count(int32_t unused);
int32_t mfsys_pool_length(int32_t k);
int32_t mfsys_pool_char(int32_t k, int32_t j);

/* Pascal's write and write_ln on text files */
void mf_write_char(mffile f, unsigned char c);
void mf_write_str(mffile f, const char *s);
void mf_write_int(mffile f, int32_t n);
void mf_write_int_w(mffile f, int32_t n, int32_t width);
void mf_write_ln(mffile f);
int32_t mf_abs(int32_t x);

/* defined in mf_web.c */
extern const char *const mf_pool_strings[];
extern const int mf_pool_count;
void mf_program(void);
void mf_alloc_arrays(void);
void mf_free_arrays(void);
void mf_reset_globals(void);
void mf_set_mem_max(int32_t v);
void mf_set_mem_top(int32_t v);
int32_t mf_get_history(void);

#endif
