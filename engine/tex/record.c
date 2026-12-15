/* Record and replay (docs/tex-core-roadmap.md, section 5). This file holds the recorder's core (the hooks the interpreter calls, the
 * pieces of a unit, applying and undoing bodies, D, the reuse test and the replay of a unit, paranoid mode); the rest is split by
 * subsystem (5.70): rec_proj.c (macro bodies read whole, 5.51), rec_pagerun.c (runs of page pieces, 5.66), rec_span.c (spans,
 * 5.54, 5.85), rec_freeze.c (the idle pass, 5.85), rec_box.c (box records and cuts, 5.41, 5.46), rec_build.c (the build loop, locating the edit, included files, outputs,
 * the session's life, line marks across an edit). The list below is the state of all of them.
 *
 * A build is a sequence of units (5.1). The recorder watches the one unit being executed: the
 * cells it read first (reads), the net change it made to every cell it wrote (writes, with the
 * group level, since a cell is its value and its level), the save stack below which it did not
 * go (5.5), and its effects, which are the transcript bytes and the virtual-file operations.
 * That is a Body. A Body can be undone (rewind), applied again (replay) and compared.
 *
 * The warm rebuild is algorithm 5.4: rewind the old units from the last one back to the unit
 * containing the first changed byte, execute forward, and keep the diff set D, the cells whose
 * value differs from what the old timeline had at the old unit boundary we are heading for.
 * When a new checkpoint lands on an old unit's start (shifted through the common suffix) the old
 * unit is replayed if none of its reads is in D, and when D is empty everything left is
 * replayed in one go.
 *
 * State outside cells that crosses a checkpoint, and how it is handled:
 *   cells and their levels      write log (old and new value, old and new level)
 *   save stack                  entries above the lowest depth reached: start and end entries
 *   group_depth, cur_group      scalar inputs (must match) and outputs (absolute)
 *   align_state, open_parens    scalar inputs (must match) and outputs (absolute)
 *   file_offset, term_offset    not inputs: a body keeps what it printed (characters, line ends, and TeX's tests of the columns
 *                               before a name or a number) and lays it out again from the columns it finds (transcript_lay)
 *   history                     the highest value the unit asked for; replay raises to at least it; the value at the start of a unit
 *                               (Unit.history) for a rewind
 *   error_count                 a scalar (Scal.errors): an input of a piece that raised an error (F_ERRORS), which must match, and
 *                               then an output; a piece with no error that ran end_graf's reset (F_RESETS_ERRORS) sets it to 0
 *   failed                      only rises: an F_ERRORS piece sets it; the value at the start of a unit (Unit.failed) for a rewind
 *   exit_status                 zero at every checkpoint of a kept build, except after the final unit's report of a missing font
 *                               (F_TAINT); a jump that sets it stops the build, which is abandoned (5.21)
 *   transcript                  laid out on replay from what the body printed (Body.tr); a line mark printed into it is kept as
 *                               the mark and laid out with the number its LINE cell holds then, unread (5.48)
 *   virtual output files        ops (create, append) replayed in order; a chain-node cell per file
 *                               and a directory cell make them visible to dependency tracking. An append
 *                               does not read the content cell: its write is relative (the chain extended
 *                               by the appended bytes from the value found, rec_fold), so a placement
 *                               keeps the value it left where it is not the body's (the second part of Piece.ov)
 *   \read positions and files   STREAM cells (state, position, content id of the file)
 *   disk files read             FILE cells (content id, mtime), refreshed from disk at every build, or from the client's buffer of the
 *                               file (buffers.c, 5.82), which then stands for the disk in full: bytes and date
 *   the client's buffers        (buffers.c) process state outside the session, changed only between builds by put, edit and drop; a
 *                               build sees them only through FILE cells and the main file's text, as it sees the disk. The edit range
 *                               of the main file (since the version Rec.source_version names, versions never reused) only narrows the
 *                               comparison of the old and new source, whose result is the full comparison's (checked in paranoid mode)
 *   line numbers                \the\inputlineno in an expanding text makes a line mark whose number is a LINE cell (5.27), moved
 *                               with its line at the start of a warm build; other uses pin the unit to an unchanged shift
 *   line-mark index, free ids   the session's map from (file, line) to ids (Rec.lines) and the file of each id (Rec.line_file,
 *                               fixed when the id is handed out), rebuilt from the LINE cells; LINE cells
 *                               are written only here, at the start of a build, when a mark is first made, and on abandon
 *   locate reads seen           exact set of LINE and FILE cells pushed into any segment since startup. Never removed (id recycling or
 *                               abandon can only cause extra searches); a loaded session does not use this negative test.
 *   glyph table                 the format's \pdfglyphtounicode map (s->glyph_map) is fixed once the format is loaded (a block of the
 *                               format); every entry a run gives is an item (PI_GLYPHUNI) shipped with pdf_ship like \pdfinfo, so it is
 *                               recorded and replayed with its unit; the writer reads both when it writes the file, a format dump
 *                               folds the items into the map it saves (5.29)
 *   input stack below a unit    a unit that begins inside a file read by \input (5.31) keeps the levels below that file as a shared
 *                               Frame: their depth, parameters and tokens are inputs (capacities) that must fit; a unit that ends
 *                               the file (a closer) reads the levels down to the one it ends on, compared in full (closer_fits),
 *                               and on replay pops them and seeks that file (closer_land); a unit that opens a file and ends
 *                               before its first line (an opener, Unit.opens, 5.57) reads the levels it kept the same way
 *                               (opener_fits), and on replay makes the stack again from the frame of the unit after it
 *                               (opener_land); any other unit that ends deeper is never replayed (Unit.moves). The live frame
 *                               (Rec.live) follows the stack at checkpoints. Where an old unit and the build are in two files read
 *                               from one line (biblatex's \begin{document} ends the .aux and reads the .bbl), the old timeline's
 *                               order of the two decides which comes first (sibling_order, rec_build.c; its last answer is kept in
 *                               Rec.sib_*, for one build): only the speed depends on it
 *   token levels at a loop      (5.93, rec_loop.c) a loop checkpoint is taken between two commands of the outer vertical list, after a
 *   checkpoint                  paragraph begun by a token list's tokens ended there (TexState.loop_pars, loop_par_tokens,
 *                               transient between checkpoints), or (5.94) once the running unit has made LOOP_CALLS macro calls
 *                               outside output routines (TexState.unit_calls, cleared when a unit begins, and unit_calls_output,
 *                               which the end of an output routine puts back: transient between checkpoints), where the innermost file
 *                               is inside a line under token levels of the kinds whose end only pops them. The unit after it keeps
 *                               them as a Loop (Unit.loop: the file's partly read line and the tokenizer's state, each level's kind,
 *                               whole list, place, macro name, arguments as entries of the table held by the recorder, sync_col and
 *                               interchar_char, and TexState.sync_cs_at and sync_file_at), how many of them it kept to its end
 *                               (Unit.loop_keep, the levels born before it began: InputLevel.birth, compared within the unit alone),
 *                               and whether it ended on another (Unit.loop_end: the next unit's Loop). An old unit is replayed only
 *                               where it reads what it read (loop_fits_old): the same levels, kinds, flags, arguments and columns;
 *                               of each level it kept, the tokens it read from it; of each level above, all of the rest; when it kept
 *                               none, the same line from the same place. The rest of a kept level is never read by it and stays the
 *                               build's; the part already read and the macro names are seen only by the context of an error, after
 *                               which the unit is replayed only on the same stack in full (Unit.loop_ctx, loop_same). Its replay
 *                               lands on the stack it left (loop_land: the kept levels moved on by what it read, the levels above
 *                               them and the line from the next old unit's Loop), and the stack the build is on is Rec.live_loop
 *                               (loop_compose), which a failed replay puts back (loop_put). The parameter stack follows the levels'
 *                               arguments; the conditional stack is handled as in a file read by \input (below); \afterassignment's
 *                               token, a scan, an alignment, a line given back, a file's bytes owed and \endinput are never pending
 *                               at a loop checkpoint. Loop units join level-1 spans (rec_span.c: span_loop_fits, the landing in
 *                               span_forward_apply), never a level-2 span, and are never a closer or an opener. A unit that began at a
 *                               line end of an included file may end at a loop checkpoint over a file of its frame below it, the
 *                               file it returned to (5.94, rec_build.c: loop_return_possible): a closer that ends on a loop stack,
 *                               whose loop_keep counts the token levels of its frame it kept (loop_kept_fit), with no conditional
 *                               open; closer_land lands it on the next old unit's Loop
 *   conditional stack           (5.49) empty at every checkpoint at a line end of the root file; in a file read by \input, and at a
 *                               loop checkpoint (5.93), it may hold conditionals (LaTeX's \include reads its file inside two;
 *                               plain TeX's \loop ends a paragraph inside its \ifnum). unit_cond_base, the depth where the running unit
 *                               began, and unit_cond_read are set when a unit begins (cur_anchor); a unit that looks at a conditional
 *                               open there (\fi, \else, \or at or below that depth, \currentif..., \showifs, the level in a trace,
 *                               the end of the job) or ends on another depth keeps the stack it began on and the one it left
 *                               (Unit.cond_reads, cond_in, cond_out): it is replayed only where the stack is cond_in in full, and
 *                               leaves cond_out. Any other unit ends on the stack it began on and never sees below it. A page piece
 *                               run alone that looks at the stack sends its unit to be executed. cond_read_count only rises; a box
 *                               being recorded compares it with its value where the box began (a box that looked keeps no record)
 *   file serials, unit_files    InputLevel.serial numbers the files opened in a build (TexState.file_serial, from 1 at every build);
 *                               unit_files is how many file levels were open when the running unit began (current_line_is_old),
 *                               unit_anchor_serial the serial of the one it began in (new_save_level):
 *                               all are set at a checkpoint and never read across one except through the frame comparison
 *   the first line of a file    a checkpoint at the start of a file just opened (mouth_file_fresh) keeps its buffered first line
 *                               as an input (Unit.fresh_limit, fresh_char, the bytes before src_start)
 *   a line given back           (5.57) a control sequence read ahead from the start of the next line is given back to its file
 *                               at a boundary (mouth_read_ahead_back), and a letter, an other character, a math shift or an active
 *                               character too (5.74), also by a closer in the file it ends in: the unit depends on the bytes of that
 *                               line the tokenizer looked at to make the token (Unit.ahead_end; the whole line when the line's end
 *                               decided it, or when the context of an error showed the line in the unit: Cur.shown_birth, transient
 *                               inside the unit), and the next read of it makes the used-up list pdfTeX keeps (TexState.ahead_back,
 *                               recently_read_again), checking that it read the same token (ahead_back_tok, Unit.ahead_tok). The flag
 *                               and the token cross the checkpoint: set again by the replay of a unit or a span whose last unit gave a
 *                               line back and at the start of a build after one (Unit.gives_back), cleared at the start of every
 *                               replay and by reset_transient; an old unit is replayed only where it is as it was before it
 *                               (back_fits, 5.58)
 *   a file's bytes owed         (5.60) \input reads a disk file's content cell for its length alone (READ_FSIZE); the read of the
 *                               bytes is owed until the next token is taken (TexState.file_length_pending, rec_file_consumed) and
 *                               never crosses a checkpoint: a unit that ends before the first line of the file drops it (an opener),
 *                               one that ends anywhere else makes it (file_length_settle), and a unit begins without one
 *   mc_nested                   transient inside an output routine; reset with the rest at the start of a build (reset_transient),
 *                               since a jump out of a build can leave it set
 *   draft                       --draft (5.28): fixed for the session, set from the configuration when the state is made; the flag draft_fetch and
 *                               the name draft_name are transient inside one command (a mark is drawn by the command that met it)
 *   shell_escape, environment   --shell-escape (shell.c): fixed for the session, set from the configuration when the state is made; it
 *                               and, when on, the whole environment (which the commands inherit) are part of the session's identity
 *   shell commands              (shell.c) a command run by \write18 is an effect of its unit: what it read is read through cells (the
 *                               virtual files, the FILE cells of its paths, FpathKind: content, kind and size, listing, lstat identity
 *                               outside the working directory, or a cell new at every look when it cannot be tracked), what it did to
 *                               the working directory is virtual files (VFileKind) replayed with the unit's ops; a replayed unit does
 *                               not run it again. What it does outside the working directory (allowed only when it leaves nothing
 *                               there) and its use of the clock are not tracked (DEVIATIONS.md)
 *   shell_memo                  (shell.c) the runs of this state: a re-executed unit whose command, directory and every cell value its
 *                               earlier run read are the same takes that run's effects instead of running it; it reads those cells,
 *                               so its dependencies are those of a run. Not saved: a state loaded from a session starts without it
 *   unicode                     a Unicode document (5.92): fixed for the session, set from the configuration when the state is made,
 *                               part of the format's and the session's identity (the engine byte); Names.utf8 follows it. A change of
 *                               the document's kind replaces the session (core.c, session_follow_kind)
 *   kind_from_files             fixed for the session, set from the configuration when the state is made
 *   wants_unicode               set by start_input just before it jumps out of the build, read and cleared by session_build after the
 *                               jump (the build is abandoned and writes nothing)
 *   name_fetch                  transient inside get_r_token (the name a definition fetches is not read, rec_name_fetch_free); reset
 *                               with the rest at the start of a build (reset_transient)
 *   append_fetch                (5.45) transient inside scan_toks's fetch of a token it only appends (its meaning is read for its
 *                               kind); reset with the rest at the start of a build (reset_transient)
 *   reads that are not values   (5.35) a save taken back by the group that made it in the same segment, e-TeX's test of an
 *                               assignment, the kind of a meaning in a macro's argument (READ_KIND keys), the bucket of shipped
 *                               destinations a name falls in: the recorder's own bookkeeping (Cur.sonly), nothing that crosses a
 *                               checkpoint. The kind of a meaning in skipped conditional text (READ_SKIP keys, 5.45) likewise. A
 *                               save-only read pending where a box began goes on when the box's cut is taken back (BoxMark.pre_sonly,
 *                               sonly_resume), inside one unit
 *   rec_serial, serial_top/era  the segment serial that rstamp/wstamp are compared with: handed out by serial_bump from Rec.serial_top,
 *                               which only rises, so that a segment that goes on after a box (sonly_resume) has its own serial again
 *                               and no other segment shares it; the era counts the wraparounds that clear every stamp. Stamps are
 *                               the recorder's bookkeeping inside one segment, nothing that crosses a checkpoint; so are the
 *                               kind and skip stamps of the meaning region (Region.kstamp, sstamp, note_meaning_kind). Between
 *                               builds (no segment open) the idle pass gives their pages back (5.86, region_give_back): they read
 *                               zero after, which no serial is, as after a wraparound; so do the pages of Region.data and level
 *                               that held only zeros
 *   cmp                         (5.38) the scan of the operands of a comparison (TexState.cmp): transient from the first operand of
 *                               a conditional to its outcome, reset with the rest at the start of a build (reset_transient); what
 *                               it leaves is the comparison's record in the piece (Body.cmps) and its READ_CMP keys
 *   proj, level_births          (5.51) the scan of a macro's body read whole by a call's matching (TexState.proj): transient from the
 *                               \expandafter that expands the macro to the end of the call's matching, and its watch of the call's
 *                               arguments to the \ifx that reads one, both inside one segment (the serial is compared); reset with
 *                               the rest at the start of a build (reset_transient). What it leaves is the piece's record
 *                               (Body.projs) and its READ_PROJ key. level_births numbers the input levels as they are pushed (the
 *                               scan's test that nothing came between), a count that only grows and is compared with itself alone
 *   link_unnumbered             (5.43) the node of the last \pdfstartlink, which has no number until \pdflastlink gives it one: transient
 *                               inside the unit being executed, compared only with the nodes of the lists being built; cleared when a
 *                               unit begins, when a box record that wrote PS_LASTLINK is applied, and with the rest at the start of a
 *                               build (reset_transient)
 *   annot_unnumbered            (5.46) the same for the last \pdfannot made inside a list being built and \pdflastannot, PS_LASTANNOT
 *   box_watch, box_cond_low     (5.41) the input level and the conditional depth below which a box being recorded would read what it
 *                               found: transient inside the unit being executed (a record is made inside one unit), cleared when
 *                               a unit begins or ends and with the rest at the start of a build (reset_transient)
 *   lazy pause                  (5.84) Rec.lazy: the page count a build's first pass pauses at, whether it paused, input seen by
 *                               rec_poll: process state of the build in progress, read only at unit boundaries (lazy_point) and at
 *                               the end of the first pass of a build of several (lazy_end_point, before anything is written), never
 *                               an input of a unit; the hook (the serve loop) answers the client there and changes nothing of the
 *                               engine's state but the view (output only). A discard is an interruption (5.21)
 *   a signal that ends          (stop.c) SIGTERM, SIGHUP, SIGINT or SIGPIPE caught by `nutex serve` or `watch`: process state read
 *                               by rec_poll, never an input of a unit; the build in progress is interrupted (5.21) and writes nothing
 *   where the state stands      (5.84) between builds the state is the kept timeline's at its end, or, after an abandoned warm build,
 *                               where unit Rec.at_k begins (Rec.positioned); the next build applies or undoes kept units to reach its
 *                               own start, and a session saved or an unchanged build's files written applies the rest first
 *                               (rec_state_to_end). Rec.kept_pages is the kept timeline's page count meanwhile
 *   spans                       (5.54, 5.85, 5.92, rec_span.c) summaries of runs of plain units: the run's net change of cells (first
 *                               old, last new value of each), its save stack in and out, file operations, transcript bytes and line
 *                               marks, undone and replayed in one step each, on the lines they were made on or others (5.56).
 *                               Derived from the placements, immutable, shared (refcounted). Level 1 (Rec.spans, Rec.tail_spans):
 *                               made by a rewind over units of the root file, holding nothing of the state, never saved; the pieces
 *                               of a unit replayed through one are shared with the old unit (Unit.share) until a timeline is
 *                               dropped. Level 2 (rec_freeze.c): between builds, a run of kept units far from the author is replaced
 *                               by one Unit holding a span composed from the units' level-1 spans and pieces, which owns its values
 *                               and the set of cells the run read or wrote; the units begin and end in one file, the root file or
 *                               (5.86) a file read by \input, and the span keeps their frame (the levels below that file), reused
 *                               only where the build's frame fits it as a unit's would (frame_fits). Saved in the session; one
 *                               allocation (span_pack, 5.86). Reused whole only when no cell of that set is in D (compared cell by
 *                               cell: never a hash) and the guards of span_fits hold. Its units are a record of the far store (5.92,
 *                               Span.far, written by the idle pass from the units, the span holding the token lists they name):
 *                               where the span is not reused whole, or an edit or the build's place falls inside it, they are read
 *                               back and take its place in the kept timeline (span_descend) after they are checked to compose
 *                               into it, and are tried one by one as any old unit; a span without a record (or one that cannot be
 *                               read back: the store is broken, said) is undone (after checking that the state is the one it ends
 *                               in) and its units executed again, hot. Rec.fz.last_far: the fault spanfar. The freeze plan (Rec.fz: window,
 *                               view, page prefix, cursor) is process state between builds, never an input; it is made again when
 *                               the timeline (Rec.timeline_serial) or the view changes. Rec.para_span/span_check: the paranoid
 *                               comparison of a level-2 span's end, transient in a build. Rec.fz.give_*: where the idle pass's
 *                               giving back of memory stands (5.86), process state between builds, never an input
 *   the recorder's heap         (5.86, rec_heap.c) where bodies and their arrays are allocated: chunks of one size class, given back
 *                               whole when empty. Memory only: no output depends on where a block is
 *   far pages and the far store (5.87, pdfout.c, store.c) a shipped page outside the window keeps its glyphs in the far store
 *                               (PdfItem.far, far_ref: an immutable record of all its operations) and reads them back when a build
 *                               or a view needs them (pdf_item_need). Whether an item's glyphs are in RAM is not part of what it is:
 *                               every reader of its glyphs asks for them first, and a far item's glyph read through PDF_OP is an
 *                               internal error. The record is the item's own (written from it, referred to only by it), read back
 *                               through the reference the item holds; it is checked against what stayed in RAM (the count of
 *                               operations, the others, the hash) and its checksum, and any mismatch breaks the store, which drops
 *                               the session (store_drop_session: the next build is cold). Process state: the store's files and
 *                               counts (store.c), the list of items with a record (pdfout.c, far_list) and the far pass's index
 *                               (Rec.fz.far_at), all between builds, never an input. The records of level-2 spans' units are
 *                               the spans' own in the same way (spans above); compaction moves both (pdf_far_move,
 *                               spans_far_move)
 *   the repack                  (5.87, session.c) Rec.rp: the child encoding the state as a session between builds, its unlinked
 *                               file, the timeline serial and far store epoch it began at (the load needs both unchanged, and a
 *                               build that begins discards it), the size after the last one. Process state between builds, never
 *                               an input: the state loaded is a saved session's, which builds continue as they continue one loaded
 *                               at start. Kept across it, as they are not the state's: the files on disk being current
 *                               (Rec.disk_current) and where their transcript is (Rec.transcript, Rec.disk_transcript: the load
 *                               does not touch them), the session to be saved (session_dirty), the freeze plan's window and view, the
 *                               view's record of the PDF on disk (re-pointed at the loaded items when it was the state's list,
 *                               pdf_view_disk_adopt; carried otherwise, pdf_view_disk_carry), the far store (held open meanwhile,
 *                               store_hold), the client's buffer version of the source (Rec.source_version: the same bytes), and
 *                               what a saved session does not keep of the writer's cache (pages' spans, /ID leaves, destinations,
 *                               the /ID's regions, the sorted names, the name tree: pdf_cache_carry_over, paired by position with
 *                               entries whose item, fonts and content stream are compared; each block is still used only after
 *                               its full key is compared)
 *   the outer paragraph         (5.89) a checkpoint may be taken inside the outer paragraph while its list is empty (after a display
 *                               or \noindent): the nest is then the outer vertical list and one horizontal level, whose fields are
 *                               the PS_PARA cells, written at the checkpoint where they change (outer_par_store). While the recorder
 *                               works at a checkpoint (replays, their page pieces, a lazy pause) that level is off the nest
 *                               (outer_par_lift); where a unit begins it is made again from the cells, which the unit reads
 *                               (outer_par_resume). Its line (NestFrame.mode_line) crosses as the number of lines before the
 *                               checkpoint's, so that it moves with them (a unit that prints it uses the line, as for any number
 *                               printed); NestFrame.mode_serial (the file of that line) is set by push_nest and where the level is
 *                               made again. TexState.para_ignoring (\ignorespaces in that empty list) crosses as PARA_IGNORING;
 *                               reset with the rest at the start of a build (reset_transient)
 *   native fonts (XeTeX)        (otfont.c, otnames.c) a font or mapping file in the working directory or named by a path, and an
 *                               installed font's file, is read through file_identity (a FILE cell); one of the TeX tree is fixed
 *                               for the session, as every file of it is. The index of installed fonts (otnames.c: the names of the
 *                               faces in the tree's, the system's and the user's font directories) is made once per process and
 *                               taken as fixed as the tree is (DEVIATIONS.md). A Font keeps its blobs and specification, the
 *                               HarfBuzz objects are made from them (otfont_reopen for a loaded session), and shaping is a
 *                               function of font and text: a native word keeps its text, and its glyphs are shaped again where
 *                               they are needed. Each OtFont keeps what shaping gave for short texts (its shaping memo, bounded,
 *                               found by the text compared in full), derived data of the font that nothing else sees. The PDF
 *                               writer keeps the objects of each native font of the last file (OtfEnt), keyed by every input
 *                               of their bytes, compared in full
 *   the page builder's copy     (5.55, page.c) the page builder keeps its copy of the page list between calls (PageBuilder.kept)
 *                               and takes it again only while the page cell holds the box-table entry it stored, the same node
 *                               (held by the copy); anything else in the cell makes it copy the cell. The copy is never an input:
 *                               a replay, a rewind or an output routine that changes the cell is seen there; it is freed at the
 *                               start of every build and not counted by node_memory_exhausted
 *   a run of page pieces        (5.66) the page pieces of one replayed unit that run again run as one (Rec.prun, PageRun): its map
 *                               of the cells the run read and wrote and those the old pieces it stands for wrote, its slots (where
 *                               each call stands among the typesetting pieces applied inside it) and the scalars it began with are
 *                               transient inside the replay of one unit; the run ends (run_close) before the unit is left, and an
 *                               open run is closed at the end of a build and dropped at its start. While a run is open the page
 *                               builder keeps the page list in its copy and stores it in the page cell once, when the run ends
 *                               (TexState.page_defer, page_defer_begin and page_defer_end in page.c): nothing reads the cell
 *                               meanwhile (page_cell_current is a fatal error if it is read), and the record of the run notes the
 *                               write when it is made. unit_fired (fire_up was called in the running segment) is one of the unit
 *                               flags (flags_take), kept in a piece's flags as F_FIRED
 *   keys put in order           (5.68) the planes of bits through which the reads of a piece are put in order and the first writes of a
 *                               cell found (Rec.ksort, kseen), and the cells of D a level-1 span is tested against (Rec.dcells): scratch
 *                               inside one call, empty (or unread) between calls
 *   shared leaf nodes           (5.78) TexState.leaves: one glue, kern or penalty node for each value appended where nothing changes
 *                               it afterwards, shared by every list that has it as a character's node is (char_node); derived
 *                               from those values alone, never emptied before the state is freed, never saved (a loaded session's
 *                               lists hold nodes of their own, equal to them); node_memory_exhausted counts a shared leaf where it
 *                               stands (Node.shared)
 *   trim_owed                   (5.78) Rec.trim_owed: the bodies freed since malloc's free pages were last given back; says only
 *                               when memory goes back to the system (heap_give_back), nothing any build reads
 *   read arrays                 (5.78) Rec.rpool: the bodies' read arrays, shared by bodies whose keys are equal (compared in
 *                               full); immutable once pooled, counted by their bodies
 *   a body's filter of cells    (5.68) Body.cfilter: a function of the body's reads and writes, made with the body and kept with the
 *                               arrays it was made from (a body with other arrays is tested key by key); immutable, never saved
 *   replaced units              (5.64) the units of the timeline a kept build replaced (Rec.replaced) are freed after the reply, not
 *                               when the build is kept: until then they hold their bodies, token lists, nodes, frames and box
 *                               records as the units of an old timeline do, which no build reads. What their holding could change
 *                               is the live node count, which only says when node_memory_exhausted counts the nodes the state
 *                               holds (main_control frees them before that count and looks again, so that it is made where it
 *                               would be made without them); a node they share with the state is copied where the state changes
 *                               it (a copy freed with them, so that the count is the same afterwards); the holders that
 *                               NUTEX_CHECK_REFS counts (rec_count_holders counts them); a saved session (session_store frees
 *                               them first). They are freed by session_free_replaced: after the reply of a long-running process,
 *                               before a session is saved, and at the end. Idle release polls for requests every 32 units and
 *                               stays on the engine thread (shared bodies, nodes and token tables). At most RETIRED_LIMIT units are
 *                               queued; overflow is released at commit, after any live page, without growing the idle backlog.
 *   a saved session             (5.44, session.c) everything above that a session holds between builds, written to the cache after a
 *                               kept build and loaded by a process that starts on the same document with the same engine, tree,
 *                               format and options (its identity, compared in full); the shadow of the save stack is dropped first,
 *                               as the next build would. The files on disk are not the session's (disk_current is false), so the
 *                               first build after a load writes them all; the start time (\time, \day, the PDF's dates) is the
 *                               session's, as across the builds of one `nutex serve`, and a session of another day is not loaded
 *   the pages a client shows    (5.67, pdfout.c, g_view) the range of pages a `nutex serve` client names, the pages it has, the record of
 *                               the PDF on disk and the writer's cache for page files: output only, outside the state (it outlives
 *                               a cold build) and never read by the engine. A page shipped while a pass executes (pdf_view_run,
 *                               around step 3 of session_build) is compared with it and may be written to a file of its own; the
 *                               document's file is made from the items alone, as before. With glyph pages (5.75, glyphs.c) the fonts
 *                               announced (their files' bytes, ids for the life of the process) and what each TFM name of the
 *                               state leads to (dropped with the state, pdf_free) are output only in the same way. The record of
 *                               the page files written (pagefiles.c: name, size, time, inode, for removing them when no server
 *                               serves them) is process state of the same kind, never read by a build
 *   the last BibTeX run         (5.72, bibbuild.c, Rec.bib) every file lookup of the last run (the name asked for, the file found
 *                               and its full bytes), the capacities and the .bbl and .blg it wrote: output only, never read by the
 *                               engine. A run is skipped only when all of them are found again, compared in full; otherwise BibTeX
 *                               runs, and it is a function of those inputs alone. Not saved with a session: the first build after
 *                               a load runs BibTeX again and writes the same bytes. The run of the last good build: a build that
 *                               fails puts back the run it began with (BibState.kept), as its files are the ones on disk. The last
 *                               Biber run (biberbuild.c, BiberBuild) is kept in the same way: its questions and their answers, its
 *                               status and the .bbl and .blg it wrote
 *   the last nuindex runs       (idxbuild.c, Rec.idx) for each index the last build made: its plan (index, style, output and
 *                               transcript names, sort locale), every file lookup of the run (the name asked for, found or not, the path and its
 *                               full bytes), its status and the files it wrote: output only, never read by the engine. A run is
 *                               reused only when its plan is the same and every lookup gives the same answer, compared in full;
 *                               otherwise nuindex runs, a function of those inputs alone. Not saved with a session (the first
 *                               build after a load runs it again and writes the same bytes); a build that fails puts back the runs
 *                               it began with (IdxState.kept), as BibTeX's are
 *   the outputs of a build     (stage.c, Rec.out) what the passes of a build write (the transcript, the files of \openout, the .bbl
 *                               and .blg, the removal of a file the last good build wrote and the pass did not) is staged in memory:
 *                               the later passes of the build read it in place of the disk (disk_look, ident.c, and Biber's and
 *                               BibTeX's reads), and the disk gets it only when the build ends well (build_end, rec_build.c); a build
 *                               that fails or is interrupted drops it. A staged file has the time it was staged, as a file just
 *                               written has. Empty between builds
 *   source lines of material    (5.90, sync.c) NestFrame.sync, where each line's material begins in a horizontal list (or the lines
 *                               of a display), lives inside one unit: at a checkpoint inside the outer paragraph the list is empty
 *                               and the level is made again where the next unit begins, which tags its list from the line it is on
 *                               just as the level pushed in that unit's place did. Node.sync and PdfItem.sync are values of the
 *                               nodes and pages (compared with them), and hold line ids (rec_sync_id), which move with their
 *                               lines as line marks do: a unit that made one is replayed only where it still names the line it
 *                               would read now (Body.made). Whether material is tagged reads PS_OUTPUT_ACTIVE. The page last
 *                               answered is not kept: a request reads the pages and the LINE cells as they are
 *   source columns              (5.91, sync.c) TexState.sync_file_at and sync_cs_at, InputLevel.sync_col, NestFrame.cols, LN.col: where in
 *                               its line a character token began, and the last control sequence read from the line and expanded.
 *                               Output only. sync_cs_at is reset when a line is read and when a file ends, so it holds nothing from
 *                               before the line being read and a unit (which begins with a line) finds it as a cold run does;
 *                               sync_file_at is reset when a file ends (5.94: a closer that ends on a loop stack keeps none of
 *                               another unit's); the rest are positions in the unit's own lines. Node.sync's column entries and PdfItem.gcodes are values
 *                               of the boxes and pages (compared with them), relative to their lines, so an edit elsewhere or a line
 *                               added above leaves them as they are
 *   the TeX tree                (tree.c, texlive.c) fixed for the session: every lookup is answered from an index made from TeX
 *                               Live's pinned catalogue (or a walk of NUTEX_TEXMF), whose roots are part of a saved session's identity.
 *                               A fetch in the middle of a build only puts on disk the file the index already named, with the bytes
 *                               the catalogue's checksum fixed, so the answer to a lookup is the same before and after it; a file read
 *                               is a FILE cell as any other. pdftex.map, which grows as packages are fetched, is derived data of the
 *                               writer (PdfState, read again when tree_generation changes): the line of every font looked up is the
 *                               one of a full installation once the packages texlive_font_map names are present
 *   fonts METAFONT makes        (mfont.c, pdfpk.c) a TFM or PK file made by METAFONT is a function of the files its run read, every
 *                               one read through the working directory's FILE cells or noted from the tree, in the command that
 *                               asked for it (\font, the first page that shows the font: FX_PDF_PK holds the resolution); METAFONT's
 *                               base (mfont.c, process state) is made from the tree alone. The PK files the writer uses (PdfState's
 *                               PkTable) are derived data, replaced at every lookup; the writer looks again for one it does not
 *                               hold. METAFONT's and GFtoPK's own state (mf_web.c, gftopk_web.c) lives inside one run
 * Everything else in TexState is transient inside one command or fixed for the run. */
#define _POSIX_C_SOURCE 200809L
#include "tex.h"
#include "record.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "record_int.h"
#include "stop.h"

static void cset_clear(CSet *c) { if (c->count) memset(c->k, 0, c->cap * sizeof *c->k); c->count = 0; }
void cset_add(CSet *c, Cell cell) {
    if (cset_has(c, cell)) return;
    if ((c->count + 1) * 2 > c->cap) {
        size_t ncap = c->cap ? c->cap * 2 : 64;
        uint64_t *old = c->k;
        size_t ocap = c->cap;
        c->k = xcalloc(ncap, sizeof *c->k);
        c->cap = ncap;
        for (size_t i = 0; i < ocap; ++i) if (old[i]) {
            size_t k = ((uint32_t)(old[i] - 1) * 2654435761u) & (ncap - 1);
            while (c->k[k]) k = (k + 1) & (ncap - 1);
            c->k[k] = old[i];
        }
        free(old);
    }
    size_t i = (cell * 2654435761u) & (c->cap - 1);
    while (c->k[i]) i = (i + 1) & (c->cap - 1);
    c->k[i] = (uint64_t)cell + 1;
    ++c->count;
}

/* The faults asked for by NUTEX_FAULT (record_int.h), read once by fault_parse. */
uint64_t fault_mask;
uint64_t fault_mask2;
bool trace_on;           /* NUTEX_TRACE=1: one line on stderr for every unit executed, replayed or skipped */

void fault_parse(void) {
    trace_on = getenv("NUTEX_TRACE") != NULL;
    const char *e = getenv("NUTEX_FAULT");
    static const struct { const char *name; uint64_t bit; } names[] = {
        {"reads", FAULT_READS}, {"levelreads", FAULT_LEVELREADS}, {"saveread", FAULT_SAVEREAD}, {"dlive", FAULT_DLIVE},
        {"dskip", FAULT_DSKIP}, {"lines", FAULT_LINES}, {"cols", FAULT_COLS},
        {"sstart", FAULT_SSTART}, {"align", FAULT_ALIGN}, {"holders", FAULT_HOLDERS}, {"gorder", FAULT_GORDER}, {"pageread", FAULT_GPAGEREAD}, {"gtouch", FAULT_GTOUCH}, {"gstate", FAULT_GSTATE}, {"errcount", FAULT_ERRCOUNT}, {"vappend", FAULT_VAPPEND}, {"linemark", FAULT_LINEMARK}, {"saveonly", FAULT_SAVEONLY}, {"kindread", FAULT_KINDREAD}, {"assigntest", FAULT_ASSIGNTEST},
        {"lineseen", FAULT_LINESEEN}, {"namefetch", FAULT_NAMEFETCH}, {"destseen", FAULT_DESTSEEN},
        {"destreport", FAULT_DESTREPORT}, {"objfold", FAULT_OBJFOLD}, {"cmpread", FAULT_CMPREAD}, {"boxread", FAULT_BOXREAD},
        {"oncestale", FAULT_ONCESTALE}, {"boxline", FAULT_BOXLINE}, {"linkpend", FAULT_LINKPEND},
        {"sessionread", FAULT_SESSIONREAD}, {"sonlybox", FAULT_SONLYBOX}, {"skipread", FAULT_SKIPREAD},
        {"annotpend", FAULT_ANNOTPEND}, {"printmark", FAULT_PRINTMARK},
        {"condframe", FAULT_CONDFRAME}, {"projargs", FAULT_PROJARGS},
        {"projifx", FAULT_PROJIFX}, {"spanold", FAULT_SPANOLD}, {"spanlevel", FAULT_SPANLEVEL}, {"spansave", FAULT_SPANSAVE},
        {"spanitem", FAULT_SPANITEM}, {"spancols", FAULT_SPANCOLS},
        {"pagekeep", FAULT_PAGEKEEP}, {"spanshift", FAULT_SPANSHIFT},
        {"openline", FAULT_OPENLINE}, {"spandread", FAULT_SPANDREAD}, {"fileread", FAULT_FILEREAD}, {"filesize", FAULT_FILESIZE}, {"openfirst", FAULT_OPENFIRST},
        {"fsizescan", FAULT_FSIZESCAN}, {"pagerun", FAULT_PAGERUN}, {"pagereorder", FAULT_PAGEREORDER},
        {"keybits", FAULT_KEYBITS}, {"seenwrite", FAULT_SEENWRITE},
        {"dfilter", FAULT_DFILTER}, {"peekshort", FAULT_PEEKSHORT}, {"editrange", FAULT_EDITRANGE},
        {"lazyundo", FAULT_LAZYUNDO}, {"lazywrite", FAULT_LAZYWRITE}, {"spaninput", FAULT_SPANINPUT},
        {"spanframe", FAULT_SPANFRAME}, {"dispgraf", FAULT_DISPGRAF}};
    fault_mask = 0;
    fault_mask2 = 0;
    if (!e) return;
    for (size_t i = 0; i < sizeof names / sizeof *names; ++i)
        if (strstr(e, names[i].name)) fault_mask |= names[i].bit;
    if (strstr(e, "syncabs") != NULL) {
        fault_mask2 |= FAULT2_SYNCABS;
    }
    if (strstr(e, "colsave") != NULL) {
        fault_mask2 |= FAULT2_COLSAVE;
    }
    if (strstr(e, "keptdiags") != NULL) {
        fault_mask2 |= FAULT2_KEPTDIAGS;
    }
    if (strstr(e, "boxcol") != NULL) {
        fault_mask2 |= FAULT2_BOXCOL;
    }
    if (strstr(e, "spancompose") != NULL) {
        fault_mask2 |= FAULT2_SPANCOMPOSE;
    }
    if (strstr(e, "spanchild") != NULL) {
        fault_mask2 |= FAULT2_SPANCHILD;
    }
    if (strstr(e, "spanfar") != NULL) {
        fault_mask2 |= FAULT2_SPANFAR;
    }
    if (strstr(e, "spandheld") != NULL) {
        fault_mask2 |= FAULT2_SPANDHELD;
    }
    if (strstr(e, "spandfold") != NULL) {
        fault_mask2 |= FAULT2_SPANDFOLD;
    }
    if (strstr(e, "spandadj") != NULL) {
        fault_mask2 |= FAULT2_SPANDADJ;
    }
    if (strstr(e, "spanpcells") != NULL) {
        fault_mask2 |= FAULT2_SPANPCELLS;
    }
    if (strstr(e, "loopctx") != NULL) {
        fault_mask2 |= FAULT2_LOOPCTX;
    }
    if (strstr(e, "looptail") != NULL) {
        fault_mask2 |= FAULT2_LOOPTAIL;
    }
    if (strstr(e, "loopkeep") != NULL) {
        fault_mask2 |= FAULT2_LOOPKEEP;
    }
    if (strstr(e, "loopspan") != NULL) {
        fault_mask2 |= FAULT2_LOOPSPAN;
    }
}

/* ---- small helpers ---- */

Frame *frame_retain(Frame *f) {
    if (f != NULL) {
        f->refs += 1;
    }
    return f;
}

void frame_release(Frame *f) {
    if (f == NULL) {
        return;
    }
    f->refs -= 1;
    if (f->refs != 0) {
        return;
    }
    for (size_t i = 0; i + 1 < f->depth; ++i) {
        FrameLevel *l = &f->lv[i];
        free(l->tokens);
        free(l->arg_lengths);
        free(l->args);
        free(l->line);
    }
    free(f->lv);
    free(f->places);
    free(f);
}

Conds *conds_retain(Conds *c) {
    if (c != NULL) {
        c->refs += 1;
    }
    return c;
}

void conds_release(Conds *c) {
    if (c == NULL) {
        return;
    }
    c->refs -= 1;
    if (c->refs != 0) {
        return;
    }
    free(c->entries);
    free(c);
}

/* The conditional stack now is c, in full (5.49): the conditionals open, their lines, the innermost one's limit, type and line. */
bool conds_match(const Conds *c, const TexState *s) {
    if (c->length != s->cond_length) {
        return false;
    }
    if (c->if_limit != s->if_limit || c->cur_if != s->cur_if || c->if_line != s->if_line) {
        return false;
    }
    for (size_t i = 0; i < c->length; ++i) {
        const CondEntry *a = &c->entries[i];
        const CondEntry *b = &s->cond[i];
        if (a->limit != b->limit || a->cur_if != b->cur_if || a->line != b->line) {
            return false;
        }
    }
    return true;
}

bool conds_same(const Conds *a, const Conds *b) {
    if (a->length != b->length) {
        return false;
    }
    if (a->if_limit != b->if_limit || a->cur_if != b->cur_if || a->if_line != b->if_line) {
        return false;
    }
    for (size_t i = 0; i < a->length; ++i) {
        const CondEntry *x = &a->entries[i];
        const CondEntry *y = &b->entries[i];
        if (x->limit != y->limit || x->cur_if != y->cur_if || x->line != y->line) {
            return false;
        }
    }
    return true;
}

/* A copy of the conditional stack as it is now (one reference). */
static Conds *conds_take(const TexState *s) {
    Conds *c = xcalloc(1, sizeof *c);
    c->refs = 1;
    c->length = s->cond_length;
    if (c->length > 0) {
        c->entries = xmalloc(c->length * sizeof *c->entries);
        memcpy(c->entries, s->cond, c->length * sizeof *c->entries);
    }
    c->if_limit = s->if_limit;
    c->cur_if = s->cur_if;
    c->if_line = s->if_line;
    return c;
}

/* The conditional stack becomes c (a replayed unit leaves the stack it left, 5.49). */
void conds_set(TexState *s, const Conds *c) {
    if (c->length > s->cond_capacity) {
        s->cond_capacity = c->length;
        s->cond = xrealloc(s->cond, s->cond_capacity * sizeof *s->cond);
    }
    if (c->length > 0) {
        memcpy(s->cond, c->entries, c->length * sizeof *s->cond);
    }
    s->cond_length = c->length;
    s->if_limit = c->if_limit;
    s->cur_if = c->cur_if;
    s->if_line = c->if_line;
}

/* The conditional stack as it is now (one reference), shared with the one of the last unit that began while it is the same. */
Conds *conds_now(Rec *R) {
    TexState *s = R->s;
    if (R->live_conds != NULL && conds_match(R->live_conds, s)) {
        return conds_retain(R->live_conds);
    }
    conds_release(R->live_conds);
    R->live_conds = conds_take(s);
    return conds_retain(R->live_conds);
}

static void retain_entry(TexState *s, const SaveEntry *e) { toktab_retain(s, entry_tok(s, e)); }          /* the live save stack */
static void release_entry(TexState *s, const SaveEntry *e) { toktab_release(s, entry_tok(s, e)); }
void rec_retain_entry(TexState *s, const SaveEntry *e) { toktab_rec_retain(s, entry_tok(s, e)); }       /* records */
void rec_release_entry(TexState *s, const SaveEntry *e) { toktab_rec_release(s, entry_tok(s, e)); }

/* The holder counts of a cell that changes from `old_value` to `value` (the new value first, in case they are the same list). */
__attribute__((noinline)) void cell_raw_holders(TexState *s, Cell cell, Value value, Value old_value) {
    uint32_t in = cell_tok_index(cell, value);
    uint32_t out = cell_tok_index(cell, old_value);
    toktab_retain(s, in);
    toktab_release(s, out);
}

void save_truncate(TexState *s, size_t length) {
    while (s->save_length > length) release_entry(s, &s->save[--s->save_length]);
}

void save_push_raw(TexState *s, const SaveEntry *e) {
    s->save = xgrow(s->save, &s->save_capacity, s->save_length + 1, sizeof *s->save, 64);
    s->save[s->save_length++] = *e;
    retain_entry(s, e);
}

bool entry_equal(const SaveEntry *a, const SaveEntry *b, bool lines) {
    if (a->kind != b->kind || a->group != b->group) return false;
    switch (a->kind) {
    case SAVE_RESTORE: return a->cell == b->cell && a->value == b->value && a->level == b->level;
    case SAVE_TOKEN: return a->value == b->value;
    default: return !lines || a->value == b->value;
    }
}

/* Sorts n keys in increasing order: insertion sort on runs of 16, then merging through a scratch array (qsort's call of a
 * comparison for each step was 7% of a cold build, from the bodies of the pieces). Also used when the radix counters would overflow. */
static void sort_u64_merge(uint64_t *keys, size_t n, int low) {
    enum { RUN_LENGTH = 16 };
    for (size_t run = 0; run < n; run += RUN_LENGTH) {
        size_t end = run + RUN_LENGTH;
        if (end > n) {
            end = n;
        }
        for (size_t i = run + 1; i < end; ++i) {
            uint64_t key = keys[i];
            size_t k = i;
            while (k > run && (keys[k - 1] >> low) > (key >> low)) {
                keys[k] = keys[k - 1];
                k -= 1;
            }
            keys[k] = key;
        }
    }
    if (n <= RUN_LENGTH) {
        return;
    }
    uint64_t *scratch = xmalloc(n * sizeof *scratch);
    uint64_t *from = keys;
    uint64_t *to = scratch;
    for (size_t width = RUN_LENGTH; width < n; width *= 2) {
        for (size_t left = 0; left < n; left += 2 * width) {
            size_t middle = left + width;
            if (middle > n) {
                middle = n;
            }
            size_t right = middle + width;
            if (right > n) {
                right = n;
            }
            size_t i = left;
            size_t k = middle;
            size_t out = left;
            while (i < middle && k < right) {
                if ((from[k] >> low) < (from[i] >> low)) {
                    to[out] = from[k];
                    k += 1;
                } else {
                    to[out] = from[i];
                    i += 1;
                }
                out += 1;
            }
            memcpy(to + out, from + i, (middle - i) * sizeof *to);
            out += middle - i;
            memcpy(to + out, from + k, (right - k) * sizeof *to);
        }
        uint64_t *swap = from;
        from = to;
        to = swap;
    }
    if (from != keys) {
        memcpy(keys, from, n * sizeof *keys);
    }
    free(scratch);
}

/* Sorts n keys in increasing order. From RADIX_MIN keys on, a least-significant-digit radix sort on digits of RADIX_BITS bits:
 * the keys of a piece's reads are a cell shifted by one with two flag bits above it (42 bits), so the counts of every digit
 * are taken in one pass and a digit that is the same in every key (the flags, most regions) costs no pass. The merge sort
 * was 6% of the instructions of a warm build that ran many pieces (roadmap 5.41). */
enum { RADIX_BITS = 11, RADIX_DIGITS = (64 + RADIX_BITS - 1) / RADIX_BITS, RADIX_BUCKETS = 1 << RADIX_BITS, RADIX_MIN = 256 };

/* Stable on bits [low, 64): ties stay in execution order, including in the small merge sort. */
static void sort_bits(uint64_t *keys, size_t n, int low) {
    if (n < RADIX_MIN || n > UINT32_MAX) {
        sort_u64_merge(keys, n, low);
        return;
    }
    uint64_t all_or = 0;
    uint64_t all_and = ~(uint64_t)0;
    for (size_t i = 0; i < n; ++i) {
        all_or |= keys[i];
        all_and &= keys[i];
    }
    uint64_t varying = all_or & ~all_and;              /* the bits that are not the same in every key */
    if ((varying >> low) == 0) {
        return;
    }
    uint32_t (*counts)[RADIX_BUCKETS] = xmalloc(RADIX_DIGITS * sizeof *counts);
    memset(counts, 0, RADIX_DIGITS * sizeof *counts);
    int digits = 0;
    int digit_shift[RADIX_DIGITS];
    for (int shift = low; shift < 64; shift += RADIX_BITS) {
        uint64_t mask = ((uint64_t)RADIX_BUCKETS - 1) << shift;
        if ((varying & mask) != 0) {
            digit_shift[digits] = shift;
            digits += 1;
        }
    }
    for (size_t i = 0; i < n; ++i) {
        uint64_t key = keys[i];
        for (int d = 0; d < digits; ++d) {
            uint32_t bucket = (uint32_t)((key >> digit_shift[d]) & (RADIX_BUCKETS - 1));
            counts[d][bucket] += 1;
        }
    }
    uint64_t *scratch = xmalloc(n * sizeof *scratch);
    uint64_t *from = keys;
    uint64_t *to = scratch;
    for (int d = 0; d < digits; ++d) {
        uint32_t *count = counts[d];
        uint32_t total = 0;
        for (uint32_t b = 0; b < RADIX_BUCKETS; ++b) {
            uint32_t here = count[b];
            count[b] = total;
            total += here;
        }
        int shift = digit_shift[d];
        for (size_t i = 0; i < n; ++i) {
            uint64_t key = from[i];
            uint32_t bucket = (uint32_t)((key >> shift) & (RADIX_BUCKETS - 1));
            to[count[bucket]] = key;
            count[bucket] += 1;
        }
        uint64_t *swap = from;
        from = to;
        to = swap;
    }
    if (from != keys) {
        memcpy(keys, from, n * sizeof *keys);
    }
    free(scratch);
    free(counts);
}

static void sort_u64(uint64_t *keys, size_t n) {
    sort_bits(keys, n, 0);
}

/* The high word holds the cell. Keep its accesses in order (compose_input_set). */
void sort_cell_accesses(uint64_t *keys, size_t n) {
    sort_bits(keys, n, 32);
}

/* Sorts n keys and drops repeats; returns how many are left. */
static size_t sort_unique_u64(uint64_t *keys, size_t n) {
    sort_u64(keys, n);
    size_t kept = 0;
    for (size_t i = 0; i < n; ++i) {
        if (kept == 0 || keys[i] != keys[kept - 1]) {
            keys[kept] = keys[i];
            kept += 1;
        }
    }
    return kept;
}

/* ---- keys in order without a sort (5.68) ---- */

/* The words of the level above one of n words: a bit for each. */
static size_t key_words_above(size_t n) {
    return (n + 63) / 64;
}

static uint64_t *key_words_grow(uint64_t *words, size_t old_n, size_t new_n) {
    uint64_t *grown = xrealloc(words, new_n * sizeof *grown);
    memset(grown + old_n, 0, (new_n - old_n) * sizeof *grown);
    return grown;
}

/* Plane p holds at least `needed` words of slots; the bits it holds stay where they are. */
static void key_plane_grow(KeyPlane *p, size_t needed) {
    size_t nl0 = p->nl0;
    if (nl0 == 0) {
        nl0 = 64;
    }
    while (nl0 < needed) {
        nl0 *= 2;
    }
    size_t old1 = key_words_above(p->nl0);
    size_t old2 = key_words_above(old1);
    size_t new1 = key_words_above(nl0);
    size_t new2 = key_words_above(new1);
    p->l0 = key_words_grow(p->l0, p->nl0, nl0);
    p->l1 = key_words_grow(p->l1, old1, new1);
    p->l2 = key_words_grow(p->l2, old2, new2);
    p->nl0 = nl0;
}

static void keybits_make(KeyBits *kb) {
    if (kb->planes != NULL) {
        return;
    }
    kb->planes = xcalloc(KEY_PLANES, sizeof *kb->planes);
    kb->touched = xmalloc(KEY_PLANES * sizeof *kb->touched);
    kb->ntouched = 0;
}

static void keybits_free(KeyBits *kb) {
    if (kb->planes == NULL) {
        return;
    }
    for (size_t i = 0; i < KEY_PLANES; ++i) {
        free(kb->planes[i].l0);
        free(kb->planes[i].l1);
        free(kb->planes[i].l2);
    }
    free(kb->planes);
    free(kb->touched);
    memset(kb, 0, sizeof *kb);
}

/* Whether every key of a set whose bits are `all_or` (all the keys or'd) has a plane: no bit between the cell and the flags, none above
 * the flags. */
static bool keys_have_planes(uint64_t all_or) {
    uint64_t above = all_or >> 45;
    uint64_t between = (all_or >> 33) & 0x7Fu;
    return above == 0 && between == 0;
}

static size_t key_plane_of(uint64_t key) {
    uint64_t flags = key >> 40;
    uint64_t region = (key >> KEY_SLOT_BITS) & 0xFFu;
    return (size_t)((flags << 8) | region);
}

static size_t key_slot_of(uint64_t key) {
    return (size_t)(key & (((uint64_t)1 << KEY_SLOT_BITS) - 1));
}

/* Puts `key` (which has a plane) in the set. */
static void keybits_put(KeyBits *kb, uint64_t key) {
    size_t pid = key_plane_of(key);
    KeyPlane *p = &kb->planes[pid];
    size_t slot = key_slot_of(key);
    size_t w0 = slot >> 6;
    if (w0 >= p->nl0) {
        key_plane_grow(p, w0 + 1);
    }
    if (!p->touched) {
        p->touched = true;
        kb->touched[kb->ntouched] = (uint16_t)pid;
        kb->ntouched += 1;
    }
    if (p->l0[w0] == 0) {
        size_t w1 = w0 >> 6;
        if (p->l1[w1] == 0) {
            size_t w2 = w1 >> 6;
            p->l2[w2] |= (uint64_t)1 << (w1 & 63);
        }
        p->l1[w1] |= (uint64_t)1 << (w0 & 63);
    }
    p->l0[w0] |= (uint64_t)1 << (slot & 63);
}

/* Takes every key out of the set into `out`, in increasing order, each once; returns how many. The set is empty afterwards. */
static size_t keybits_take(KeyBits *kb, uint64_t *out) {
    for (size_t i = 1; i < kb->ntouched; ++i) {
        uint16_t pid = kb->touched[i];
        size_t k = i;
        while (k > 0 && kb->touched[k - 1] > pid) {
            kb->touched[k] = kb->touched[k - 1];
            k -= 1;
        }
        kb->touched[k] = pid;
    }
    size_t n = 0;
    for (size_t t = 0; t < kb->ntouched; ++t) {
        size_t pid = kb->touched[t];
        KeyPlane *p = &kb->planes[pid];
        uint64_t base = ((uint64_t)(pid >> 8) << 40) | ((uint64_t)(pid & 0xFFu) << KEY_SLOT_BITS);
        size_t nl2 = key_words_above(key_words_above(p->nl0));
        for (size_t w2 = 0; w2 < nl2; ++w2) {
            uint64_t m2 = p->l2[w2];
            p->l2[w2] = 0;
            while (m2 != 0) {
                size_t w1 = w2 * 64 + (size_t)__builtin_ctzll(m2);
                m2 &= m2 - 1;
                uint64_t m1 = p->l1[w1];
                p->l1[w1] = 0;
                while (m1 != 0) {
                    size_t w0 = w1 * 64 + (size_t)__builtin_ctzll(m1);
                    m1 &= m1 - 1;
                    uint64_t m0 = p->l0[w0];
                    p->l0[w0] = 0;
                    if (FAULT(FAULT_KEYBITS) && pid < 256 && m1 == 0 && m2 == 0) {
                        m0 &= m0 - 1;           /* fault: the first value read of the last word of slots of a region is lost */
                    }
                    while (m0 != 0) {
                        out[n] = base | (uint64_t)(w0 * 64 + (size_t)__builtin_ctzll(m0));
                        n += 1;
                        m0 &= m0 - 1;
                    }
                }
            }
        }
        p->touched = false;
    }
    kb->ntouched = 0;
    return n;
}

/* Whether `key` (which has a plane) was in the set, which it is in afterwards. Only the bits of the slots are used: the caller takes
 * each key out again with keybits_forget. */
static bool keybits_seen(KeyBits *kb, uint64_t key) {
    KeyPlane *p = &kb->planes[key_plane_of(key)];
    size_t slot = key_slot_of(key);
    size_t w0 = slot >> 6;
    if (w0 >= p->nl0) {
        key_plane_grow(p, w0 + 1);
    }
    uint64_t bit = (uint64_t)1 << (slot & 63);
    bool was = (p->l0[w0] & bit) != 0;
    p->l0[w0] |= bit;
    return was;
}

static void keybits_forget(KeyBits *kb, uint64_t key) {
    KeyPlane *p = &kb->planes[key_plane_of(key)];
    size_t slot = key_slot_of(key);
    p->l0[slot >> 6] &= ~((uint64_t)1 << (slot & 63));
}

void paranoid_internal(const char *what) {
    fprintf(stderr, "NuTeX: PARANOID MISMATCH: %s\n", what);
    fflush(stderr);
    exit(99);
}

/* From this many keys on, the reads of a piece are put in order through R->ksort, below it sorted (a few dozen keys sort faster than
 * they go through the planes). */
enum { KEYBITS_MIN = 48 };

/* Puts the n keys in increasing order and drops repeats, as sort_unique_u64 does; returns how many are left. Paranoid mode makes the
 * keys again with the sort and stops where the two differ. */
static size_t keys_in_order(Rec *R, uint64_t *keys, size_t n) {
    if (n < KEYBITS_MIN) {
        return sort_unique_u64(keys, n);
    }
    uint64_t all_or = 0;
    for (size_t i = 0; i < n; ++i) {
        all_or |= keys[i];
    }
    if (!keys_have_planes(all_or)) {
        return sort_unique_u64(keys, n);
    }
    uint64_t *check = NULL;
    if (R->paranoid) {
        check = xmalloc(n * sizeof *check);
        memcpy(check, keys, n * sizeof *check);
    }
    keybits_make(&R->ksort);
    for (size_t i = 0; i < n; ++i) {
        keybits_put(&R->ksort, keys[i]);
    }
    size_t kept = keybits_take(&R->ksort, keys);
    if (check != NULL) {
        size_t expected = sort_unique_u64(check, n);
        bool same = expected == kept && memcmp(check, keys, kept * sizeof *keys) == 0;
        free(check);
        if (!same) {
            paranoid_internal("the reads of a piece put in order through bits differ from those sorted");
        }
    }
    return kept;
}

/* ---- the filter of a body's cells (5.68) ---- */

/* From this many reads and writes on, a body has a filter of its cells; a smaller one is tested key by key, which reads less. */
enum { CFILTER_MIN = 32 };

static void cfilter_put(uint64_t *words, uint32_t nwords, Cell cell) {
    uint64_t h = cfilter_hash(cell);
    words[cfilter_word(h, nwords)] |= cfilter_bits(h);
}

/* Makes the filter of body b's cells from its reads and writes as they are now (none below CFILTER_MIN of them). */
void body_filter_make(Body *b) {
    rheap_free(b->cfilter);
    b->cfilter = NULL;
    size_t keys = (size_t)b->nreads + b->nwrites;
    if (keys < CFILTER_MIN) {
        return;
    }
    uint32_t nwords = 1;
    /* Four bits per key: positives still search the actual reads and writes. */
    while ((size_t)nwords * 64 < keys * 4) {
        nwords *= 2;
    }
    struct BodyFilter *filter = rheap_zalloc(sizeof *filter + (size_t)nwords * sizeof *filter->words);
    uint64_t *words = filter->words;
    if (!FAULT(FAULT_DFILTER)) {
        for (uint32_t i = 0; i < b->nreads; ++i) {
            cfilter_put(words, nwords, (Cell)((b->reads[i] & ~READ_FLAGS) >> 1));     /* fault: the filter stays empty */
        }
        for (uint32_t i = 0; i < b->nwrites; ++i) {
            cfilter_put(words, nwords, b->writes[i].cell);
        }
    }
    filter->nwords = nwords;
    filter->reads = b->reads;
    filter->writes = b->writes;
    filter->nreads = b->nreads;
    filter->nwrites = b->nwrites;
    b->cfilter = filter;
}

bool body_filter_valid(const Body *b) {
    if (b->cfilter == NULL) {
        return false;
    }
    const struct BodyFilter *filter = b->cfilter;
    return filter->reads == b->reads && filter->nreads == b->nreads && filter->writes == b->writes && filter->nwrites == b->nwrites;
}

/* The first of the n sorted keys that is not below `key`. */
static uint32_t keys_lower_bound(const uint64_t *keys, uint32_t n, uint64_t key) {
    uint32_t lo = 0;
    uint32_t hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (keys[mid] < key) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/* The CM_ bit of a read key (record_int.h). */
uint8_t read_key_mask(uint64_t key) {
    if (key & READ_PROJ) {
        return CM_REFUSE;
    }
    if (key & READ_KIND) {
        return CM_KIND;
    }
    if (key & READ_SKIP) {
        return CM_SKIP;
    }
    if (key & READ_CMP) {
        return CM_VALUE;                    /* (conservative: a comparison holds where the value is the same) */
    }
    if (key & READ_FSIZE) {
        return CM_FSIZE;
    }
    if (key & 1) {
        return CM_LEVEL;
    }
    return CM_VALUE;
}

/* How body b reads `cell` (CM_ bits but CM_WRITE), with any flag (`values` false: its reads with no flag are left out). Its reads are
 * sorted, those of each flag together. */
uint8_t body_cell_mask(const Body *b, Cell cell, bool values) {
    static const uint64_t flags[] = {0, READ_KIND, READ_CMP, READ_SKIP, READ_PROJ, READ_FSIZE};
    uint8_t mask = 0;
    for (size_t f = 0; f < sizeof flags / sizeof *flags; ++f) {
        if (!values && flags[f] == 0) {
            continue;
        }
        uint64_t key = flags[f] | ((uint64_t)cell << 1);
        uint32_t at = keys_lower_bound(b->reads, b->nreads, key);
        while (at < b->nreads && (b->reads[at] >> 1) == (key >> 1)) {
            mask |= read_key_mask(b->reads[at]);
            at += 1;
        }
    }
    return mask;
}

/* Whether body b writes `cell`. */
bool body_writes_cell(const Body *b, Cell cell) {
    for (uint32_t i = 0; i < b->nwrites; ++i) {
        if (b->writes[i].cell == cell) {
            return true;
        }
    }
    return false;
}

/* Whether body b reads `cell`, with any flag, or writes it. Its reads are sorted, those of each flag together. */
bool body_holds_cell(const Body *b, Cell cell) {
    static const uint64_t flags[] = {0, READ_KIND, READ_CMP, READ_SKIP, READ_PROJ, READ_FSIZE};
    for (size_t f = 0; f < sizeof flags / sizeof *flags; ++f) {
        uint64_t key = flags[f] | ((uint64_t)cell << 1);
        uint32_t at = keys_lower_bound(b->reads, b->nreads, key);
        if (at < b->nreads && (b->reads[at] >> 1) == (key >> 1)) {
            return true;
        }
    }
    for (uint32_t i = 0; i < b->nwrites; ++i) {
        if (b->writes[i].cell == cell) {
            return true;
        }
    }
    return false;
}

static void d_rehash(DSet *d, size_t cap) {
    DEnt *old = d->e;
    size_t oldcap = d->cap;
    d->e = xcalloc(cap, sizeof *d->e);
    d->cap = cap;
    d->tomb = 0;
    for (size_t i = 0; i < oldcap; ++i) {
        if (old[i].used != 1) continue;
        size_t mask = cap - 1, k = (old[i].cell * 2654435761u) & mask;
        while (d->e[k].used) k = (k + 1) & mask;
        d->e[k] = old[i];
    }
    free(old);
}

static void d_put_raw(Rec *R, Cell cell, Value ov, uint32_t ol) {
    DSet *d = &R->d;
    DEnt *e = d_find(d, cell);
    if (e) { e->ov = ov; e->ol = ol; return; }
    if (!d->cap) {
        d_rehash(d, 64);
        d->bucket = xcalloc(D_BUCKETS, sizeof *d->bucket);
    } else if ((d->count + d->tomb + 1) * 2 > d->cap) d_rehash(d, d->count * 4 > d->cap ? d->cap * 2 : d->cap);
    size_t mask = d->cap - 1, i = (cell * 2654435761u) & mask;
    while (d->e[i].used == 1) i = (i + 1) & mask;
    if (d->e[i].used == 2) --d->tomb;
    d->e[i].used = 1; d->e[i].cell = cell; d->e[i].ov = ov; d->e[i].ol = ol;
    ++d->count;
    ++d->bucket[d_bucket(cell)];
    if ((long)d->count > R->st.d_peak) R->st.d_peak = (long)d->count;
}

static void d_del_raw(Rec *R, Cell cell) {
    DEnt *e = d_find(&R->d, cell);
    if (!e) return;
    e->used = 2;
    --R->d.count;
    ++R->d.tomb;
    --R->d.bucket[d_bucket(cell)];
}

/* While a unit is being replayed piece by piece, a piece may turn out not to follow the ones before it (a typesetting piece that reads
 * what a page piece run again changed): the changes made to D are taken back, newest first. */
static void d_journal(Rec *R, Cell cell) {
    if (!R->dj_on) return;
    R->dj = xgrow(R->dj, &R->djcap, R->ndj + 1, sizeof *R->dj, 64);
    DEnt *e = d_find(&R->d, cell);
    R->dj[R->ndj].cell = cell;
    R->dj[R->ndj].had = e != NULL;
    R->dj[R->ndj].ov = e ? e->ov : 0;
    R->dj[R->ndj].ol = e ? e->ol : 0;
    ++R->ndj;
}

void d_put(Rec *R, Cell cell, Value ov, uint32_t ol) { d_journal(R, cell); d_put_raw(R, cell, ov, ol); }
void d_del(Rec *R, Cell cell) { if (R->dj_on && !d_find(&R->d, cell)) return; d_journal(R, cell); d_del_raw(R, cell); }

/* D made the `n` entries `e` (a d_snapshot): NUTEX_CHECK_SPANS takes back the units it replayed for a comparison. */
void d_reset_to(Rec *R, const DEnt *e, size_t n) {
    DSet *d = &R->d;
    for (size_t i = 0; i < d->cap; ++i) {
        if (d->e[i].used == 1) {
            d_del_raw(R, d->e[i].cell);
        }
    }
    for (size_t i = 0; i < n; ++i) {
        d_put_raw(R, e[i].cell, e[i].ov, e[i].ol);
    }
}

static void d_journal_undo(Rec *R) {
    while (R->ndj) {
        struct DJ *j = &R->dj[--R->ndj];
        if (j->had) d_put_raw(R, j->cell, j->ov, j->ol); else d_del_raw(R, j->cell);
    }
}

/* ---- bodies ---- */

static void vop_free(VOp *v) { free(v->name); free(v->bytes); pdf_item_release(v->item); }

static void body_free(Rec *R, Body *b) {
    TexState *s = R->s;
    R->trim_owed += 1;
    for (uint32_t i = 0; i < b->nwrites; ++i) {
        toktab_rec_release(s, val_tok(s, b->writes[i].cell, b->writes[i].old_v));
        toktab_rec_release(s, val_tok(s, b->writes[i].cell, b->writes[i].new_v));
    }
    for (uint32_t i = 0; i < b->nstart; ++i) rec_release_entry(s, &b->sstart[i]);
    for (uint32_t i = 0; i < b->nend; ++i) rec_release_entry(s, &b->send[i]);
    for (uint32_t i = 0; i < b->nvops; ++i) vop_free(&b->vops[i]);
    for (uint32_t i = 0; i < b->nscript; ++i) if (b->script[i]) node_release(b->script[i]);
    rheap_free(b->cslot);
    rheap_free(b->script);
    rheap_free(b->sline);
    rec_reads_release(R, b->reads);
    body_array_free(b->writes);
    body_array_free(b->sstart);
    body_array_free(b->send);
    body_array_free(b->tr);
    body_array_free(b->vops);
    body_array_free(b->made);
    body_array_free(b->cmps);
    rheap_free(b->projs);
    rheap_free(b->ptok);
    rheap_free(b->dreport);
    rheap_free(b->cfilter);
    rheap_free(b);
}

void body_release(Rec *R, Body *b) {
    if (--b->refs == 0) body_free(R, b);
}

/* ---- hooks called from the interpreter ---- */

void push_read(Rec *R, uint64_t key) {
    Cell cell = (Cell)(key >> 1);
    if ((CELL_REGION(cell) == REGION_LINE || CELL_REGION(cell) == REGION_FILE) && !FAULT(FAULT_LINESEEN)) {
        cset_add(&R->locate_reads_seen, cell);
    }
    Cur *c = &R->cur;
    c->reads = xgrow(c->reads, &c->rcap, c->nreads + 1, sizeof *c->reads, 256);
    c->reads[c->nreads++] = key;
}

/* A kind read or a level read, which nothing reads back by its place in `reads` (only value reads are rewritten there: a save taken
 * back, a comparison): it is left out when the running segment holds it already, which the slot of its key says, checked against
 * `reads` itself (so that a record truncated, a segment that began since, or a cut taken back cannot make a stale slot count). A key
 * that collides is pushed again: the sort of the piece removes what is left. Thesis: about 2 of the 4.6 million reads a cold build
 * notes are repeated kind reads. */
static void push_read_once(Rec *R, uint64_t key) {
    Cur *c = &R->cur;
    size_t slot = (size_t)((key * 0x9E3779B97F4A7C15ull) >> (64 - READ_ONCE_BITS));
    size_t at = c->once_pos[slot];
    if (c->once_key[slot] == key && FAULT(FAULT_ONCESTALE)) {
        return;                                 /* fault: a slot is trusted without looking at the segment's reads */
    }
    if (c->once_key[slot] == key && at >= c->seg.r && at < c->nreads && c->reads[at] == key) {
        return;
    }
    push_read(R, key);
    c->once_key[slot] = key;
    c->once_pos[slot] = c->nreads - 1;
}

void rec_read_first(TexState *s, Cell cell) {
    s->regions[CELL_REGION(cell)].rstamp[CELL_INDEX(cell)] = s->rec_serial;
    Rec *R = s->rec;
    if (R && R->cur.open && FAULT(FAULT_GPAGEREAD) && R->cur.in_g && !R->cur.gonly) return;      /* fault: the reads of a page piece are not recorded */
    if (R && R->cur.open && !FAULT(FAULT_READS)) { push_read(R, (uint64_t)cell << 1); }
}

void rec_read_beyond(TexState *s, Cell cell) {
    Rec *R = s->rec;
    if (R && R->cur.open && !FAULT(FAULT_READS)) { push_read(R, (uint64_t)cell << 1); }
}

void rec_note_level_read(TexState *s, Cell cell) {
    Rec *R = s->rec;
    if (R && R->cur.open && !FAULT(FAULT_LEVELREADS)) {
        push_read_once(R, ((uint64_t)cell << 1) | 1);
    }
}

static void sonly_push(Cur *c, Cell cell, bool compare, size_t save_index, size_t read_pos, size_t wlog_pos) {
    if (c->nsonly == c->sonlycap) {
        c->sonlycap = 2 * c->sonlycap + 16;
        c->sonly = xrealloc(c->sonly, c->sonlycap * sizeof *c->sonly);
    }
    /* a save is made on top of the stack, after every entry kept here; a test at the boundary of its group may go below some */
    size_t at = c->nsonly;
    while (at > 0 && c->sonly[at - 1].save_index > save_index) {
        at -= 1;
    }
    if (at < c->nsonly) {
        memmove(&c->sonly[at + 1], &c->sonly[at], (c->nsonly - at) * sizeof *c->sonly);
    }
    c->nsonly += 1;
    SaveOnly *o = &c->sonly[at];
    o->cell = cell;
    o->compare = compare;
    o->resumed = false;
    o->save_index = save_index;
    o->read_pos = read_pos;
    o->wlog_pos = wlog_pos;
}

/* Whether e-TeX's test of an assignment to `cell` found its value in the running segment, in a group that has not ended. */
static bool sonly_compare_pending(const Cur *c, Cell cell) {
    for (size_t k = 0; k < c->nsonly; ++k) {
        if (c->sonly[k].compare && c->sonly[k].cell == cell) {
            return true;
        }
    }
    return false;
}

void rec_note_value_read(TexState *s, Cell cell) {
    Rec *R = s->rec;
    if (R && R->cur.open && !FAULT(FAULT_SAVEREAD)) {
        Cur *c = &R->cur;
        push_read(R, (uint64_t)cell << 1);
        /* called right after the first write of the cell and the save it made: that write is no longer blind; if it was blind,
         * or the one read before it was e-TeX's test of an assignment that found the value (rec_assign_test), the read is the
         * save's alone, and goes again if the segment restores the entry (rec_note_pop_entry) */
        if (c->nw == 0 || c->wlog[c->nw - 1].cell != cell) {
            return;
        }
        LogOld *w = &c->wlog[c->nw - 1];
        bool was_blind = w->blind;
        w->blind = false;
        if (s->save_length == 0) {
            return;
        }
        if (!was_blind && !sonly_compare_pending(c, cell)) {
            return;
        }
        sonly_push(c, cell, false, s->save_length - 1, c->nreads - 1, c->nw - 1);
    }
}

/* A save-only read is taken back: the read becomes a read of the level alone (which the local assignment or the test made anyway),
 * and the cell counts as unread in the segment, so that a read that follows is noted afresh. */
static void sonly_take_back(TexState *s, Cur *c, const SaveOnly *o) {
    c->reads[o->read_pos] = ((uint64_t)o->cell << 1) | 1;
    Region *r = &s->regions[CELL_REGION(o->cell)];
    size_t i = CELL_INDEX(o->cell);
    if (!FAULT(FAULT_SAVEONLY)) {
        r->rstamp[i] = 0;                       /* fault: a read of the restored value is not noted */
    }
}

/* A save-only read that went on after a box's cut was taken back (sonly_resume) is taken back: the cell holds what it held when the
 * segment began, and every write logged for it since the read's own is undone too. Such writes are logged when the box's segments, whose
 * serials differ, wrote the cell, or when a write after the box found their stamp; left in the log, the first of them would give the
 * piece a write of the cell with an old value that is not the one it found. The reads they made of it stay, which only makes the piece
 * read more. */
static void sonly_drop_later(Cur *c, const SaveOnly *o) {
    for (size_t i = o->wlog_pos + 1; i < c->nw; ++i) {
        if (c->wlog[i].cell == o->cell) {
            c->wlog[i].dropped = true;
        }
    }
}

/* Save entry `index` has been popped: a value restored to its cell (POP_RESTORED), one dropped because the cell was assigned
 * globally (POP_RETAINED), or the boundary of a group (POP_BOUNDARY). A save the running segment made as a save-only read, restored,
 * leaves the cell as it was when the segment began, with its old value never seen: the read is taken back, the first write is
 * dropped and the cell counts as unwritten. The end of the group in which e-TeX's test found the value a cell already had
 * (rec_assign_test) does the same for the test, when nothing in the segment has written the cell since: had the value been
 * another, the assignment would have saved it and the group would have restored it here. While \tracingrestores is positive the
 * restores are printed, and which ones there are depends on the values: nothing is taken back. */
void rec_note_pop_entry(TexState *s, size_t index, Cell cell, SavePop how) {
    Rec *R = s->rec;
    if (!R || !R->cur.open) {
        return;
    }
    Cur *c = &R->cur;
    /* the entries are by save index: those above `index` have been popped already (unmatched) and go; those at `index` are this one */
    size_t top = c->nsonly;
    while (top > 0 && c->sonly[top - 1].save_index > index) {
        top -= 1;
    }
    size_t bottom = top;
    while (bottom > 0 && c->sonly[bottom - 1].save_index == index) {
        bottom -= 1;
    }
    bool tracing = false;
    if (bottom < top) {
        tracing = (long)cell_get(s, CELL(REGION_INT, INT_TRACINGRESTORES)) > 0;
    }
    for (size_t k = bottom; k < top; ++k) {
        SaveOnly o = c->sonly[k];
        Region *r = &s->regions[CELL_REGION(o.cell)];
        size_t i = CELL_INDEX(o.cell);
        switch (how) {
        case POP_RESTORED:
            if (o.compare || o.cell != cell || tracing) {
                break;
            }
            sonly_take_back(s, c, &o);
            c->wlog[o.wlog_pos].dropped = true;
            if (o.resumed && !FAULT(FAULT_SONLYBOX)) {
                sonly_drop_later(c, &o);        /* fault: a write logged since by a box, or after it, is left as the cell's first */
            }
            r->wstamp[i] = 0;
            break;
        case POP_RETAINED:
            break;
        case POP_BOUNDARY:
            if (!o.compare || tracing || r->wstamp[i] == s->rec_serial) {
                break;
            }
            sonly_take_back(s, c, &o);
            break;
        }
    }
    c->nsonly = bottom;
}

/* What a READ_FSIZE key reads of a FILE content cell's value: the length of the file, -1 when there is none (5.60). The blobs of a
 * session are never freed, so the old value D keeps still names its bytes. */
long file_size_of(TexState *s, Value content) {
    if (content == 0) {
        return -1;
    }
    return (long)blob_get(s, (uint32_t)content)->length;
}

bool meaning_kind_plain(Value meaning) {
    return cmd_kind_plain(MEANING_CMD(meaning));
}

/* What pass_text sees of a meaning that is plain in the sense of meaning_kind_plain and is neither a conditional nor \fi, \else or
 * \or: nothing, and it goes on. */
bool meaning_kind_skip(Value meaning) {
    int cmd = MEANING_CMD(meaning);
    if (!meaning_kind_plain(meaning)) {
        return false;
    }
    if (cmd == CMD_IF_TEST || cmd == CMD_FI_OR_ELSE) {
        return false;
    }
    return true;
}

/* A read of a meaning's kind with key flag `flag`, unless its value has been read in this piece already, or the same read or a
 * stricter one: a READ_SKIP key passes only meanings that a READ_KIND key passes (meaning_kind_skip), so a kind read after a skip
 * read of the cell adds nothing. The read stamp is left as it is, so that a read of the value that follows is noted as one; the kind
 * and skip stamps (Region.kstamp, sstamp) say that the segment noted those keys, as the read stamp does for a value. */
static void note_meaning_kind(TexState *s, Cell cell, uint64_t flag) {
    Region *r = &s->regions[CELL_REGION(cell)];
    size_t i = CELL_INDEX(cell);
    if (i >= r->size) {
        region_grow(r, i + 1);                  /* (so that the read is the same kind of key whether or not the cell exists yet) */
    }
    if (r->rstamp[i] == s->rec_serial) {
        return;
    }
    if (r->sstamp[i] == s->rec_serial) {
        return;                                 /* (a skip read, which is also a kind read) */
    }
    if ((flag == READ_KIND || flag == READ_FSIZE) && r->kstamp[i] == s->rec_serial) {
        return;
    }
    Rec *R = s->rec;
    if (!R || !R->cur.open || FAULT(FAULT_READS)) {
        return;
    }
    push_read_once(R, flag | ((uint64_t)cell << 1));
    if (flag == READ_SKIP) {
        r->sstamp[i] = s->rec_serial;
    } else {
        r->kstamp[i] = s->rec_serial;
    }
}

/* The meaning of a control sequence in a macro's argument, or in a token list scanned without expansion, was looked at for its kind
 * alone, and it is plain (cmd_kind_plain; mouth.c, set_from_cs). The piece reads that much of it: a key of its own, which a meaning of
 * another kind fails in D (reusable_why). */
void rec_note_kind_read(TexState *s, Cell cell) {
    if (FAULT(FAULT_KINDREAD)) {
        return;                                 /* fault: the kind read is not noted */
    }
    note_meaning_kind(s, cell, READ_KIND);
}

/* A lookup of a disk file found its content cell (files.c, disk_content) for whether the file exists and how long it is, and nothing
 * else: \pdffilesize, and \input, whose bytes the units that read them depend on (rec_file_opened). The piece reads that much of the
 * cell (READ_FSIZE, 5.60), a key that another content of the same length passes in D (reusable_why). The kind stamp keeps it from
 * repeating in a segment (a FILE cell is never a meaning). */
void rec_note_file_size_read(TexState *s, Cell cell) {
    note_meaning_kind(s, cell, READ_FSIZE);
}

/* \input has just opened a disk file whose content cell it read for its length alone (rec_note_file_size_read). The bytes are read by
 * the segment that takes the next token from the input (rec_file_consumed, from get_next_slow), which comes right after the opening
 * unless the unit ends there, before the file's first line: an opener (5.57), whose replay opens the file again with the bytes it has
 * then, and whose next unit, anchored in that file, has its lines tested by the file's blocks and fresh_fits. A segment that reads
 * the bytes holds that read next to its read of the length, so that no piece or box record replays the bytes on the length alone.
 * TexState.file_length_pending says that the read is owed. */
void rec_file_opened(TexState *s, Cell cell) {
    Rec *R = s->rec;
    if (R == NULL || !R->cur.open) {
        return;
    }
    if (s->file_length_pending) {
        rec_file_consumed(s);                   /* (not expected: a token is taken from a file before another is opened) */
    }
    s->file_length_pending = true;
    s->file_length_cell = cell;
}

/* A token is about to be taken from the input after a file was opened (rec_file_opened): the running segment reads its bytes. */
void rec_file_consumed(TexState *s) {
    s->file_length_pending = false;
    Rec *R = s->rec;
    if (R == NULL || !R->cur.open) {
        return;
    }
    if (FAULT(FAULT_FILEREAD)) {
        return;                                 /* fault: the segment that reads the lines of a file it opened keeps its length alone */
    }
    (void)cell_get(s, s->file_length_cell);
}

/* The unit ends with the read of a file's bytes owed (rec_file_opened): before the first line of that file, nothing more is read (an
 * opener); anywhere else (a build that stopped there), the bytes are read. */

static void file_length_settle(Rec *R) {
    TexState *s = R->s;
    if (!s->file_length_pending) {
        return;
    }
    bool before_first_line = false;
    if (s->input_length > 0) {
        const InputLevel *top = s->input_top;
        if (top->kind == LV_FILE && fresh_now(s) && top->loc == 0 && top->line_number == 1) {
            before_first_line = true;
        }
    }
    if (before_first_line) {
        s->file_length_pending = false;
        return;
    }
    rec_file_consumed(s);
}

/* The meaning of a control sequence in conditional text being skipped (pass_text) was looked at for its kind alone, and it is plain
 * there (meaning_kind_skip): the piece reads that much of it (5.45). LaTeX skips the branches that test and set its scratch macros
 * (\ifx\@tempa\@tempb), whose values then do not matter to the piece. */
void rec_note_skip_read(TexState *s, Cell cell) {
    if (FAULT(FAULT_SKIPREAD)) {
        return;                                 /* fault: the read of a meaning in skipped text is not noted */
    }
    note_meaning_kind(s, cell, READ_SKIP);
}

/* get_r_token fetches the name a definition is about to give a meaning to (TexState.name_fetch): what the name means now changes
 * nothing that follows, so the fetch is not a read, unless an alignment entry could end there (align_state 0, where a meaning of &
 * or \cr inserts the template instead) or a scanner is running (where an \outer meaning is an error). */
bool rec_name_fetch_free(const TexState *s) {
    if (!s->name_fetch) {
        return false;
    }
    if (s->scanner_status != SCAN_NORMAL) {
        return false;
    }
    if (s->align_state == 0 && !FAULT(FAULT_NAMEFETCH)) {
        return false;                           /* fault: a fetch where an entry could end is not a read either */
    }
    return true;
}

/* ---- comparisons (5.38) ----
 *
 * An \ifnum, \ifdim or \ifodd reads cells to scan its operands, and what it does next depends on the outcome alone. When an operand
 * is a cell read as it is (a register, an integer or dimension parameter, through \numexpr or \dimexpr of that one term), or the
 * digits of a parameterless macro read straight through as a number, the piece's first read of that cell becomes a READ_CMP key with
 * a record of the comparison (CmpRec): a value of the cell in D fails the key only when the comparison, worked out again with the
 * value, comes out the other way (cmp_holds). Everything else the scan read (the meanings of \numexpr, of the macro's name looked at
 * for its kind of command, \tracingmacros) stays a read of a value. While the operands are scanned (TexState.cmp), each such read of
 * a cell counts as the piece's last: the cell is unread again at once, so that any other use of its value in the piece is noted
 * afresh, and the source of every value scanned is passed up (scan.c, expr.c) to the comparison, which keeps it only when the value
 * went to the operand unchanged. The key's flag, READ_CMP, is defined in record_int.h. */

/* The cell counts as not read in the running piece: a read that follows is noted. */
void cell_unread(TexState *s, Cell cell) {
    Region *r = &s->regions[CELL_REGION(cell)];
    size_t i = CELL_INDEX(cell);
    if (i < r->size) {
        r->rstamp[i] = 0;
    }
}

/* A read of a cell whose value may become an operand: `pos` is where the read is in the piece's record if it was the piece's first
 * (and with `unread` the cell is then unread again), or CMP_NO_READ. */
Value rec_cmp_read(TexState *s, Cell cell, uint32_t *pos, bool unread) {
    *pos = CMP_NO_READ;
    Rec *R = s->rec;
    if (!R || !R->cur.open) {
        return cell_get(s, cell);
    }
    Cur *c = &R->cur;
    size_t before = c->nreads;
    Value value = cell_get(s, cell);
    if (c->nreads != before + 1 || c->reads[before] != ((uint64_t)cell << 1) || before >= CMP_NO_READ) {
        return value;
    }
    *pos = (uint32_t)before;
    if (unread) {
        cell_unread(s, cell);
    }
    return value;
}

/* get_next has read the meaning of a macro while operands are scanned (set_from_cs), its token just read: `pos` as rec_cmp_read gives
 * it. The cell is left read: only a macro whose digits become an operand makes it unread (rec_cmp_macro). */
void rec_cmp_meaning(TexState *s, Cell cell, uint32_t pos) {
    CmpScan *k = &s->cmp;
    k->meaning_cell = cell;
    k->meaning_pos = pos;
    k->meaning_depth = s->input_length;
    k->meaning_index = 0;
    k->meaning_loc = 0;
    k->meaning_line = 0;
    if (s->input_length == 0) {
        return;
    }
    const InputLevel *top = &s->input[s->input_length - 1];
    k->meaning_index = top->index;
    k->meaning_loc = top->loc;
    k->meaning_line = top->line_number;
}

/* At the start of a macro call: whether the input stack is where it was just after the token whose meaning rec_cmp_meaning noted, so
 * that the call comes from that read and no other token has been read since. A read of the same name by get_next's fast path (the
 * meaning noted already in the piece) does not pass through set_from_cs: the place tells them apart. */
bool rec_cmp_fresh(const TexState *s) {
    const CmpScan *k = &s->cmp;
    if (k->meaning_pos == CMP_NO_READ || k->meaning_cell != CELL(REGION_MEANING, s->cur_cs) || s->input_length != k->meaning_depth) {
        return false;
    }
    if (s->input_length == 0) {
        return false;
    }
    const InputLevel *top = &s->input[s->input_length - 1];
    return top->index == k->meaning_index && top->loc == k->meaning_loc && top->line_number == k->meaning_line;
}

void rec_cmp_begin(TexState *s, CmpTrace *t) {
    memset(t, 0, sizeof *t);
    if (s->cmp.on) {
        s->cmp.spoiled = true;                  /* (a conditional among the operands of another: neither is recorded as a comparison) */
        return;
    }
    Rec *R = s->rec;
    if (!R || !R->cur.open) {
        return;
    }
    memset(&s->cmp, 0, sizeof s->cmp);
    s->cmp.on = true;
    s->cmp.meaning_pos = CMP_NO_READ;
    t->active = true;
    t->serial = s->rec_serial;
    t->errors = s->error_count;
    t->history = s->history;
}

void rec_cmp_operand(TexState *s, CmpTrace *t, int k, long value) {
    t->value[k] = value;
    if (!t->active) {
        return;
    }
    t->src[k] = s->cmp.src;
    s->cmp.src.kind = CMP_SRC_NONE;
}

/* The value of the digits of a macro's body, when the body is nothing but digits (category 12), which scan_int reads as one decimal
 * number without an error. */
static bool digits_body(const TokList *list, long *value) {
    if (list->length < 2 || list->tokens[0] != TOK_SPECIAL(SPEC_END_MATCH, 0)) {
        return false;
    }
    long v = 0;
    for (uint32_t i = 1; i < list->length; ++i) {
        Token t = list->tokens[i];
        if (t < TOK_CHAR(CAT_OTHER, '0') || t > TOK_CHAR(CAT_OTHER, '9')) {
            return false;
        }
        long d = (long)(t - TOK_CHAR(CAT_OTHER, '0'));
        if (v >= 214748364 && (v > 214748364 || d > 7)) {
            return false;                       /* (scan_int: "Number too big") */
        }
        v = v * 10 + d;
    }
    *value = v;
    return true;
}

/* A parameterless macro has been called while operands are scanned (macro_call); its level is on top of the input stack, its first
 * token at `first`. If its body is digits and its meaning was the piece's first read of the cell, its digits may be an operand. */
void rec_cmp_macro(TexState *s, const TokList *macro, size_t first, bool fresh) {
    CmpScan *k = &s->cmp;
    Cell cell = CELL(REGION_MEANING, s->warning_index);
    long value = 0;
    k->macro_on = false;
    if (!fresh || k->meaning_cell != cell || k->meaning_pos == CMP_NO_READ) {
        return;
    }
    if (first != 1 || !digits_body(macro, &value)) {
        return;
    }
    if ((long)cell_get(s, CELL(REGION_INT, INT_TRACINGMACROS)) > 0) {
        return;                                 /* (the body is in the transcript) */
    }
    k->macro_on = true;
    k->macro_serial += 1;
    k->macro_cell = cell;
    k->macro_pos = k->meaning_pos;
    k->macro_cmd = s->cur_cmd;
    k->macro_list = macro;
    k->macro_depth = s->input_length;
    k->macro_first = first;
    k->macro_digits = macro->length - 1;
    k->macro_next = 0;
    k->meaning_pos = CMP_NO_READ;
    cell_unread(s, cell);                       /* (any other use of the meaning in the piece is noted afresh) */
}

/* Which digit of that macro the token just read (cur_tok, on top of the input stack) is: read from the macro's level, or from the
 * level back_input made of one; -1 for any other token. */
long rec_cmp_digit_at_top(const TexState *s) {
    const CmpScan *k = &s->cmp;
    if (!k->macro_on || s->input_length == 0) {
        return -1;
    }
    const InputLevel *top = &s->input[s->input_length - 1];
    if (top->kind != LV_TOKENS) {
        return -1;
    }
    if (top->token_type == TT_MACRO && s->input_length == k->macro_depth && top->list == k->macro_list) {
        if (top->index < k->macro_first + 1 || top->index > top->count) {
            return -1;
        }
        if (top->tokens[top->index - 1] != s->cur_tok) {
            return -1;
        }
        return (long)(top->index - 1 - k->macro_first);
    }
    if (k->backup_on && top->token_type == TT_BACKED_UP && s->input_length == k->backup_depth && top->tokens == top->one &&
        top->count == 1 && top->index == 1 && top->one[0] == s->cur_tok) {
        return (long)k->backup_digit;
    }
    return -1;
}

/* back_input has put the token back on a level of its own; `digit` is which digit of the macro it is (rec_cmp_digit_at_top, asked
 * before), or -1. */
void rec_cmp_backed_up(TexState *s, long digit) {
    CmpScan *k = &s->cmp;
    if (digit < 0) {
        k->backup_on = false;
        return;
    }
    k->backup_on = true;
    k->backup_depth = s->input_length;
    k->backup_digit = (uint32_t)digit;
}

/* scan_int has taken the token just read as a digit of a decimal number. */
void rec_cmp_digit(TexState *s, CmpDigits *d) {
    CmpScan *k = &s->cmp;
    d->count += 1;
    long digit = rec_cmp_digit_at_top(s);
    if (digit < 0 || (uint32_t)digit != k->macro_next) {
        d->bad = true;
        return;
    }
    if (d->count == 1) {
        d->serial = k->macro_serial;
    } else if (d->serial != k->macro_serial) {
        d->bad = true;
        return;
    }
    k->macro_next += 1;
}

/* The source of a decimal number scan_int has read without an error, with no sign: the macro, when its digits were the number's,
 * each read once, in order. */
CmpSrc rec_cmp_digits_src(const TexState *s, const CmpDigits *d) {
    const CmpScan *k = &s->cmp;
    CmpSrc src;
    memset(&src, 0, sizeof src);
    src.kind = CMP_SRC_NONE;
    if (d->bad || !k->macro_on || d->count == 0 || d->serial != k->macro_serial) {
        return src;
    }
    if (d->count != k->macro_digits || k->macro_next != k->macro_digits) {
        return src;
    }
    src.kind = CMP_SRC_DIGITS;
    src.cell = k->macro_cell;
    src.read_pos = k->macro_pos;
    src.cmd = k->macro_cmd;
    return src;
}

/* The value of an operand with the cells as they are now; false when a macro is no longer one of digits. */
static bool cmp_operand_now(TexState *s, const CmpOp *op, long *value) {
    switch (op->kind) {
    case CMP_SRC_NONE:
        *value = op->value;
        return true;
    case CMP_SRC_CELL:
        *value = (long)cell_peek(s, op->cell);
        return true;
    case CMP_SRC_DIGITS: {
        Value meaning = cell_peek(s, op->cell);
        if (MEANING_CMD(meaning) != op->cmd) {
            return false;
        }
        return digits_body(toktab_get(s, (uint32_t)MEANING_OPERAND(meaning)), value);
    }
    }
    return false;
}

static bool cmp_outcome(const CmpRec *c, const long *v) {
    long a = v[0];
    long b = v[1];
    if (c->absolute) {
        a = labs(a);
        b = labs(b);
    }
    switch (c->test) {
    case '<':
        return a < b;
    case '=':
        return a == b;
    case '>':
        return a > b;
    case 'o':
        return (a & 1) != 0;
    }
    return !c->outcome;
}

/* Whether every comparison of the body with an operand from `cell` comes out as it did. */
static bool cmp_holds(TexState *s, const Body *b, Cell cell) {
    if (FAULT(FAULT_CMPREAD)) {
        return true;                            /* fault: a comparison that reads a changed cell is taken to come out the same */
    }
    for (uint32_t i = 0; i < b->ncmp; ++i) {
        const CmpRec *c = &b->cmps[i];
        bool reads_cell = false;
        for (int k = 0; k < c->nops; ++k) {
            if (c->op[k].kind != CMP_SRC_NONE && c->op[k].cell == cell) {
                reads_cell = true;
            }
        }
        if (!reads_cell) {
            continue;
        }
        long v[2] = {0, 0};
        for (int k = 0; k < c->nops; ++k) {
            if (!cmp_operand_now(s, &c->op[k], &v[k])) {
                return false;
            }
        }
        if (cmp_outcome(c, v) != c->outcome) {
            return false;
        }
    }
    return true;
}

/* The outcome of the comparison is known. If the piece's record is the one the scan began in and the scan raised no error, each operand
 * that came from a cell turns that cell's read into a READ_CMP key, and the comparison is noted. */
void rec_cmp_end(TexState *s, CmpTrace *t, int nops, char test, bool absolute, bool outcome) {
    if (!t->active) {
        return;
    }
    bool spoiled = s->cmp.spoiled;
    memset(&s->cmp, 0, sizeof s->cmp);
    Rec *R = s->rec;
    if (spoiled || !R || !R->cur.open || s->rec_serial != t->serial || s->error_count != t->errors || s->history != t->history) {
        return;
    }
    Cur *c = &R->cur;
    bool any = false;
    CmpRec rec;
    memset(&rec, 0, sizeof rec);
    rec.test = test;
    rec.absolute = absolute;
    rec.outcome = outcome;
    rec.nops = nops;
    for (int k = 0; k < nops; ++k) {
        CmpSrc src = t->src[k];
        rec.op[k].kind = CMP_SRC_NONE;
        rec.op[k].value = t->value[k];
        if (src.kind == CMP_SRC_NONE) {
            continue;
        }
        if (src.read_pos >= c->nreads || c->reads[src.read_pos] != ((uint64_t)src.cell << 1)) {
            return;                             /* (not the read it was: nothing is changed) */
        }
        rec.op[k].kind = src.kind;
        rec.op[k].cell = src.cell;
        rec.op[k].cmd = src.cmd;
        any = true;
    }
    if (!any) {
        return;
    }
    for (int k = 0; k < nops; ++k) {
        if (rec.op[k].kind != CMP_SRC_NONE) {
            c->reads[t->src[k].read_pos] = READ_CMP | ((uint64_t)rec.op[k].cell << 1);
        }
    }
    c->cmps = xgrow(c->cmps, &c->cmpcap, c->ncmp + 1, sizeof *c->cmps, 16);
    c->cmps[c->ncmp] = rec;
    c->ncmp += 1;
}

bool rec_fault_dest_seen(void) {
    return FAULT(FAULT_DESTSEEN) != 0;
}

bool rec_fault_page_keep(void) {
    return FAULT(FAULT_PAGEKEEP) != 0;
}

/* e-TeX's test of a local assignment (cell_assign_ex): a cell that already has the value assigned is left alone ("reassigning").
 * When this segment has not read the cell's value yet, the test need not stay a read. Where the assignment saves nothing either
 * way (the cell's level is the group's), the cell holds the value afterwards in both cases: the assignment is made with no test
 * (ASSIGN_TEST_SET). Otherwise an assignment that changes the cell saves its old value, which is a read (rec_note_value_read), and
 * one that finds the value there reads it; both reads are taken back if the segment closes the group too (rec_note_pop_entry),
 * since the cell is then as it was in either case, so that which of the two happened leaves the same record. The cells are those
 * that no command changes in place behind the save stack's back (boxes and \leftskip, \rightskip can be: cell_set_keep_level);
 * the others are tested as before (ASSIGN_TEST_READ). ASSIGN_TEST_SAME: the value was there, the assignment is done. */
AssignTest rec_assign_test(TexState *s, Cell cell, Value value) {
    CellRegion region = CELL_REGION(cell);
    bool kept_level = region == REGION_BOX || region == REGION_GLUE;
    bool assignable = region == REGION_MEANING || region == REGION_INT || region == REGION_DIMEN || region == REGION_MUGLUE ||
                      region == REGION_TOKS || region == REGION_COUNT || region == REGION_DIMENREG || region == REGION_SKIP ||
                      region == REGION_MUSKIP || region == REGION_TOKSREG || region == REGION_CATCODE || region == REGION_LCCODE ||
                      region == REGION_UCCODE || region == REGION_SFCODE || region == REGION_MATHCODE || region == REGION_DELCODE;
    if (kept_level || !assignable) {
        return ASSIGN_TEST_READ;
    }
    Region *r = &s->regions[region];
    size_t i = CELL_INDEX(cell);
    if (i >= r->size) {
        region_grow(r, i + 1);                  /* (as the assignment would: the test must not depend on whether it has been made) */
    }
    if (r->rstamp[i] == s->rec_serial) {
        return ASSIGN_TEST_READ;
    }
    Rec *R = s->rec;
    if (!R || !R->cur.open || FAULT(FAULT_READS) || FAULT(FAULT_LEVELREADS)) {
        return ASSIGN_TEST_READ;
    }
    if (r->level[i] == (uint32_t)s->group_depth) {
        return ASSIGN_TEST_SET;
    }
    if (r->data[i] != value) {
        return ASSIGN_TEST_SET;                 /* (the save it makes is the read) */
    }
    /* the value is there: a read of it and of its level, the first taken back at the end of the group (the boundary below the
     * entries above it) if nothing in the segment writes the cell before */
    size_t boundary = s->save_length;
    while (boundary > 0 && s->save[boundary - 1].kind != SAVE_BOUNDARY) {
        boundary -= 1;
    }
    r->rstamp[i] = s->rec_serial;
    push_read(R, (uint64_t)cell << 1);
    push_read(R, ((uint64_t)cell << 1) | 1);
    if (boundary == 0) {
        return ASSIGN_TEST_SAME;                /* (the level differs from group_depth, which is then above 0: not reached) */
    }
    Cur *c = &R->cur;
    if (FAULT(FAULT_ASSIGNTEST)) {
        c->reads[c->nreads - 2] = ((uint64_t)cell << 1) | 1;   /* fault: taken back at once, whether the group ends in the segment or not */
        r->rstamp[i] = 0;
        return ASSIGN_TEST_SAME;
    }
    sonly_push(c, cell, true, boundary - 1, c->nreads - 2, 0);
    return ASSIGN_TEST_SAME;
}

/* A read of a cell this piece has already written: noted when the write did not read it first (a relative write, the append of
 * files.c), since what the piece reads then depends on the value the cell had before the piece as well as on the piece. */
void rec_read_written(TexState *s, Cell cell) {
    const Region *r = &s->regions[CELL_REGION(cell)];
    size_t i = CELL_INDEX(cell);
    if (i >= r->size || r->wstamp[i] != s->rec_serial) {
        return;                                             /* not written in this piece: cell_get noted the read as usual */
    }
    Rec *R = s->rec;
    if (!R || !R->cur.open || FAULT(FAULT_READS)) {
        return;
    }
    push_read(R, (uint64_t)cell << 1);
}

void rec_write_first(TexState *s, Cell cell, bool level_read) {
    Region *r = &s->regions[CELL_REGION(cell)];
    size_t i = CELL_INDEX(cell);
    bool blind = r->rstamp[i] != s->rec_serial;
    r->wstamp[i] = r->rstamp[i] = s->rec_serial;
    Rec *R = s->rec;
    if (!R || !R->cur.open) return;
    Cur *c = &R->cur;
    c->wlog = xgrow(c->wlog, &c->wcap, c->nw + 1, sizeof *c->wlog, 128);
    LogOld *w = &c->wlog[c->nw++];
    w->cell = cell; w->value = r->data[i]; w->level = r->level[i]; w->blind = blind; w->dropped = false;
    if (r->holds_toks) toktab_rec_retain(s, cell_tok_index(cell, w->value));
    if (level_read && !FAULT(FAULT_LEVELREADS)) {
        push_read_once(R, ((uint64_t)cell << 1) | 1);
    }
}

/* A save-stack entry that was there when the unit (and the running segment) began is popped: it is an input of both. */
static void capture_entry(Rec *R, size_t index) {
    Cur *c = &R->cur;
    if (index < c->low) {
        c->cap = xgrow(c->cap, &c->capcap, c->ncap + 1, sizeof *c->cap, 32);
        c->cap[c->ncap++] = R->s->save[index];
        rec_retain_entry(R->s, &R->s->save[index]);
        c->low = index;
    }
    if (index < c->slow) {
        c->scap = xgrow(c->scap, &c->scapcap, c->nscap + 1, sizeof *c->scap, 32);
        c->scap[c->nscap++] = R->s->save[index];
        rec_retain_entry(R->s, &R->s->save[index]);
        c->slow = index;
    }
}

void rec_note_pop(TexState *s, size_t index) {
    Rec *R = s->rec;
    if (!R || !R->cur.open || (index >= R->cur.low && index >= R->cur.slow)) return;
    capture_entry(R, index);
}

void rec_note_save_read_all(TexState *s) {
    Rec *R = s->rec;
    if (!R || !R->cur.open) return;
    while (R->cur.low > 0 || R->cur.slow > 0) capture_entry(R, (R->cur.low > R->cur.slow ? R->cur.low : R->cur.slow) - 1);
}

static void push_vop(Rec *R, VOp v) {
    Cur *c = &R->cur;
    c->vops = xgrow(c->vops, &c->vcap, c->nv + 1, sizeof *c->vops, 8);
    c->vops[c->nv++] = v;
}

void rec_vop_new(TexState *s, const char *name) {
    Rec *R = s->rec;
    if (!R || !R->cur.open) return;
    VOp v = {true, 0, xmalloc(strlen(name) + 1), NULL, 0, NULL};
    memcpy(v.name, name, strlen(name) + 1);
    push_vop(R, v);
}

/* ---- the transcript as printed ----
 *
 * A body keeps what it printed, not the bytes: characters with their destination (log and terminal, log, terminal), line ends,
 * and TeX's two tests of the columns (print_nl's, and print_gap's before a file name, a page number or a message). Laid out from
 * the columns found (transcript_lay, which does what print.c's out_char and out_ln do), it gives the bytes and the columns the
 * piece would print there, so the columns are not an input of a piece. The codes: a byte other than TR_ESC is a character;
 * TR_ESC is followed by TR_ESC (the character 255), TR_DEST and the destination of the characters that follow, TR_LN, TR_NL and
 * one byte of flags, TR_GAP, the limit (4 bytes, little-endian, two's complement) and one byte of flags, or TR_MARK and the id of a
 * line mark (3 bytes, little-endian), which is laid out as the digits of the number its line has where it is laid out (5.48), or
 * TR_UNCOUNTED and a byte that is written without moving the columns (a leading byte of a character in a Unicode document, print.c). */
enum { TR_NL_TERM = 1, TR_NL_FILE = 2, TR_GAP_TERM = 1, TR_GAP_SPACE_IS_LN = 2 };

static void tr_push(Cur *c, uint8_t byte) {
    if (c->ntr == c->trcap) {
        c->trcap = c->trcap ? c->trcap * 2 : 256;
        c->tr = xrealloc(c->tr, c->trcap);
    }
    c->tr[c->ntr++] = byte;
}

void tr_dest(Cur *c, int dest) {
    if (c->tr_dest == dest) {
        return;
    }
    tr_push(c, TR_ESC);
    tr_push(c, TR_DEST);
    tr_push(c, (uint8_t)dest);
    c->tr_dest = dest;
}

void rec_print_char(TexState *s, int dest, int c) {
    Rec *R = s->rec;
    if (!R || !R->cur.open) {
        return;
    }
    tr_dest(&R->cur, dest);
    if (c == TR_ESC) {
        tr_push(&R->cur, TR_ESC);
    }
    tr_push(&R->cur, (uint8_t)c);
}

void rec_print_uncounted(TexState *s, int dest, int c) {
    Rec *R = s->rec;
    if (!R || !R->cur.open) {
        return;
    }
    tr_dest(&R->cur, dest);
    tr_push(&R->cur, TR_ESC);
    tr_push(&R->cur, TR_UNCOUNTED);
    tr_push(&R->cur, (uint8_t)c);
}

void rec_print_ln(TexState *s, int dest) {
    Rec *R = s->rec;
    if (!R || !R->cur.open) {
        return;
    }
    tr_dest(&R->cur, dest);
    tr_push(&R->cur, TR_ESC);
    tr_push(&R->cur, TR_LN);
}

void rec_print_nl(TexState *s, int dest, bool term_counts, bool file_counts) {
    Rec *R = s->rec;
    if (!R || !R->cur.open) {
        return;
    }
    uint8_t flags = 0;
    if (term_counts) {
        flags |= TR_NL_TERM;
    }
    if (file_counts) {
        flags |= TR_NL_FILE;
    }
    tr_dest(&R->cur, dest);
    tr_push(&R->cur, TR_ESC);
    tr_push(&R->cur, TR_NL);
    tr_push(&R->cur, flags);
}

void rec_print_gap(TexState *s, int dest, long limit, bool term_counts, bool space_is_ln) {
    Rec *R = s->rec;
    if (!R || !R->cur.open) {
        return;
    }
    if (limit < INT32_MIN || limit > INT32_MAX) {
        tex_fatal(s, "internal error: a column limit out of range (%ld)", limit);
    }
    uint32_t bits = (uint32_t)(int32_t)limit;
    uint8_t flags = 0;
    if (term_counts) {
        flags |= TR_GAP_TERM;
    }
    if (space_is_ln) {
        flags |= TR_GAP_SPACE_IS_LN;
    }
    tr_dest(&R->cur, dest);
    tr_push(&R->cur, TR_ESC);
    tr_push(&R->cur, TR_GAP);
    for (int i = 0; i < 4; ++i) {
        tr_push(&R->cur, (uint8_t)(bits >> (8 * i)));
    }
    tr_push(&R->cur, flags);
}

/* A line mark printed into the transcript, kept as the mark (print.c, 5.48); false when nothing is being recorded, and the printer
 * then prints the digits as characters, reading the line's cell. (The fault: the digits it has now are kept as characters, which
 * replays the old number after the line moved.) */
bool rec_print_mark(TexState *s, int dest, Token mark) {
    Rec *R = s->rec;
    if (!R || !R->cur.open) {
        return false;
    }
    uint32_t id = TOK_LINE_MARK_ID(mark);
    tr_dest(&R->cur, dest);
    if (FAULT(FAULT_PRINTMARK)) {
        char digits[LINE_DIGITS_MAX];
        size_t n = line_mark_digits_unread(s, mark, digits);
        for (size_t i = 0; i < n; ++i) {
            tr_push(&R->cur, (uint8_t)digits[i]);
        }
        return true;
    }
    tr_push(&R->cur, TR_ESC);
    tr_push(&R->cur, TR_MARK);
    tr_push(&R->cur, (uint8_t)(id & 0xFFu));
    tr_push(&R->cur, (uint8_t)((id >> 8) & 0xFFu));
    tr_push(&R->cur, (uint8_t)((id >> 16) & 0xFFu));
    return true;
}

/* The columns and the bytes of a lay-out; the state, whose LINE cells give the digits of a mark. */
typedef struct { StrBuf *log; int file_off, term_off, max; const TexState *s; } Layout;

static void lay_chars(Layout *o, int dest, const uint8_t *text, size_t n) {
    if (dest != PRINT_LOG) {
        o->term_off = (int)(((size_t)o->term_off + n) % (size_t)o->max);
    }
    if (dest == PRINT_TERM) {
        return;
    }
    while (n > 0) {
        size_t room = (size_t)(o->max - o->file_off);
        size_t take = n;
        if (take > room) {
            take = room;
        }
        strbuf_append_bytes(o->log, text, take);
        o->file_off += (int)take;
        text += take;
        n -= take;
        if (o->file_off == o->max) {
            strbuf_append(o->log, '\n');
            o->file_off = 0;
        }
    }
}

static void lay_ln(Layout *o, int dest) {
    if (dest != PRINT_LOG) {
        o->term_off = 0;
    }
    if (dest == PRINT_TERM) {
        return;
    }
    strbuf_append(o->log, '\n');
    o->file_off = 0;
}

/* Lays out n bytes of TR_ codes; false if they are damaged (an internal error for the caller). */
/* Whether the n bytes at tr are a transcript transcript_lay can lay out: every code complete, a destination given before anything
 * is printed, a known destination, and a line mark's id in range. A loaded session's transcripts are input from outside (session.c);
 * one that is not well formed makes the session not used, instead of an internal error when it is laid out. Pure: a loader thread
 * calls it. */
bool rec_transcript_well_formed(const uint8_t *tr, size_t n) {
    bool have_dest = false;
    size_t i = 0;
    while (i < n) {
        if (tr[i] != TR_ESC) {
            if (!have_dest) {
                return false;
            }
            i += 1;
            continue;
        }
        if (i + 1 >= n) {
            return false;
        }
        uint8_t op = tr[i + 1];
        i += 2;
        if (op == TR_DEST) {
            if (i >= n || tr[i] > PRINT_TERM) {
                return false;
            }
            have_dest = true;
            i += 1;
            continue;
        }
        if (!have_dest) {
            return false;
        }
        if (op == TR_ESC || op == TR_LN) {
            continue;
        }
        if (op == TR_NL || op == TR_UNCOUNTED) {
            if (i + 1 > n) {
                return false;
            }
            i += 1;
            continue;
        }
        if (op == TR_GAP) {
            if (i + 5 > n) {
                return false;
            }
            i += 5;
            continue;
        }
        if (op == TR_MARK) {
            if (i + 3 > n) {
                return false;
            }
            uint32_t id = (uint32_t)tr[i] | ((uint32_t)tr[i + 1] << 8) | ((uint32_t)tr[i + 2] << 16);
            if (id == 0 || id > LINE_MARK_ID_MAX) {
                return false;
            }
            i += 3;
            continue;
        }
        return false;
    }
    return true;
}

static bool transcript_lay(Layout *o, const uint8_t *tr, size_t n) {
    int dest = -1;
    size_t i = 0;
    while (i < n) {
        if (tr[i] != TR_ESC) {
            const uint8_t *esc = memchr(tr + i, TR_ESC, n - i);
            size_t run = n - i;
            if (esc) {
                run = (size_t)(esc - (tr + i));
            }
            if (dest < 0) {
                return false;
            }
            lay_chars(o, dest, tr + i, run);
            i += run;
            continue;
        }
        if (i + 1 >= n) {
            return false;
        }
        uint8_t op = tr[i + 1];
        i += 2;
        if (op == TR_ESC) {
            if (dest < 0) {
                return false;
            }
            uint8_t ff = TR_ESC;
            lay_chars(o, dest, &ff, 1);
            continue;
        }
        if (op == TR_DEST) {
            if (i >= n || tr[i] > PRINT_TERM) {
                return false;
            }
            dest = tr[i];
            i += 1;
            continue;
        }
        if (dest < 0) {
            return false;
        }
        if (op == TR_LN) {
            lay_ln(o, dest);
            continue;
        }
        if (op == TR_UNCOUNTED) {
            if (i >= n) {
                return false;
            }
            if (dest != PRINT_TERM) {
                strbuf_append(o->log, tr[i]);
            }
            i += 1;
            continue;
        }
        if (op == TR_NL) {
            if (i >= n) {
                return false;
            }
            uint8_t flags = tr[i];
            i += 1;
            bool term = o->term_off > 0 && (flags & TR_NL_TERM);
            bool file = o->file_off > 0 && (flags & TR_NL_FILE);
            if (term || file) {
                lay_ln(o, dest);
            }
            continue;
        }
        if (op == TR_GAP) {
            if (i + 5 > n) {
                return false;
            }
            uint32_t bits = (uint32_t)tr[i] | ((uint32_t)tr[i + 1] << 8) | ((uint32_t)tr[i + 2] << 16) | ((uint32_t)tr[i + 3] << 24);
            long limit = (long)(int32_t)bits;
            uint8_t flags = tr[i + 4];
            i += 5;
            if (o->term_off > limit) {
                lay_ln(o, dest);
                continue;
            }
            bool term = o->term_off > 0 && (flags & TR_GAP_TERM);
            if (!term && o->file_off == 0) {
                continue;
            }
            if (flags & TR_GAP_SPACE_IS_LN) {
                lay_ln(o, dest);
                continue;
            }
            uint8_t space = ' ';
            lay_chars(o, dest, &space, 1);
            continue;
        }
        if (op == TR_MARK) {
            if (i + 3 > n) {
                return false;
            }
            uint32_t id = (uint32_t)tr[i] | ((uint32_t)tr[i + 1] << 8) | ((uint32_t)tr[i + 2] << 16);
            i += 3;
            if (id == 0 || id > LINE_MARK_ID_MAX) {
                return false;
            }
            Value stored = cell_peek(o->s, CELL(REGION_LINE, id));
            if (stored <= 0) {
                return false;               /* (a mark in the timeline names a line of the source: 5.27's invariant) */
            }
            char digits[LINE_DIGITS_MAX];
            size_t ndigits = line_number_digits((long)(stored - 1), digits);
            lay_chars(o, dest, (const uint8_t *)digits, ndigits);
            continue;
        }
        return false;
    }
    return true;
}

/* Lays out transcript `tr` (TR_ codes, as a body keeps it) onto `out` from the columns *file_off and *term_off, and leaves them where
 * the layout ends; false if the codes are damaged. A span keeps its units' transcript so, and lays it out where it is applied
 * (rec_span.c), from the columns it finds there, as its units replayed one by one do. */
bool rec_transcript_lay(const TexState *s, StrBuf *out, int *file_off, int *term_off, const uint8_t *tr, size_t n) {
    Layout o = {out, *file_off, *term_off, s->max_print_line, s};
    if (!transcript_lay(&o, tr, n)) {
        return false;
    }
    *file_off = o.file_off;
    *term_off = o.term_off;
    return true;
}

/* The transcript of a body that is being made: what the unit printed from tr_from on. Paranoid mode checks that laying it out from
 * the columns the body began at gives the bytes that were printed (from log_from on) and the columns now. */
static void body_transcript(Rec *R, Body *b, size_t tr_from, Scal start, size_t log_from, size_t tr_to, size_t log_to, Scal end) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    b->ntr = tr_to - tr_from;
    b->tr = body_array(b->ntr, 1);
    if (b->ntr) {
        memcpy(b->tr, c->tr + tr_from, b->ntr);
    }
    if (!R->paranoid) {
        return;
    }
    StrBuf bytes = {0};
    Layout o = {&bytes, start.file_off, start.term_off, s->max_print_line, s};
    bool ok = transcript_lay(&o, b->tr, b->ntr);
    size_t printed = log_to - log_from;
    if (ok) {
        ok = bytes.length == printed && (printed == 0 || memcmp(bytes.data, s->logbuf.data + log_from, printed) == 0);
    }
    if (ok) {
        ok = o.file_off == end.file_off && o.term_off == end.term_off;
    }
    strbuf_free(&bytes);
    if (!ok) {
        tex_fatal(s, "internal error: the transcript of a piece laid out again is not what was printed");
    }
}

void rec_vop_append(TexState *s, long index, const uint8_t *bytes, size_t length) {
    Rec *R = s->rec;
    if (!R || !R->cur.open) return;
    VOp v = {false, (uint32_t)index, NULL, xmalloc(length), length, NULL};
    memcpy(v.bytes, bytes, length);
    push_vop(R, v);
}

/* A shipped page or a piece of document-level PDF text is an effect like a file operation (M8, pdfout.c). */
void rec_vop_item(TexState *s, PdfItem *item) {
    Rec *R = s->rec;
    if (!R || !R->cur.open) return;
    VOp v = {false, 0, NULL, NULL, 0, pdf_item_retain(item)};
    push_vop(R, v);
}

/* ---- line marks (docs/tex-core-roadmap.md 5.27) ----
 *
 * The id of the mark of a line of the root file or of a file read by \input (5.32), the file of each id (Rec.line_file), and the
 * number of the line (plus one) in the LINE cell of the id. The session keeps the map from (file, line) to ids for the files being
 * built; lines_move carries it to the new text of the root file and of the included files that changed at the start of a warm
 * build. */

void line_index_clear(LineIndex *x) {
    if (x->count) {
        memset(x->key, 0, x->cap * sizeof *x->key);
    }
    x->count = 0;
}

/* The key of line `line` of file `file` (Rec.fnames; 0 is the root file) in a LineIndex. */
long line_key(uint32_t file, long line) {
    return (long)(((uint64_t)file << 32) | (uint64_t)(uint32_t)line);
}

static uint32_t line_index_get(const LineIndex *x, long line_key_value) {
    if (x->count == 0) {
        return 0;
    }
    long key = line_key_value + 1;
    size_t mask = x->cap - 1;
    size_t i = ((size_t)key * 2654435761u) & mask;
    while (x->key[i] != 0) {
        if (x->key[i] == key) {
            return x->id[i];
        }
        i = (i + 1) & mask;
    }
    return 0;
}

/* Takes line (its line_key) out of the index when `id` holds it (another id holding it stays), moving the entries after it back so that
 * every entry stays reachable from its home slot (linear probing). */
void line_index_remove(LineIndex *x, long line_key_value, uint32_t id) {
    if (x->count == 0) {
        return;
    }
    long key = line_key_value + 1;
    size_t mask = x->cap - 1;
    size_t i = ((size_t)key * 2654435761u) & mask;
    while (x->key[i] != key) {
        if (x->key[i] == 0) {
            return;
        }
        i = (i + 1) & mask;
    }
    if (x->id[i] != id) {
        return;
    }
    size_t j = i;
    for (;;) {
        j = (j + 1) & mask;
        if (x->key[j] == 0) {
            break;
        }
        size_t home = ((size_t)x->key[j] * 2654435761u) & mask;
        bool stays = false;
        if (i <= j) {
            stays = i < home && home <= j;
        } else {
            stays = i < home || home <= j;
        }
        if (!stays) {
            x->key[i] = x->key[j];
            x->id[i] = x->id[j];
            i = j;
        }
    }
    x->key[i] = 0;
    x->id[i] = 0;
    x->count -= 1;
}

/* The id of line `line` of file `file`, or 0 when the line has none (cursor sync asks: 5.90). */
uint32_t rec_line_id_find(const Rec *R, uint32_t file, long line) {
    return line_index_get(&R->lines, line_key(file, line));
}

/* Enters a line (its line_key) â id; false if the line has an id already (which stays). */
bool line_index_put(LineIndex *x, long line_key_value, uint32_t id) {
    if ((x->count + 1) * 2 > x->cap) {
        size_t old_cap = x->cap;
        long *old_key = x->key;
        uint32_t *old_id = x->id;
        size_t cap = 64;
        if (old_cap > 0) {
            cap = old_cap * 2;
        }
        x->key = xcalloc(cap, sizeof *x->key);
        x->id = xcalloc(cap, sizeof *x->id);
        x->cap = cap;
        x->count = 0;
        for (size_t i = 0; i < old_cap; ++i) {
            if (old_key[i] != 0) {
                line_index_put(x, old_key[i] - 1, old_id[i]);
            }
        }
        free(old_key);
        free(old_id);
    }
    long key = line_key_value + 1;
    size_t mask = x->cap - 1;
    size_t i = ((size_t)key * 2654435761u) & mask;
    while (x->key[i] != 0) {
        if (x->key[i] == key) {
            return false;
        }
        i = (i + 1) & mask;
    }
    x->key[i] = key;
    x->id[i] = id;
    x->count += 1;
    return true;
}

/* The map from lines to ids, made again from the LINE cells (a line that two ids would name keeps the first: the second is gone). */
void line_index_rebuild(Rec *R) {
    TexState *s = R->s;
    line_index_clear(&R->lines);
    for (uint32_t id = 1; id <= R->nline_ids; ++id) {
        Cell cell = CELL(REGION_LINE, id);
        Value stored = cell_peek(s, cell);
        if (stored <= 0) {
            continue;
        }
        if (!line_index_put(&R->lines, line_key(R->line_file[id], (long)(stored - 1)), id)) {
            cell_init_raw(s, cell, 0);
        }
    }
}

/* The ids whose line is gone, to be handed out again: made when a build is kept or abandoned, never during one (the old timeline
 * of the build in progress may still name an id whose line the edit removed). */
void line_free_rebuild(Rec *R) {
    R->nline_free = 0;
    for (uint32_t id = R->nline_ids; id >= 1; --id) {
        if (cell_peek(R->s, CELL(REGION_LINE, id)) != 0) {
            continue;
        }
        R->line_free = xgrow(R->line_free, &R->line_free_cap, R->nline_free + 1, sizeof *R->line_free, 64);
        R->line_free[R->nline_free] = id;
        R->nline_free += 1;
    }
}

/* The id of line `line` of file `file`, handed out now if the line has none; 0 when every id is taken. */
static uint32_t line_id_of(Rec *R, uint32_t file, long line) {
    TexState *s = R->s;
    uint32_t id = line_index_get(&R->lines, line_key(file, line));
    if (id != 0) {
        return id;
    }
    if (R->nline_free > 0) {
        R->nline_free -= 1;
        id = R->line_free[R->nline_free];
    } else {
        if (R->nline_ids >= LINE_MARK_ID_MAX) {
            return 0;
        }
        R->nline_ids += 1;
        id = R->nline_ids;
    }
    if (id >= R->line_file_cap) {
        size_t cap = 256;
        while (cap <= id) {
            cap = cap * 2;
        }
        R->line_file = xrealloc(R->line_file, cap * sizeof *R->line_file);
        R->line_file_cap = cap;
    }
    R->line_file[id] = file;
    cell_init_raw(s, CELL(REGION_LINE, id), (Value)line + 1);
    line_index_put(&R->lines, line_key(file, line), id);
    return id;
}

/* The running unit made (or used) the id of line `line`: noted in Cur.made, relative to the unit's first line when the line is one of
 * the file the unit began in (`own_file`), else absolute. */
static void line_id_made(Rec *R, uint32_t id, long line, bool own_file) {
    if (!R->cur.open) {
        return;
    }
    Cur *c = &R->cur;
    c->made = xgrow(c->made, &c->madecap, c->nmade + 1, sizeof *c->made, 16);
    c->made[c->nmade].id = id;
    if (own_file) {
        c->made[c->nmade].offset = line - c->unit_line;
        c->made[c->nmade].absolute = false;
    } else {
        c->made[c->nmade].offset = line;
        c->made[c->nmade].absolute = true;
    }
    c->nmade += 1;
}

/* The mark of the line of the innermost file that the unit being executed is reading (the_toks_in_text), or 0 where a line number
 * is digits as before: without a session, and for a line of a file that is neither the root file nor the file on disk read by
 * \input that the unit began in (5.27, 5.32). A mark names a line of its file; the line's cell holds its number in this build. */
Token rec_line_mark(TexState *s) {
    Rec *R = s->rec;
    if (R == NULL) {
        return 0;
    }
    if (s->input_file == 0) {
        return 0;
    }
    const InputLevel *level = &s->input[s->input_file - 1];
    uint32_t file = 0;
    if (s->input_file != 1) {
        /* a line of an included file: only of the file the unit began in, whose lines move as the unit's first line (Unit.line) */
        if (!R->cur.open) {
            return 0;
        }
        if (level->kind != LV_FILE || !level->on_disk || level->name_code != 20) {
            return 0;
        }
        if (s->input_file - 1 != R->cur.anchor || level->serial != R->cur.anchor_serial) {
            return 0;
        }
        file = fname_id(R, level->name);
    }
    long line = level->line_number;
    uint32_t id = line_id_of(R, file, line);
    if (id == 0) {
        overflow(s, "line marks", LINE_MARK_ID_MAX);
    }
    bool own_file = s->input_file - 1 == R->cur.anchor && level->serial == R->cur.anchor_serial;
    line_id_made(R, id, line, own_file);
    return TOK_LINE_MARK(id);
}

/* The id of a line for cursor sync (roadmap 5.90): of the line being read in the innermost file, when that file is the root file or a
 * file read from disk by \input, else 0; also 0 when every id is taken (sync then finds nothing there; never an error). The id is
 * noted as made by the running unit as a line mark is (relative to its first line in the file it began in, else absolute), so that
 * the unit is replayed only where the id still names the line it would read now. */
uint32_t rec_sync_id(TexState *s) {
    Rec *R = s->rec;
    if (R == NULL || s->input_file == 0) {
        return 0;
    }
    const InputLevel *level = &s->input[s->input_file - 1];
    uint32_t file = 0;
    if (s->input_file != 1) {
        if (level->kind != LV_FILE || !level->on_disk || level->name_code != 20 || level->name == NULL) {
            return 0;
        }
        /* (the file of the last line asked for, kept: fname_id looks through every name) */
        if (R->sync_fname < R->nfnames && strcmp(R->fnames[R->sync_fname], level->name) == 0) {
            file = R->sync_fname;
        } else {
            file = fname_id(R, level->name);
            R->sync_fname = file;
        }
    }
    long line = level->line_number;
    if (line <= 0) {
        return 0;
    }
    uint32_t id = line_id_of(R, file, line);
    if (id == 0) {
        return 0;
    }
    bool own_file = R->cur.open && s->input_file - 1 == R->cur.anchor && level->serial == R->cur.anchor_serial;
    if (FAULT2(FAULT2_SYNCABS)) {
        own_file = false;
    }
    if (R->cur.open && R->cur.nmade > R->cur.seg.m && R->cur.made[R->cur.nmade - 1].id == id) {
        return id;                      /* (noted already in this piece: the lines of a paragraph ask for the same id again and again) */
    }
    line_id_made(R, id, line, own_file);
    return id;
}

/* Every token-list holder the recorder owns, for NUTEX_CHECK_REFS. */
void count_body(Rec *R, const Body *b, uint32_t *seen) {
    TexState *s = R->s;
    for (uint32_t i = 0; i < b->nwrites; ++i) {
        ++seen[val_tok(s, b->writes[i].cell, b->writes[i].old_v)];
        ++seen[val_tok(s, b->writes[i].cell, b->writes[i].new_v)];
    }
    for (uint32_t i = 0; i < b->nstart; ++i) ++seen[entry_tok(s, &b->sstart[i])];
    for (uint32_t i = 0; i < b->nend; ++i) ++seen[entry_tok(s, &b->send[i])];
}

static void count_unit_overrides(Rec *R, const Unit *u, uint32_t *seen, uint32_t tick) {
    if (u->span != NULL) {
        /* (a level-2 span has no pieces: span_count_all counts it, 5.85; the cells its placement keeps are the unit's) */
        span_adj_count(R->s, u->span_adj, u->nadj, seen);
        return;
    }
    if (u->share != NULL) {
        if (u->share->mark == tick) {
            return;                         /* (pieces shared with a copy, counted once: 5.54) */
        }
        u->share->mark = tick;
    }
    for (uint32_t p = 0; p < u->np; ++p)
        for (uint32_t k = 0; k < u->pc[p].nov; ++k) ++seen[val_tok(R->s, u->pc[p].body->writes[u->pc[p].ov[k].index].cell, u->pc[p].ov[k].value)];
}

void rec_count_holders(TexState *s, uint32_t *seen) {
    Rec *R = s->rec;
    if (!R || FAULT(FAULT_HOLDERS)) return;
    uint32_t tick = ++R->mark_tick;
    for (size_t i = 0; i < R->nunits; ++i) {
        count_unit_overrides(R, &R->units[i], seen, tick);
        loop_count(s, R->units[i].loop, seen, tick);
    }
    for (size_t i = 0; i < R->nn; ++i) {
        count_unit_overrides(R, &R->ntail[i], seen, tick);
        loop_count(s, R->ntail[i].loop, seen, tick);
    }
    for (size_t i = 0; i < R->nreplaced; ++i) {
        count_unit_overrides(R, &R->replaced[i], seen, tick);
        loop_count(s, R->replaced[i].loop, seen, tick);
    }
    loop_count(s, R->live_loop, seen, tick);
    loop_count(s, R->cur.loop, seen, tick);
    for (size_t i = 0; i < R->nunits; ++i) {
        for (uint32_t p = 0; p < R->units[i].np; ++p) { Body *b = R->units[i].pc[p].body; if (b->mark != tick) { b->mark = tick; count_body(R, b, seen); } }
    }
    for (size_t i = 0; i < R->nn; ++i) {
        for (uint32_t p = 0; p < R->ntail[i].np; ++p) { Body *b = R->ntail[i].pc[p].body; if (b->mark != tick) { b->mark = tick; count_body(R, b, seen); } }
    }
    for (size_t i = 0; i < R->nreplaced; ++i) {
        for (uint32_t p = 0; p < R->replaced[i].np; ++p) {
            Body *b = R->replaced[i].pc[p].body;
            if (b->mark != tick) {
                b->mark = tick;
                count_body(R, b, seen);
            }
        }
    }
    span_count_all(R, seen, tick);
    if (R->cur.open) {
        for (size_t i = 0; i < R->cur.nw; ++i) ++seen[val_tok(s, R->cur.wlog[i].cell, R->cur.wlog[i].value)];
        for (size_t i = 0; i < R->cur.ncap; ++i) ++seen[entry_tok(s, &R->cur.cap[i])];
        for (size_t i = 0; i < R->cur.nscap; ++i) ++seen[entry_tok(s, &R->cur.scap[i])];
        for (size_t i = 0; i < R->cur.npieces; ++i) {
            Body *b = R->cur.pieces[i];
            if (b->mark != tick) {          /* (a body an applied box record shares with an old unit holds its values once, 5.41) */
                b->mark = tick;
                count_body(R, b, seen);
            }
        }
        for (uint32_t k = 0; k < R->cur.nmarks; ++k) {
            /* the piece begun where a box began, whose cut is not made yet, and its reads and writes made there in paranoid mode */
            if (R->cur.marks[k].pre != NULL) {
                count_body(R, R->cur.marks[k].pre, seen);
            }
            if (R->cur.marks[k].shadow != NULL) {
                count_body(R, R->cur.marks[k].shadow, seen);
            }
        }
    }
    for (size_t i = 0; i < R->nshadow; ++i) ++seen[entry_tok(s, &R->shadow[i])];
    run_check_count(R, seen, tick);
}

/* ---- units ---- */

static void serial_bump(Rec *R) {
    TexState *s = R->s;
    if (R->serial_top < s->rec_serial) {
        R->serial_top = s->rec_serial;
    }
    R->serial_top += 1;
    if (R->serial_top == 0) {
        for (int r = 0; r < REGION_COUNT_; ++r) {
            Region *region = &s->regions[r];
            memset(region->rstamp, 0, region->size * sizeof(uint32_t));
            memset(region->wstamp, 0, region->size * sizeof(uint32_t));
            memset(region->kstamp, 0, region->size * sizeof(uint32_t));
            memset(region->sstamp, 0, region->size * sizeof(uint32_t));
        }
        R->serial_top = 1;
        R->serial_era += 1;
    }
    s->rec_serial = R->serial_top;
}

UFlags flags_take(TexState *s) {
    UFlags f = {s->unit_uses_line, s->unit_reads_save_line, s->unit_reads_history, s->unit_errors, s->unit_resets_errors, s->unit_fired};
    return f;
}
void flags_put(TexState *s, UFlags f) {
    s->unit_uses_line = f.line; s->unit_reads_save_line = f.saveline; s->unit_reads_history = f.hist;
    s->unit_errors = f.errors; s->unit_resets_errors = f.resets;
    s->unit_fired = f.fired;
}
UFlags flags_or(UFlags a, UFlags b) {
    return (UFlags){a.line || b.line, a.saveline || b.saveline, a.hist || b.hist, a.errors || b.errors, a.resets || b.resets,
                    a.fired || b.fired};
}

static bool reusable_why(Rec *R, size_t j, const Body *b, bool fast, long dline, const char **why);

/* Paranoid mode, at the start of a segment: would the old unit's piece with the same number have been replayed here? The cells the
 * pieces of this unit wrote so far are taken as equal (they are compared when their pieces end). */
static void para_begin_seg(Rec *R, bool g) {
    Cur *c = &R->cur;
    c->para_ok = false;
    if (!c->para_alive || R->para_j < 0) return;
    const Unit *old = &R->units[R->para_j];
    if (old->refused || c->para_idx >= old->np) { c->para_alive = false; return; }
    if (old->np == 1 && (old->pc[0].body->flags & F_PAGE) == 0) {
        /* the old unit was kept whole (the last unit, an error): the pieces made here at the boxes it holds (5.41) have nothing to be
         * compared with one by one; paranoid_compare compares the units */
        c->para_alive = false;
        return;
    }
    const Body *ob = old->pc[c->para_idx].body;
    if (((ob->flags & F_PAGE) != 0) != g) return;               /* an empty typesetting piece is not made: the next segment tries again */
    if (c->para_idx == 0 && !g) { c->para_ok = true; return; }  /* the first piece passed its test at the checkpoint */
    CSet ex = {0};
    for (size_t i = 0; i < c->nw; ++i) {
        if (c->wlog[i].dropped) {
            continue;               /* (a save taken back: the group restored the cell, which holds what it held before) */
        }
        if (cell_relative(c->wlog[i].cell)) {
            continue;               /* a relative write (an append, a count): the same one from another value leaves another (D says) */
        }
        cset_add(&ex, c->wlog[i].cell);
    }
    for (size_t i = 0; i < c->para_seen.cap; ++i) {
        if (c->para_seen.k[i] == 0) {
            continue;
        }
        Cell seen = (Cell)(c->para_seen.k[i] - 1);
        if (cell_relative(seen)) {
            continue;
        }
        cset_add(&ex, seen);
    }
    R->d_exempt = &ex;
    const char *why = NULL;
    c->para_ok = reusable_why(R, (size_t)R->para_j, ob, false, c->line - old->line, &why);
    R->d_exempt = NULL;
    free(ex.k);
}

/* A segment begins: its own record of first reads and writes, flags and history floor start empty. */
void seg_begin(Rec *R, bool g) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    serial_bump(R);
    c->seg = (Seg){g, c->nreads, c->nw, c->nv, s->logbuf.length, c->ntr, s->save_length, c->nmade, c->ncmp, c->nproj, scal_now(s), s->history, s->failed};
    c->tr_dest = -1;
    c->nsonly = 0;
    c->slow = s->save_length;
    for (size_t i = 0; i < c->nscap; ++i) rec_release_entry(s, &c->scap[i]);
    c->nscap = 0;
    s->hist_floor = 0;
    flags_put(s, (UFlags){0});
    if (R->paranoid) para_begin_seg(R, g);
}

/* The running segment ends: what it looked at joins what the unit looked at. */
void seg_end(Rec *R) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    c->segf = flags_take(s);
    c->segfloor = s->hist_floor;
    c->uf = flags_or(c->uf, c->segf);
    if (c->segfloor > c->ufloor) c->ufloor = c->segfloor;
}

static void cur_reset(Cur *c) {
    c->in_g = c->had_g = c->gonly = false;
    c->had_box = false;
    c->box_ordinal = 0;
    c->uf = (UFlags){0};
    c->ufloor = 0;
    for (size_t i = 0; i < c->nscript; ++i) if (c->script[i]) node_release(c->script[i]);
    c->nscript = 0;
    c->npieces = 0;
    c->para_alive = c->para_ok = false;
    c->para_idx = 0;
    if (c->para_seen.count) cset_clear(&c->para_seen);
}

/* The top of the input stack is a file just opened whose first line no token has come from yet (a checkpoint inside a line is taken
 * only there: mouth_file_fresh). */
bool fresh_now(const TexState *s) {
    const InputLevel *l = s->input_top;
    return s->input_length > 1 && l->kind == LV_FILE && l->loc <= l->limit;
}

/* The unit being recorded begins on the top level of the input stack (a file, at a checkpoint; before the root file is opened,
 * root_opened says it), in the frame below it (5.31). The files open now are the old ones for current_line_is_old. */
static void cur_anchor(Rec *R) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    frame_release(c->frame);
    c->frame = frame_retain(R->live);
    conds_release(c->conds);
    c->conds = conds_now(R);
    s->unit_cond_base = s->cond_length;
    s->unit_cond_low = s->cond_length;
    s->unit_cond_read = false;
    c->anchor = 0;
    if (s->input_length > 0) {
        c->anchor = s->input_length - 1;
        size_t base = loop_file_base(s);
        if (base != SIZE_MAX) {
            c->anchor = base;           /* (at a loop checkpoint, the file under the token levels: 5.93) */
        }
    }
    c->anchor_serial = s->input[c->anchor].serial;
    if (s->input_length == 0) {
        c->anchor_serial = s->input_top->serial;
    }
    loop_release(s, c->loop);
    c->loop = loop_retain(R->live_loop);
    c->loop_ctx = false;
    c->loop_keep = 0;
    c->births0 = s->level_births;
    s->unit_files = s->input_file;
    s->unit_anchor_serial = c->anchor_serial;
    c->fresh = false;
    c->fresh_limit = 0;
    c->fresh_char = 0;
    if (fresh_now(s)) {
        c->fresh = true;
        c->fresh_limit = s->input_top->limit;
        c->fresh_char = s->input_top->line[s->input_top->limit];
    }
}

static double trace_unit_t0;       /* for the trace: when the unit being executed began (ms) */

/* ---- a checkpoint inside the outer paragraph (roadmap 5.89) ----
 *
 * After a display, TeX's resume_after_display pushes a fresh horizontal list for the rest of the paragraph (after line_break(true) put
 * the lines before the display on the vertical list and build_page took them): nothing of the material before it is pending there.
 * The same holds after \noindent in outer vertical mode. While that list is still empty, the nest is the outer vertical list (cells)
 * and one horizontal level whose fields are a few numbers: a checkpoint may be taken there, with those numbers in the PS_PARA cells.
 * At every checkpoint the cells say what the nest holds above the outer list; at one in vertical mode they are all 0. */

/* The nest is the outer paragraph's empty list, in a state its cells can hold, at a checkpoint in file level `l`: the list is the outer
 * horizontal mode with nothing in it and nothing kept for it, and the line it began on is a line of that file at or before l's. */
bool outer_par_at_boundary(const TexState *s, const InputLevel *l) {
    if (s->mode != HMODE_ID || s->nest_len != 2 || s->nest[0].mode != VMODE_ID || s->nest[0].list.count != 0) {
        return false;
    }
    const NestFrame *f = &s->nest[1];
    if (f->mode != HMODE_ID || f->list.count != 0 || f->incompleat != NULL || f->delim_ptr != NULL || f->target != NULL ||
        f->ntraps != 0) {
        return false;
    }
    if (f->prev_depth != 0 || f->pg != 0 || f->box_context != 0 || f->spec_code != 0 || f->spec_dimen != 0 || f->saved_num != 0 ||
        f->saved_pre != 0 || f->group != 0 || f->target_field != 0) {
        return false;
    }
    if (f->mode_line <= 0 || f->mode_serial != l->serial || f->mode_line > l->line_number) {
        return false;           /* (a paragraph that began in another file, or with no file: its line would not move with this one) */
    }
    return true;
}

/* The checkpoint's PS_PARA cells from the nest (outer_par_at_boundary, or the outer vertical list alone): each is written only where it
 * changes. That is enough: every unit read PS_PARA where it began, and all of them where it was open (outer_par_resume), so a unit is
 * replayed only where the cells hold what they held when it was executed, and its writes take them to what they hold here. */
void outer_par_store(TexState *s, const InputLevel *l) {
    Value v[7] = {PARA_CLOSED, 0, 0, 0, 0, 0, 0};
    if (s->nest_len == 2) {
        const NestFrame *f = &s->nest[1];
        v[0] = PARA_OPEN;
        if (s->para_ignoring) {
            v[0] = PARA_IGNORING;
        }
        v[1] = f->space_factor;
        v[2] = f->clang;
        v[3] = f->lang0;
        v[4] = f->l_hyf;
        v[5] = f->r_hyf;
        v[6] = l->line_number - f->mode_line;
    }
    for (uint32_t i = 0; i < 7; ++i) {
        Cell cell = CELL(REGION_PSEUDO, PS_PARA + i);
        if (cell_peek(s, cell) != v[i]) {
            cell_set(s, cell, v[i], true);
        }
    }
}

/* The outer paragraph's empty list leaves the nest at a checkpoint: what the recorder does there (replays, the page pieces they run,
 * a lazy pause) finds the outer vertical list alone, as at any other checkpoint. outer_par_resume puts it back. */
void outer_par_lift(TexState *s) {
    if (s->nest_len != 2) {
        return;
    }
    pop_nest(s);
    s->para_ignoring = false;
}

/* A unit begins: it reads PS_PARA (whether it begins inside the outer paragraph), and when that is open the other cells, from which the
 * paragraph's empty list is made again on top of the outer vertical list. Its line is the line of the file the unit begins in that
 * lies PS_PARA_LINES lines before the one it begins on. */
static void outer_par_resume(Rec *R) {
    TexState *s = R->s;
    Value open = cell_get(s, CELL(REGION_PSEUDO, PS_PARA));
    if (open == PARA_CLOSED) {
        return;
    }
    if (open != PARA_OPEN && open != PARA_IGNORING) {
        tex_fatal(s, "internal error: PS_PARA holds %lld", (long long)open);
    }
    if (s->nest_len != 1 || s->mode != VMODE_ID || s->input_length == 0 || s->input_top->kind != LV_FILE) {
        tex_fatal(s, "internal error: a unit begins inside the outer paragraph where the nest or the input is not a checkpoint's");
    }
    Value sf = cell_get(s, CELL(REGION_PSEUDO, PS_PARA_SF));
    Value clang = cell_get(s, CELL(REGION_PSEUDO, PS_PARA_CLANG));
    Value lang0 = cell_get(s, CELL(REGION_PSEUDO, PS_PARA_LANG));
    Value l_hyf = cell_get(s, CELL(REGION_PSEUDO, PS_PARA_LHYF));
    Value r_hyf = cell_get(s, CELL(REGION_PSEUDO, PS_PARA_RHYF));
    Value lines = cell_get(s, CELL(REGION_PSEUDO, PS_PARA_LINES));
    const InputLevel *l = s->input_top;
    if (lines < 0 || lines >= l->line_number) {
        tex_fatal(s, "internal error: the outer paragraph began %lld lines before line %ld", (long long)lines, l->line_number);
    }
    push_nest(s, HMODE_ID);
    NestFrame *f = CURF(s);
    f->mode_line = l->line_number - (long)lines;
    f->mode_serial = l->serial;
    f->space_factor = (long)sf;
    f->clang = (long)clang;
    f->lang0 = (int)lang0;
    f->l_hyf = (int)l_hyf;
    f->r_hyf = (int)r_hyf;
    s->para_ignoring = open == PARA_IGNORING;
}

/* The record of a unit opened at byte `pos` of the source, on line `line` (`unit_line`: the line the unit is placed on); `g`: a record of
 * one page piece alone. What unit_begin and unit_begin_g share. */
static void unit_open(Rec *R, size_t pos, long line, long unit_line, bool g) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    c->open = true;
    cur_reset(c);
    box_marks_clear(s, c);
    s->link_unnumbered = NULL;
    s->annot_unnumbered = NULL;
    boxset_release(c->boxes);
    c->boxes = NULL;
    if (g) {
        c->gonly = true;
        c->in_g = true;
        c->had_g = true;
    }
    c->nreads = 0;
    c->nw = 0;
    c->ncap = 0;
    c->nv = 0;
    c->nscap = 0;
    c->ntr = 0;
    c->nmade = 0;
    c->ncmp = 0;
    c->nproj = 0;
    c->nptok = 0;
    c->has_dreport = false;
    c->ndreport = 0;
    c->s0 = s->save_length;
    c->low = s->save_length;
    c->log_start = s->logbuf.length;
    c->src_start = pos;
    c->ahead_end = 0;
    c->back_at = 0;
    c->ahead_serial = 0;
    c->ahead_tok = 0;
    c->nshown = 0;
    c->shown_overflow = false;
    s->file_length_pending = false;
    c->line = line;
    c->unit_line = unit_line;
    c->start = scal_now(s);
    c->history = s->history;
    c->failed = s->failed;
}

void unit_begin(Rec *R, size_t pos, long line) {
    R->s->unit_calls = 0;
    if (trace_on) {
        trace_unit_t0 = now_ms();
    }
    if (R->live_loop != NULL || (R->twin >= 0 && (size_t)R->twin < R->nunits && R->units[R->twin].loop != NULL)) {
        R->twin = -1;                   /* (box records are tried in units of a line alone: 5.93) */
    }
    unit_open(R, pos, line, line, false);
    R->cur.para_alive = R->para_j >= 0;
    cur_anchor(R);
    seg_begin(R, false);
    outer_par_resume(R);
}

/* A record of one page piece alone, for a replayed unit whose page state differs: the page builder runs on the script of the old piece. */
void unit_begin_g(Rec *R, size_t pos, long line, long unit_line) {
    unit_open(R, pos, line, unit_line, true);
    cur_anchor(R);
    seg_begin(R, true);
}

bool rec_script_mode(TexState *s) {
    Rec *R = s->rec;
    return R && R->cur.open && !R->cur.in_g;
}

/* ---- the pieces of a unit ---- */

uint64_t rec_no_elements[1];

/* ---- the read arrays of bodies (5.78) ---- */

static ReadArr *read_arr_of(uint64_t *keys) {
    return (ReadArr *)(void *)((char *)keys - offsetof(ReadArr, keys));
}

uint64_t *rec_reads_alloc(size_t n) {
    if (n > UINT32_MAX) {
        fputs("NuTeX: a body reads more than 2^32 cells\n", stderr);
        exit(2);
    }
    ReadArr *a = rheap_alloc(sizeof *a + (n + 1) * sizeof a->keys[0]);
    a->refs = 1;
    a->n = 0;
    a->room = (uint32_t)n;
    a->pooled = false;
    a->hash = 0;
    return a->keys;
}

uint64_t *rec_reads_retain(uint64_t *keys) {
    read_arr_of(keys)->refs += 1;
    return keys;
}

static uint64_t reads_hash(const uint64_t *keys, uint32_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    for (uint32_t i = 0; i < n; ++i) {
        h ^= keys[i];
        h *= 0xff51afd7ed558ccdull;
        h ^= h >> 32;
    }
    return h;
}

/* Doubles the pool's slots (16 at first), putting every array again. */
static void read_pool_grow(ReadPool *pool) {
    size_t cap = 16;
    if (pool->cap > 0) {
        cap = pool->cap * 2;
    }
    ReadArr **slot = xcalloc(cap, sizeof *slot);
    for (size_t i = 0; i < pool->cap; ++i) {
        ReadArr *a = pool->slot[i];
        if (a == NULL) {
            continue;
        }
        size_t j = (size_t)a->hash & (cap - 1);
        while (slot[j] != NULL) {
            j = (j + 1) & (cap - 1);
        }
        slot[j] = a;
    }
    free(pool->slot);
    pool->slot = slot;
    pool->cap = cap;
}

/* Takes a out of the pool: the arrays after it in its run move back so that every search still finds them. */
static void read_pool_remove(ReadPool *pool, const ReadArr *a) {
    size_t mask = pool->cap - 1;
    size_t i = (size_t)a->hash & mask;
    while (pool->slot[i] != a) {
        if (pool->slot[i] == NULL) {
            paranoid_internal("a pooled read array is not in the pool");
            return;
        }
        i = (i + 1) & mask;
    }
    pool->slot[i] = NULL;
    pool->count -= 1;
    size_t j = i;
    for (;;) {
        j = (j + 1) & mask;
        ReadArr *x = pool->slot[j];
        if (x == NULL) {
            return;
        }
        size_t home = (size_t)x->hash & mask;
        /* x may move to the hole at i unless its home lies cyclically in (i, j] */
        bool stays = false;
        if (i <= j) {
            stays = home > i && home <= j;
        } else {
            stays = home > i || home <= j;
        }
        if (!stays) {
            pool->slot[i] = x;
            pool->slot[j] = NULL;
            i = j;
        }
    }
}

void rec_reads_release(Rec *R, uint64_t *keys) {
    if (keys == NULL) {
        return;
    }
    ReadArr *a = read_arr_of(keys);
    a->refs -= 1;
    if (a->refs > 0) {
        return;
    }
    if (a->pooled) {
        read_pool_remove(&R->rpool, a);
    }
    rheap_free(a);
}

void rec_reads_pool(Rec *R, Body *b) {
    ReadArr *own = read_arr_of(b->reads);
    if (own->pooled || own->refs != 1 || b->nreads > own->room) {
        paranoid_internal("a read array pooled twice");
        return;
    }
    uint64_t h = reads_hash(b->reads, b->nreads);
    ReadPool *pool = &R->rpool;
    if (2 * (pool->count + 1) > pool->cap) {
        read_pool_grow(pool);
    }
    size_t mask = pool->cap - 1;
    size_t j = (size_t)h & mask;
    while (pool->slot[j] != NULL) {
        ReadArr *x = pool->slot[j];
        if (x->hash == h && x->n == b->nreads && memcmp(x->keys, b->reads, (size_t)b->nreads * sizeof x->keys[0]) == 0) {
            x->refs += 1;
            rheap_free(own);
            b->reads = x->keys;
            return;
        }
        j = (j + 1) & mask;
    }
    /* a new array: the room for the keys that sorting dropped is given back */
    if (own->room > b->nreads) {
        own = rheap_realloc(own, sizeof *own + ((size_t)b->nreads + 1) * sizeof own->keys[0]);
        own->room = b->nreads;
    }
    own->n = b->nreads;
    own->hash = h;
    own->pooled = true;
    pool->slot[j] = own;
    pool->count += 1;
    b->reads = own->keys;
}

/* The reads of a body: the n keys from `reads`, in order, without repeats, pooled. */
static void body_reads(Rec *R, Body *b, const uint64_t *reads, size_t n) {
    b->reads = rec_reads_alloc(n);
    b->nreads = 0;
    if (n > 0) {
        memcpy(b->reads, reads, n * sizeof *b->reads);
        b->nreads = (uint32_t)keys_in_order(R, b->reads, n);
    }
    rec_reads_pool(R, b);
}

/* The line marks of a body: the n entries of `made`, in order. */
void body_made(Body *b, const LineMade *made, size_t n) {
    b->made = body_array(n, sizeof *b->made);
    if (n > 0) {
        memcpy(b->made, made, n * sizeof *b->made);
    }
    b->nmade = (uint32_t)n;
}

/* The comparisons of a body: the n records of `cmps`, in order. */
static void body_cmps(Body *b, const CmpRec *cmps, size_t n) {
    b->cmps = body_array(n, sizeof *b->cmps);
    if (n > 0) {
        memcpy(b->cmps, cmps, n * sizeof *b->cmps);
    }
    b->ncmp = (uint32_t)n;
}

/* The macro bodies read whole of a body (5.51): the n records of `projs`, in order, with their tokens from `pool` in a pool of its own. */
void body_projs(Body *b, const ProjRec *projs, size_t n, const Token *pool) {
    b->projs = NULL;
    b->ptok = NULL;
    b->nproj = 0;
    b->nptok = 0;
    if (n == 0) {
        return;                                 /* (most bodies have none: no allocation) */
    }
    size_t total = 0;
    for (size_t i = 0; i < n; ++i) {
        total += projs[i].ntok;
    }
    b->projs = rheap_alloc((n + 1) * sizeof *b->projs);
    b->ptok = rheap_alloc((total + 1) * sizeof *b->ptok);
    size_t at = 0;
    for (size_t i = 0; i < n; ++i) {
        b->projs[i] = projs[i];
        b->projs[i].base = (uint32_t)at;
        if (projs[i].ntok > 0) {
            memcpy(b->ptok + at, pool + projs[i].base, projs[i].ntok * sizeof *pool);
        }
        at += projs[i].ntok;
    }
    b->nproj = (uint32_t)n;
    b->nptok = (uint32_t)total;
}

/* The writes of a body: the first entry of each cell in the n entries of `wlog` (not counting dropped ones), in the order of first writing (undo restores in
 * reverse), against the value the cell had where the piece ended: the value it has now, or the one `at_end` holds for it (a piece made
 * after its end, cut_make). A cell back at its old value and level is left out unless its write was blind. */
/* The first entry of each cell among the n entries of `wlog` that are not dropped, into `order` (room for n): their places, in the order
 * of first writing. Returns how many. */
static size_t writes_first_sorted(const LogOld *wlog, size_t n, uint64_t *order) {
    size_t nlive = 0;
    for (size_t i = 0; i < n; ++i) {
        if (wlog[i].dropped) {
            continue;
        }
        order[nlive] = ((uint64_t)wlog[i].cell << 32) | (uint64_t)i;        /* by cell, then by position */
        nlive += 1;
    }
    sort_u64(order, nlive);
    size_t nkeep = 0;
    uint64_t previous_cell = 0;
    for (size_t i = 0; i < nlive; ++i) {
        uint64_t cell = order[i] >> 32;
        if (i == 0 || cell != previous_cell) {
            order[nkeep] = order[i] & 0xFFFFFFFFu;              /* (nkeep <= i: the entry overwritten has been read) */
            nkeep += 1;
        }
        previous_cell = cell;
    }
    sort_u64(order, nkeep);
    return nkeep;
}

/* The first live entry of each cell among the n entries of `wlog`: their positions, in increasing order, go to `order`; returns how many.
 * A cell is marked in R->kseen at its first entry and every mark is taken back afterwards (5.68; the sort by cell and position that
 * did this, writes_first_sorted, is paranoid mode's check). */
static size_t writes_first(Rec *R, const LogOld *wlog, size_t n, uint64_t *order) {
    keybits_make(&R->kseen);
    size_t nkeep = 0;
    for (size_t i = 0; i < n; ++i) {
        if (wlog[i].dropped) {
            continue;
        }
        uint64_t key = (uint64_t)wlog[i].cell << 1;
        if (keybits_seen(&R->kseen, key)) {
            continue;
        }
        order[nkeep] = i;
        nkeep += 1;
    }
    for (size_t q = 0; q < nkeep; ++q) {
        if (FAULT(FAULT_SEENWRITE) && q == 0) {
            continue;                           /* fault: the mark of the first cell stays, and the next piece loses its write of it */
        }
        keybits_forget(&R->kseen, (uint64_t)wlog[order[q]].cell << 1);
    }
    if (R->paranoid) {
        uint64_t *check = xmalloc((n + 1) * sizeof *check);
        size_t expected = writes_first_sorted(wlog, n, check);
        bool same = expected == nkeep && (nkeep == 0 || memcmp(check, order, nkeep * sizeof *order) == 0);
        free(check);
        if (!same) {
            paranoid_internal("the first writes of a piece found through bits differ from those sorted");
        }
    }
    return nkeep;
}

/* Whether the first write `w` of a piece is one of its writes, against the value and level the cell had where the piece ended (the
 * cell's now, or those `at_end` holds for it), which go to *cv and *cl: a cell back at its old value and level is not, unless the
 * write was blind. */
static bool write_kept(const TexState *s, const LogOld *w, const VMap *at_end, Value *cv, uint32_t *cl) {
    const Region *r = &s->regions[CELL_REGION(w->cell)];
    size_t idx = CELL_INDEX(w->cell);
    *cv = r->data[idx];
    *cl = r->level[idx];
    if (at_end != NULL) {
        Value then_v = 0;
        uint32_t then_l = 0;
        if (vmap_get(at_end, w->cell, &then_v, &then_l)) {
            *cv = then_v;
            *cl = then_l;
        }
    }
    if (*cv == w->value && *cl == w->level && !w->blind) {
        return false;
    }
    return true;
}

static void body_writes(Rec *R, Body *b, const LogOld *wlog, size_t n, const VMap *at_end) {
    TexState *s = R->s;
    uint64_t *order = xmalloc((n + 1) * sizeof *order);
    size_t nkeep = writes_first(R, wlog, n, order);
    b->writes = body_array(nkeep, sizeof *b->writes);
    for (size_t q = 0; q < nkeep; ++q) {
        const LogOld *w = &wlog[order[q]];
        Value cv = 0;
        uint32_t cl = 0;
        if (!write_kept(s, w, at_end, &cv, &cl)) {
            continue;
        }
        WriteRec *o = &b->writes[b->nwrites];
        b->nwrites += 1;
        o->cell = w->cell;
        o->old_v = w->value;
        o->old_l = w->level;
        o->new_v = cv;
        o->new_l = cl;
        if (s->regions[CELL_REGION(w->cell)].holds_toks) {
            toktab_rec_retain(s, cell_tok_index(w->cell, w->value));
            toktab_rec_retain(s, cell_tok_index(w->cell, cv));
        }
    }
    free(order);
    /* about half of the first writes are not kept (the cell came back to its value): the array gives back their room (5.78) */
    if (b->nwrites == 0) {
        body_array_free(b->writes);
        b->writes = body_array(0, sizeof *b->writes);
    } else if (b->nwrites < nkeep) {
        b->writes = rheap_realloc(b->writes, (size_t)b->nwrites * sizeof *b->writes);
    }
}

static void vop_clone(VOp *to, const VOp *v) {
    *to = *v;
    if (v->name) { to->name = xstrdup(v->name); }
    if (v->bytes) { to->bytes = xmalloc(v->n + 1); memcpy(to->bytes, v->bytes, v->n); }
    if (v->item) to->item = pdf_item_retain(v->item);
}

/* A piece that can never be reused: it set the exit status without jumping (pdfTeX's report of a missing font at the end of the job), or
 * set `failed` without raising an error, which nothing replays. An error alone does not taint (F_ERRORS, 5.21). `failed_before`: the
 * value of `failed` when the piece began. */
static bool piece_tainted(const TexState *s, UFlags uf, bool failed_before) {
    if (s->exit_status) {
        return true;
    }
    bool fails_silently = s->failed && !failed_before && !uf.errors;
    return fails_silently;
}

/* The body of the segment that has just ended. The record of the unit (the write log, the captured save entries and the effects) stays as
 * it is: a piece holds its own references. */
/* The destination warnings the unit printed go with the body made next (the one whose transcript holds them). */
static void body_dreport(Cur *c, Body *b) {
    if (!c->has_dreport) {
        return;
    }
    b->has_dreport = true;
    b->ndreport = c->ndreport;
    b->dreport = rheap_alloc(c->ndreport + 1);
    if (c->ndreport > 0) {
        memcpy(b->dreport, c->dreport, c->ndreport);
    }
    c->has_dreport = false;
    c->ndreport = 0;
}

void rec_note_dest_report(TexState *s, const uint8_t *names, size_t length) {
    Rec *R = s->rec;
    if (!R || !R->cur.open) {
        return;
    }
    Cur *c = &R->cur;
    if (length > c->dreportcap) {
        c->dreportcap = length;
        c->dreport = xrealloc(c->dreport, c->dreportcap);
    }
    if (length > 0) {
        memcpy(c->dreport, names, length);
    }
    c->ndreport = length;
    c->has_dreport = true;
}

/* Whether the end-of-job report a replayed piece printed (the missing destinations, the \pdffontattr conflicts and the list of font
 * files, pdf_end_report) is the one this build would print: it is made again from the pages shipped so far (the final unit's pieces
 * have been applied) and compared byte for byte. */
static bool dreport_holds(Rec *R, const Body *b) {
    if (!b->has_dreport || FAULT(FAULT_DESTREPORT)) {
        return true;                            /* fault: the warnings of the old build are replayed as they were */
    }
    StrBuf now = {0};
    pdf_end_report(R->s, &now);
    bool same = now.length == b->ndreport;
    if (same && now.length > 0) {
        same = memcmp(now.data, b->dreport, now.length) == 0;
    }
    strbuf_free(&now);
    return same;
}

/* Whether the body of the running segment, if it ended now, would print nothing, write no file and have no flag but those body_apply
 * replays (box_memo_make), without making it. */
bool seg_keepable(Rec *R) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    const Seg *sg = &c->seg;
    UFlags uf = flags_take(s);
    bool keepable = c->ntr == sg->tr && c->nv == sg->v && !uf.hist && !uf.errors && !piece_tainted(s, uf, sg->failed0) &&
                    !c->has_dreport && s->hist_floor == 0 && !sg->g;
    return keepable;
}

/* How many reads and writes the body of the running segment would hold if it ended now (make_piece), without making it; its reads,
 * sorted (body_reads), go to *reads (*nreads of them; the caller frees them, or make_piece_read does). */
size_t seg_size_now(Rec *R, uint64_t **reads, size_t *nreads) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    const Seg *sg = &c->seg;
    size_t nr = c->nreads - sg->r;
    size_t nw = c->nw - sg->w;
    uint64_t *keys = xmalloc((nr + 1) * sizeof *keys);
    if (nr > 0) {
        memcpy(keys, c->reads + sg->r, nr * sizeof *keys);
    }
    size_t unique = keys_in_order(R, keys, nr);
    size_t size = unique;
    uint64_t *order = xmalloc((nw + 1) * sizeof *order);
    size_t nkeep = writes_first(R, c->wlog + sg->w, nw, order);
    for (size_t q = 0; q < nkeep; ++q) {
        Value cv = 0;
        uint32_t cl = 0;
        if (write_kept(s, &c->wlog[sg->w + order[q]], NULL, &cv, &cl)) {
            size += 1;
        }
    }
    free(order);
    *reads = keys;
    *nreads = unique;
    return size;
}

/* Where the record stands now: the start of a segment that would begin here. */
Seg seg_here(Rec *R, bool g) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    Seg here = {g, c->nreads, c->nw, c->nv, s->logbuf.length, c->ntr, s->save_length, c->nmade, c->ncmp, c->nproj, scal_now(s), s->history, s->failed};
    return here;
}

/* The part of the body of the segment that has just ended (seg_end) that is made from the state now: the save stack (what the segment
 * popped from below where it began, its inputs, and what stands above the lowest depth it reached), the scalars, the flags, the
 * destination warnings. The rest, made from the raw record (piece_fill), may be made later (cut_make, roadmap 5.46). */
Body *piece_head(Rec *R) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    const Seg *sg = &c->seg;
    Body *b = rheap_zalloc(sizeof *b);
    b->refs = 1;
    b->line0 = c->unit_line;
    body_dreport(c, b);
    b->low = (uint32_t)c->slow;
    b->nstart = (uint32_t)c->nscap;
    b->sstart = body_array(c->nscap, sizeof *b->sstart);
    for (size_t i = 0; i < c->nscap; ++i) {
        b->sstart[i] = c->scap[c->nscap - 1 - i];     /* the holds move over */
    }
    c->nscap = 0;
    b->nend = (uint32_t)(s->save_length - c->slow);
    b->send = body_array(b->nend, sizeof *b->send);
    for (uint32_t i = 0; i < b->nend; ++i) {
        b->send[i] = s->save[c->slow + i];
        rec_retain_entry(s, &b->send[i]);
    }
    b->in = sg->start;
    b->in_history = sg->hist0;
    b->out = scal_now(s);
    b->hist_floor = c->segfloor;
    UFlags uf = c->segf;
    if (uf.line) {
        b->flags |= F_USES_LINE;
    }
    if (uf.saveline) {
        b->flags |= F_SAVE_LINE;
    }
    if (uf.hist) {
        b->flags |= F_HISTORY;
    }
    if (uf.errors) {
        b->flags |= F_ERRORS;
    }
    if (piece_tainted(s, uf, sg->failed0)) {
        b->flags |= F_TAINT;
    }
    if (uf.resets) {
        b->flags |= F_RESETS_ERRORS;
    }
    if (uf.fired) {
        b->flags |= F_FIRED;
    }
    if (sg->g) {
        b->flags |= F_PAGE;
        /* (copied at their size into the recorder's heap: the running arrays stay for the next piece, 5.86) */
        b->script = NULL;
        b->sline = NULL;
        if (c->script != NULL) {
            b->script = rheap_alloc((c->nscript + 1) * sizeof *b->script);
            b->sline = rheap_alloc((c->nscript + 1) * sizeof *b->sline);
            memcpy(b->script, c->script, c->nscript * sizeof *b->script);
            memcpy(b->sline, c->sline, c->nscript * sizeof *b->sline);
        }
        b->nscript = (uint32_t)c->nscript;
        c->nscript = 0;
    }
    return b;
}

/* The part of a body made from the raw record: the segment from `sg` to `end` (where the next began), its reads, its writes against the
 * values at its end (the values now, or those `at_end` holds), its line marks, comparisons, transcript and file operations. */
void piece_fill(Rec *R, Body *b, const Seg *sg, const Seg *end, const VMap *at_end) {
    Cur *c = &R->cur;
    if (b->reads == NULL) {
        body_reads(R, b, c->reads + sg->r, end->r - sg->r);
    }
    body_writes(R, b, c->wlog + sg->w, end->w - sg->w, at_end);
    body_made(b, c->made + sg->m, end->m - sg->m);
    body_cmps(b, c->cmps + sg->cm, end->cm - sg->cm);
    body_projs(b, c->projs + sg->pj, end->pj - sg->pj, c->ptok);
    body_transcript(R, b, sg->tr, sg->start, sg->log, end->tr, end->log, end->start);
    b->nvops = (uint32_t)(end->v - sg->v);
    b->vops = body_array(b->nvops, sizeof *b->vops);
    for (uint32_t i = 0; i < b->nvops; ++i) {
        vop_clone(&b->vops[i], &c->vops[sg->v + i]);
    }
}

/* The body of the segment that has just ended (seg_end). The record of the unit (the write log, the captured save entries and the
 * effects) stays as it is: a piece holds its own references. */
Body *make_piece(Rec *R) {
    Cur *c = &R->cur;
    Body *b = piece_head(R);
    Seg end = seg_here(R, c->seg.g);
    piece_fill(R, b, &c->seg, &end, NULL);
    return b;
}

/* make_piece, with the segment's reads sorted already (seg_size_now): the body pools them, and the array is freed. */
Body *make_piece_read(Rec *R, uint64_t *reads, size_t nreads) {
    Cur *c = &R->cur;
    Body *b = piece_head(R);
    b->reads = rec_reads_alloc(nreads);
    if (nreads > 0) {
        memcpy(b->reads, reads, nreads * sizeof *reads);
    }
    free(reads);
    b->nreads = (uint32_t)nreads;
    rec_reads_pool(R, b);
    Seg end = seg_here(R, c->seg.g);
    piece_fill(R, b, &c->seg, &end, NULL);
    return b;
}

/* A typesetting piece that did and saw nothing is not kept. */
bool piece_empty(const Body *b) {
    return !b->nreads && !b->nwrites && !b->ntr && !b->nvops && !b->nstart && !b->nend && !b->nmade && !b->ncmp && !b->nproj && !b->flags && !b->hist_floor && scal_equal(&b->in, &b->out);
}

static void script_equal_or_fail(Rec *R, size_t j, const Body *x, const Body *y) {
    if (x->nscript != y->nscript) paranoid_fail(R, j, "script of the page piece");
    for (uint32_t i = 0; i < x->nscript; ++i)
        if ((x->script[i] == NULL) != (y->script[i] == NULL) || (x->script[i] && !node_equal(x->script[i], y->script[i]))) paranoid_fail(R, j, "script of the page piece (nodes)");
}

/* A piece of the unit being executed is made: paranoid mode compares it with the old unit's piece of the same number when that one
 * would have been replayed here. */
void piece_push(Cur *c, Body *b, size_t w0, size_t w1) {
    c->pieces = xgrow(c->pieces, &c->piececap, c->npieces + 1, sizeof *c->pieces, 16);
    if (c->npieces >= c->pwcap) {
        c->pwcap = c->piececap;
        c->pw0 = xrealloc(c->pw0, c->pwcap * sizeof *c->pw0);
        c->pw1 = xrealloc(c->pw1, c->pwcap * sizeof *c->pw1);
    }
    c->pw0[c->npieces] = w0;
    c->pw1[c->npieces] = w1;
    c->pieces[c->npieces++] = b;
}

/* Paranoid mode: piece `b` is compared with the old unit's piece of the same number when that one would have been replayed here. */
void piece_para(Rec *R, const Body *b) {
    Cur *c = &R->cur;
    if (!c->para_alive || R->para_j < 0) return;
    if (!c->para_ok) { c->para_alive = false; return; }
    const Unit *old = &R->units[R->para_j];
    const Body *ob = old->pc[c->para_idx].body;
    body_compare(R, (size_t)R->para_j, b, ob, c->unit_line, false);
    if (b->flags & F_PAGE) script_equal_or_fail(R, (size_t)R->para_j, b, ob);
    for (uint32_t i = 0; i < b->nwrites; ++i) cset_add(&c->para_seen, b->writes[i].cell);
    for (uint32_t i = 0; i < ob->nwrites; ++i) cset_add(&c->para_seen, ob->writes[i].cell);
    ++c->para_idx;
}

void piece_done(Rec *R, Body *b) {
    Cur *c = &R->cur;
    piece_push(c, b, c->seg.w, c->nw);
    box_piece_check(R, b);
    piece_para(R, b);
}

/* The line the unit's own file is on now (the file it began in: lines are counted from its start). A unit that has left that file
 * is never replayed (Unit.moves), so what it records here is never used. */
static long anchor_line_now(const Rec *R) {
    const TexState *s = R->s;
    const Cur *c = &R->cur;
    if (s->input_length <= c->anchor || s->input[c->anchor].serial != c->anchor_serial) {
        return c->line;
    }
    return s->input[c->anchor].line_number;
}

/* The page builder is about to run: a page piece begins (unless one is already running, or there is nothing for the builder to do). */
void rec_g_enter(TexState *s) {
    Rec *R = s->rec;
    if (!R || !R->cur.open || R->cur.in_g || s->g_pb_depth) return;
    Cur *c = &R->cur;
    /* a call with no nodes waiting and none on the contribution list does nothing but read two cells: it stays in the typesetting piece */
    if (!s->oscript.count && !cell_get(s, CELL(REGION_PSEUDO, PS_CONTRIB))) return;          /* (a read: whether the piece is cut here depends on the cell) */
    if (trace_on) fprintf(stderr, "  page builder entered in unit at %zu, source position %zu, %zu script nodes\n", c->src_start, s->input_length ? s->input[0].position : (size_t)0, s->oscript.count);
    cuts_make(R);                           /* (no box is open in outer vertical mode: nothing to make, normally) */
    seg_end(R);
    Body *t = make_piece(R);
    if (piece_empty(t)) body_release(R, t); else piece_done(R, t);
    c->had_g = true;
    c->in_g = true;
    seg_begin(R, true);
    if (trace_on) fprintf(stderr, "  page piece %zu in unit at %zu with %zu script nodes\n", c->npieces, c->src_start, s->oscript.count);
    /* the script: what the unit appended since the last piece, then a call of the page builder */
    size_t n = s->oscript.count;
    c->nscript = 0;
    if (n + 1 > c->scriptcap) {
        c->scriptcap = (n + 1) * 2;
        c->script = xrealloc(c->script, c->scriptcap * sizeof *c->script);
        c->sline = xrealloc(c->sline, c->scriptcap * sizeof *c->sline);
    }
    for (size_t i = 0; i < n; ++i) { c->sline[c->nscript] = 0; c->script[c->nscript++] = node_retain(s->oscript.items[i]); }
    c->sline[c->nscript] = anchor_line_now(R) - c->line;
    c->script[c->nscript++] = NULL;
    outer_script_flush(s);
}

/* A build can be abandoned: when the time limit (--build-timeout) has passed, when a signal has come that ends the process (stop.h),
 * or, with --interrupt-on-input, when something arrives on stdin (a new request makes the build in progress stale). The jump is the
 * one a fatal error makes; the abort that follows restores the committed state and writes nothing. */
void rec_poll(TexState *s) {
    s->poll_count = 4096;
    Rec *R = s->rec;
    if (!R || !R->cfg.long_running) return;
    bool stop = false;
    if (R->deadline > 0 && now_ms() > R->deadline) stop = true;
    if (stop_signal() != 0) {
        stop = true;
    }
    if (!stop && R->lazy.paused) {
        /* a build that paused (5.84) hands what arrives to the serve loop at its next unit boundary, which may discard it */
        struct pollfd pf = {0, POLLIN, 0};
        if (poll(&pf, 1, 0) > 0 && (pf.revents & (POLLIN | POLLHUP))) {
            R->lazy.input_seen = true;
        }
        return;
    }
    if (!stop && R->interrupt_input) {
        struct pollfd pf = {0, POLLIN, 0};
        if (poll(&pf, 1, 0) > 0 && (pf.revents & (POLLIN | POLLHUP))) stop = true;
    }
    if (!stop) return;
    R->interrupted = true;
    s->failed = true;
    s->exit_status = 130;
    longjmp(s->jump, 1);
}

bool rec_shell_watch(TexState *s, double *deadline_ms, bool *input) {
    *deadline_ms = 0;
    *input = false;
    Rec *R = s->rec;
    if (R == NULL) {
        return false;
    }
    /* the command's tracer waits for any child of the process (shellrun.c): the session writer a long-running process may have left
     * running between builds is waited for first (the repack's child was ended when the build began) */
    session_store_wait(R);
    if (!R->cfg.long_running) {
        return false;
    }
    *deadline_ms = R->deadline;
    /* (a lazy build that paused hands what arrives to the serve loop at its next unit boundary: the input does not stop it) */
    *input = R->interrupt_input && !R->lazy.paused;
    return true;
}

void rec_shell_interrupted(TexState *s) {
    Rec *R = s->rec;
    if (R != NULL) {
        R->interrupted = true;
    }
    s->failed = true;
    s->exit_status = 130;
    longjmp(s->jump, 1);
}

void rec_shell_ran(TexState *s, double ms) {
    Rec *R = s->rec;
    if (R == NULL) {
        return;
    }
    R->st.shell_runs += 1;
    R->st.t_shell += ms;
}

void rec_shell_reused(TexState *s) {
    Rec *R = s->rec;
    if (R == NULL) {
        return;
    }
    R->st.shell_reused += 1;
}

/* The page builder, and the output routine it may have started, are done: the page piece ends. */
void rec_g_leave(TexState *s) {
    Rec *R = s->rec;
    if (!R || !R->cur.open || !R->cur.in_g || R->cur.gonly || s->g_pb_depth) return;
    if (cell_peek(s, CELL(REGION_PSEUDO, PS_OUTPUT_ACTIVE))) return;        /* the output routine the builder started is still to run */
    Cur *c = &R->cur;
    seg_end(R);
    piece_done(R, make_piece(R));
    c->in_g = false;
    seg_begin(R, false);
}

/* ---- closing a unit: the pieces made as it ran, or one body for the whole of it ---- */

/* The body of the whole unit, from the raw record. */
static Body *make_mono(Rec *R, bool final) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    Body *b = rheap_zalloc(sizeof *b);
    b->refs = 1;
    b->line0 = c->unit_line;
    body_reads(R, b, c->reads, c->nreads);
    /* a later entry of a cell only arises from a change of segment */
    body_writes(R, b, c->wlog, c->nw, NULL);
    body_made(b, c->made, c->nmade);
    body_cmps(b, c->cmps, c->ncmp);
    body_projs(b, c->projs, c->nproj, c->ptok);
    body_dreport(c, b);
    b->low = (uint32_t)c->low;
    b->nstart = (uint32_t)c->ncap;
    b->sstart = body_array(c->ncap, sizeof *b->sstart);
    for (size_t i = 0; i < c->ncap; ++i) b->sstart[i] = c->cap[c->ncap - 1 - i];     /* the holds move over */
    c->ncap = 0;
    b->nend = (uint32_t)(s->save_length - c->low);
    b->send = body_array(b->nend, sizeof *b->send);
    for (uint32_t i = 0; i < b->nend; ++i) {
        b->send[i] = s->save[c->low + i];
        rec_retain_entry(s, &b->send[i]);
    }
    body_transcript(R, b, 0, c->start, c->log_start, c->ntr, s->logbuf.length, scal_now(s));
    b->vops = body_array(c->nv, sizeof *b->vops);
    for (size_t i = 0; i < c->nv; ++i) b->vops[b->nvops++] = c->vops[i];          /* ownership moves */
    c->nv = 0;
    b->in = c->start;
    b->in_history = c->history;
    b->out = scal_now(s);
    b->hist_floor = c->ufloor;
    UFlags uf = c->uf;
    if (uf.line) b->flags |= F_USES_LINE;
    if (uf.saveline) b->flags |= F_SAVE_LINE;
    if (uf.hist) b->flags |= F_HISTORY;
    if (final) b->flags |= F_FINAL;
    if (uf.errors) {
        b->flags |= F_ERRORS;
    }
    if (piece_tainted(s, uf, c->failed)) {
        b->flags |= F_TAINT;
    }
    if (uf.resets) b->flags |= F_RESETS_ERRORS;
    return b;
}

/* What the raw record still holds when its bodies are made: the old values of the write log, entries nobody took, effects nobody took. */
static void cur_cleanup(Rec *R) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    for (size_t i = 0; i < c->nw; ++i)
        if (s->regions[CELL_REGION(c->wlog[i].cell)].holds_toks) toktab_rec_release(s, cell_tok_index(c->wlog[i].cell, c->wlog[i].value));
    c->nw = 0;
    for (size_t i = 0; i < c->ncap; ++i) rec_release_entry(s, &c->cap[i]);
    c->ncap = 0;
    for (size_t i = 0; i < c->nscap; ++i) rec_release_entry(s, &c->scap[i]);
    c->nscap = 0;
    for (size_t i = 0; i < c->nv; ++i) vop_free(&c->vops[i]);
    c->nv = 0;
    for (size_t i = 0; i < c->nscript; ++i) if (c->script[i]) node_release(c->script[i]);
    c->nscript = 0;
    c->nreads = 0;
    c->nmade = 0;
    c->ncmp = 0;
    c->nproj = 0;
    c->nptok = 0;
}

static void piece_sl(Piece *p) {
    size_t nb = 0;
    for (uint32_t i = 0; i < p->body->nstart; ++i) nb += p->body->sstart[i].kind == SAVE_BOUNDARY;
    p->sl = NULL;
    if (!nb) return;
    p->sl = xmalloc(nb * sizeof *p->sl);
    nb = 0;
    for (uint32_t i = 0; i < p->body->nstart; ++i) if (p->body->sstart[i].kind == SAVE_BOUNDARY) p->sl[nb++] = (long)p->body->sstart[i].value;
}

/* Closes the running unit and returns it. */
/* A unit that ended deeper than it began, at a checkpoint before the first line of a file it opened itself (fresh: mouth_file_fresh),
 * over the levels it began on (the lowest ones, which it may have left) and token lists it pushed, is an opener that can be replayed
 * (Unit.opens, 5.57). The frame of the next unit (R->live, made at this checkpoint) holds every level below the file. */
static void opener_detect(Rec *R, Unit *u) {
    TexState *s = R->s;
    const Cur *c = &R->cur;
    if (s->input_length < 2 || R->live == NULL || !R->live_ok) {
        return;
    }
    const InputLevel *top = s->input_top;
    if (top->kind != LV_FILE || top->name_code != 20 || !top->on_disk || top->birth <= c->births0) {
        return;
    }
    if (!fresh_now(s) || top->loc != 0 || top->line_number != 1) {
        return;
    }
    size_t base = 0;
    while (base + 1 < s->input_length && s->input[base].birth <= c->births0) {
        base += 1;
    }
    if (base == 0) {
        return;
    }
    for (size_t i = base; i + 1 < s->input_length; ++i) {
        if (s->input[i].kind != LV_TOKENS) {
            return;                         /* (another file opened on the way: its place would have to be found again) */
        }
    }
    size_t e = base - 1;
    if (e > c->anchor) {
        return;
    }
    if (e < c->anchor && c->frame == NULL) {
        return;
    }
    u->opens = true;
    u->opens_base = base;
}

Unit unit_finalize(Rec *R, size_t src_end, bool final, bool moves) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    file_length_settle(R);                  /* (before its last segment ends: a read goes into it) */
    if (s->cond_length > s->unit_cond_low) {
        /* It leaves open conditionals of its own: they hold the lines they began on, which move with the unit (5.49). (A page piece
         * run alone that does this sends its unit to be executed.) */
        s->unit_uses_line = true;
    }
    cuts_make(R);                           /* (a box still open when the unit ends, a jump out of it: its cut stays, as when it began) */
    seg_end(R);
    box_marks_clear(s, c);
    bool tainted = piece_tainted(s, c->uf, c->failed);
    Unit u;
    memset(&u, 0, sizeof u);
    u.src_start = c->src_start; u.src_end = src_end; u.line = c->line; u.log_start = c->log_start; u.start = c->start; u.history = c->history;
    u.failed = c->failed;
    if (c->gonly) {
        /* the record of a page piece run on its own: only that piece is made, the caller attaches it */
        u.pc = xcalloc(1, sizeof *u.pc);
        u.pcap = 1;
        u.pc[0].body = make_piece(R);
        u.np = 1;
        piece_sl(&u.pc[0]);
        cur_cleanup(R);
        boxset_release(c->boxes);
        c->boxes = NULL;
        loop_release(s, c->loop);           /* (the unit it belongs to keeps its own) */
        c->loop = NULL;
        c->open = false;
        return u;
    }
    bool pieces = (c->had_g || c->had_box) && !final && !tainted && !c->in_g;
    if (c->had_g && !final && !pieces) ++R->st.split_refused;
    if (pieces) {
        Body *t = make_piece(R);
        if (piece_empty(t)) body_release(R, t); else piece_done(R, t);
        u.pc = xcalloc(c->npieces + 1, sizeof *u.pc);
        u.pcap = (uint32_t)c->npieces + 1;
        for (size_t i = 0; i < c->npieces; ++i) { u.pc[i].body = c->pieces[i]; piece_sl(&u.pc[i]); }
        u.np = (uint32_t)c->npieces;
        c->npieces = 0;
        ++R->st.units_split;
        u.boxes = c->boxes;
        c->boxes = NULL;
    } else {
        boxset_release(c->boxes);           /* (its records name pieces the unit does not keep) */
        c->boxes = NULL;
        for (size_t i = 0; i < c->npieces; ++i) body_release(R, c->pieces[i]);
        c->npieces = 0;
        u.pc = xcalloc(2, sizeof *u.pc);
        u.pcap = 2;
        u.pc[0].body = make_mono(R, final);
        u.np = 1;
        u.refused = c->had_g;
        piece_sl(&u.pc[0]);
    }
    u.frame = frame_retain(c->frame);
    u.loop = c->loop;                       /* (the unit takes the reference: 5.93) */
    c->loop = NULL;
    u.loop_ctx = c->loop_ctx;
    u.loop_keep = c->loop_keep;
    u.loop_end = !final && R->live_loop != NULL;
    c->loop_keep = 0;
    if (s->unit_cond_read || s->cond_length != s->unit_cond_base) {
        u.cond_reads = true;
        u.cond_in = conds_retain(c->conds);
        u.cond_out = conds_take(s);
    }
    u.moves = moves;
    u.fresh = c->fresh;
    u.fresh_limit = c->fresh_limit;
    u.fresh_char = c->fresh_char;
    /* the file level it ends on: the top of the input stack, or the file under the loop stack it ends on (5.93) */
    size_t end_file = 0;
    if (s->input_length > 0) {
        end_file = s->input_length - 1;
        if (u.loop_end) {
            end_file = loop_file_base(s);
            if (end_file == SIZE_MAX) {
                tex_fatal(s, "internal error: a unit ends on a loop stack with no file under it");
            }
        }
    }
    u.end_depth = s->input_length;
    if (s->input_length > 0) {
        u.end_line = s->input[end_file].line_number;
    }
    if (moves && !final && c->frame != NULL && s->input_length > 0 && u.loop == NULL) {
        size_t e = end_file;
        if (e < c->anchor && e + 1 < c->frame->depth) {
            const FrameLevel *fl = &c->frame->lv[e];
            u.closer = fl->kind == LV_FILE && fl->serial == s->input[e].serial;
        }
        if (u.closer) {
            u.end_depth = e + 1;            /* (one that ends on a loop stack: the levels above its file are the next unit's, 5.94) */
        }
    }
    if (moves && u.loop_end && !u.closer) {
        tex_fatal(s, "internal error: a unit that left its file ends on a loop stack and is not a closer");
    }
    /* A line read ahead and given back in the file the unit ends in: the one it began in, or the one a closer ends on (5.74). One given
     * back in a file it then left is covered by what it read of that file (unit_in_block, closer_fits). */
    bool ahead_here = false;
    if (c->ahead_end != 0 && s->input_length > 0 && c->ahead_serial == s->input[end_file].serial) {
        ahead_here = !moves || u.closer;
    }
    if (ahead_here) {
        u.ahead_end = c->ahead_end;
        u.gives_back = c->back_at == src_end;
    }
    if (u.gives_back) {
        u.ahead_tok = c->ahead_tok;
    }
    if (moves && !final && !u.closer && u.loop == NULL) {
        opener_detect(R, &u);
    }
    cur_cleanup(R);
    c->open = false;
    return u;
}

void ntail_push(Rec *R, Unit u) {
    R->ntail = xgrow(R->ntail, &R->ncap, R->nn + 1, sizeof *R->ntail, 64);
    R->ntail[R->nn++] = u;
}

/* Room for n more units in the timeline being built, which a caller then makes in their places (R->ntail[R->nn], then R->nn + 1). */
void ntail_reserve(Rec *R, size_t n) {
    R->ntail = xgrow(R->ntail, &R->ncap, R->nn + n, sizeof *R->ntail, 64);
}

/* ---- applying and undoing bodies ---- */

void vfile_pop(TexState *s) {
    VFile *v = &s->vfiles[--s->vfile_count];
    free(v->name);
    strbuf_free(&v->data);
}

static void part_undo(Rec *R, const Body *b, const Ov *ov, uint32_t nov, const long *sl) {
    TexState *s = R->s;
    for (uint32_t i = b->nvops; i-- > 0;) {
        const VOp *v = &b->vops[i];
        if (v->item) pdf_pop(s);
        else if (v->is_new) vfile_pop(s);
        else s->vfiles[v->vfile].data.length -= v->n;
    }
    /* The value a cell had before this unit is the body's, unless the unit was replayed on a state that
     * differed there (a cell the unit overwrites without reading): then the placement remembers it. */
    for (uint32_t i = b->nwrites; i-- > 0;) {
        if (nov && ov[nov - 1].index == i) {
            --nov;
            cell_raw_set(s, b->writes[i].cell, ov[nov].value, ov[nov].level);
        } else cell_raw_set(s, b->writes[i].cell, b->writes[i].old_v, b->writes[i].old_l);
    }
    save_truncate(s, b->low);
    for (uint32_t i = 0; i < b->nstart; ++i) {
        SaveEntry e = b->sstart[i];
        if (e.kind == SAVE_BOUNDARY) e.value = *sl++;
        save_push_raw(s, &e);
    }
}

void body_undo(Rec *R, const Unit *u) {
    if (u->span != NULL) {
        span_unit_undo(R, u);                  /* (a level-2 span, in one step: 5.85) */
        return;
    }
    for (uint32_t k = u->np; k-- > 0;) part_undo(R, u->pc[k].body, u->pc[k].ov, u->pc[k].nov, u->pc[k].sl);
}

/* The value relative cell w_index of body b (cell_relative) has after the body, starting from `from`: what executing the body would
 * leave whatever the cell held before, since the body adds to it without reading it. The content cell of a virtual file: what
 * vfile_appended (files.c) computes when the body runs, one link of the chain per append, in order. An object counter of pdfTeX
 * (pdfext.c, pdf_objects_add): the same number added. */
Value rec_fold(Rec *R, const Body *b, uint32_t w_index, Value from) {
    const WriteRec *w = &b->writes[w_index];
    if (CELL_REGION(w->cell) != REGION_VFILE) {
        if (from == w->old_v || FAULT(FAULT_OBJFOLD)) {
            return w->new_v;                /* (the count the body made; the fault: as if the write were absolute) */
        }
        return from + (w->new_v - w->old_v);
    }
    if (from == w->old_v || FAULT(FAULT_VAPPEND)) {
        return w->new_v;                    /* (the chain the body made; the fault: as if the write were absolute) */
    }
    uint32_t file = CELL_INDEX(w->cell);
    Value value = from;
    for (uint32_t i = 0; i < b->nvops; ++i) {
        const VOp *v = &b->vops[i];
        if (v->item || v->is_new || v->vfile != file) {
            continue;
        }
        value = (Value)vchain_intern(R->s, (uint32_t)value, v->bytes, v->n);
    }
    return value;
}

/* The transcript of a body replayed: laid out from the columns found. (The fault: laid out from the columns the body began at, which
 * is what replaying the bytes did, and the columns it ended at.) */
static void body_transcript_apply(Rec *R, const Body *b) {
    TexState *s = R->s;
    Layout o = {&s->logbuf, s->file_offset, s->term_offset, s->max_print_line, s};
    if (FAULT(FAULT_COLS)) {
        o.file_off = b->in.file_off;
        o.term_off = b->in.term_off;
    }
    if (!transcript_lay(&o, b->tr, b->ntr)) {
        tex_fatal(s, "internal error: a damaged transcript in a record");
    }
    s->file_offset = o.file_off;
    s->term_offset = o.term_off;
    if (!R->cur.open) {
        return;
    }
    Cur *c = &R->cur;                       /* the unit being recorded takes the body's transcript as its own */
    for (size_t i = 0; i < b->ntr; ++i) {
        tr_push(c, b->tr[i]);
    }
    c->tr_dest = -1;                        /* (the destination after it is not known: the next character says it again) */
}

/* Replays the effects of a body on the current state (which has the body's inputs), for a unit that begins on line `unit_line`.
 * `placement`, when given, is the piece being placed: it keeps the values of appends that differ from the body's. */
void body_apply(Rec *R, const Body *b, long unit_line, Piece *placement) {
    TexState *s = R->s;
    for (uint32_t i = 0; i < b->nwrites; ++i) {
        const WriteRec *w = &b->writes[i];
        if (!cell_relative(w->cell)) {
            cell_raw_set(s, w->cell, w->new_v, w->new_l);
            continue;
        }
        Value value = rec_fold(R, b, i, cell_peek(s, w->cell));
        cell_raw_set(s, w->cell, value, w->new_l);
        if (placement && value != w->new_v) {
            size_t at = (size_t)placement->nov + placement->nnv;
            placement->ov = xrealloc(placement->ov, (at + 1) * sizeof *placement->ov);
            placement->ov[at] = (Ov){i, w->new_l, value};
            placement->nnv += 1;
        }
    }
    save_truncate(s, b->low);
    for (uint32_t i = 0; i < b->nend; ++i) {
        SaveEntry e = relocate(b, &b->send[i], unit_line);
        save_push_raw(s, &e);
    }
    for (uint32_t i = 0; i < b->nvops; ++i) {
        const VOp *v = &b->vops[i];
        if (v->item) pdf_push(s, pdf_item_retain(v->item));
        else if (v->is_new) {
            s->vfiles = xrealloc(s->vfiles, (s->vfile_count + 1) * sizeof *s->vfiles);
            VFile *f = &s->vfiles[s->vfile_count++];
            memset(f, 0, sizeof *f);
            f->name = xstrdup(v->name);
        } else strbuf_append_bytes(&s->vfiles[v->vfile].data, v->bytes, v->n);
    }
    body_transcript_apply(R, b);
    if (b->hist_floor > s->history) s->history = b->hist_floor;
    if (b->flags & F_ERRORS) {
        s->error_count = b->out.errors;
        s->failed = true;
    } else if (b->flags & F_RESETS_ERRORS) {
        s->error_count = 0;
    }
    s->open_parens = b->out.parens;
    s->align_state = b->out.align;
    s->group_depth = b->out.depth;
    s->cur_group = b->out.group;
}

/* ---- the shadow of the old timeline's save stack ---- */

void shadow_truncate(Rec *R, size_t length) {
    while (R->nshadow > length) rec_release_entry(R->s, &R->shadow[--R->nshadow]);
}

void shadow_push(Rec *R, const SaveEntry *e) {
    R->shadow = xgrow(R->shadow, &R->shcap, R->nshadow + 1, sizeof *R->shadow, 64);
    R->shadow[R->nshadow++] = *e;
    rec_retain_entry(R->s, e);
}

/* eqp: the length of the common prefix of the current save stack and the shadow. */
void eq_extend(Rec *R, size_t changed_from) {
    TexState *s = R->s;
    size_t m = s->save_length < R->nshadow ? s->save_length : R->nshadow;
    size_t i = R->eqp < changed_from ? R->eqp : changed_from;
    if (i > m) i = m;
    while (i < m && entry_equal(&s->save[i], &R->shadow[i], true)) ++i;
    R->eqp = i;
}

bool stack_in_sync(const Rec *R) { return R->eqp == R->s->save_length && R->eqp == R->nshadow; }

/* ---- D maintenance ---- */

/* The new unit changed these cells: D is relative to the old timeline's state, which did not move. */
void d_after_live(Rec *R, const Body *b) {
    if (FAULT(FAULT_DLIVE)) return;
    for (uint32_t i = 0; i < b->nwrites; ++i) {
        const WriteRec *w = &b->writes[i];
        DEnt *e = d_find(&R->d, w->cell);
        if (e) { if (e->ov == w->new_v && e->ol == w->new_l) d_del(R, w->cell); }
        else if (w->old_v != w->new_v || w->old_l != w->new_l) d_put(R, w->cell, w->old_v, w->old_l);    /* a blind write may change nothing */
    }
    eq_extend(R, b->low);
}

/* The old timeline moves past a write that left `cell` at (old_timeline, level) there: D takes that value, or loses the cell where the
 * state has it. */
void d_skip_write(Rec *R, Cell cell, Value old_timeline, uint32_t level) {
    TexState *s = R->s;
    const Region *r = &s->regions[CELL_REGION(cell)];
    size_t idx = CELL_INDEX(cell);
    Value cv = r->deflt;
    uint32_t cl = 0;
    if (idx < r->size) {
        cv = r->data[idx];
        cl = r->level[idx];
    }
    if (cv == old_timeline && cl == level) {
        d_del(R, cell);
    } else {
        d_put(R, cell, old_timeline, level);
    }
}

/* The old timeline moves past a piece without running it: D takes the values the piece left in that timeline. */
void skip_cells(Rec *R, const Piece *p) {
    TexState *s = R->s;
    const Body *b = p->body;
    for (uint32_t i = 0; i < b->nwrites && !FAULT(FAULT_DSKIP); ++i) {
        const WriteRec *w = &b->writes[i];
        const Region *r = &s->regions[CELL_REGION(w->cell)];
        size_t idx = CELL_INDEX(w->cell);
        Value cv = idx < r->size ? r->data[idx] : r->deflt;
        uint32_t cl = idx < r->size ? r->level[idx] : 0;
        Value old_timeline = w->new_v;
        if (cell_relative(w->cell)) {
            old_timeline = placement_new(p, i);
        }
        if (cv == old_timeline && cl == w->new_l) {
            d_del(R, w->cell);
        } else {
            d_put(R, w->cell, old_timeline, w->new_l);
        }
    }
}

/* The old timeline moves past old unit j without running it. */
void skip_old(Rec *R, size_t j) {
    if (R->units[j].span != NULL) {
        span_skip(R, j);                  /* (a level-2 span, in one step: 5.85) */
        return;
    }
    for (uint32_t k = 0; k < R->units[j].np; ++k) {
        const Body *b = R->units[j].pc[k].body;
        skip_cells(R, &R->units[j].pc[k]);
        shadow_truncate(R, b->low);
        for (uint32_t i = 0; i < b->nend; ++i) {
            SaveEntry e = relocate(b, &b->send[i], R->units[j].line);
            shadow_push(R, &e);
        }
        eq_extend(R, b->low);
    }
    if (trace_on) fprintf(stderr, "skip   old %zu [%zu,%zu) D %zu\n", j, R->units[j].src_start, R->units[j].src_end, R->d.count);
}

/* ---- the reuse test (5.4 step 6) ---- */

/* `fast`: D is empty and the stacks agree, so the reads and the start entries need no test. */
static bool reusable_why(Rec *R, size_t j, const Body *b, bool fast, long dline, const char **why);

/* The test at a checkpoint: would the unit's first piece be replayed here? (A page piece can always be run, so a unit that starts with
 * one is tried; the typesetting pieces after it test themselves.) */

/* Old unit j, a closer at the same place as the build is now, reads what it read before: the levels of the frame from the one it ends on
 * up are alike (frame_level_equal: the token lists, the arguments of the macro calls, the lines in the buffers and their numbers), and
 * the files among them have the text the closer read where it read it, at the same place: a file left to its end to the end, the file it
 * ends in to where it ended. So the lines it read after its file ended are the lines it read before, with the same numbers: a line mark it
 * made there (LineMade.absolute) is tested like any other, by reusable_why. The file it began in may have moved: a group it opened after
 * that file ended keeps a line that does not move with the unit (SAVE_LINE_OTHER, 5.42), so that is no reason to refuse it (5.43). */
static bool levels_read_fit(Rec *R, size_t j, size_t e, size_t stop, size_t ahead_end);

static bool closer_fits(Rec *R, size_t j) {
    const Unit *u = &R->units[j];
    if (u->end_depth == 0) {
        return false;
    }
    return levels_read_fit(R, j, u->end_depth - 1, u->src_end, u->ahead_end);
}

/* The levels of old unit j's frame from level e up, which it read after it left its file, are as they were, and where it stopped in
 * level e (a file: `stop`, a place in it, and the bytes before ahead_end of a line it read ahead and gave back, 5.74) is still covered
 * by the block of that file it began in (closer_fits; an opener that left its file, opener_fits). */
static bool levels_read_fit(Rec *R, size_t j, size_t e, size_t stop, size_t ahead_end) {
    const Unit *u = &R->units[j];
    const Frame *fo = u->frame;
    const Frame *fn = R->live;
    if (fo == NULL || fn == NULL || fo->depth != fn->depth) {
        return false;
    }
    if (e + 1 >= fn->depth) {
        return false;
    }
    for (size_t i = e; i + 1 < fn->depth; ++i) {
        const FrameLevel *a = &fo->lv[i];
        const FrameLevel *b = &fn->lv[i];
        if (!frame_level_equal(a, b)) {
            return false;
        }
        if (b->kind != LV_FILE) {
            continue;
        }
        BlockMap m = file_map(R, b->name);
        const SrcBlock *blk = block_at(m, b->position);
        if (blk == NULL) {
            return false;
        }
        if (a->position + blk->new_start != b->position + blk->old_start) {
            return false;                       /* (not the same place of the file) */
        }
        bool last = blk == &m.b[m.n - 1];
        if (i == e) {
            if (!last && stop >= blk->old_start + blk->length) {
                return false;
            }
            if (!last && ahead_end > blk->old_start + blk->length) {
                return false;
            }
        } else if (!last) {
            return false;
        }
    }
    return true;
}

/* Old unit j begins as the build is now with respect to a line given back (5.58): the unit before it in the old timeline gave its first
 * line back exactly when the unit before it now did (TexState.ahead_back). The first control sequence of a line given back is read
 * again with the used-up list pdfTeX keeps above the file (recently_read_again), which a context shows ("<recently read>"); a unit
 * recorded with it shows it, one recorded without does not. */
bool back_fits(const Rec *R, size_t j) {
    bool old_back = false;
    if (j > 0) {
        old_back = R->units[j - 1].gives_back;
    }
    return old_back == R->s->ahead_back;
}

/* Old unit j begins as the build is now: after a line read to its end, or (both) before the first line of a file just opened, whose
 * buffer holds the same line (the bytes are the same by unit_in_block; the end of the buffer says which end-of-line character). */
static bool fresh_fits(const Rec *R, size_t j) {
    const Unit *u = &R->units[j];
    const InputLevel *l = R->s->input_top;
    bool fresh = fresh_now(R->s);
    if (u->fresh != fresh) {
        return false;
    }
    if (!fresh) {
        return true;
    }
    if (u->fresh_limit != l->limit) {
        return false;
    }
    return u->fresh_char == l->line[l->limit];
}

/* The frame the opener j left for the unit after it (the levels below the file it opened), from the old timeline. */
const Frame *opener_frame(const Rec *R, size_t j) {
    if (j + 1 >= R->nunits) {
        return NULL;
    }
    const Frame *f = R->units[j + 1].frame;
    if (f == NULL || f->depth != R->units[j].end_depth || R->units[j].opens_base + 1 > f->depth) {
        return NULL;
    }
    return f;
}

/* The index of the level an opener began on (its file), in the frame it began in. */
size_t unit_anchor_index(const Unit *u) {
    if (u->frame == NULL) {
        return 0;
    }
    return u->frame->depth - 1;
}

/* Where the first line of a file's bytes ends: after its CR, LF or CR LF (web2c's input_line), or at the end of the bytes. */
static size_t first_line_end(const Blob *b) {
    for (size_t i = 0; i < b->length; ++i) {
        if (b->data[i] == '\n') {
            return i + 1;
        }
        if (b->data[i] == '\r') {
            if (i + 1 < b->length && b->data[i + 1] == '\n') {
                return i + 2;
            }
            return i + 1;
        }
    }
    return b->length;
}

/* An opener reads the first line of the file it opens into the buffer (where it ends is its src_end): the file it opens has the first
 * line it had in the old timeline (5.60). Its lookup read the file's length alone, so a file whose bytes changed and whose length did
 * not passes the reads (READ_FSIZE); its old bytes are those of the value D keeps for its content cell. */
static bool opener_first_line_fits(Rec *R, const Frame *nf) {
    TexState *s = R->s;
    if (R->d.count == 0) {
        return true;
    }
    long id = fpath_id(s, R->fnames[nf->anchor]);
    Cell cell = CELL(REGION_FILE, 2 * id);
    const DEnt *e = d_find(&R->d, cell);
    if (e == NULL) {
        return true;                    /* (its bytes are those of the old timeline) */
    }
    Value now = cell_peek(s, cell);
    if (e->ov == 0 || now == 0) {
        return false;
    }
    if (FAULT(FAULT_OPENFIRST)) {
        return true;                    /* fault: an opener is replayed whatever the first line of its file */
    }
    const Blob *old_bytes = blob_get(s, (uint32_t)e->ov);
    const Blob *new_bytes = blob_get(s, (uint32_t)now);
    size_t old_end = first_line_end(old_bytes);
    size_t new_end = first_line_end(new_bytes);
    if (old_end != new_end) {
        return false;
    }
    if (old_end == 0) {
        return true;
    }
    return memcmp(old_bytes->data, new_bytes->data, old_end) == 0;
}

/* Old opener j can be replayed here: the unit after it left a frame, the file it opens begins with the line it began with, and if the
 * opener left the file it began in, the levels it read after that are as they were (5.57). The bytes of its own file up to where it
 * stopped are tested by unit_in_block. */
static bool opener_fits(Rec *R, size_t j) {
    const Unit *u = &R->units[j];
    const Frame *nf = opener_frame(R, j);
    if (nf == NULL) {
        return false;
    }
    if (!opener_first_line_fits(R, nf)) {
        return false;
    }
    size_t e = u->opens_base - 1;
    if (e == unit_anchor_index(u)) {
        return true;
    }
    size_t stop = 0;
    if (nf->lv[e].kind == LV_FILE) {
        stop = nf->lv[e].position;
    }
    return levels_read_fit(R, j, e, stop, 0);
}

/* Old unit j begins on the stack the build is on (5.93): both at a line end, or on loop stacks where it reads what it read
 * (loop_fits_old); one that showed the context of an error on its loop stack, on the same one in full. */
static bool loop_fits(Rec *R, size_t j) {
    const Unit *u = &R->units[j];
    if (u->loop == NULL || R->live_loop == NULL) {
        return u->loop == NULL && R->live_loop == NULL;
    }
    if (u->loop_ctx && !FAULT2(FAULT2_LOOPCTX)) {
        return loop_same(R->s, u->loop, R->live_loop);      /* (fault loopctx: the context is replayed with the old read parts) */
    }
    return loop_fits_old(R->s, u->loop, u->loop_keep, loop_next_old(R, j), R->live_loop);
}

bool reusable(Rec *R, size_t j, bool fast) {
    const char *why = NULL;
    if (!loop_fits(R, j)) {
        if (trace_on) {
            fprintf(stderr, "reject old %zu: the loop stack it begins on is not the build's\n", j);
        }
        return false;
    }
    if (R->units[j].opens && !opener_fits(R, j)) {
        if (trace_on) {
            fprintf(stderr, "reject old %zu: the levels it opens a file over are not as they were\n", j);
        }
        return false;
    }
    if (R->units[j].moves && !R->units[j].closer && !R->units[j].opens) {
        if (trace_on) {
            fprintf(stderr, "reject old %zu: it leaves the file it begins in\n", j);
        }
        return false;
    }
    if (R->units[j].closer && !closer_fits(R, j)) {
        if (trace_on) {
            fprintf(stderr, "reject old %zu: the levels it reads after its file are not as they were\n", j);
        }
        return false;
    }
    if (R->units[j].closer && R->units[j].loop_end &&
        !loop_kept_fit(R->s, R->units[j].end_depth - 1, R->units[j].loop_keep, loop_next_old(R, j))) {
        if (trace_on) {
            fprintf(stderr, "reject old %zu: the levels of its frame it ends on a loop stack over are not as they were\n", j);
        }
        return false;
    }
    if (!fresh_fits(R, j)) {
        if (trace_on) {
            fprintf(stderr, "reject old %zu: the first line of its file is not as it was\n", j);
        }
        return false;
    }
    if (!back_fits(R, j)) {
        if (trace_on) {
            fprintf(stderr, "reject old %zu: its first line was given back in one timeline and not in the other\n", j);
        }
        return false;
    }
    if (R->units[j].cond_reads && !FAULT(FAULT_CONDFRAME) && !conds_match(R->units[j].cond_in, R->s)) {
        if (trace_on) {
            fprintf(stderr, "reject old %zu: the conditionals open where it begins are not as they were\n", j);
        }
        return false;
    }
    const Body *b = R->units[j].pc[0].body;
    if (b->flags & F_PAGE) return true;
    size_t place = 0;
    long line_now = 0;
    loop_file_place(R->s, &place, &line_now);
    bool ok = reusable_why(R, j, b, fast, line_now - R->units[j].line, &why);
    if (!ok && trace_on) fprintf(stderr, "reject old %zu: %s\n", j, why);
    return ok;
}

/* `shift`: how far the unit has moved in the root file (new first line minus old first line) */
static bool reusable_piece(Rec *R, size_t j, uint32_t k, bool fast, long shift) {
    const char *why = NULL;
    bool ok = reusable_why(R, j, R->units[j].pc[k].body, fast, shift, &why);
    if (!ok && trace_on) fprintf(stderr, "reject old %zu piece %u (%s): %s\n", j, (unsigned)k, (R->units[j].pc[k].body->flags & F_PAGE) ? "page" : "typesetting", why);
    return ok;
}

/* NUTEX_TRACE: one line naming a cell (the control sequence, for a meaning cell of a multi-letter name). */
void trace_cell(TexState *s, const char *before, Cell cell, const char *after) {
    unsigned region = (unsigned)CELL_REGION(cell);
    unsigned index = (unsigned)CELL_INDEX(cell);
    if (region == REGION_MEANING && index >= NAME_FIRST_MULTI && index < name_count(&s->names)) {
        size_t length = 0;
        const uint8_t *text = name_text(&s->names, (NameId)index, &length);
        fprintf(stderr, "%s region %u index %u (\\%.*s)%s\n", before, region, index, (int)length, (const char *)text, after);
        return;
    }
    fprintf(stderr, "%s region %u index %u%s\n", before, region, index, after);
}

/* For the trace: the reads of a body from `from` on whose cells are in D with another value (the first one has been printed). */
static void trace_more_reads_in_d(Rec *R, const Body *b, uint32_t from) {
    TexState *s = R->s;
    for (uint32_t i = from; i < b->nreads; ++i) {
        Cell cell = (Cell)((b->reads[i] & ~READ_FLAGS) >> 1);
        if ((b->reads[i] & 1) || (b->reads[i] & READ_FLAGS)) {
            continue;
        }
        DEnt *e = d_find(&R->d, cell);
        if (!e) {
            continue;
        }
        if (cell_peek(s, cell) != e->ov) {
            trace_cell(s, "  also read of", cell, " is in D");
        }
    }
}

/* Whether read i of body b fails against D, as reusable_why tests it: what fails, or NULL when the read holds (its cell is not in D, or
 * is with a value the read accepts). A read kept as a record of a macro body (READ_PROJ) holds here: its records are tested whole
 * (projs_hold). */
const char *read_fails(Rec *R, const Body *b, uint32_t i) {
    TexState *s = R->s;
    Cell cell = (Cell)((b->reads[i] & ~READ_FLAGS) >> 1);
    DEnt *e = d_find(&R->d, cell);
    if (e == NULL) {
        return NULL;
    }
    if (R->d_exempt != NULL && cset_has(R->d_exempt, cell)) {
        return NULL;
    }
    if (b->reads[i] & READ_KIND) {
        if (!meaning_kind_plain(cell_peek(s, cell))) {
            return "a kind read is in D";
        }
        return NULL;
    }
    if (b->reads[i] & READ_SKIP) {
        if (!meaning_kind_skip(cell_peek(s, cell))) {
            return "a read of a meaning in skipped text is in D";
        }
        return NULL;
    }
    if (b->reads[i] & READ_CMP) {
        if (cell_peek(s, cell) != e->ov && !cmp_holds(s, b, cell)) {
            return "a comparison's outcome changes";
        }
        return NULL;
    }
    if (b->reads[i] & READ_PROJ) {
        return NULL;
    }
    if (b->reads[i] & READ_FSIZE) {
        if (file_size_of(s, cell_peek(s, cell)) != file_size_of(s, e->ov) && !FAULT(FAULT_FILESIZE)) {
            return "a file read for its length has another length";
        }
        return NULL;
    }
    if (b->reads[i] & 1) {
        if (level_peek(s, cell) != e->ol) {
            return "a level read is in D";
        }
        return NULL;
    }
    if (cell_peek(s, cell) != e->ov) {
        return "a read is in D";
    }
    return NULL;
}

/* Whether every READ_PROJ record of body `b` holds here. `earlier`: for a box, the cells its earlier pieces wrote (NULL otherwise). */
bool projs_hold(const ProjWhere *w, const Body *b, const CSet *earlier) {
    Rec *R = w->R;
    CSet banned = {0};
    bool banned_made = false;
    bool ok = true;
    /* whether a macro's records need the test depends on the macro alone: a body's records are mostly of a few macros */
    enum { PROJ_MEMO = 32 };
    Cell memo_cell[PROJ_MEMO];
    bool memo_needed[PROJ_MEMO];
    size_t nmemo = 0;
    for (uint32_t i = 0; i < b->nproj && ok; ++i) {
        const ProjRec *p = &b->projs[i];
        bool needed = false;
        bool known = false;
        for (size_t k = 0; k < nmemo && !known; ++k) {
            if (memo_cell[k] == p->cell) {
                needed = memo_needed[k];
                known = true;
            }
        }
        if (!known) {
            needed = proj_needs_test(w, p);
            if (nmemo < PROJ_MEMO) {
                memo_cell[nmemo] = p->cell;
                memo_needed[nmemo] = needed;
                nmemo += 1;
            }
        }
        if (!needed) {
            continue;
        }
        if (!banned_made) {
            for (uint32_t k = 0; k < b->nwrites; ++k) {
                cset_add(&banned, b->writes[k].cell);
            }
            if (earlier != NULL) {
                for (size_t k = 0; k < earlier->cap; ++k) {
                    if (earlier->k[k] != 0) {
                        cset_add(&banned, (Cell)(earlier->k[k] - 1));
                    }
                }
            }
            banned_made = true;
        }
        if (!proj_holds(R, p, b->ptok, &banned, earlier)) {
            if (trace_on) {
                trace_cell(R->s, "  the body of", p->cell, " is not read so again by the call that read it whole");
            }
            ok = false;
        }
    }
    free(banned.k);
    return ok;
}

static bool reusable_why(Rec *R, size_t j, const Body *b, bool fast, long dline, const char **why) {
    TexState *s = R->s;
    if (b->flags & F_TAINT) { *why = "tainted"; return false; }
    if (dline != 0 && (b->flags & F_USES_LINE) && !FAULT(FAULT_LINES)) { *why = "line numbers moved"; return false; }
    /* a line mark the piece made names the line it was made on, wherever the unit now is (5.27): its id must name that line here */
    long unit_line_now = R->units[j].line + dline;
    for (uint32_t i = 0; i < b->nmade; ++i) {
        Value expected = (Value)(unit_line_now + b->made[i].offset) + 1;
        if (b->made[i].absolute) {
            expected = (Value)b->made[i].offset + 1;
        }
        if (cell_peek(s, CELL(REGION_LINE, b->made[i].id)) != expected) {
            *why = "a line mark would name another line";
            return false;
        }
    }
    Scal now = scal_now(s);
    bool later = R->piece_k > 0 && FAULT(FAULT_GSTATE);       /* fault: the state a piece after the first starts from is not checked */
    if (!later && (now.parens != b->in.parens || (now.align != b->in.align && !FAULT(FAULT_ALIGN)) || now.depth != b->in.depth || now.group != b->in.group)) { *why = "scalar input (parens/align/depth/group)"; return false; }
    if ((b->flags & F_HISTORY) && s->history != b->in_history) { *why = "history"; return false; }
    if ((b->flags & F_ERRORS) && s->error_count != b->in.errors && !FAULT(FAULT_ERRCOUNT)) {
        *why = "error count";               /* (it decides where the hundredth error falls) */
        return false;
    }
    if (fast && !(b->flags & F_SAVE_LINE)) return true;      /* (the stacks agree up to the lines of group boundaries, which moved with their units) */
    if (!later && s->save_length != (size_t)b->low + b->nstart) { *why = "save stack depth"; return false; }
    for (uint32_t i = 0; i < b->nstart && !FAULT(FAULT_SSTART) && !later; ++i)
        if (!entry_equal(&s->save[b->low + i], &b->sstart[i], (b->flags & F_SAVE_LINE) != 0)) { *why = "save stack entries"; return false; }
    if (R->d.count) {
        const uint32_t *bucket = R->d.bucket;
        for (uint32_t i = 0; i < b->nreads; ++i) {
            Cell cell = (Cell)((b->reads[i] & ~READ_FLAGS) >> 1);
            if (bucket[d_bucket(cell)] == 0) {
                continue;               /* (the usual answer, without a call) */
            }
            const char *fails = read_fails(R, b, i);
            if (fails == NULL) {
                continue;
            }
            if (trace_on) {
                if ((b->reads[i] & READ_CMP) != 0) {
                    trace_cell(s, "  comparison on", cell, " comes out the other way");
                } else if ((b->reads[i] & (READ_FLAGS | 1)) == 0) {
                    trace_cell(s, "  read of", cell, " is in D");
                    trace_more_reads_in_d(R, b, i + 1);
                }
            }
            *why = fails;
            return false;
        }
        if (b->nproj > 0) {
            ProjWhere where;
            where.R = R;
            where.box = NULL;
            where.earlier = NULL;
            if (!projs_hold(&where, b, NULL)) {
                *why = "a macro body read whole by a call is not read so again";
                return false;
            }
        }
    }
    return true;
}

/* The file a unit begins in (the top of the input stack, at a checkpoint) is put where a replayed unit left it, or back. */
void mouth_seek(TexState *s, size_t position, long line_number) {
    InputLevel *l = s->input_top;
    l->position = position;
    l->line_number = line_number;
    l->loc = 0;
    l->limit = -1;
}

/* A closer has been replayed: the levels it read to their end go, and the file it ended in stands where it left it. The next unit begins
 * there, in the frame of that file. */
static void closer_land(Rec *R, size_t j, const Unit *nt) {
    TexState *s = R->s;
    while (s->input_length > nt->end_depth) {
        mouth_pop_file(s);
    }
    mouth_seek(s, nt->src_end, nt->end_line);
    if (nt->loop_end) {
        /* (5.94) it ended on a loop stack over that file, every level of it its own: the next old unit's, in full */
        const Loop *dest = loop_next_old(R, j);
        loop_land(R, NULL, 0, dest, nt->src_end, nt->end_line);
        loop_live_set(R, loop_retain((Loop *)dest));
    }
    if (!live_frame_update(R)) {
        tex_fatal(s, "internal error: the frame of a file a replayed unit returned to");
    }
}

/* Where a replayed opener leaves the file level it opened its file from (opens_base - 1): the old place, moved with the unit when it is
 * the file the unit began in, or with the place the new frame gives that file. Shared by opener_land and paranoid_opener, so that a
 * fault here is one paranoid mode sees. */
typedef struct {
    size_t position;
    long line_number;
    long loc;
} OpenerPlace;

static OpenerPlace opener_place(const Rec *R, size_t j, const Unit *nt) {
    const Unit *u = &R->units[j];
    const FrameLevel *ol = &opener_frame(R, j)->lv[u->opens_base - 1];
    size_t e = u->opens_base - 1;
    long dpos = 0;
    long dline = 0;
    if (e == unit_anchor_index(u)) {
        dpos = (long)nt->src_start - (long)u->src_start;
        dline = nt->line - u->line;
    } else {
        dpos = (long)nt->frame->lv[e].position - (long)u->frame->lv[e].position;
        dline = nt->frame->lv[e].line_number - u->frame->lv[e].line_number;
    }
    OpenerPlace p;
    p.position = (size_t)((long)ol->position + dpos);
    p.line_number = ol->line_number + dline;
    p.loc = ol->loc;
    if (FAULT(FAULT_OPENLINE)) {
        p.loc = ol->limit + 1;          /* fault: the rest of the line the file was opened from is lost */
    }
    return p;
}

/* An opener has been replayed (5.57): the input stack becomes what it left, from the frame of the unit after it in the old timeline.
 * The levels above the ones it kept go; the last one it kept is put where it stood (a file moves with the unit when it is the file the
 * unit began in, or with the place the frame now gives that file when the unit had left it); the token lists it pushed are pushed
 * again, with their macro names and arguments; and the file it opened is opened again, which reads its first line. */
static void opener_land(Rec *R, size_t j, const Unit *nt) {
    TexState *s = R->s;
    const Unit *u = &R->units[j];
    const Frame *nf = opener_frame(R, j);
    size_t e = u->opens_base - 1;
    if (nf == NULL || s->input_length < e + 1) {
        tex_fatal(s, "internal error: the frame a replayed opener left");
    }
    while (s->input_length > e + 1) {
        mouth_pop_level(s);
    }
    InputLevel *l = s->input_top;
    const FrameLevel *ol = &nf->lv[e];
    if (l->kind != ol->kind) {
        tex_fatal(s, "internal error: the level a replayed opener kept");
    }
    if (ol->kind == LV_FILE) {
        OpenerPlace place = opener_place(R, j, nt);
        l->position = place.position;
        l->line_number = place.line_number;
        size_t n = 0;
        if (ol->limit >= 0) {
            n = (size_t)ol->limit + 1;
        }
        l->line = xrealloc(l->line, n + 4);
        if (n > 0) {
            memcpy(l->line, ol->line, n);
        }
        memset(l->line + n, 0, 4);
        l->loc = place.loc;
        l->limit = ol->limit;
        l->state = ol->state;
        l->eof_seen = ol->eof_seen;
    } else {
        l->index = ol->index;
    }
    for (size_t i = e + 1; i + 1 < nf->depth; ++i) {
        const FrameLevel *fl = &nf->lv[i];
        TokList *list = NULL;
        if (fl->count > 2) {
            list = toklist_new(fl->tokens, fl->count);
        }
        mouth_push_copy(s, fl->token_type, list, fl->tokens, fl->count, fl->index, fl->macro_name, fl->param_count, fl->arg_lengths,
                        fl->args);
    }
    const char *name = R->fnames[nf->anchor];
    uint8_t *data = NULL;
    size_t length = 0;
    if (!file_disk_bytes(s, name, &data, &length)) {
        tex_fatal(s, "internal error: the file a replayed opener opens is gone");
    }
    mouth_open_file(s, name, data, length, data);
    s->input_top->on_disk = true;
    if (!live_frame_update(R)) {
        tex_fatal(s, "internal error: the frame of a file a replayed opener opened");
    }
}

FreshLine fresh_keep(const TexState *s) {
    FreshLine f;
    memset(&f, 0, sizeof f);
    if (!fresh_now(s)) {
        return f;
    }
    const InputLevel *l = s->input_top;
    size_t n = (size_t)l->limit + 1;
    f.kept = true;
    f.line = xmalloc(n);
    memcpy(f.line, l->line, n);
    f.loc = l->loc;
    f.limit = l->limit;
    f.state = l->state;
    return f;
}

static void fresh_restore(TexState *s, const FreshLine *f) {
    if (!f->kept) {
        return;
    }
    InputLevel *l = s->input_top;
    size_t n = (size_t)f->limit + 1;
    l->line = xrealloc(l->line, n + 4);
    memcpy(l->line, f->line, n);
    memset(l->line + n, 0, 4);
    l->loc = f->loc;
    l->limit = f->limit;
    l->state = f->state;
}

void fresh_free(FreshLine *f) {
    free(f->line);
    f->line = NULL;
    f->kept = false;
}

/* The values this timeline has for the cells a body overwrites, where they differ from the body's own old values. */
static Ov *overrides_for(Rec *R, const Body *b, uint32_t *nov) {
    TexState *s = R->s;
    Ov *ov = NULL;
    *nov = 0;
    for (uint32_t i = 0; i < b->nwrites; ++i) {
        const WriteRec *w = &b->writes[i];
        Value cv = cell_peek(s, w->cell);
        uint32_t cl = level_peek(s, w->cell);
        if (cv == w->old_v && cl == w->old_l) continue;
        ov = xrealloc(ov, (*nov + 1) * sizeof *ov);
        ov[*nov].index = i; ov[*nov].level = cl; ov[*nov].value = cv;
        ++*nov;
        toktab_rec_retain(s, val_tok(s, w->cell, cv));
    }
    return ov;
}

/* Old piece `old_piece` becomes the next piece of the unit being replayed, by value: the current state has the piece's inputs. */
static void piece_apply(Rec *R, Unit *nt, const Piece *old_piece) {
    TexState *s = R->s;
    const Body *old = old_piece->body;
    unit_room(nt);
    Piece *p = &nt->pc[nt->np];
    memset(p, 0, sizeof *p);
    p->body = (Body *)old;
    ++p->body->refs;
    p->ov = overrides_for(R, old, &p->nov);
    size_t nb = 0;
    for (uint32_t i = 0; i < old->nstart; ++i) nb += old->sstart[i].kind == SAVE_BOUNDARY;
    if (nb) {
        p->sl = xmalloc(nb * sizeof *p->sl);
        nb = 0;
        for (uint32_t i = 0; i < old->nstart; ++i)
            if (old->sstart[i].kind == SAVE_BOUNDARY) p->sl[nb++] = (long)s->save[old->low + i].value;
    }
    body_apply(R, old, nt->line, p);
    /* every cell the piece wrote now has the old timeline's value after this piece, except an append made on other contents */
    for (uint32_t i = 0; i < old->nwrites; ++i) {
        Cell cell = old->writes[i].cell;
        if (!cell_relative(cell)) {
            d_del(R, cell);
            continue;
        }
        Value old_timeline = placement_new(old_piece, i);
        if (cell_peek(s, cell) == old_timeline) {
            d_del(R, cell);
        } else {
            d_put(R, cell, old_timeline, old->writes[i].new_l);
        }
    }
    shadow_truncate(R, old->low);
    for (uint32_t i = 0; i < old->nend; ++i) {
        SaveEntry e = relocate(old, &old->send[i], nt->line);       /* the old timeline's entry, moved as this placement moved it */
        shadow_push(R, &e);
    }
    eq_extend(R, old->low);
    ++nt->np;
}

/* The unit being replayed from old unit u (the last of the new timeline) is taken back: its pieces undone, newest first, the shadow of
 * the old stack back where the first of the `kdone` old pieces handled began, D's changes, the transcript, the scalars and the input as
 * they were before it. */
void unit_takeback(Rec *R, const Unit *u, uint32_t kdone, size_t pos, long line, const FreshLine *fresh) {
    TexState *s = R->s;
    Unit dead = R->ntail[--R->nn];
    for (uint32_t k = dead.np; k-- > 0;) {
        Piece *p = &dead.pc[k];
        part_undo(R, p->body, p->ov, p->nov, p->sl);
    }
    for (uint32_t k = kdone; k-- > 0;) {
        const Body *ob = u->pc[k].body;               /* the old timeline's shadow goes back to where this piece began */
        shadow_truncate(R, ob->low);
        for (uint32_t i = 0; i < ob->nstart; ++i) {
            shadow_push(R, &ob->sstart[i]);
        }
    }
    s->logbuf.length = dead.log_start;
    scal_set(s, &dead.start);
    s->history = dead.history;
    s->failed = dead.failed;
    for (uint32_t k = 0; k < dead.np; ++k) {
        Piece *p = &dead.pc[k];
        for (uint32_t i = 0; i < p->nov; ++i) {
            toktab_rec_release(s, val_tok(s, p->body->writes[p->ov[i].index].cell, p->ov[i].value));
        }
        body_release(R, p->body);
        free(p->sl);
        free(p->ov);
    }
    free(dead.pc);
    frame_release(dead.frame);
    loop_release(s, dead.loop);
    conds_release(dead.cond_in);
    conds_release(dead.cond_out);
    boxset_release(dead.boxes);
    d_journal_undo(R);
    R->dj_on = false;
    R->eqp = 0;
    eq_extend(R, 0);
    loop_put(R, R->live_loop, pos, line);       /* (the stack where the unit began: 5.93) */
    fresh_restore(s, fresh);
}

/* Replays old unit j as the next unit of the new timeline, piece by piece in the order they ran: a typesetting piece is applied when its
 * reads are not in D; a page piece is applied when its reads are not in D, and otherwise run again on the live page builder, in a run
 * with the page pieces after it (what it changes goes into D when the run ends, so the pieces after it see it). False: a typesetting
 * piece could not follow what the pieces before it did in this state; everything is back as it was and the unit has to be executed.
 * `held` (NUTEX_CHECK_PAGE_RUNS): the changes to D stay in the journal, for the comparison to take the unit back. */
bool replay_unit(Rec *R, size_t j, bool fast, bool held) {
    TexState *s = R->s;
    const Unit *u = &R->units[j];
    size_t pos = 0;
    long line = 0;
    loop_file_place(s, &pos, &line);
    long shift = line - u->line;
    FreshLine fresh = fresh_keep(s);            /* (a unit that begins before the first line of a file: that line, for a failure) */
    bool back_before = s->ahead_back;           /* (a line given back before this unit, read again unless it is replayed: 5.57) */
    s->ahead_back = false;
    bool final = (u->pc[0].body->flags & F_FINAL) != 0;
    double t_replay = 0;
    if (trace_on) {
        t_replay = now_ms();
    }
    Unit nu = *u;
    nu.boxes = boxset_retain(u->boxes);
    nu.start = scal_now(s);
    nu.history = s->history;
    nu.failed = s->failed;
    nu.log_start = s->logbuf.length;
    nu.src_start = pos;
    nu.src_end = pos + (u->src_end - u->src_start);
    if (u->ahead_end != 0 && !u->closer) {
        nu.ahead_end = pos + (u->ahead_end - u->src_start);     /* (a closer's is a place in the file it ends in: below) */
    }
    nu.line = line;
    nu.frame = frame_retain(R->live);           /* (the old unit's frame, in this timeline's places) */
    nu.loop = loop_retain(R->live_loop);        /* (the stack it begins on as it is in this timeline, read parts and all: 5.93) */
    nu.cond_in = conds_retain(u->cond_in);
    nu.cond_out = conds_retain(u->cond_out);
    nu.np = 0;
    nu.pcap = u->np + 1;
    nu.pc = xcalloc(nu.pcap, sizeof *nu.pc);
    nu.share = NULL;
    long end_line = 0;
    if (u->closer) {
        /* it ends on a level of the frame, as far into that file as it went before (closer_fits) */
        const FrameLevel *old_end = &u->frame->lv[u->end_depth - 1];
        const FrameLevel *new_end = &R->live->lv[u->end_depth - 1];
        nu.src_end = new_end->position + (u->src_end - old_end->position);
        nu.end_line = new_end->line_number + (u->end_line - old_end->line_number);
        if (u->ahead_end != 0) {
            nu.ahead_end = new_end->position + (u->ahead_end - old_end->position);     /* (a place in that file too, 5.74) */
        }
    } else if (u->opens) {
        /* it ends at the first line of the file it opened, which a replay finds as it was (its content is a read): the same place */
        nu.src_end = u->src_end;
        nu.end_line = u->end_line;
    } else if (final) {
        end_line = line;
    } else {
        end_line = R->units[j + 1].line - u->line + line;
    }
    if (trace_on) fprintf(stderr, "replay old %zu [%zu,%zu) -> new [%zu,%zu) line %ld  D %zu  %u pieces\n", j, u->src_start, u->src_end, nu.src_start, nu.src_end, line, R->d.count, (unsigned)u->np);
    ntail_push(R, nu);
    Unit *nt = &R->ntail[R->nn - 1];
    R->dj_on = true;
    R->ndj = 0;
    const Loop *old_end = NULL;
    if (!final && !u->closer && !u->opens) {
        old_end = loop_next_old(R, j);
        if (u->loop != NULL || old_end != NULL) {
            loop_land(R, u->loop, u->loop_keep, old_end, nt->src_end, end_line);     /* (5.93) */
        } else {
            mouth_seek(s, nt->src_end, end_line);
        }
    }
    /* A run may hold more than one page piece where the pieces of the new unit may be in another order than the old unit's: not where
     * box records name the pieces by place (5.41) */
    bool runs = !R->no_page_runs && u->boxes == NULL;
    PageRun *run = &R->prun;
    bool live_seen = false;
    uint32_t kdone = 0;                         /* the old pieces handled: their effects on the shadow are made or will be when the run ends */
    uint32_t sched = UINT32_MAX;                /* a run's piece whose calls are made among the typesetting pieces before it (run_sched) */
    uint32_t sched_q = 0;                       /* its next entry */
    for (uint32_t k = 0; k < u->np; ++k) {
        const Body *b = u->pc[k].body;
        R->piece_k = k;
        if (!(b->flags & F_PAGE)) {
            if (sched == UINT32_MAX) {
                uint32_t owner = run_block_owner(u, k);
                if (owner != UINT32_MAX && run->open && (u->pc[owner].body->flags & F_FIRED) != 0) {
                    run_close(R, u, nt);        /* (a page piece that fired is tested alone: see below) */
                }
                if (owner != UINT32_MAX && run_sched(R, u, owner)) {
                    if (R->no_live_pages || u->closer || u->opens) {
                        goto fail;              /* (as for a page piece run again below) */
                    }
                    sched = owner;
                    sched_q = 0;
                }
            }
            if (sched != UINT32_MAX) {
                /* the calls of the scheduled piece made before this typesetting piece */
                const Body *sb = u->pc[sched].body;
                uint32_t t = k - (sched - sb->nadmit);
                uint32_t q1 = sched_q;
                while (q1 < sb->nscript && sb->cslot[q1] <= t) {
                    ++q1;
                }
                if (q1 > sched_q) {
                    if (!run->open) {
                        run_open(R, nt, end_line, !runs);
                    }
                    live_seen = true;
                    bool fired = run_step(R, sb, sched, sched_q, q1, false, end_line, nt->line);
                    sched_q = q1;
                    if (!run_stepped(R, u, nt, fired)) {
                        goto fail;
                    }
                }
            }
            if (run->open && !run_admits(R, b)) {
                run_close(R, u, nt);
            }
            bool f = fast && !run->open && R->d.count == 0 && stack_in_sync(R);
            /* (the first piece was tested at the checkpoint) */
            if (k > 0 && !(FAULT(FAULT_GORDER) && live_seen) && !reusable_piece(R, j, k, f, shift)) goto fail;
            piece_apply(R, nt, &u->pc[k]);
            if (run->open) {
                run->nadmit += 1;
                run_rebase(R);
            }
            kdone = k + 1;
            ++R->st.pieces_replayed;
            continue;
        }
        if (k != sched && run->open && (b->flags & F_FIRED) != 0) {
            /* An old page piece that fired the page builder (shipped a page, ran the output routine) costs the most of any when it runs
             * again, and a reflow leaves most pages as they were: the run ends, and the piece is tested alone. */
            run_close(R, u, nt);
        }
        uint32_t q0 = 0;
        if (k == sched) {
            q0 = sched_q;                       /* (its calls made after every typesetting piece before it) */
            sched = UINT32_MAX;
            if (!run->open) {
                run_open(R, nt, end_line, !runs);
            }
        } else if (!run->open) {
            bool f = fast && R->d.count == 0 && stack_in_sync(R);
            if (reusable_piece(R, j, k, f, shift)) {
                piece_apply(R, nt, &u->pc[k]);
                kdone = k + 1;
                ++R->st.units_g_replayed;
                ++R->st.pieces_replayed;
                continue;
            }
            if (R->no_live_pages) {
                goto fail;                  /* (the build made again after a page piece run alone ended it) */
            }
            if (u->closer || u->opens) {
                goto fail;                  /* (a page piece run alone stands on the file the unit began in, which a closer leaves and
                                               above which an opener stands) */
            }
            if (b->cslot != NULL && !FAULT(FAULT_PAGEREORDER)) {
                goto fail;                  /* (calls made before typesetting pieces that were applied: run_sched saw no read in D) */
            }
            bool solo = !runs || b->nstart != 0 || b->nend != 0;
            run_open(R, nt, end_line, solo);
        } else if (b->nstart != 0 || b->nend != 0) {
            /* (an old page piece that leaves save entries: in a run of its own, the shadow moved past it in its place) */
            run_close(R, u, nt);
            run_open(R, nt, end_line, true);
        } else if (b->cslot != NULL && !FAULT(FAULT_PAGEREORDER)) {
            run_close(R, u, nt);            /* (calls made before typesetting pieces that were applied, see above) */
            goto fail;
        }
        live_seen = true;
        bool fired = run_step(R, b, k, q0, b->nscript, true, end_line, nt->line);
        kdone = k + 1;
        ++R->st.pieces_replayed;
        if (!run_stepped(R, u, nt, fired)) {
            goto fail;
        }
    }
    if (run->open) {
        run_close(R, u, nt);
    }
    if (final) {
        for (uint32_t k = 0; k < u->np; ++k) {
            if (!dreport_holds(R, u->pc[k].body)) {
                if (trace_on) {
                    fprintf(stderr, "  the destinations missing at the end of the job are others\n");
                }
                goto fail;
            }
        }
    }
    if (!held) {
        R->dj_on = false;
        R->ndj = 0;
    }
    R->piece_k = 0;
    ++R->st.units_replayed;
    if (trace_on) {
        fprintf(stderr, "  replayed in %.2f ms\n", now_ms() - t_replay);
    }
    if (final) R->finished = true;
    if (!final && !u->closer && !u->opens && (u->loop != NULL || old_end != NULL)) {
        loop_live_set(R, loop_compose(R, R->live_loop, u->loop, u->loop_keep, old_end));
    }
    if (u->cond_reads) {
        conds_set(s, u->cond_out);
    }
    if (u->closer) {
        closer_land(R, j, nt);
    }
    if (u->opens) {
        opener_land(R, j, nt);
        R->st.openers_replayed += 1;
    }
    if (u->gives_back) {
        s->ahead_back = true;               /* (the next unit begins with the line it gave back) */
        s->ahead_back_birth = s->input_top->birth;
        s->ahead_back_tok = u->ahead_tok;
    }
    fresh_free(&fresh);
    return true;
fail:
    if (run->open) {
        run_close(R, u, nt);
    }
    R->piece_k = 0;
    ++R->st.units_g_conflicts;
    unit_takeback(R, u, kdone, pos, line, &fresh);
    s->ahead_back = back_before;
    fresh_free(&fresh);
    return false;
}

/* Replays old unit j (replay_unit), compared with the unit replayed piece by piece under NUTEX_CHECK_PAGE_RUNS. */
bool replay(Rec *R, size_t j, bool fast) {
    if (R->check_page_runs && run_check_wanted(R, j)) {
        return replay_compared(R, j, fast);
    }
    return replay_unit(R, j, fast, false);
}

/* ---- paranoid mode ---- */

void paranoid_fail(Rec *R, size_t j, const char *what) {
    fprintf(stderr, "NuTeX: PARANOID MISMATCH in old unit %zu (source bytes %zu..%zu): %s\n", j,
            R->units[j].src_start, R->units[j].src_end, what);
    fflush(stderr);
    exit(99);
}

static void reads_compare(Rec *R, size_t j, const uint64_t *ar, uint32_t na, const uint64_t *br, uint32_t nb) {
    if (na != nb || (na && memcmp(ar, br, na * sizeof *ar))) {
        char what[240];
        uint32_t i = 0, k = 0;
        /* the first key that one has and the other lacks */
        while (i < na && k < nb && ar[i] == br[k]) { ++i; ++k; }
        uint64_t only_new = i < na ? ar[i] : 0, only_old = k < nb ? br[k] : 0;
        snprintf(what, sizeof what, "read set (new %u keys, old %u; at the first difference new has region %u index %u%s, old has region %u index %u%s)",
                 na, nb, (unsigned)CELL_REGION((Cell)(only_new >> 1)), (unsigned)CELL_INDEX((Cell)(only_new >> 1)), (only_new & 1) ? " (level)" : "",
                 (unsigned)CELL_REGION((Cell)(only_old >> 1)), (unsigned)CELL_INDEX((Cell)(only_old >> 1)), (only_old & 1) ? " (level)" : "");
        paranoid_fail(R, j, what);
    }
}

/* Compares a piece of the unit just executed with the old unit's piece (right after the piece ended, so the state is the state it left). */
/* Two end entries as they stand in a unit that begins on line `unit_line`. */
static bool end_entry_equal(const Body *a, const SaveEntry *x, const Body *b, const SaveEntry *y, long unit_line) {
    if (!entry_equal(x, y, false)) {
        return false;
    }
    if (x->kind != SAVE_BOUNDARY) {
        return true;
    }
    if (x->level != y->level) {
        return false;
    }
    SaveEntry moved_x = relocate(a, x, unit_line);
    SaveEntry moved_y = relocate(b, y, unit_line);
    return moved_x.value == moved_y.value;
}

/* `unit_line`: where the new unit begins (the end entries of both bodies are compared as they stand there). */
/* Paranoid mode, pieces with READ_PROJ records (5.51): another body of a macro read whole is matched with other kind reads, and an \ifx
 * of rule B reads the meaning of another token. The cells those reads may be of: the control sequences of the macros' bodies as they
 * are now, and the tokens of the arguments an \ifx read in either record. */
static void proj_exempt_add(TexState *s, CSet *ex, const Body *b) {
    for (uint32_t i = 0; i < b->nproj; ++i) {
        const ProjRec *p = &b->projs[i];
        Value meaning = cell_peek(s, p->cell);
        if (MEANING_CMD(meaning) >= CMD_CALL && MEANING_CMD(meaning) <= CMD_LONG_OUTER_CALL) {
            const TokList *list = toktab_get(s, (uint32_t)MEANING_OPERAND(meaning));
            for (uint32_t k = 0; k < list->length; ++k) {
                if (TOK_IS_CS(list->tokens[k])) {
                    cset_add(ex, CELL(REGION_MEANING, TOK_CS_ID(list->tokens[k])));
                }
            }
        }
        const Token *arg = b->ptok + p->base + p->nptext + p->npre + p->npost;
        for (uint8_t k = 0; k < p->nparams; ++k) {
            if (p->use[k] == PARAM_IFX && p->narg[k] == 1 && TOK_IS_CS(arg[0])) {
                cset_add(ex, CELL(REGION_MEANING, TOK_CS_ID(arg[0])));
            }
            arg += p->narg[k];
        }
    }
}

/* The keys of `keys` that paranoid mode compares when READ_PROJ records are about: all but kind reads and the reads of the values of
 * the cells in `ex` (proj_exempt_add). Returns how many are left (in place). */
static size_t proj_keys_filter(uint64_t *keys, size_t n, const CSet *ex) {
    size_t kept = 0;
    for (size_t i = 0; i < n; ++i) {
        uint64_t key = keys[i];
        Cell cell = (Cell)((key & ~READ_FLAGS) >> 1);
        if ((key & READ_KIND) != 0) {
            continue;
        }
        if ((key & READ_FLAGS) == 0 && (key & 1) == 0 && cset_has(ex, cell)) {
            continue;
        }
        keys[kept] = key;
        kept += 1;
    }
    return kept;
}

/* Paranoid mode: the read sets of a new and an old body, or of their units, with what READ_PROJ records make differ left out. */
static void reads_compare_proj(Rec *R, size_t j, const uint64_t *ar, uint32_t na, const uint64_t *br, uint32_t nb, bool projs, const CSet *ex) {
    if (!projs) {
        reads_compare(R, j, ar, na, br, nb);
        return;
    }
    uint64_t *x = xmalloc(((size_t)na + 1) * sizeof *x);
    uint64_t *y = xmalloc(((size_t)nb + 1) * sizeof *y);
    if (na > 0) {
        memcpy(x, ar, na * sizeof *x);
    }
    if (nb > 0) {
        memcpy(y, br, nb * sizeof *y);
    }
    size_t nx = proj_keys_filter(x, na, ex);
    size_t ny = proj_keys_filter(y, nb, ex);
    reads_compare(R, j, x, (uint32_t)nx, y, (uint32_t)ny);
    free(x);
    free(y);
}

/* Paranoid mode: the READ_PROJ records of a new and an old body are the same records, as sets (a record made again a moment later in
 * the same segment is kept once). */
static void projs_compare(Rec *R, size_t j, const Body *a, const Body *b) {
    for (int side = 0; side < 2; ++side) {
        const Body *x = a;
        const Body *y = b;
        if (side == 1) {
            x = b;
            y = a;
        }
        for (uint32_t i = 0; i < x->nproj; ++i) {
            bool found = false;
            for (uint32_t k = 0; k < y->nproj && !found; ++k) {
                found = proj_equal(&x->projs[i], x->ptok, &y->projs[k], y->ptok, false);
            }
            if (!found) {
                paranoid_fail(R, j, "macro bodies read whole by a call");
                return;
            }
        }
    }
}

void body_compare(Rec *R, size_t j, const Body *a, const Body *b, long unit_line, bool check_reads) {
    TexState *s = R->s;
    if (b->has_dreport && !FAULT(FAULT_DESTREPORT)) {
        /* the old piece printed the destination warnings of the end of the job: its replay compares the names (dreport_holds) and is
         * refused when they are others, so there is nothing to compare then */
        bool same = a->has_dreport && a->ndreport == b->ndreport;
        if (same && a->ndreport > 0) {
            same = memcmp(a->dreport, b->dreport, a->ndreport) == 0;
        }
        if (!same) {
            return;
        }
    }
    ++R->st.paranoid_checks;
    if ((a->flags & ~F_FINAL) != (b->flags & ~F_FINAL)) {
        char what[96];
        snprintf(what, sizeof what, "flags (new %d, old %d)", a->flags, b->flags);
        paranoid_fail(R, j, what);
    }
    if ((a->flags & F_FINAL) != (b->flags & F_FINAL)) paranoid_fail(R, j, "final unit");
    if (a->nmade != b->nmade) {
        paranoid_fail(R, j, "line marks made");
    }
    for (uint32_t i = 0; i < a->nmade; ++i) {
        if (a->made[i].id != b->made[i].id || a->made[i].offset != b->made[i].offset || a->made[i].absolute != b->made[i].absolute) {
            paranoid_fail(R, j, "line marks made (id or line)");
        }
    }
    if (a->ncmp != b->ncmp) {
        paranoid_fail(R, j, "comparisons");
    }
    for (uint32_t i = 0; i < a->ncmp && i < b->ncmp; ++i) {
        const CmpRec *x = &a->cmps[i];
        const CmpRec *y = &b->cmps[i];
        bool same = x->test == y->test && x->absolute == y->absolute && x->outcome == y->outcome && x->nops == y->nops;
        for (int k = 0; same && k < x->nops; ++k) {
            same = x->op[k].kind == y->op[k].kind && x->op[k].cell == y->op[k].cell && x->op[k].cmd == y->op[k].cmd;
            if (same && x->op[k].kind == CMP_SRC_NONE) {
                same = x->op[k].value == y->op[k].value;       /* (an operand from a cell may have another value with the same outcome) */
            }
        }
        if (!same) {
            paranoid_fail(R, j, "comparisons (test, outcome or operands)");
        }
    }
    if (a->hist_floor != b->hist_floor) { char what[120]; snprintf(what, sizeof what, "history floor (new %d, old %d)", a->hist_floor, b->hist_floor); paranoid_fail(R, j, what); }
    if (a->in.parens != b->in.parens || a->in.align != b->in.align || a->in.depth != b->in.depth || a->in.group != b->in.group) paranoid_fail(R, j, "input scalars");
    if ((a->flags & (F_ERRORS | F_RESETS_ERRORS)) && a->out.errors != b->out.errors) {
        char what[96];
        snprintf(what, sizeof what, "error count at the end (new %d, old %d)", a->out.errors, b->out.errors);
        paranoid_fail(R, j, what);
    }
    if ((a->flags & F_ERRORS) && a->in.errors != b->in.errors) {
        char what[96];
        snprintf(what, sizeof what, "error count at the start (new %d, old %d)", a->in.errors, b->in.errors);
        paranoid_fail(R, j, what);
    }
    if (a->out.parens != b->out.parens || a->out.align != b->out.align || a->out.depth != b->out.depth || a->out.group != b->out.group) paranoid_fail(R, j, "output scalars");
    projs_compare(R, j, a, b);
    if (check_reads) {
        CSet ex = {0};
        proj_exempt_add(s, &ex, a);
        proj_exempt_add(s, &ex, b);
        reads_compare_proj(R, j, a->reads, a->nreads, b->reads, b->nreads, a->nproj > 0 || b->nproj > 0, &ex);
        free(ex.k);
    }
    /* A cell the old unit wrote ends with the old unit's value. A cell only the new unit wrote must be
     * one where the two timelines differed (it is in D), because the old unit's write left it unchanged. */
    for (uint32_t i = 0; i < b->nwrites; ++i) {
        const WriteRec *y = &b->writes[i];
        const Region *r = &s->regions[CELL_REGION(y->cell)];
        size_t idx = CELL_INDEX(y->cell);
        Value cv = idx < r->size ? r->data[idx] : r->deflt;
        uint32_t cl = idx < r->size ? r->level[idx] : 0;
        if (CELL_REGION(y->cell) == REGION_VFILE) {
            continue;       /* an append is relative (rec_fold): its bytes are compared with the virtual file operations below */
        }
        if (cell_relative(y->cell)) {
            /* a count is relative (rec_fold): the new unit must add what the old one added */
            const WriteRec *mine = NULL;
            for (uint32_t k = 0; k < a->nwrites && mine == NULL; ++k) {
                if (a->writes[k].cell == y->cell) {
                    mine = &a->writes[k];
                }
            }
            if (mine == NULL || mine->new_v - mine->old_v != y->new_v - y->old_v) {
                paranoid_fail(R, j, "a count the old unit added to differs");
            }
            continue;
        }
        if (cv != y->new_v || cl != y->new_l) {
            char what[160];
            snprintf(what, sizeof what, "a cell the old unit wrote ends differently (region %u index %u: value %lld level %u, old unit's %lld level %u)",
                     (unsigned)CELL_REGION(y->cell), (unsigned)CELL_INDEX(y->cell), (long long)cv, cl, (long long)y->new_v, y->new_l);
            paranoid_fail(R, j, what);
        }
    }
    for (uint32_t i = 0; i < a->nwrites; ++i) {
        const WriteRec *x = &a->writes[i];
        bool found = false;
        for (uint32_t k = 0; k < b->nwrites && !found; ++k) found = b->writes[k].cell == x->cell;
        if (!found) found = cset_has(&R->cur.para_seen, x->cell);          /* an earlier piece of the unit wrote it, and was found equal */
        if (!found && !d_find(&R->d, x->cell)) paranoid_fail(R, j, "a cell written that the old unit did not write and that is not in D");
    }
    if (a->low != b->low || a->nstart != b->nstart || a->nend != b->nend) paranoid_fail(R, j, "save stack shape");
    for (uint32_t i = 0; i < a->nstart; ++i) if (!entry_equal(&a->sstart[i], &b->sstart[i], (a->flags & F_SAVE_LINE) != 0)) {
        char what[200];
        snprintf(what, sizeof what, "save stack start entry %u: new kind %d group %d cell %x value %lld level %u; old kind %d group %d cell %x value %lld level %u", i,
                 a->sstart[i].kind, a->sstart[i].group, a->sstart[i].cell, (long long)a->sstart[i].value, a->sstart[i].level,
                 b->sstart[i].kind, b->sstart[i].group, b->sstart[i].cell, (long long)b->sstart[i].value, b->sstart[i].level);
        paranoid_fail(R, j, what);
    }
    for (uint32_t i = 0; i < a->nend; ++i) if (!end_entry_equal(a, &a->send[i], b, &b->send[i], unit_line)) {
        char what[200];
        snprintf(what, sizeof what, "save stack end entry %u: new kind %d group %d cell %x value %lld level %u; old kind %d group %d cell %x value %lld level %u", i,
                 a->send[i].kind, a->send[i].group, a->send[i].cell, (long long)a->send[i].value, a->send[i].level,
                 b->send[i].kind, b->send[i].group, b->send[i].cell, (long long)b->send[i].value, b->send[i].level);
        paranoid_fail(R, j, what);
    }
    if (a->ntr != b->ntr || (a->ntr && memcmp(a->tr, b->tr, a->ntr))) paranoid_fail(R, j, "transcript");
    if (a->nvops != b->nvops) paranoid_fail(R, j, "virtual file operations");
    for (uint32_t i = 0; i < a->nvops; ++i) {
        const VOp *x = &a->vops[i], *y = &b->vops[i];
        if ((x->item != NULL) != (y->item != NULL) || (x->item && !pdf_item_equal(x->item, y->item))) paranoid_fail(R, j, "shipped pages");
        if (x->item) continue;
        if (x->is_new != y->is_new || x->vfile != y->vfile || x->n != y->n || (x->n && memcmp(x->bytes, y->bytes, x->n)) ||
            (x->is_new && strcmp(x->name, y->name))) paranoid_fail(R, j, "virtual file operations");
    }
}

/* The pieces were compared as they were made (piece_done); what is left is the unit as a whole. */
/* The unit executed in place of old unit j, which would have been replayed, looked at the conditionals open where it began as the old
 * one did, and left the same ones open (5.49). */
static void paranoid_conds(Rec *R, size_t j, const Unit *nu) {
    const Unit *old = &R->units[j];
    if (nu->cond_reads != old->cond_reads) {
        paranoid_fail(R, j, "whether it looks at the conditionals open where it begins");
    }
    if (nu->cond_reads && !conds_same(nu->cond_out, old->cond_out)) {
        paranoid_fail(R, j, "the conditionals open where it ends");
    }
}

/* Paranoid mode, an opener executed in place of old opener j (5.57): it left the input stack opener_land would have made. The live
 * frame (made at this checkpoint) holds the levels below the file it opened; the last level it kept is compared at its moved place. */
static void paranoid_opener(Rec *R, size_t j, const Unit *nu) {
    const Unit *old = &R->units[j];
    if (old->opens != nu->opens) {
        paranoid_fail(R, j, "an opener in one timeline and not in the other");
    }
    if (!old->opens) {
        return;
    }
    const Frame *of = opener_frame(R, j);
    const Frame *lf = R->live;
    if (of == NULL || lf == NULL || old->opens_base != nu->opens_base || of->depth != lf->depth || of->anchor != lf->anchor) {
        paranoid_fail(R, j, "the levels an opener leaves");
    }
    size_t e = old->opens_base - 1;
    for (size_t i = e; i + 1 < lf->depth; ++i) {
        const FrameLevel *a = &of->lv[i];
        const FrameLevel *b = &lf->lv[i];
        if (i == e && a->kind == LV_FILE) {
            OpenerPlace place = opener_place(R, j, nu);
            bool same = b->kind == LV_FILE && a->name == b->name && place.position == b->position &&
                        place.line_number == b->line_number && place.loc == b->loc && a->limit == b->limit && a->state == b->state &&
                        a->eof_seen == b->eof_seen && (a->limit < 0 || memcmp(a->line, b->line, (size_t)a->limit + 1) == 0);
            if (!same) {
                paranoid_fail(R, j, "the place an opener leaves the file it opened another from");
            }
            continue;
        }
        if (!frame_level_equal(a, b)) {
            paranoid_fail(R, j, "the levels an opener leaves");
        }
    }
}

/* Paranoid mode (5.74): the unit executed in place of old unit j, which would have been replayed, gave back the line after it as the old
 * one did: whether it did, how far into the line it looked, and the token it read there. A read-ahead kept too short (the fault
 * peekshort) lets an old unit be replayed after an edit of the bytes it left out, and the unit executed reads another token. */
static void paranoid_ahead(Rec *R, size_t j, const Unit *nu) {
    const Unit *old = &R->units[j];
    if (old->gives_back != nu->gives_back) {
        paranoid_fail(R, j, "whether it gives back the line after it");
    }
    if (!old->gives_back) {
        return;
    }
    if (old->ahead_end - old->src_end != nu->ahead_end - nu->src_end) {
        paranoid_fail(R, j, "the bytes of the line after it that it read ahead");
    }
    if (old->ahead_tok != nu->ahead_tok) {
        paranoid_fail(R, j, "the token it read ahead from the line after it");
    }
}

/* (5.93) The unit executed where old unit j would have been replayed ends on the stack the replay would have landed on: both at a line
 * end, or the same number of levels kept and, from the stack it began on, the one loop_compose makes is the one it ended on in full. */
static void paranoid_loop(Rec *R, size_t j, const Unit *nu) {
    const Unit *old = &R->units[j];
    if (old->loop_end != nu->loop_end) {
        paranoid_fail(R, j, "whether the unit ends on a loop stack");
    }
    if (old->loop_keep != nu->loop_keep) {
        paranoid_fail(R, j, "the levels of its loop stack the unit kept");
    }
    if (!nu->loop_end) {
        return;
    }
    if (old->closer != nu->closer) {
        paranoid_fail(R, j, "whether the unit that ends on a loop stack returned to a file below its own");
    }
    Loop *landed = NULL;
    if (old->closer) {
        landed = loop_retain((Loop *)loop_next_old(R, j));      /* (closer_land, 5.94) */
    } else {
        landed = loop_compose(R, nu->loop, old->loop, old->loop_keep, loop_next_old(R, j));
    }
    bool same = landed != NULL && R->live_loop != NULL && loop_same(R->s, landed, R->live_loop);
    loop_release(R->s, landed);
    if (!same) {
        paranoid_fail(R, j, "the loop stack a replay of the unit would land on");
    }
}

static void paranoid_compare(Rec *R, size_t j, const Unit *nu) {
    const Unit *old = &R->units[j];
    bool same_length = nu->src_end - nu->src_start == old->src_end - old->src_start;
    if (old->opens || nu->opens) {
        same_length = old->opens && nu->opens && nu->src_end == old->src_end;    /* (a place in the file it opened) */
    }
    if (old->closer || nu->closer) {
        /* (it ends in another file: as far into it from the place of that file in the frame) */
        same_length = false;
        if (old->closer && nu->closer && old->end_depth == nu->end_depth) {
            size_t e = old->end_depth - 1;
            same_length = nu->src_end - nu->frame->lv[e].position == old->src_end - old->frame->lv[e].position;
        }
    }
    bool nsplit = nu->np > 1 || (nu->pc[0].body->flags & F_PAGE), osplit = old->np > 1 || (old->pc[0].body->flags & F_PAGE);
    if (nu->refused != old->refused || (!nu->refused && nsplit != osplit)) {
        /* The unit was kept whole in one timeline and cut into pieces in the other (an error, the last unit), or it entered the page builder
         * in one and not in the other: the first piece passed its reuse test, and what differs depends on the page state. */
        return;
    }
    if (nu->refused || !nsplit) {
        if (!same_length) {
            paranoid_fail(R, j, "length of the unit's source");
        }
        paranoid_opener(R, j, nu);
        paranoid_ahead(R, j, nu);
        paranoid_conds(R, j, nu);
        paranoid_loop(R, j, nu);
        body_compare(R, j, nu->pc[0].body, old->pc[0].body, nu->line, true);
        return;
    }
    /* cut into pieces: every piece that was compared passed, so the two units must have the same number of them and the same length (a
     * piece after the first that would not have been replayed may read on to another end) */
    if (!R->cur.para_alive) return;
    if (!same_length) {
        paranoid_fail(R, j, "length of the unit's source");
    }
    if (nu->np != old->np || R->cur.para_idx != old->np) paranoid_fail(R, j, "number of pieces");
    paranoid_opener(R, j, nu);      /* (only where the unit would have been replayed: every piece passed its reuse test) */
    paranoid_ahead(R, j, nu);
    paranoid_conds(R, j, nu);
    paranoid_loop(R, j, nu);
    /* Which piece reads a cell first can depend on where the mouth stood when the unit began (the end of the previous line may or may not
     * have been taken yet, mouth_root_line_finish), so the read sets are compared for the unit, not for each piece. */
    uint64_t *x[2];
    uint32_t nx[2];
    for (int side = 0; side < 2; ++side) {
        const Unit *u = side ? old : nu;
        size_t total = 0;
        for (uint32_t k = 0; k < u->np; ++k) total += u->pc[k].body->nreads;
        x[side] = xmalloc((total + 1) * sizeof **x);
        size_t n = 0;
        for (uint32_t k = 0; k < u->np; ++k) for (uint32_t i = 0; i < u->pc[k].body->nreads; ++i) x[side][n++] = u->pc[k].body->reads[i];
        nx[side] = (uint32_t)sort_unique_u64(x[side], n);
    }
    CSet ex = {0};
    bool projs = false;
    for (int side = 0; side < 2; ++side) {
        const Unit *u = nu;
        if (side == 1) {
            u = old;
        }
        for (uint32_t k = 0; k < u->np; ++k) {
            proj_exempt_add(R->s, &ex, u->pc[k].body);
            if (u->pc[k].body->nproj > 0) {
                projs = true;
            }
        }
    }
    reads_compare_proj(R, j, x[0], nx[0], x[1], nx[1], projs, &ex);
    free(ex.k);
    free(x[0]); free(x[1]);
}

void rec_note_cond_read(TexState *s, bool unit) {
    if (unit) {
        s->unit_cond_read = true;
    }
    s->cond_read_count += 1;
}

/* A changed file leaves D once no old unit from j on reads it. */
void expire_files(Rec *R) {
    for (size_t i = 0; i < R->nfexp;) {
        if (R->j > R->fexp[i].until) {
            d_del(R, R->fexp[i].cell);
            R->fexp[i] = R->fexp[--R->nfexp];
        } else ++i;
    }
}

/* `moves`: the unit ended elsewhere than on the file level it began on (5.31). */
void finish_unit(Rec *R, size_t pos, bool final, bool moves) {
    double t0 = now_ms();
    TexState *s = R->s;
    if (R->cur.gonly) {
        /* a build that stopped inside the page phase of a replayed unit: the record belongs to the unit already in the timeline */
        Unit tmp = unit_finalize(R, pos, final, false);
        if (R->nn > 0 && R->ntail[R->nn - 1].share != NULL) {
            tex_fatal(s, "internal error: a page piece run alone for a unit whose pieces are shared");
        }
        if (R->nn) R->ntail[R->nn - 1].pc[R->ntail[R->nn - 1].np++] = tmp.pc[0]; else body_release(R, tmp.pc[0].body);
        free(tmp.pc);
        return;
    }
    if (s->oscript.count) {                       /* what the unit appended and nobody asked the page builder about goes into the cell */
        outer_script_flush(s);
    }
    Unit nu = unit_finalize(R, pos, final, moves);
    if (R->para_j >= 0) {
        paranoid_compare(R, (size_t)R->para_j, &nu);
        R->para_j = -1;
    }
    if (R->warm) for (uint32_t k = 0; k < nu.np; ++k) d_after_live(R, nu.pc[k].body);
    if (trace_on) {
        const char *whole = "";
        if (nu.refused) {
            whole = " (kept whole)";
        }
        fprintf(stderr, "exec   new [%zu,%zu) line %ld  %.2f ms  %u pieces%s D %zu:", nu.src_start, nu.src_end, nu.line, now_ms() - trace_unit_t0,
                (unsigned)nu.np, whole, R->d.count);
        for (uint32_t k = 0; k < nu.np; ++k) fprintf(stderr, " %c%u/%u", (nu.pc[k].body->flags & F_PAGE) ? 'G' : 'T', nu.pc[k].body->nreads, nu.pc[k].body->nwrites);
        fprintf(stderr, "\n");
    }
    ntail_push(R, nu);
    ++R->st.units_executed;
    (void)s;
    R->st.t_execute += now_ms() - t0;
}

/* ---- for session.c, which saves a session and loads it back (roadmap 5.44) ---- */

void rec_body_take_holders(Rec *R, const Body *b) {
    TexState *s = R->s;
    for (uint32_t i = 0; i < b->nwrites; ++i) {
        toktab_rec_retain(s, val_tok(s, b->writes[i].cell, b->writes[i].old_v));
        toktab_rec_retain(s, val_tok(s, b->writes[i].cell, b->writes[i].new_v));
    }
    for (uint32_t i = 0; i < b->nstart; ++i) {
        rec_retain_entry(s, &b->sstart[i]);
    }
    for (uint32_t i = 0; i < b->nend; ++i) {
        rec_retain_entry(s, &b->send[i]);
    }
}

bool rec_fault_session_reads(void) {
    return FAULT(FAULT_SESSIONREAD) != 0;
}

/* The shadow of the save stack holds record references until the next build drops it (build_reset): the session written before then
 * is the session as that build will find it, without them. */
void rec_shadow_drop(Rec *R) {
    shadow_truncate(R, 0);
    R->eqp = 0;
}

void rec_units_free(Rec *R, Unit *u, size_t n) {
    units_free(R, u, n);
}

Frame *rec_frame_retain(Frame *f) {
    return frame_retain(f);
}

void rec_frame_release(Frame *f) {
    frame_release(f);
}

void rec_conds_release(Conds *c) {
    conds_release(c);
}

BoxSet *rec_boxset_retain(BoxSet *b) {
    return boxset_retain(b);
}

void rec_boxset_release(BoxSet *b) {
    boxset_release(b);
}

void rec_body_release(Rec *R, Body *b) {
    body_release(R, b);
}

void rec_state_attach(Rec *R) {
    state_attach(R);
}

/* A state fresh from the format, as state_attach makes it, that is not the session's: what a saved session's cells are written
 * against (5.47). NULL when the format does not load (it did when the session began). */
TexState *rec_format_state(const Rec *R) {
    TexState *s = state_new(R->cfg.etex, R->cfg.unicode);
    if (R->cfg.fmt_data && !fmt_load(s, R->cfg.fmt_data, R->cfg.fmt_len, R->cfg.fmt_payload)) {
        state_free(s);
        return NULL;
    }
    return s;
}

/* After a session was loaded: the index of the line marks and the ids free to be handed out again, made from the LINE cells as an
 * abandoned build makes them (lines_restore). */
void rec_lines_loaded(Rec *R) {
    line_index_rebuild(R);
    line_free_rebuild(R);
}

void session_free(Rec *R) {
    if (!R) return;
    tree_free(R->cfg.tex_tree);             /* (no state ever took it) */
    spans_free(R);                          /* (they hold no holders: before or after the units) */
    if (R->s) {
        session_free_replaced(R);
        units_free(R, R->units, R->nunits);
        units_free(R, R->ntail, R->nn);
        R->nunits = R->nn = 0;
        shadow_truncate(R, 0);
        loop_live_set(R, NULL);
        loop_release(R->s, R->cur.loop);
        R->cur.loop = NULL;
        R->s->rec = NULL;
        state_free(R->s);
    }
    for (size_t i = 0; i < R->nwritten; ++i) free(R->written[i]);
    free(R->written);
    for (size_t i = 0; i < R->nkept_inputs; ++i) {
        free(R->kept_inputs[i]);
    }
    free(R->kept_inputs);
    for (size_t i = 0; i < R->out.nwritten; ++i) {
        free(R->out.written[i]);
    }
    free(R->out.written);
    free(R->out.log);
    bib_state_free(R->bib);
    idx_state_free(R->idx);
    free(R->units); free(R->replaced); free(R->ntail); free(R->shadow); free(R->fcommit); free(R->source); free(R->newsrc);
    free(R->d.e); free(R->d.bucket); free(R->fexp);
    free(R->blocks);
    for (size_t i = 0; i < R->nfmaps; ++i) {
        free(R->fmaps[i].blocks);
    }
    free(R->fmaps);
    for (size_t i = 0; i < R->nfnames; ++i) {
        free(R->fnames[i]);
    }
    free(R->fnames);
    frame_release(R->live);
    frame_release(R->cur.frame);
    conds_release(R->live_conds);
    conds_release(R->cur.conds);
    free(R->lines.key); free(R->lines.id); free(R->line_free); free(R->line_commit); free(R->cur.made); free(R->cur.cmps);
    free(R->cur.projs);
    free(R->cur.ptok);
    free(R->proj_in.data);
    free(R->proj_args.data);
    free(R->locate_reads_seen.k);
    free(R->line_file);
    free(R->cur.reads); free(R->cur.wlog); free(R->cur.sonly); free(R->cur.dreport); free(R->cur.cap); free(R->cur.vops); free(R->cur.tr);
    cur_reset(&R->cur);
    free(R->cur.pieces); free(R->cur.script); free(R->cur.sline); free(R->cur.scap); free(R->cur.para_seen.k);
    for (uint32_t k = 0; k < R->cur.nmarks; ++k) {
        free(R->cur.marks[k].index);
        free(R->cur.marks[k].f_rest);
        free(R->cur.marks[k].pre_sonly);
    }
    box_popped_clear(&R->cur);
    free(R->cur.popped);
    boxset_release(R->cur.boxes);
    free(R->cur.pw0);
    free(R->cur.pw1);
    vmap_free(&R->cur.bold.prefix);
    vmap_free(&R->cur.bold.start);
    free(R->dj);
    free(R->prun.olds);
    run_map_free(&R->prun.map);
    free(R->prun.slots);
    keybits_free(&R->ksort);
    keybits_free(&R->kseen);
    free(R->dcells);
    free(R->rpool.slot);                    /* (every body is gone: the pool is empty) */
    freeze_free(R);
    free(R->input); free(R->log_path); free(R->jobname); free(R->output_dir);
    free(R->transcript);
    free(R->disk_transcript);
    free(R);
}
