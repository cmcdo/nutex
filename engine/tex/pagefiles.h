/* The files a `nutex serve` client is sent (pagefiles.c): the page files STEM.page-N.pdf, and with glyph pages STEM.glyphs-N.bin and
 * STEM.font-N.bin, all next to the document's PDF. They are culled when no server is serving them: a server removes those it wrote
 * when it ends (signals included: stop.h), and a later run of the same document removes those a server that was killed by SIGKILL
 * or crashed left behind. Only files
 * NuTeX wrote are removed: each is recorded in a list in the cache directory (session_pages_list_path) with its size, modification
 * time and inode, and removed only while it still has them. */
#ifndef NUTEX_TEX_PAGEFILES_H
#define NUTEX_TEX_PAGEFILES_H

#include <stdbool.h>

/* At the start of a process, before its first build. `list_path` is the document's list in the cache directory `cache_dir` (both
 * NULL when there is none: then nothing is culled at the start and a server's record is kept in memory only); `pdf_path` is the
 * document's PDF (NULL: none, and nothing is done). The files on the list that a server no longer running wrote, and that are
 * still as it wrote them, are removed. With `serving`, this process becomes the list's owner: the files it writes are recorded in
 * it (pagefiles_written) and removed by pagefiles_end. A list owned by a server that is still running is left alone, and a second
 * server of the same document then keeps its record in memory. */
void pagefiles_start(const char *cache_dir, const char *list_path, const char *pdf_path, bool serving);
/* The server has written `path` (STEM.page-N.pdf, STEM.glyphs-N.bin or STEM.font-N.bin): it is recorded, in the list on disk too,
 * before the client is told of it. */
void pagefiles_written(const char *path);
/* The server is ending (`quit`, the end of its input, a signal): every file it recorded that is still as it wrote it is removed, the one
 * the client shows included. */
void pagefiles_end(void);

#endif
