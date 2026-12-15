#!/usr/bin/env python3
"""Live LaTeX editor backend.

Serves the editor page and keeps one `nutex serve` process alive for the
project: a folder under the home folder and its main .tex file. The page talks
to it over one WebSocket (/ws): every change to a file of the project is passed
to nutex as an edit of its copy of the text and built at once, and nutex's
answers are passed on as they come: each page on screen that changed, while the
build is still running, as a glyph page (engine/tex/glyphs.c) or, for a
page with graphics, as a one-page PDF; then the build's result with the new PDF
and its diagnostics. The server saves the text to disk once typing pauses.

The WebSocket protocol (one page at a time; a new connection replaces the old):

  page -> server, text frames of JSON (N increasing across source and edit);
  FILE is a path relative to the project folder:
    {"type": "source", "seq": N, "file": FILE, "source": TEXT}
        the whole text of the file the editor shows (on opening it, and on
        connecting); it becomes the file the editor shows after a reload
    {"type": "edit", "seq": N, "file": FILE, "changes": [{"offset": O, "delete": D, "insert": TEXT}]}
        the changes since the last message, in the order they apply, each to
        the text the ones before it left: D bytes at UTF-8 byte offset O are
        replaced by TEXT
    {"type": "view", "first": A, "last": B}       pages A..B are on screen (at most 32)
    {"type": "view", "first": null, "last": null} no page is on screen
    {"type": "cursor", "file": FILE, "line": L, "col": C}
        the editor's cursor: line L (from 1), byte C of the line (UTF-8, from 0)
    {"type": "click", "page": P, "x": X, "y": Y}  a click on page P at (X, Y) points
        from its top-left corner, y down
    {"type": "pick-folder"}                       show the system's folder dialog; the
        folder chosen becomes the project
    {"type": "set-main", "file": FILE}            build FILE as the main file

  server -> page, binary frames: a 4-byte big-endian length, that many bytes of
  JSON, then a payload (a file, or nothing):
    {"type": "font", "id": F, "key": MD5}    payload: a font file (NUGF) for glyph
        pages. Every font of the nutex process comes before the first page
        that uses it, also to a page that connects later.
    {"type": "fonts-reset"}                  nutex restarted: font ids start again
    {"type": "reload"}                       the project changed: load the page again
    {"type": "pick-done"}                    the folder dialog closed with no folder chosen
    {"type": "sync", "for": "cursor", "none": false, "page": P, "x", "y", "w", "h",
     "col": C, "asked_file": F, "asked_line": L, "asked_col": A, "file": FILE}
        where the cursor is on the pages: page P, the box (points, top-left,
        y down) of the glyph made from byte C of line L of F (C <= A, the
        column asked; null when the line has no glyph, and the box is the
        line's)
    {"type": "sync", "for": "cursor", "none": true}   the cursor's line is on no page
    {"type": "sync", "for": "click", "none": false, "line": L, "col": C, "file": FILE}
        what a click on a page points at (C null: the line's start)
    {"type": "glyphs", "seq": N, "page": P, "pass": K}   payload: page P as a glyph
        page (NUGP), built from edit N
    {"type": "page", "seq": N, "page": P, "pass": K}     payload: page P alone as a
        PDF (a page glyph pages cannot express); for one page, the later of
        "glyphs" and "page" wins
    {"type": "done", "seq": N, "outcome": "superseded"}
        a newer edit's build replaced edit N's: its pages stay until a build ends
    {"type": "done", "seq": N, "covers": C, "outcome": O, "status": S, "keep": K,
     "pdf": D, "unchanged": U, "diags": G, "engine_ms": T}
        O: "built"; "timeout" (stopped after BUILD_TIMEOUT_MS: the document
           loops); "fetching" (stopped after BUILD_TIMEOUT_MS while it waited
           for packages of TeX Live: the server builds edit N again).
        K: 1 if the page files sent for edits C..N show their pages exactly as
           the PDF does (builds C..N-1 were discarded by newer edits, and this
           build sent only the pages that differ from theirs); 0 if they must
           be dropped; null if none could be sent. Page files of edits before C
           are dropped either way.
        D: "new" (payload: the whole new PDF), "same" (the page has it), "none"
           (there is no PDF on disk).
        U: [A, B] when D is "new" and K is 1: every page A..B this build did
           not send is the same in the new PDF as in the page's previous one,
           so it need not be drawn again; else null.
        G: the build's errors, warnings and bad boxes, [{"kind", "file", "line",
           "last", "msg"}] (file: as nutex names it; line..last: its lines, 0
           when none), or null when the build wrote no transcript (keep the
           ones shown).
    {"type": "fetch", "bytes": B, "packages": NAMES}
        the build waits for B bytes of TeX Live packages (NAMES, separated by
        spaces) to be downloaded into NuTeX's cache: the first use only
    {"type": "error", "message": M}   nutex failed; the next edit starts it again

HTTP: GET /api/project (the folder, main and open file, the files), GET
/api/file?path=FILE (a file's text as the editor last sent it), GET /api/pdf
(the PDF on disk).
"""

import argparse
import base64
import collections
import hashlib
import http.server
import json
import os
import pathlib
import signal
import struct
import subprocess
import sys
import threading
import time
import urllib.parse

HERE = pathlib.Path(__file__).resolve().parent
STATIC_DIR = HERE / "static"
# The repository's own build: this folder sits at the root of the repository.
DEFAULT_NUTEX = HERE.parent / "nutex"
DEFAULT_DOC = HERE / "doc" / "main.tex"

# A document larger than this is refused rather than written to disk.
MAX_SOURCE_BYTES = 16 * 1024 * 1024
# A WebSocket message from the page: the whole text with its JSON around it.
MAX_MESSAGE_BYTES = MAX_SOURCE_BYTES + 64 * 1024
# One edit message holds at most this many changes (one per cursor).
MAX_CHANGES_PER_EDIT = 10000
# The text is saved to disk this long after the last change.
SAVE_DELAY_MS = 1000
# A build paused after the pages on screen finishes the rest of the document
# after this much quiet (engine/tex/core.c, the lazy hook).
LAZY_IDLE_MS = 250
# nutex reads request lines of at most this many bytes.
MAX_REQUEST_LINE_BYTES = 255
# nutex sends at most this many diag lines per build.
MAX_DIAGNOSTICS = 1000
# The project listing in the sidebar stops after this many entries or this
# many folders deep.
MAX_PROJECT_ENTRIES = 5000
MAX_PROJECT_DEPTH = 8
# "Open folder…" shows the system's folder dialog (zenity), run by the server
# so that it gets the folder's real path; given up after this long.
ZENITY = "zenity"
PICK_TIMEOUT_S = 600
# Files the editor opens: text a LaTeX project holds. Others are listed only.
EDITABLE_EXTENSIONS = {
    ".tex", ".bib", ".sty", ".cls", ".bst", ".bbx", ".cbx", ".lbx", ".dbx", ".cfg", ".def",
    ".clo", ".ltx", ".dtx", ".ins", ".txt", ".md", ".csv", ".dat", ".tikz", ".pgf",
}
# What a build of the main file writes beside it (STEM + one of these): not listed.
BUILD_OUTPUT_SUFFIXES = (
    ".aux", ".log", ".log.failed", ".pdf", ".out", ".toc", ".lof", ".lot", ".fls", ".fdb_latexmk",
    ".synctex.gz", ".bbl", ".blg", ".nav", ".snm", ".vrb", ".run.xml", ".bcf",
)
# The main file is looked for in the first this-many bytes of a .tex file.
MAIN_SNIFF_BYTES = 64 * 1024
# A click on the PDF: page coordinates in points, bounded to sane values.
MAX_PAGE_POINTS = 100000
# nutex abandons a build that runs longer than this: half-typed LaTeX can
# loop forever (pdfLaTeX loops too), and nothing else would stop it.
BUILD_TIMEOUT_MS = 5000
# The status nutex gives a build it abandoned (timeout or newer input).
BUILD_INTERRUPTED = 130
# nutex sends page files for at most this many pages on screen.
MAX_VIEW_PAGES = 32
# A page file, glyph page or font file larger than this is taken as damaged
# (a dense glyph page is about 40 KB, a font a few hundred; a one-page PDF
# holds its images, so it gets room for large ones).
MAX_NUTEX_FILE_BYTES = 256 * 1024 * 1024

WEBSOCKET_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
OPCODE_CONTINUATION = 0x0
OPCODE_TEXT = 0x1
OPCODE_BINARY = 0x2
OPCODE_CLOSE = 0x8
OPCODE_PING = 0x9
OPCODE_PONG = 0xA

STATIC_TYPES = {
    ".html": "text/html; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".css": "text/css; charset=utf-8",
}


class ProtocolError(Exception):
    pass


# ---------------------------------------------------------------- WebSocket


class WebSocketClosed(Exception):
    pass


def unmask(payload, mask):
    # XOR as one big integer: a loop over the bytes in Python would take
    # about 100 ms for a 1 MB document.
    n = len(payload)
    if n == 0:
        return payload
    repeated_mask = (mask * (n // 4 + 1))[:n]
    value = int.from_bytes(payload, "big") ^ int.from_bytes(repeated_mask, "big")
    return value.to_bytes(n, "big")


class Connection:
    """The server side of one WebSocket (RFC 6455), on a handler's streams."""

    def __init__(self, rfile, wfile):
        self.rfile = rfile
        self.wfile = wfile
        # Writes come from the handler thread (pongs, close) and the nutex
        # reader thread (answers); a frame must go out whole.
        self.write_lock = threading.Lock()
        self.closed = False

    def _read_exactly(self, n):
        data = self.rfile.read(n)
        if data is None or len(data) != n:
            raise WebSocketClosed("connection closed mid-frame")
        return data

    def _read_frame(self):
        head = self._read_exactly(2)
        fin = (head[0] & 0x80) != 0
        if (head[0] & 0x70) != 0:
            raise ProtocolError("reserved WebSocket bits set")
        opcode = head[0] & 0x0F
        masked = (head[1] & 0x80) != 0
        if not masked:
            raise ProtocolError("unmasked frame from the page")
        length = head[1] & 0x7F
        if length == 126:
            length = struct.unpack(">H", self._read_exactly(2))[0]
        elif length == 127:
            length = struct.unpack(">Q", self._read_exactly(8))[0]
        if length > MAX_MESSAGE_BYTES:
            raise ProtocolError("WebSocket frame of %d bytes is too large" % length)
        mask = self._read_exactly(4)
        payload = self._read_exactly(length)
        return fin, opcode, unmask(payload, mask)

    def read_message(self):
        """The next text message; answers pings on the way. Raises WebSocketClosed."""
        parts = []
        total = 0
        message_opcode = None
        while True:
            fin, opcode, payload = self._read_frame()
            if opcode == OPCODE_CLOSE:
                self._send_frame(OPCODE_CLOSE, payload[:2])
                raise WebSocketClosed("closed by the page")
            if opcode == OPCODE_PING:
                self._send_frame(OPCODE_PONG, payload)
                continue
            if opcode == OPCODE_PONG:
                continue
            if opcode == OPCODE_CONTINUATION:
                if message_opcode is None:
                    raise ProtocolError("continuation frame without a message")
            elif opcode == OPCODE_TEXT or opcode == OPCODE_BINARY:
                if message_opcode is not None:
                    raise ProtocolError("new message inside a fragmented one")
                message_opcode = opcode
            else:
                raise ProtocolError("unknown WebSocket opcode %d" % opcode)
            total += len(payload)
            if total > MAX_MESSAGE_BYTES:
                raise ProtocolError("WebSocket message is too large")
            parts.append(payload)
            if fin:
                break
        if message_opcode != OPCODE_TEXT:
            raise ProtocolError("expected a text message")
        return b"".join(parts).decode("utf-8")

    def _send_frame(self, opcode, payload):
        n = len(payload)
        if n < 126:
            head = struct.pack(">BB", 0x80 | opcode, n)
        elif n < 65536:
            head = struct.pack(">BBH", 0x80 | opcode, 126, n)
        else:
            head = struct.pack(">BBQ", 0x80 | opcode, 127, n)
        with self.write_lock:
            if self.closed:
                raise WebSocketClosed("already closed")
            try:
                self.wfile.write(head + payload)
            except OSError as exc:
                self.closed = True
                raise WebSocketClosed("write failed: %s" % exc) from exc

    def send(self, meta, payload=b""):
        """One answer: length of the JSON, the JSON, then the payload."""
        meta_bytes = json.dumps(meta).encode("utf-8")
        self._send_frame(OPCODE_BINARY, struct.pack(">I", len(meta_bytes)) + meta_bytes + payload)

    def close(self):
        try:
            # 4000: replaced by a newer page.
            self._send_frame(OPCODE_CLOSE, struct.pack(">H", 4000))
        except WebSocketClosed:
            # Already gone: nothing to tell it.
            pass
        with self.write_lock:
            self.closed = True


# ---------------------------------------------------------------- nutex


class Nutex:
    """One long-lived `nutex serve` process for one project.

    A project is a folder and its main .tex file (None when the folder has
    none: then no nutex runs, and files can still be edited). The server
    holds the text of every file the editor opened. nutex gets it as a
    buffer (`put` once, then `edit` per change: engine/tex/buffers.c), so
    a keystroke writes and reads no file; the text is saved to disk
    SAVE_DELAY_MS after the last change. Opening another
    folder, or making another file the main one, saves everything and starts
    nutex again there.

    Every change is followed by `build` at once, without waiting for the
    build before it: with --interrupt-on-input a line abandons a build still
    running, and with `lazy on` a build pauses once the pages on screen are
    made (engine/tex/core.c, the lazy hook): the rest of the document is made in
    the background, or the build is discarded by the next change.

    nutex answers every request line in order, so `expected` lists the lines
    sent whose answers are still to come; a reader thread matches each answer
    to its line and passes it on to the page. A build that paused leaves the
    queue for `background`: its final (or discarded) reply comes later, on its
    own or before the answer to a later line.
    """

    def __init__(self, nutex_path, root, main):
        self.nutex_path = nutex_path
        # The project: its folder (resolved), its main file relative to it
        # (None: none), and the file the editor shows (None: none).
        self.root = root
        self.main = main
        self.open_file = main
        # Guards everything below, and keeps "change the text, send the
        # lines, note what was sent" in one order across threads.
        self.lock = threading.Lock()
        # Wakes the saver thread.
        self.changed = threading.Condition(self.lock)
        self.proc = None
        # One entry per request line whose answer is still to come, oldest
        # first: {"kind": "build", "seq": N, "keep": K, "pdf": P, "diags": D,
        # "fetched": F} (P: the `pages` line's pdf=, None without one; F:
        # the build waited for packages of TeX Live to be downloaded),
        # {"kind": "view"}, {"kind": "text"} (put, edit), {"kind": "setup",
        # "word": "lazy" | "diagnostics"} or {"kind": "sync", "for": "cursor" |
        # "click", "file", "line", "col": what was asked (None for a click)}.
        self.expected = collections.deque()
        # The build that paused and goes on in the background, or None.
        self.background = None
        # The text of every file the editor opened: name -> bytearray, and
        # the names whose text disk does not have yet.
        self.buffers = {}
        self.unsaved = set()
        # The newest edit, and the pages the page has on screen (None: none).
        self.seq = 0
        self.view = None
        # The range last sent to nutex (None: none).
        self.sent_view = None
        # The page may not have the PDF on disk: a build wrote one that was
        # not passed on (a newer build was queued), or the page connected
        # after it was written. The next build passed on brings the PDF.
        self.pdf_not_sent = False
        # The view changed while a build ran. It is sent once nutex is idle:
        # a line that arrives during a running build abandons it.
        self.view_pending = False
        # The oldest build of the discarded builds just before the current
        # one, whose page files the next final reply's `keep` covers too.
        self.discarded_from = None
        # diag lines of the block being read, and whether that block answers
        # `diagnostics on` (then it is not a build's).
        self.diag_lines = []
        self.diag_block_is_answer = False
        # The fonts nutex announced in this process: id -> file name.
        self.fonts = {}
        # When a text last changed.
        self.changed_at = 0.0
        # Cursor sync (engine/tex/sync.c): where the editor's cursor
        # is, (file, line, byte column), and whether nutex should be asked
        # for its place on the pages; the last click on a page, (page, x, y)
        # in points, not asked yet. A sync is sent only while no build runs:
        # with --interrupt-on-input a line during a build abandons it.
        self.cursor = None
        self.cursor_dirty = False
        self.click = None
        # The folder dialog is open (one at a time).
        self.picking = False
        self.client = None
        saver = threading.Thread(target=self._save_when_quiet, daemon=True)
        saver.start()

    # -------------------------------------------------- called by handlers

    def attach(self, client):
        with self.lock:
            old = self.client
            self.client = client
            self.pdf_not_sent = True
            # Under the lock, so that no glyph page reaches the new page
            # before the fonts it uses.
            for font_id, name in sorted(self.fonts.items()):
                try:
                    data = read_nutex_file(self.root / name)
                except ProtocolError as exc:
                    send_to(client, {"type": "error", "message": str(exc)})
                    continue
                send_to(client, {"type": "font", "id": font_id, "key": font_key(data)}, data)
        if old is not None:
            old.close()

    def detach(self, client):
        with self.lock:
            if self.client is client:
                self.client = None

    def pdf_path(self):
        """The PDF nutex writes, or None when the project has no main file."""
        with self.lock:
            return self._pdf_path()

    def project(self):
        """What the sidebar shows: the folder, its main and open file, its files."""
        with self.lock:
            root = self.root
            main = self.main
            open_file = self.open_file
        entries, truncated = list_project(root, main)
        return {
            "root": display_path(root),
            "main": main,
            "open": open_file,
            "entries": entries,
            "truncated": truncated,
        }

    def file_text(self, name):
        """A project file's text as the editor last sent it, or as disk has it."""
        with self.lock:
            path = project_file(self.root, name)
            text = self.buffers.get(name)
            if text is not None:
                return bytes(text)
        return path.read_bytes()

    def put(self, seq, name, source_bytes):
        """A file's whole text: when the editor opens it, and on connecting."""
        with self.lock:
            project_file(self.root, name)
            self.seq = seq
            self.open_file = name
            self.buffers[name] = bytearray(source_bytes)
            self._note_change(name)
            if self.main is None:
                return
            if self.proc is None:
                self._start()
                return
            self._send_text_line(b"put %s %d\n" % (name.encode("utf-8"), len(source_bytes)), bytes(source_bytes))
            self._send_build(seq)

    def edit(self, seq, name, changes):
        """changes: [(offset, delete, insert bytes)], in the order they apply."""
        with self.lock:
            text = self.buffers.get(name)
            if text is None:
                raise ProtocolError("edit of %r before its text was sent" % name)
            length = len(text)
            for offset, delete, insert in changes:
                if offset + delete > length:
                    raise ProtocolError("edit at %d+%d beyond the text (%d bytes)" % (offset, delete, length))
                length = length - delete + len(insert)
                if length > MAX_SOURCE_BYTES:
                    raise ProtocolError("edit: file too large")
            self.seq = seq
            for offset, delete, insert in changes:
                text[offset:offset + delete] = insert
            self._note_change(name)
            if self.main is None:
                return
            if self.proc is None:
                self._start()
                return
            encoded = name.encode("utf-8")
            for offset, delete, insert in changes:
                self._send_text_line(b"edit %s %d %d %d\n" % (encoded, offset, delete, len(insert)), insert)
            self._send_build(seq)

    def set_view(self, view):
        with self.lock:
            if view == self.view:
                return
            self.view = view
            if self.proc is None:
                # Sent once nutex has started and built.
                return
            if self._build_expected():
                self.view_pending = True
                return
            self._send_view()

    def set_cursor(self, name, line, col):
        with self.lock:
            cursor = (name, line, col)
            if cursor == self.cursor:
                return
            self.cursor = cursor
            self.cursor_dirty = True
            self._pump_sync()

    def set_click(self, page, x, y):
        with self.lock:
            self.click = (page, x, y)
            self._pump_sync()

    def pick_folder(self):
        """Shows the system's folder dialog and opens the folder chosen."""
        with self.lock:
            if self.picking:
                return
            self.picking = True
            start = self.root
        try:
            chosen = run_folder_dialog(start)
        except ProtocolError as exc:
            with self.lock:
                client = self.client
            send_to(client, {"type": "error", "message": str(exc)})
            send_to(client, {"type": "pick-done"})
            return
        finally:
            with self.lock:
                self.picking = False
        if chosen is None:
            with self.lock:
                client = self.client
            send_to(client, {"type": "pick-done"})
            return
        self.open_project(chosen)

    def open_project(self, root):
        """Saves everything and makes `root` the project; the page reloads."""
        with self.lock:
            proc = self._leave_project()
            self.root = root
            self.main = find_main(root)
            self.open_file = self.main
            client = self.client
        quit_process(proc)
        send_to(client, {"type": "reload"})

    def set_main(self, name):
        """Saves everything and builds `name` as the main file; the page reloads."""
        with self.lock:
            project_file(self.root, name)
            if not name.endswith(".tex"):
                raise ProtocolError("only a .tex file can be the main file: %r" % name)
            proc = self._leave_project()
            self.main = name
            self.open_file = name
            client = self.client
        quit_process(proc)
        send_to(client, {"type": "reload"})

    def stop(self):
        with self.lock:
            proc = self._leave_project()
        quit_process(proc)

    # -------------------------------------------------- with self.lock held

    def _pdf_path(self):
        if self.main is None:
            return None
        return self.root / pdf_name(self.main)

    def _leave_project(self):
        """Saves every file and lets go of nutex; returns its process (or None) to quit."""
        self._save_all()
        proc = self.proc
        self.proc = None
        self.expected.clear()
        self.background = None
        self.buffers = {}
        self.unsaved = set()
        self.fonts = {}
        self.view = None
        self.sent_view = None
        self.cursor = None
        self.cursor_dirty = False
        self.click = None
        return proc

    def _start(self):
        # The startup build reads the disk, so the texts go there first; the
        # buffers then take over.
        self._save_all()
        args = [
            str(self.nutex_path),
            "serve",
            "-o", pdf_name(self.main),
            "--draft",
            "--stats",
            "--interrupt-on-input",
            "--build-timeout", str(BUILD_TIMEOUT_MS),
            self.main,
        ]
        proc = subprocess.Popen(
            args,
            cwd=str(self.root),
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,  # errors come as diagnostics on stdout
        )
        self.proc = proc
        self.expected.clear()
        self.background = None
        self.view_pending = False
        self.discarded_from = None
        self.diag_lines = []
        self.diag_block_is_answer = False
        # A new process numbers its fonts from 1 and watches no pages.
        self.fonts = {}
        self.sent_view = None
        send_to(self.client, {"type": "fonts-reset"})
        reader = threading.Thread(target=self._read_answers, args=(proc,), daemon=True)
        reader.start()
        # nutex builds once on start, from the text just written, and
        # answers for that build first. The lines below abandon it if it is
        # still running; the `build` after them builds from the buffer.
        self.expected.append(new_build_entry(self.seq))
        self._send_line(b"diagnostics on\n")
        self.expected.append({"kind": "setup", "word": "diagnostics"})
        self._send_line(b"lazy on %d\n" % LAZY_IDLE_MS)
        self.expected.append({"kind": "setup", "word": "lazy"})
        for name, text in sorted(self.buffers.items()):
            self._send_text_line(b"put %s %d\n" % (name.encode("utf-8"), len(text)), bytes(text))
        self._send_build(self.seq)
        if self.view is not None:
            self.view_pending = True

    def _send_line(self, data):
        try:
            self.proc.stdin.write(data)
            self.proc.stdin.flush()
        except BrokenPipeError:
            # The reader thread sees the exit and tells the page; the next
            # edit starts nutex again.
            pass

    def _send_text_line(self, line, payload):
        if len(line) > MAX_REQUEST_LINE_BYTES:
            raise ProtocolError("request line too long: %r" % line[:80])
        self._send_line(line + payload)
        self.expected.append({"kind": "text"})

    def _send_build(self, seq):
        self._send_line(b"build\n")
        self.expected.append(new_build_entry(seq))

    def _send_view(self):
        if self.view is None:
            self._send_line(b"view none\n")
        else:
            self._send_line(b"view %d %d glyphs\n" % self.view)
        self.sent_view = self.view
        self.expected.append({"kind": "view"})
        self.view_pending = False

    def _note_change(self, name):
        self.changed_at = time.monotonic()
        self.unsaved.add(name)
        self.changed.notify()

    def _pump_sync(self):
        """Asks nutex for a pending sync, if no build runs and none is asked."""
        if self.proc is None or self._build_expected():
            return
        for entry in self.expected:
            if entry["kind"] == "sync":
                return
        if self.click is not None:
            page, x, y = self.click
            self.click = None
            self._send_line(b"sync page %d %.3f %.3f\n" % (page, x, y))
            self.expected.append({"kind": "sync", "for": "click", "file": None, "line": None, "col": None})
            return
        if self.cursor is not None and self.cursor_dirty:
            name, line, col = self.cursor
            self.cursor_dirty = False
            self._send_line(b"sync %s %d %d\n" % (name.encode("utf-8"), line, col))
            self.expected.append({"kind": "sync", "for": "cursor", "file": name, "line": line, "col": col})

    def _head(self, kind, line):
        if len(self.expected) == 0 or self.expected[0]["kind"] != kind:
            raise ProtocolError("nutex answered %r, expected a %s answer" % (line[:200], kind))
        return self.expected[0]

    def _current_build(self, line):
        """The build that nutex's page and diagnostics lines belong to."""
        if self.background is not None:
            return self.background
        return self._head("build", line)

    def _build_expected(self):
        for entry in self.expected:
            if entry["kind"] == "build":
                return True
        return False

    # -------------------------------------------------- saving

    def _save_when_quiet(self):
        while True:
            with self.lock:
                while len(self.unsaved) == 0:
                    self.changed.wait()
                wait_s = self.changed_at + SAVE_DELAY_MS / 1000 - time.monotonic()
                if wait_s <= 0:
                    self._save_all()
            if wait_s > 0:
                time.sleep(wait_s)

    def _save_all(self):
        """Writes every unsaved text to disk (lock held); tells the page of a failure."""
        for name in sorted(self.unsaved):
            try:
                write_atomically(self.root / name, bytes(self.buffers[name]))
            except OSError as exc:
                send_to(self.client, {"type": "error", "message": "could not save %s: %s" % (name, exc)})
                # Tried again after the save delay, not in a tight loop.
                self.changed_at = time.monotonic()
                continue
            self.unsaved.discard(name)

    # -------------------------------------------------- reader thread

    def _read_answers(self, proc):
        error = None
        try:
            while True:
                raw = proc.stdout.readline()
                if raw == b"":
                    code = proc.wait()
                    error = "nutex exited (status %s)" % code
                    break
                line = raw.decode("utf-8", errors="replace").rstrip("\n")
                with self.lock:
                    current = self.proc is proc
                if not current:
                    # The project was left; this process is quitting.
                    if line.startswith("build status="):
                        proc.stdout.readline()
                    continue
                if line.startswith("build status="):
                    stats_line = proc.stdout.readline()
                    if stats_line == b"":
                        code = proc.wait()
                        error = "nutex exited mid-answer (status %s)" % code
                        break
                    self._on_build_reply(line, stats_line.decode("utf-8", errors="replace"))
                elif line.startswith("page "):
                    self._on_page(line, "page", "%s.page-%d.pdf")
                elif line.startswith("glyphs "):
                    self._on_page(line, "glyphs", "%s.glyphs-%d.bin")
                elif line.startswith("font "):
                    self._on_font(line)
                elif line.startswith("pages "):
                    self._on_pages(line)
                elif line.startswith("fetch "):
                    self._on_fetch(line)
                elif line.startswith("diag "):
                    self._on_diag(line)
                elif line.startswith("diags "):
                    self._on_diags(line)
                elif line.startswith("view ") or line.startswith("error view"):
                    self._on_view_answer(line)
                elif line.startswith("sync ") or line.startswith("error sync"):
                    self._on_sync_answer(line)
                elif line.startswith("put ") or line.startswith("edit "):
                    with self.lock:
                        self._head("text", line)
                        self.expected.popleft()
                elif line.startswith("lazy on") or line == "diagnostics on":
                    with self.lock:
                        self._head("setup", line)
                        self.expected.popleft()
                        if line == "diagnostics on":
                            # Its answer goes on with the last build's block.
                            self.diag_block_is_answer = True
                else:
                    # `error put:`, `error edit:`, `error unknown command`, or
                    # a line this server does not know: the text nutex has
                    # may no longer be the server's.
                    raise ProtocolError("unexpected line from nutex: %r" % line[:200])
        except ProtocolError as exc:
            # The answers can no longer be matched to the lines sent: stop
            # this process; the next edit starts another.
            error = str(exc)
            proc.kill()
            proc.wait()

        with self.lock:
            if self.proc is not proc:
                # Quit on purpose, when the project was left.
                return
            self.proc = None
            self.expected.clear()
            self.background = None
            client = self.client
        send_to(client, {"type": "error", "message": error})

    def _on_page(self, line, word, name_format):
        """A `page` (one-page PDF) or `glyphs` (glyph page) line."""
        fields = parse_fields(line, word, ["n", "pass", "file"])
        page_number = parse_int(fields["n"], line)
        pass_number = parse_int(fields["pass"], line)
        # The path nutex names must be the one it documents, beside the PDF.
        with self.lock:
            stem = pdf_name(self.main)[:-len(".pdf")]
            root = self.root
        expected_name = name_format % (stem, page_number)
        if fields["file"] != expected_name:
            raise ProtocolError("unexpected page file %r" % fields["file"])
        with self.lock:
            seq = self._current_build(line)["seq"]
            client = self.client
        if client is None:
            return
        # Every page is passed on, also one of a build a newer edit will
        # abandon: nutex sends a later build only the pages that differ from
        # those a discarded build sent, so the page must have them all.
        data = read_nutex_file(root / expected_name)
        send_to(client, {"type": word, "seq": seq, "page": page_number, "pass": pass_number}, data)

    def _on_font(self, line):
        fields = parse_fields(line, "font", ["id", "key", "file"])
        font_id = parse_int(fields["id"], line)
        with self.lock:
            stem = pdf_name(self.main)[:-len(".pdf")]
            root = self.root
        expected_name = "%s.font-%d.bin" % (stem, font_id)
        if fields["file"] != expected_name:
            raise ProtocolError("unexpected font file %r" % fields["file"])
        data = read_nutex_file(root / expected_name)
        key = font_key(data)
        if key != fields["key"]:
            raise ProtocolError("font %d: file has MD5 %s, nutex said %s" % (font_id, key, fields["key"]))
        # Under the lock, in order with attach (which sends every font to a
        # new page).
        with self.lock:
            self.fonts[font_id] = expected_name
            send_to(self.client, {"type": "font", "id": font_id, "key": key}, data)

    def _on_pages(self, line):
        """`pages keep=K pdf=P`: whether the page files hold, and whether the PDF was written."""
        fields = parse_named_fields(line, "pages")
        keep = parse_int(field(fields, "keep", line), line)
        pdf = parse_int(field(fields, "pdf", line), line)
        with self.lock:
            entry = self._current_build(line)
            entry["keep"] = keep
            entry["pdf"] = pdf

    def _on_fetch(self, line):
        """`fetch bytes=N packages=NAME NAME ...`: the build waits for TeX Live
        packages to be downloaded (NuTeX's own tree, first use only)."""
        fields = parse_fields(line, "fetch", ["bytes", "packages"])
        size_bytes = parse_int(fields["bytes"], line)
        with self.lock:
            entry = self._current_build(line)
            entry["fetched"] = True
            client = self.client
        print("nutex: downloading %d bytes of TeX Live: %s" % (size_bytes, fields["packages"]), file=sys.stderr)
        send_to(client, {"type": "fetch", "bytes": size_bytes, "packages": fields["packages"]})

    def _on_diag(self, line):
        fields = parse_named_fields(line, "diag")
        if len(self.diag_lines) >= MAX_DIAGNOSTICS:
            raise ProtocolError("more than %d diag lines in one block" % MAX_DIAGNOSTICS)
        self.diag_lines.append({
            "kind": field(fields, "kind", line),
            "file": normalize_nutex_name(percent_decode(field(fields, "file", line))),
            "line": parse_int(field(fields, "line", line), line),
            "last": parse_int(field(fields, "last", line), line),
            "msg": percent_decode(field(fields, "msg", line)),
        })

    def _on_diags(self, line):
        """The end of a diagnostics block: `diags count=...` or `diags none`."""
        diags = None
        if line != "diags none":
            fields = parse_named_fields(line, "diags")
            count = parse_int(field(fields, "count", line), line)
            if count != len(self.diag_lines):
                raise ProtocolError("diags count=%d after %d diag lines" % (count, len(self.diag_lines)))
            diags = self.diag_lines
        self.diag_lines = []
        with self.lock:
            if self.diag_block_is_answer:
                # The last build's block, which the page already had.
                self.diag_block_is_answer = False
                return
            self._current_build(line)["diags"] = diags

    def _on_view_answer(self, line):
        with self.lock:
            self._head("view", line)
            self.expected.popleft()
            if line.startswith("error"):
                # nutex kept a range this server no longer knows for sure.
                self.sent_view = None
        if line.startswith("error"):
            # The page asked for pages the PDF does not have (it shrank under
            # it); the next view it sends replaces this one.
            print("nutex refused a view: %s" % line, file=sys.stderr)

    def _on_sync_answer(self, line):
        with self.lock:
            entry = self._head("sync", line)
            self.expected.popleft()
            client = self.client
            answer = parse_sync_answer(line)
            self._pump_sync()
        if answer is None:
            if entry["for"] == "cursor":
                send_to(client, {"type": "sync", "for": "cursor", "none": True})
            return
        meta = {"type": "sync", "for": entry["for"], "none": False}
        meta.update(answer)
        meta["asked_file"] = entry["file"]
        meta["asked_line"] = entry["line"]
        meta["asked_col"] = entry["col"]
        send_to(client, meta)

    def _on_build_reply(self, status_line, stats_line):
        fields = parse_named_fields(status_line, "build")
        status = parse_int(field(fields, "status", status_line), status_line)
        committed = parse_int(field(fields, "committed", status_line), status_line) == 1
        try:
            stats = json.loads(stats_line)
        except json.JSONDecodeError as exc:
            raise ProtocolError("nutex stats are not JSON: %r" % stats_line[:200]) from exc
        if not isinstance(stats, dict):
            raise ProtocolError("nutex stats are not an object: %r" % stats_line[:200])

        with self.lock:
            # A build that paused goes on in the background; the next reply
            # that is not a request's answer is its.
            if self.background is not None:
                entry = self.background
            else:
                entry = self._head("build", status_line)
                self.expected.popleft()
            if "paused" in fields:
                # The pages on screen are made; the rest comes later.
                self.background = entry
                if self.view_pending and not self._build_expected():
                    # Answered while paused, without abandoning it.
                    self._send_view()
                # The pages moved: where the cursor is, again.
                self.cursor_dirty = True
                self._pump_sync()
                return
            self.background = None
            if "discarded" in fields:
                # A newer change replaced it; the page files it sent stay
                # what the page shows, and the next final reply covers them.
                if self.discarded_from is None:
                    self.discarded_from = entry["seq"]
                client = self.client
                send_to(client, {"type": "done", "seq": entry["seq"], "outcome": "superseded"})
                return

            covers = entry["seq"]
            if self.discarded_from is not None and status != BUILD_INTERRUPTED:
                covers = self.discarded_from
            self.discarded_from = None
            # Another build is still to come: this one's text is stale.
            superseded = self._build_expected()
            # The `pages` line says whether the PDF was written (a build with
            # an error leaves the last good one alone); without one (no page
            # on screen), a committed build that changed something may have.
            if entry["pdf"] is not None:
                wrote_pdf = entry["pdf"] == 1
            else:
                wrote_pdf = committed and stats.get("unchanged") is not True
            # nutex sends the pages on screen that differ from what the page
            # has; the rest are unchanged for the page only if the PDF the
            # page has is the one on disk.
            page_has_disk_pdf = not self.pdf_not_sent
            if superseded:
                if wrote_pdf:
                    self.pdf_not_sent = True
            elif self.pdf_not_sent:
                wrote_pdf = True
                self.pdf_not_sent = False
            if self.view_pending and not superseded:
                # nutex is idle now: the view goes out before the next build.
                self._send_view()
            if not superseded:
                self.cursor_dirty = True
                self._pump_sync()
            # A build stopped by the timeout while it waited for packages of
            # TeX Live to be downloaded is no loop: the packages it fetched
            # stay, so the same text is built again. One that fetched nothing
            # is left stopped.
            fetch_again = False
            if not superseded and status == BUILD_INTERRUPTED and entry["fetched"]:
                fetch_again = True
                self._send_build(entry["seq"])
            view_now = self.sent_view
            client = self.client

        if superseded:
            send_to(client, {"type": "done", "seq": entry["seq"], "outcome": "superseded"})
            return
        outcome = "built"
        if status == BUILD_INTERRUPTED:
            if fetch_again:
                outcome = "fetching"
            else:
                outcome = "timeout"

        pdf = "same"
        payload = b""
        if wrote_pdf:
            try:
                payload = self.pdf_path().read_bytes()
                pdf = "new"
            except FileNotFoundError:
                # No PDF on disk: NuTeX writes one blank page for a document
                # without pages, so only a PDF removed by hand leaves none.
                pdf = "none"
            except OSError as exc:
                raise ProtocolError("could not read the PDF: %s" % exc) from exc

        unchanged = None
        if pdf == "new" and entry["keep"] == 1 and view_now is not None and page_has_disk_pdf:
            unchanged = list(view_now)

        meta = {
            "type": "done",
            "seq": entry["seq"],
            "covers": covers,
            "outcome": outcome,
            "status": status,
            "keep": entry["keep"],
            "pdf": pdf,
            "unchanged": unchanged,
            "diags": entry["diags"],
            "engine_ms": stats.get("ms", {}).get("total", 0.0),
        }
        send_to(client, meta, payload)


def new_build_entry(seq):
    """What `expected` holds for a `build` line (or the startup build) of edit `seq`."""
    return {"kind": "build", "seq": seq, "keep": None, "pdf": None, "diags": None, "fetched": False}


def quit_process(proc):
    """Lets a nutex process finish what it holds and end (it removes its page files)."""
    if proc is None:
        return
    try:
        proc.stdin.write(b"quit\n")
        proc.stdin.flush()
    except BrokenPipeError:
        # Already gone; nothing to tell it.
        pass
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()


def pdf_name(main):
    """The PDF nutex writes for a main file: beside it, with its stem."""
    stem = main
    if stem.endswith(".tex"):
        stem = stem[:-len(".tex")]
    return stem + ".pdf"


def normalize_nutex_name(name):
    """A file name as nutex prints it, as the project names it (no leading ./)."""
    while name.startswith("./"):
        name = name[2:]
    return name


def nutex_name_ok(name):
    """nutex takes the text of a file whose name is relative, at most 200 bytes,
    with no space or control character and no empty, . or .. part
    (engine/tex/buffers.c)."""
    if name == "" or len(name.encode("utf-8")) > 200:
        return False
    for c in name:
        if ord(c) <= 0x20 or ord(c) == 0x7F:
            return False
    for part in name.split("/"):
        if part == "" or part == "." or part == "..":
            return False
    return True


def is_editable_name(name):
    return nutex_name_ok(name) and pathlib.PurePosixPath(name).suffix.lower() in EDITABLE_EXTENSIONS


def project_file(root, name):
    """The path of an editable file of the project; ProtocolError if it is not one."""
    if not isinstance(name, str) or not is_editable_name(name):
        raise ProtocolError("not a file the editor opens: %r" % name)
    path = (root / name).resolve()
    if not path.is_relative_to(root):
        raise ProtocolError("%r is outside the project" % name)
    if not path.is_file():
        raise ProtocolError("no such file in the project: %r" % name)
    if path.stat().st_size > MAX_SOURCE_BYTES:
        raise ProtocolError("%r is larger than %d bytes" % (name, MAX_SOURCE_BYTES))
    return root / name


def home_dir():
    return pathlib.Path.home().resolve()


def display_path(path):
    """A folder as people say it: under the home folder as ~/..."""
    home = home_dir()
    if path == home:
        return "~"
    if path.is_relative_to(home):
        return "~/" + path.relative_to(home).as_posix()
    return path.as_posix()


def is_generated(name, stem, tex_stems):
    """What a build writes beside a .tex file of the folder (tex_stems: their
    paths without .tex), nutex's page files beside the main file's PDF, and
    temporary files: not listed."""
    if name.endswith(".tmp"):
        return True
    for suffix in BUILD_OUTPUT_SUFFIXES:
        if name.endswith(suffix) and name[:-len(suffix)] in tex_stems:
            return True
    if stem is None:
        return False
    for kind, suffix in ((".page-", ".pdf"), (".glyphs-", ".bin"), (".font-", ".bin")):
        prefix = stem + kind
        if name.startswith(prefix) and name.endswith(suffix) and name[len(prefix):-len(suffix)].isdigit():
            return True
    return False


def list_project(root, main):
    """The project's files in tree order: [{"path", "name", "kind", "depth", "editable"}]."""
    stem = None
    if main is not None:
        stem = pdf_name(main)[:-len(".pdf")]
    entries = []

    def walk(folder, prefix, depth):
        try:
            children = sorted(os.scandir(folder), key=lambda e: (not e.is_dir(), e.name.lower()))
        except OSError:
            # An unreadable folder shows as empty.
            return False
        tex_stems = set()
        for child in children:
            if child.name.endswith(".tex"):
                tex_stems.add(prefix + child.name[:-len(".tex")])
        for child in children:
            if child.name.startswith(".") or child.name == "__pycache__":
                continue
            path = prefix + child.name
            if child.is_dir():
                if len(entries) >= MAX_PROJECT_ENTRIES:
                    return True
                entries.append({"path": path, "name": child.name, "kind": "dir", "depth": depth, "editable": False})
                if depth + 1 < MAX_PROJECT_DEPTH and walk(child.path, path + "/", depth + 1):
                    return True
                continue
            if is_generated(path, stem, tex_stems):
                continue
            if len(entries) >= MAX_PROJECT_ENTRIES:
                return True
            entries.append({"path": path, "name": child.name, "kind": "file", "depth": depth,
                            "editable": is_editable_name(path)})
        return False

    truncated = walk(root, "", 0)
    return entries, truncated


def run_folder_dialog(start):
    """The folder chosen in zenity's dialog (resolved), or None if it was closed."""
    args = [
        ZENITY, "--file-selection", "--directory",
        "--title=Open a LaTeX project folder",
        "--filename=%s/" % start,
    ]
    try:
        result = subprocess.run(args, capture_output=True, timeout=PICK_TIMEOUT_S)
    except FileNotFoundError as exc:
        raise ProtocolError("cannot show the folder dialog: %s is not installed" % ZENITY) from exc
    except subprocess.TimeoutExpired as exc:
        raise ProtocolError("the folder dialog was open for %d s: given up" % PICK_TIMEOUT_S) from exc
    except OSError as exc:
        raise ProtocolError("cannot show the folder dialog: %s" % exc) from exc
    if result.returncode == 1:
        # Cancelled, or the window was closed.
        return None
    if result.returncode != 0:
        detail = result.stderr.decode("utf-8", errors="replace").strip()[:200]
        raise ProtocolError("the folder dialog failed (status %d): %s" % (result.returncode, detail))
    text = result.stdout.decode("utf-8", errors="replace").rstrip("\n")
    path = pathlib.Path(text)
    if not path.is_absolute() or not path.is_dir():
        raise ProtocolError("the folder dialog gave %r, not a folder" % text)
    return path.resolve()


def find_main(root):
    """The main file of a folder: main.tex if it has \\documentclass, else the first
    .tex at the top that has it; None when none has."""
    candidates = []
    try:
        names = sorted(entry.name for entry in os.scandir(root) if entry.is_file() and entry.name.endswith(".tex"))
    except OSError:
        return None
    for name in names:
        if not is_editable_name(name):
            continue
        try:
            with open(root / name, "rb") as f:
                head = f.read(MAIN_SNIFF_BYTES)
        except OSError:
            continue
        if b"\\documentclass" in head:
            candidates.append(name)
    if "main.tex" in candidates:
        return "main.tex"
    if len(candidates) > 0:
        return candidates[0]
    return None


def parse_sync_answer(line):
    """A sync answer as a dict, or None for `sync none` and a refused request.
    `sync page=N x= y= w= h= [col=C] file=F` (where a line is) or `sync line=L
    [col=C] file=F` (what a point is); FILE is the last field."""
    if line.startswith("error sync"):
        print("nutex refused a sync: %s" % line, file=sys.stderr)
        return None
    rest = line[len("sync "):]
    name = None
    at = rest.find("file=")
    if at >= 0:
        name = normalize_nutex_name(rest[at + len("file="):])
        rest = rest[:at].strip()
    if rest == "none":
        return None
    fields = parse_named_fields("sync " + rest, "sync")
    col = None
    if "col" in fields:
        col = parse_int(fields["col"], line)
    if "page" in fields:
        return {
            "page": parse_int(fields["page"], line),
            "x": parse_float(field(fields, "x", line), line),
            "y": parse_float(field(fields, "y", line), line),
            "w": parse_float(field(fields, "w", line), line),
            "h": parse_float(field(fields, "h", line), line),
            "col": col,
            "file": name,
        }
    return {"line": parse_int(field(fields, "line", line), line), "col": col, "file": name}


def parse_float(text, line):
    try:
        value = float(text)
    except ValueError as exc:
        raise ProtocolError("non-numeric field %r in %r" % (text, line[:200])) from exc
    if value != value or value in (float("inf"), float("-inf")):
        raise ProtocolError("non-finite field %r in %r" % (text, line[:200]))
    return value


def send_to(client, meta, payload=b""):
    if client is None:
        return
    try:
        client.send(meta, payload)
    except WebSocketClosed:
        # The page went away; its handler thread detaches it.
        pass


def read_nutex_file(path):
    """A file nutex named in an answer; a missing or huge one is a protocol error."""
    try:
        size = path.stat().st_size
        if size > MAX_NUTEX_FILE_BYTES:
            raise ProtocolError("%s is %d bytes, more than %d" % (path.name, size, MAX_NUTEX_FILE_BYTES))
        return path.read_bytes()
    except OSError as exc:
        raise ProtocolError("could not read %s: %s" % (path.name, exc)) from exc


def font_key(data):
    return hashlib.md5(data).hexdigest()


def parse_fields(line, word, names):
    """Parse `WORD k=v k=v ...` with exactly these names; the last may hold spaces (a path)."""
    if not line.startswith(word + " "):
        raise ProtocolError("unexpected line from nutex: %r" % line[:200])
    rest = line[len(word) + 1:]
    fields = {}
    for index, name in enumerate(names):
        prefix = name + "="
        if not rest.startswith(prefix):
            raise ProtocolError("missing %s in %r" % (name, line[:200]))
        rest = rest[len(prefix):]
        if index == len(names) - 1:
            fields[name] = rest
        else:
            value, sep, rest = rest.partition(" ")
            if sep != " ":
                raise ProtocolError("missing fields after %s in %r" % (name, line[:200]))
            fields[name] = value
    return fields


def parse_named_fields(line, word):
    """Parse `WORD k=v k=v ...` where no value holds a space; unknown names are kept (and ignored)."""
    parts = line.split(" ")
    if parts[0] != word:
        raise ProtocolError("unexpected line from nutex: %r" % line[:200])
    fields = {}
    for part in parts[1:]:
        name, sep, value = part.partition("=")
        if sep != "=":
            raise ProtocolError("field without = in %r" % line[:200])
        fields[name] = value
    return fields


def field(fields, name, line):
    if name not in fields:
        raise ProtocolError("missing %s in %r" % (name, line[:200]))
    return fields[name]


def parse_int(text, line):
    try:
        return int(text)
    except ValueError as exc:
        raise ProtocolError("non-numeric field %r in %r" % (text, line[:200])) from exc


def percent_decode(text):
    """nutex's encoding of diagnostic fields: %XX for bytes up to space, % and DEL."""
    return urllib.parse.unquote(text, encoding="utf-8", errors="replace")


def write_atomically(path, data):
    tmp_path = path.with_name(path.name + ".tmp")
    with open(tmp_path, "wb") as f:
        f.write(data)
    os.replace(tmp_path, path)


# ---------------------------------------------------------------- messages from the page


def parse_page_message(text):
    """Validate a message from the page; returns (kind, ...) as below."""
    try:
        message = json.loads(text)
    except json.JSONDecodeError as exc:
        raise ProtocolError("message is not JSON: %s" % exc) from exc
    if not isinstance(message, dict):
        raise ProtocolError("message is not an object")
    kind = message.get("type")
    if kind == "source":
        seq = message.get("seq")
        name = message.get("file")
        source = message.get("source")
        if not is_int(seq) or seq < 1:
            raise ProtocolError("source: bad seq")
        if not isinstance(name, str):
            raise ProtocolError("source: file is not text")
        if not isinstance(source, str):
            raise ProtocolError("source: source is not text")
        source_bytes = source.encode("utf-8", errors="surrogatepass")
        if len(source_bytes) > MAX_SOURCE_BYTES:
            raise ProtocolError("source: file too large")
        return ("source", seq, name, source_bytes)
    if kind == "edit":
        seq = message.get("seq")
        name = message.get("file")
        changes = message.get("changes")
        if not is_int(seq) or seq < 1:
            raise ProtocolError("edit: bad seq")
        if not isinstance(name, str):
            raise ProtocolError("edit: file is not text")
        if not isinstance(changes, list) or len(changes) == 0 or len(changes) > MAX_CHANGES_PER_EDIT:
            raise ProtocolError("edit: changes must be a list of 1 to %d" % MAX_CHANGES_PER_EDIT)
        parsed = []
        for change in changes:
            if not isinstance(change, dict):
                raise ProtocolError("edit: a change is not an object")
            offset = change.get("offset")
            delete = change.get("delete")
            insert = change.get("insert")
            if not is_int(offset) or offset < 0 or not is_int(delete) or delete < 0:
                raise ProtocolError("edit: bad offset or delete")
            if not isinstance(insert, str):
                raise ProtocolError("edit: insert is not text")
            parsed.append((offset, delete, insert.encode("utf-8", errors="surrogatepass")))
        return ("edit", seq, name, parsed)
    if kind == "view":
        first = message.get("first")
        last = message.get("last")
        if first is None and last is None:
            return ("view", None)
        if not is_int(first) or not is_int(last):
            raise ProtocolError("view: bad page numbers")
        if first < 1 or last < first or last - first + 1 > MAX_VIEW_PAGES:
            raise ProtocolError("view: bad range %d..%d" % (first, last))
        return ("view", (first, last))
    if kind == "cursor":
        name = message.get("file")
        line = message.get("line")
        col = message.get("col")
        if not isinstance(name, str) or not nutex_name_ok(name):
            raise ProtocolError("cursor: bad file")
        if not is_int(line) or line < 1 or not is_int(col) or col < 0 or col > MAX_SOURCE_BYTES:
            raise ProtocolError("cursor: bad line or column")
        return ("cursor", name, line, col)
    if kind == "click":
        page = message.get("page")
        x = message.get("x")
        y = message.get("y")
        if not is_int(page) or page < 1:
            raise ProtocolError("click: bad page")
        for value in (x, y):
            if not is_number(value) or value < 0 or value > MAX_PAGE_POINTS:
                raise ProtocolError("click: bad point")
        return ("click", page, float(x), float(y))
    if kind == "pick-folder":
        return ("pick-folder",)
    if kind == "set-main":
        name = message.get("file")
        if not isinstance(name, str):
            raise ProtocolError("set-main: file is not text")
        return ("set-main", name)
    raise ProtocolError("unknown message type %r" % kind)


def is_number(value):
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    return value == value and value not in (float("inf"), float("-inf"))


def is_int(value):
    # bool is an int in Python; true/false are not page numbers.
    return isinstance(value, int) and not isinstance(value, bool)


# ---------------------------------------------------------------- HTTP


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    disable_nagle_algorithm = True  # small messages must not wait for an ACK
    nutex = None  # set in main()
    allowed_hosts = ()  # set in main()

    def log_message(self, fmt, *args):
        # One line per request is noise here.
        pass

    def _send(self, code, content_type, body):
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _send_json(self, code, obj):
        self._send(code, "application/json", json.dumps(obj).encode("utf-8"))

    def do_GET(self):
        # Only this server's own address: a page of another site that made
        # its name resolve here (DNS rebinding) must not read files.
        if self.headers.get("Host") not in self.allowed_hosts:
            self._send_json(403, {"error": "unexpected Host header"})
            return
        url = urllib.parse.urlsplit(self.path)
        query = urllib.parse.parse_qs(url.query)
        if url.path == "/":
            self._serve_static("index.html")
            return
        if url.path.startswith("/static/"):
            self._serve_static(url.path[len("/static/"):])
            return
        if url.path == "/ws":
            self._serve_websocket()
            return
        if url.path == "/api/project":
            self._send_json(200, self.nutex.project())
            return
        if url.path == "/api/file":
            name = query.get("path", [""])[0]
            try:
                data = self.nutex.file_text(name)
            except ProtocolError as exc:
                self._send_json(404, {"error": str(exc)})
                return
            except OSError as exc:
                self._send_json(500, {"error": "could not read %s: %s" % (name, exc)})
                return
            self._send(200, "text/plain; charset=utf-8", data)
            return
        if url.path == "/api/pdf":
            # The PDF on disk, for a page that has none yet.
            path = self.nutex.pdf_path()
            data = None
            if path is not None:
                with self.nutex.lock:
                    try:
                        data = path.read_bytes()
                    except FileNotFoundError:
                        data = None
                    except OSError as exc:
                        self._send_json(500, {"error": "could not read the PDF: %s" % exc})
                        return
            if data is None:
                self._send_json(404, {"error": "no PDF: none built yet, no main file, or no pages"})
                return
            self._send(200, "application/pdf", data)
            return
        self._send_json(404, {"error": "not found"})

    def _serve_static(self, name):
        path = (STATIC_DIR / name).resolve()
        if path.parent != STATIC_DIR:
            self._send_json(404, {"error": "not found"})
            return
        content_type = STATIC_TYPES.get(path.suffix)
        if content_type is None:
            self._send_json(404, {"error": "not found"})
            return
        try:
            data = path.read_bytes()
        except OSError:
            self._send_json(404, {"error": "not found"})
            return
        self._send(200, content_type, data)

    def _serve_websocket(self):
        upgrade = self.headers.get("Upgrade", "")
        key = self.headers.get("Sec-WebSocket-Key")
        if upgrade.lower() != "websocket" or key is None:
            self._send_json(400, {"error": "expected a WebSocket upgrade"})
            return
        # Only this server's own page may connect (the page is on the same
        # origin; another site in the browser is not).
        origin = self.headers.get("Origin")
        host = self.headers.get("Host")
        if origin is not None and origin != "http://%s" % host:
            self._send_json(403, {"error": "WebSocket from another origin"})
            return
        accept = base64.b64encode(hashlib.sha1((key + WEBSOCKET_GUID).encode("ascii")).digest()).decode("ascii")
        self.send_response(101)
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", accept)
        self.end_headers()
        self.close_connection = True

        client = Connection(self.rfile, self.wfile)
        self.nutex.attach(client)
        try:
            while True:
                text = client.read_message()
                parsed = parse_page_message(text)
                kind = parsed[0]
                if kind == "source":
                    self.nutex.put(parsed[1], parsed[2], parsed[3])
                elif kind == "edit":
                    self.nutex.edit(parsed[1], parsed[2], parsed[3])
                elif kind == "view":
                    self.nutex.set_view(parsed[1])
                elif kind == "cursor":
                    self.nutex.set_cursor(parsed[1], parsed[2], parsed[3])
                elif kind == "click":
                    self.nutex.set_click(parsed[1], parsed[2], parsed[3])
                elif kind == "pick-folder":
                    # Its own thread: the dialog waits for the user, and the
                    # page's edits go on meanwhile.
                    picker = threading.Thread(target=self.nutex.pick_folder, daemon=True)
                    picker.start()
                elif kind == "set-main":
                    self.nutex.set_main(parsed[1])
                else:
                    raise ProtocolError("unhandled message %r" % kind)
        except WebSocketClosed:
            # The page closed or was replaced; nothing more to do.
            pass
        except (ProtocolError, OSError) as exc:
            send_to(client, {"type": "error", "message": str(exc)})
            client.close()
        finally:
            self.nutex.detach(client)


def stop_on_signal(signum, frame):
    raise KeyboardInterrupt


def main():
    parser = argparse.ArgumentParser(description="Live LaTeX editor on nutex")
    parser.add_argument("--doc", type=pathlib.Path, default=DEFAULT_DOC, help="the .tex file to edit")
    parser.add_argument("--nutex", type=pathlib.Path, default=DEFAULT_NUTEX, help="the nutex binary")
    parser.add_argument("--port", type=int, default=8000)
    args = parser.parse_args()

    doc_path = args.doc.resolve()
    if not doc_path.is_file():
        print("no such document: %s" % doc_path, file=sys.stderr)
        return 1
    # nutex takes the text of a file whose name has no space or control
    # character (engine/tex/buffers.c).
    if not is_editable_name(doc_path.name) or doc_path.suffix != ".tex":
        print("nutex cannot take the text of %r: a .tex name without spaces" % doc_path.name, file=sys.stderr)
        return 1
    if not os.access(args.nutex, os.X_OK):
        print("nutex is not an executable: %s" % args.nutex, file=sys.stderr)
        return 1

    # The project starts as the document's folder; the sidebar opens others.
    Handler.nutex = Nutex(args.nutex.resolve(), doc_path.parent, doc_path.name)
    Handler.allowed_hosts = ("127.0.0.1:%d" % args.port, "localhost:%d" % args.port)
    server = http.server.ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
    server.daemon_threads = True
    # `kill` stops the server as Ctrl+C does: every file is saved first.
    signal.signal(signal.SIGTERM, stop_on_signal)
    signal.signal(signal.SIGINT, stop_on_signal)
    print("editing %s on http://127.0.0.1:%d/" % (doc_path, args.port))
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        Handler.nutex.stop()
        server.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
