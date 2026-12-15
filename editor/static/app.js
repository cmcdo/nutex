// Live LaTeX editor: CodeMirror 6 (in vim mode) on the left, the PDF from
// nutex on the right. Every edit asks the server for a build at once.

// Every CodeMirror module is pinned to the same state/view/language versions so
// that esm.sh gives one copy of each (two copies break extensions). A package
// must not be listed in its own deps: esm.sh then serves it from another path,
// which the browser loads as a second copy.
const STATE_DEPS = "deps=@codemirror/state@6.7.6";
const VIEW_DEPS = "deps=@codemirror/state@6.7.6,@codemirror/view@6.43.15";
const CM_DEPS = "deps=@codemirror/state@6.7.6,@codemirror/view@6.43.15,@codemirror/language@6.13.1";
const VIM_DEPS = "deps=@codemirror/state@6.7.6,@codemirror/view@6.43.15,@codemirror/language@6.13.1,"
  + "@codemirror/search@6.7.2,@codemirror/commands@6.11.1,@replit/codemirror-vim-core@0.1.0";
const PDFJS_BASE = "https://cdn.jsdelivr.net/npm/pdfjs-dist@6.5.438/build";

const {
  EditorState, Compartment, StateField, StateEffect,
} = await import("https://esm.sh/@codemirror/state@6.7.6");
const {
  EditorView, Decoration, keymap, lineNumbers, highlightActiveLine, highlightActiveLineGutter, drawSelection,
} = await import(`https://esm.sh/@codemirror/view@6.43.15?${STATE_DEPS}`);
const {
  StreamLanguage, syntaxHighlighting, defaultHighlightStyle, HighlightStyle, bracketMatching,
} = await import(`https://esm.sh/@codemirror/language@6.13.1?${VIEW_DEPS}`);
// The very URL @codemirror/language imports it from: one copy, so that its
// tags are the ones the stex mode's tokens carry.
const { tags } = await import("https://esm.sh/@lezer/highlight@^1.0.0?target=es2022");
const { defaultKeymap, history, historyKeymap, indentWithTab } = await import(`https://esm.sh/@codemirror/commands@6.11.1?${CM_DEPS}`);
// search depends only on state and view; esm.sh drops language from its deps
// for the copy vim imports, so it is left out here too (else: two copies).
const { searchKeymap, highlightSelectionMatches } = await import(`https://esm.sh/@codemirror/search@6.7.2?${VIEW_DEPS}`);
const { stex } = await import(`https://esm.sh/@codemirror/legacy-modes@6.5.5/mode/stex?${CM_DEPS}`);
const { oneDark } = await import(`https://esm.sh/@codemirror/theme-one-dark@6.1.3?${CM_DEPS}`);
const { vim, Vim } = await import(`https://esm.sh/@replit/codemirror-vim@6.4.0?${VIM_DEPS}`);
const pdfjsLib = await import(`${PDFJS_BASE}/pdf.min.mjs`);
const { FontCache, decodePage, drawPage, SP_PER_BP } = await import("./glyphs.js");
const { EDITOR_SCHEMES, PDF_SCHEMES, rgb, luminance } = await import("./schemes.js");

// A worker cannot be started from another origin directly; a same-origin blob
// that imports the CDN module can. Without a worker pdf.js would parse on the
// main thread and stall typing.
const workerBlob = new Blob([`import "${PDFJS_BASE}/pdf.worker.min.mjs";`], { type: "text/javascript" });
// One PDFWorker for the page's lifetime, passed to every getDocument: a worker
// given explicitly is not torn down with a document, so a new PDF can be
// opened while the previous one is still being destroyed.
const pdfWorker = new pdfjsLib.PDFWorker({
  port: new Worker(URL.createObjectURL(workerBlob), { type: "module" }),
});

const pagesEl = document.getElementById("pages");
const problemsEl = document.getElementById("problems");
const problemBadgeEl = document.getElementById("problem-badge");
const problemListEl = document.getElementById("problem-list");
const sidebarEl = document.getElementById("sidebar");
const sidebarEdgeEl = document.getElementById("sidebar-edge");
const sidebarHideEl = document.getElementById("sidebar-hide");
const projectNameEl = document.getElementById("project-name");
const openFolderEl = document.getElementById("open-folder");
const fileListEl = document.getElementById("file-list");

// The project (a folder and its main .tex file, from GET /api/project) and the
// file of it the editor shows (a path relative to the folder; null: none).
let project = null;
let currentFile = null;
// The PDF viewer window, while it holds the preview (else null; see "viewer
// window" below).
let viewerWindow = null;

// ---------------------------------------------------------------- talking to the server
//
// One WebSocket to the server (its protocol is described in server.py). The
// whole text goes once, when the connection opens; after that every edit is
// sent at once as what changed, in UTF-8 byte offsets as nutex counts them,
// numbered; nutex abandons a build that a newer edit has made stale. While a build runs, each page on
// screen that it changed arrives and is shown at once: as a glyph page, drawn
// here from cached font outlines (glyphs.js), or as a one-page PDF for a page
// with graphics; the build's result then brings the whole PDF.

// A dropped connection is tried again after this long.
const RECONNECT_DELAY_MS = 1000;
// The server closes a page with this code when another tab connects.
const CLOSE_REPLACED = 4000;
// nutex sends early pages for at most this many pages on screen.
const MAX_VIEW_PAGES = 32;

// The open connection; null while connecting or disconnected.
let socket = null;
let lastSentSeq = 0;
// A position of the editor's text whose UTF-8 byte offset is known, so that
// the offset of an edit near it is counted from there rather than from the
// start of a long document: { pos (UTF-16), bytes }.
let byteAnchor = { pos: 0, bytes: 0 };
// The pages on screen as last sent ("3-5" or "none"); null after connecting.
let sentView = null;

function connect() {
  const ws = new WebSocket(`ws://${location.host}/ws`);
  ws.binaryType = "arraybuffer";
  ws.addEventListener("open", () => {
    socket = ws;
    sentView = null;
    // The server sends the fonts of its nutex process again.
    resetGlyphState();
    sendView();
    // Builds the text as it is now: it may have been edited while the
    // connection was down, or the server may have restarted.
    sentCursor = null;
    sendSource();
    sendCursor();
  });
  ws.addEventListener("message", (event) => {
    onServerMessage(event.data);
  });
  ws.addEventListener("close", (event) => {
    if (socket === ws) {
      socket = null;
    }
    if (event.code === CLOSE_REPLACED) {
      showProblem("This document is open in another tab; reload this one to edit here");
      return;
    }
    showProblem("server unreachable: trying again");
    setTimeout(connect, RECONNECT_DELAY_MS);
  });
}

function onEdit(update) {
  // An error found while typing is usually only a half-typed command, so the
  // error badge waits until typing pauses; each keystroke restarts the wait.
  cancelErrorReveal();
  sendChanges(update.startState.doc, update.changes);
}

function sendSource() {
  if (socket === null || currentFile === null) {
    return;
  }
  lastSentSeq += 1;
  byteAnchor = { pos: 0, bytes: 0 };
  socket.send(JSON.stringify({
    type: "source", seq: lastSentSeq, file: currentFile, source: editor.state.doc.toString(),
  }));
}

// Sends a change of the text (a CodeMirror ChangeSet over oldDoc) as byte
// edits. They go highest first, so each offset, counted in oldDoc, is still
// right when the edits before it have been applied.
function sendChanges(oldDoc, changes) {
  if (socket === null || currentFile === null) {
    // The whole text is sent when the connection opens.
    return;
  }
  const ascending = [];
  changes.iterChanges((fromA, toA, fromB, toB, inserted) => {
    ascending.push({
      newPos: fromB,
      offset: byteOffsetAt(oldDoc, fromA),
      delete: utf8Length(oldDoc, fromA, toA),
      insert: inserted.toString(),
    });
  });
  if (ascending.length === 0) {
    return;
  }
  // The lowest change starts at the same place in the old and new text.
  byteAnchor = { pos: ascending[0].newPos, bytes: ascending[0].offset };
  const wire = [];
  for (let i = ascending.length - 1; i >= 0; i--) {
    wire.push({ offset: ascending[i].offset, delete: ascending[i].delete, insert: ascending[i].insert });
  }
  lastSentSeq += 1;
  socket.send(JSON.stringify({ type: "edit", seq: lastSentSeq, file: currentFile, changes: wire }));
}

// The cursor as last sent ("file:line:col"), so a move within it is not sent
// again; null after connecting.
let sentCursor = null;

// Tells the server where the cursor is, as a line and a UTF-8 byte column, so
// nutex can say where that is on the pages (cursor sync).
function sendCursor() {
  if (socket === null || currentFile === null) {
    return;
  }
  const state = editor.state;
  const head = state.selection.main.head;
  const line = state.doc.lineAt(head);
  const col = utf8Length(state.doc, line.from, head);
  const key = `${currentFile}:${line.number}:${col}`;
  if (key === sentCursor) {
    return;
  }
  sentCursor = key;
  socket.send(JSON.stringify({ type: "cursor", file: currentFile, line: line.number, col: col }));
}

// The UTF-16 position in `text` (a line) of its UTF-8 byte `bytes`; a byte
// inside a character gives that character.
function utf16Column(text, bytes) {
  let counted = 0;
  for (let i = 0; i < text.length; i++) {
    if (counted >= bytes) {
      return i;
    }
    const code = text.charCodeAt(i);
    if (code < 0x80) {
      counted += 1;
    } else if (code < 0x800) {
      counted += 2;
    } else if (code >= 0xd800 && code <= 0xdbff && i + 1 < text.length) {
      counted += 4;
      i += 1;
    } else {
      counted += 3;
    }
  }
  return text.length;
}

function byteOffsetAt(doc, pos) {
  if (pos >= byteAnchor.pos) {
    return byteAnchor.bytes + utf8Length(doc, byteAnchor.pos, pos);
  }
  return byteAnchor.bytes - utf8Length(doc, pos, byteAnchor.pos);
}

// The UTF-8 length of doc's text from `from` to `to` (UTF-16 positions).
const NON_ASCII = /[^\x00-\x7f]/;
function utf8Length(doc, from, to) {
  let bytes = 0;
  const iter = doc.iterRange(from, to);
  while (!iter.next().done) {
    const chunk = iter.value;
    if (!NON_ASCII.test(chunk)) {
      bytes += chunk.length;
      continue;
    }
    for (let i = 0; i < chunk.length; i++) {
      const code = chunk.charCodeAt(i);
      if (code < 0x80) {
        bytes += 1;
      } else if (code < 0x800) {
        bytes += 2;
      } else if (code >= 0xd800 && code <= 0xdbff && i + 1 < chunk.length
                 && chunk.charCodeAt(i + 1) >= 0xdc00 && chunk.charCodeAt(i + 1) <= 0xdfff) {
        // A surrogate pair: one character of four bytes.
        bytes += 4;
        i += 1;
      } else {
        // Other BMP characters, and a lone surrogate (the server encodes it
        // in three bytes too).
        bytes += 3;
      }
    }
  }
  return bytes;
}

// Tells the server which pages are on screen, so nutex sends those early.
function sendView() {
  if (socket === null) {
    return;
  }
  let first = null;
  let last = null;
  for (const pageNumber of visiblePages) {
    if (pageNumber > slots.length) {
      continue;
    }
    if (first === null || pageNumber < first) {
      first = pageNumber;
    }
    if (last === null || pageNumber > last) {
      last = pageNumber;
    }
  }
  let key = "none";
  if (first !== null) {
    if (last - first + 1 > MAX_VIEW_PAGES) {
      last = first + MAX_VIEW_PAGES - 1;
    }
    key = `${first}-${last}`;
  }
  if (key === sentView) {
    return;
  }
  sentView = key;
  socket.send(JSON.stringify({ type: "view", first: first, last: last }));
}

// A binary message: a 4-byte big-endian length, that much JSON, then a PDF
// or nothing.
function onServerMessage(data) {
  if (!(data instanceof ArrayBuffer) || data.byteLength < 4) {
    showProblem("unexpected message from the server");
    return;
  }
  const metaLength = new DataView(data).getUint32(0);
  if (4 + metaLength > data.byteLength) {
    showProblem("truncated message from the server");
    return;
  }
  let meta;
  try {
    meta = JSON.parse(new TextDecoder().decode(new Uint8Array(data, 4, metaLength)));
  } catch (err) {
    showProblem(`unreadable message from the server: ${err.message}`);
    return;
  }
  const payload = new Uint8Array(data, 4 + metaLength);
  if (meta.type === "page") {
    onPage(meta, payload);
  } else if (meta.type === "glyphs") {
    onPage(meta, payload);
  } else if (meta.type === "font") {
    onFont(meta, payload);
  } else if (meta.type === "fonts-reset") {
    resetGlyphState();
    scheduleVisiblePages();
  } else if (meta.type === "done") {
    onDone(meta, payload);
  } else if (meta.type === "sync") {
    onSync(meta);
  } else if (meta.type === "pick-done") {
    onPickDone();
  } else if (meta.type === "reload") {
    // Another folder or main file: everything on this page belongs to the old one.
    location.reload();
  } else if (meta.type === "fetch") {
    onFetch(meta);
  } else if (meta.type === "error") {
    showProblem(`nutex: ${meta.message}`);
  } else {
    showProblem(`unknown message from the server: ${meta.type}`);
  }
}

// One page of the PDF being built, ready before the build ends: a glyph page
// (meta.type "glyphs") or a one-page PDF ("page"). For one page, the later
// message wins, whichever its kind.
function onPage(meta, payload) {
  if (!Number.isInteger(meta.page) || !Number.isInteger(meta.seq) || meta.page < 1) {
    showProblem("bad page message from the server");
    return;
  }
  noteSentPage(meta.seq, meta.page);
  if (meta.page > slots.length) {
    // Not a page of the PDF on screen; the whole PDF brings it.
    return;
  }
  fileCount += 1;
  if (meta.type === "glyphs") {
    let page;
    try {
      page = decodePage(payload.slice().buffer);
    } catch (err) {
      // The whole PDF at the end of the build shows the page instead.
      showProblem(`unreadable glyph page ${meta.page}: ${err.message}`);
      return;
    }
    pageFiles.set(meta.page, { id: fileCount, seq: meta.seq, kind: "glyphs", page: page, sameAs: null });
  } else {
    pageFiles.set(meta.page, { id: fileCount, seq: meta.seq, kind: "pdf", bytes: payload.slice(), sameAs: null });
  }
  scheduleVisiblePages();
}

// Records that edit seq's build sent this page: that page changed, even if it
// was not kept (off the end of the PDF on screen).
function noteSentPage(seq, pageNumber) {
  let pages = sentPages.get(seq);
  if (pages === undefined) {
    pages = new Set();
    sentPages.set(seq, pages);
  }
  pages.add(pageNumber);
}

// A font for glyph pages, sent before the first page that uses it.
function onFont(meta, payload) {
  if (!Number.isInteger(meta.id)) {
    showProblem("bad font message from the server");
    return;
  }
  try {
    glyphFonts.add(meta.id, payload.slice().buffer);
  } catch (err) {
    // Pages in this font cannot be drawn here; each says so when it comes,
    // and the whole PDF shows them.
    showProblem(`unreadable font ${meta.id}: ${err.message}`);
  }
}

// Forgets the fonts and every glyph page drawn with them: a new nutex
// process (or server) numbers its fonts from 1 again.
function resetGlyphState() {
  glyphFonts.clear();
  for (const [pageNumber, file] of [...pageFiles]) {
    if (file.kind === "glyphs") {
      pageFiles.delete(pageNumber);
    }
  }
  for (const slot of slots) {
    // The pixels stay; the next glyph page is drawn whole.
    slot.glyphs = null;
  }
}

function onDone(meta, payload) {
  if (meta.outcome === "superseded") {
    // A newer edit's build is on its way. Pages this one sent stay on
    // screen until a build ends and says whether they still hold.
    return;
  }
  if (meta.outcome === "timeout") {
    showProblems([{
      message: "Build stopped after 5 s: the document loops forever",
      context: "pdfLaTeX would loop on it too. The preview shows the last good build;\n"
        + "it updates again with the next edit that ends.",
      line: null,
    }]);
  } else if (meta.outcome === "fetching") {
    showProblems([{
      message: "Still downloading TeX Live packages: building again",
      context: "The first build of a document fetches the packages it uses into NuTeX's cache.",
      file: null,
      line: null,
    }]);
  } else {
    updateErrors(meta.status, meta.diags, meta.seq);
  }

  // The page files of this build show their pages as the PDF now has them
  // only if nutex said so (keep=1); any others are replaced from the PDF.
  // unchanged: the pages on screen this build left as they were, which need
  // not be drawn again from the new PDF.
  // The pages any build up to this one sent changed (also those of builds
  // abandoned on the way), whether or not they were kept.
  const sent = new Set();
  for (const [seq, pages] of [...sentPages]) {
    if (seq <= meta.seq) {
      for (const pageNumber of pages) {
        sent.add(pageNumber);
      }
      sentPages.delete(seq);
    }
  }
  let unchanged = null;
  if (Array.isArray(meta.unchanged) && meta.unchanged.length === 2
      && Number.isInteger(meta.unchanged[0]) && Number.isInteger(meta.unchanged[1])) {
    unchanged = { first: meta.unchanged[0], last: meta.unchanged[1], sent: sent };
  }
  let covers = meta.seq;
  if (Number.isInteger(meta.covers) && meta.covers <= meta.seq) {
    covers = meta.covers;
  }
  const settle = { seq: meta.seq, covers: covers, keep: meta.keep === 1, unchanged: unchanged };
  if (meta.pdf === "none") {
    // No PDF on disk (NuTeX writes a blank page for an empty body, so this
    // is a PDF removed by hand).
    showNoPages();
    return;
  }
  if (meta.pdf === "new") {
    renderPdf(payload.slice(), settle);
    return;
  }
  // "same": the PDF on screen is still the one on disk.
  settlePageFiles(settle);
  scheduleVisiblePages();
}

// The build waits for packages of TeX Live to be downloaded (first use only).
function onFetch(meta) {
  if (!Number.isInteger(meta.bytes) || typeof meta.packages !== "string") {
    showProblem("bad fetch message from the server");
    return;
  }
  const megabytes = (meta.bytes / (1024 * 1024)).toFixed(1);
  showProblems([{
    message: `Downloading TeX Live packages (${megabytes} MB): ${meta.packages}`,
    context: "",
    file: null,
    line: null,
  }]);
}

// The PDF on disk, for a page that has none yet.
async function loadExistingPdf() {
  let response;
  try {
    response = await fetch("/api/pdf");
  } catch (err) {
    showProblem(`could not fetch the PDF: ${err.message}`);
    return;
  }
  if (response.status === 404) {
    // Not built yet, or no pages: the first build brings it.
    showBlankPage();
    return;
  }
  if (!response.ok) {
    showProblem(`could not fetch the PDF: HTTP ${response.status}`);
    return;
  }
  const bytes = new Uint8Array(await response.arrayBuffer());
  renderPdf(bytes, null);
}

// How long typing must pause before a failed build's errors are shown.
const ERROR_REVEAL_DELAY_MS = 1000;
// At most this many errors are listed (TeX stops after 100 anyway).
const MAX_PROBLEMS = 20;
let errorRevealTimer = null;

function cancelErrorReveal() {
  if (errorRevealTimer !== null) {
    clearTimeout(errorRevealTimer);
    errorRevealTimer = null;
  }
}

// diags: the build's diagnostics from nutex, or null when it wrote no
// transcript (the errors shown stay).
function updateErrors(buildStatus, diags, seq) {
  if (!Array.isArray(diags)) {
    return;
  }
  const problems = problemsFrom(buildStatus, diags);
  if (problems.length === 0) {
    // A clean build clears the errors at once.
    cancelErrorReveal();
    hideProblems();
    return;
  }
  if (seq !== lastSentSeq) {
    // A newer edit was sent; its build decides what is shown.
    return;
  }
  cancelErrorReveal();
  errorRevealTimer = setTimeout(() => {
    errorRevealTimer = null;
    showProblems(problems);
  }, ERROR_REVEAL_DELAY_MS);
}

// The errors among nutex's diagnostics (warnings and bad boxes are not
// shown): the message's first line, the rest (TeX's context lines), and the
// file of the project and its line (both null when it names none, or a file
// outside the project).
function problemsFrom(buildStatus, diags) {
  const kept = [];
  for (const diag of diags) {
    if (diag === null || typeof diag !== "object" || diag.kind !== "error" || typeof diag.msg !== "string") {
      continue;
    }
    // "Emergency stop" and "==> Fatal error occurred" only repeat that an
    // earlier error ended the run.
    if (diag.msg.startsWith("Emergency stop") || diag.msg.startsWith("==> Fatal error")) {
      continue;
    }
    if (kept.length === MAX_PROBLEMS) {
      break;
    }
    const newline = diag.msg.indexOf("\n");
    let message = diag.msg;
    let context = "";
    if (newline >= 0) {
      message = diag.msg.slice(0, newline);
      context = diag.msg.slice(newline + 1);
    }
    let file = null;
    let line = null;
    const inProject = typeof diag.file === "string" && diag.file !== "" && !diag.file.startsWith("/");
    if (inProject && Number.isInteger(diag.line) && diag.line > 0) {
      file = diag.file;
      line = diag.line;
    }
    kept.push({ message: message, context: context, file: file, line: line });
  }
  if (kept.length === 0 && buildStatus !== 0) {
    return [{ message: "The build failed", context: "nutex reported no error to show", file: null, line: null }];
  }
  return kept;
}

// Shows the error badge (the list stays closed until it is clicked) and marks
// the error lines in the editor.
// The errors shown, so their lines are marked again in a file opened later.
let shownProblems = [];

// "line 4" in the file the editor shows, "chapters/one.tex:4" in another.
function whereText(problem) {
  if (problem.file === currentFile) {
    return `line ${problem.line}`;
  }
  return `${problem.file}:${problem.line}`;
}

function showProblems(problems) {
  cancelErrorReveal();
  shownProblems = problems;
  const first = problems[0];
  let badgeText = first.message;
  if (first.line !== null) {
    badgeText = `${badgeText} · ${whereText(first)}`;
  }
  if (problems.length > 1) {
    badgeText = `${badgeText} (+${problems.length - 1})`;
  }
  problemBadgeEl.textContent = badgeText;
  problemBadgeEl.title = "Show the errors";

  problemListEl.replaceChildren();
  for (const problem of problems) {
    const item = document.createElement("li");
    const button = document.createElement("button");
    button.type = "button";
    const head = document.createElement("span");
    head.className = "problem-head";
    if (problem.line !== null) {
      head.textContent = `${whereText(problem)}  ${problem.message}`;
      button.addEventListener("click", () => {
        jumpTo(problem.file, problem.line);
      });
    } else {
      head.textContent = problem.message;
      button.disabled = true;
    }
    button.appendChild(head);
    if (problem.context !== "") {
      const context = document.createElement("pre");
      context.textContent = problem.context;
      button.appendChild(context);
    }
    item.appendChild(button);
    problemListEl.appendChild(item);
  }

  markProblemLines();
  problemsEl.hidden = false;
}

// Marks the lines of the file the editor shows that the errors point at.
function markProblemLines() {
  const lines = [];
  for (const problem of shownProblems) {
    if (problem.line !== null && problem.file === currentFile) {
      lines.push(problem.line);
    }
  }
  markErrorLines(lines);
}

function hideProblems() {
  cancelErrorReveal();
  problemsEl.hidden = true;
  problemListEl.hidden = true;
  problemListEl.replaceChildren();
  shownProblems = [];
  markErrorLines([]);
}

problemBadgeEl.addEventListener("click", () => {
  problemListEl.hidden = !problemListEl.hidden;
});

document.addEventListener("keydown", (event) => {
  if (event.key === "Escape" && !problemListEl.hidden) {
    problemListEl.hidden = true;
  }
});

// Puts the cursor on a line (and byte column, or the line's start when null)
// of a project file, opening the file first if the editor shows another.
async function jumpTo(file, lineNumber, byteCol = null) {
  problemListEl.hidden = true;
  if (file !== currentFile) {
    const opened = await openFile(file);
    if (!opened) {
      return;
    }
  }
  const doc = editor.state.doc;
  if (lineNumber < 1 || lineNumber > doc.lines) {
    return;
  }
  const line = doc.line(lineNumber);
  let pos = line.from;
  if (byteCol !== null) {
    pos = line.from + utf16Column(line.text, byteCol);
  }
  editor.dispatch({ selection: { anchor: pos }, scrollIntoView: true });
  editor.focus();
}

// ---------------------------------------------------------------- rendering
//
// Each page has a slot: an element holding the canvas on screen, and a spare
// canvas of the same size. A page is drawn into its spare, which is then
// swapped in, so a page is never blank while it redraws and no canvas is
// allocated per keystroke. Only the pages on screen are drawn; a page off
// screen keeps its old pixels until it scrolls into view.
//
// A slot shows either its page of the whole PDF or, while a build is still
// settling, the one-page PDF nutex sent for it early (pageFiles). Each slot
// records what it shows; when that differs from what it should show, or the
// pages changed size, it is drawn again.

// Space around each page, in CSS pixels (matches the padding in style.css).
const PAGE_GAP_PX = 16;
// A page is drawn when it is this close to the visible part of the pane.
const PRELOAD_MARGIN_PX = 200;
// Height over width of a page not drawn yet: A4, the paper TeX Live's
// pdfTeX gives a PDF unless the document sets another.
const DEFAULT_PAGE_ASPECT = 297 / 210;
// A canvas larger than this is drawn at a lower resolution and stretched:
// browsers refuse or slow down on very large canvases when zoomed far in.
const MAX_CANVAS_PIXELS = 32 * 1024 * 1024;

// ---------------------------------------------------------------- zoom state
//
// The code and the PDF zoom separately: Ctrl+wheel (or a pinch), Ctrl+= /
// Ctrl+- / Ctrl+0 zoom the pane under the pointer. Both are remembered in this
// browser.

const CODE_FONT_DEFAULT_PX = 15;
const CODE_FONT_MIN_PX = 8;
const CODE_FONT_MAX_PX = 40;
// The PDF zoom multiplies the width that fits the pane.
const PDF_ZOOM_DEFAULT = 1;
const PDF_ZOOM_MIN = 0.25;
const PDF_ZOOM_MAX = 4;
// One key press zooms by this factor.
const ZOOM_KEY_STEP = 1.1;
// A wheel turn of one pixel zooms by exp(this); one mouse notch is about 100 px.
const ZOOM_WHEEL_RATE_PER_PX = 0.0015;
const CODE_FONT_STORAGE_KEY = "live-latex.codeFont_px";
const PDF_ZOOM_STORAGE_KEY = "live-latex.pdfZoom";

let codeFont_px = readStoredNumber(CODE_FONT_STORAGE_KEY, CODE_FONT_MIN_PX, CODE_FONT_MAX_PX, CODE_FONT_DEFAULT_PX);
let pdfZoom = readStoredNumber(PDF_ZOOM_STORAGE_KEY, PDF_ZOOM_MIN, PDF_ZOOM_MAX, PDF_ZOOM_DEFAULT);

// Browser storage can be missing or blocked (private windows); zoom then
// starts at its default and is not remembered.
function readStoredNumber(key, min, max, fallback) {
  let text = null;
  try {
    text = window.localStorage.getItem(key);
  } catch (err) {
    return fallback;
  }
  if (text === null) {
    return fallback;
  }
  const value = Number(text);
  if (!Number.isFinite(value) || value < min || value > max) {
    return fallback;
  }
  return value;
}

function storeNumber(key, value) {
  try {
    window.localStorage.setItem(key, String(value));
  } catch (err) {
    // Not remembered across reloads; the zoom itself still applies.
  }
}

function clamp(value, min, max) {
  if (value < min) {
    return min;
  }
  if (value > max) {
    return max;
  }
  return value;
}

// The whole PDF: { loadingTask, pdf, loadSeq }; pdf.js 6 frees a document
// through its loading task. null when there is none (not built yet, or no
// pages).
let current = null;
// Increases with every new whole PDF, and with every new page size (zoom or
// pane width): a slot drawn for an older one is stale.
let docGeneration = 0;
let layoutGeneration = 0;
// Increases with every PDF handed to renderPdf, so a slow parse of an older
// PDF cannot replace a newer one.
let loadSeq = 0;
// Pages nutex sent before its build ended: page number -> { id, seq, kind,
// page or bytes, sameAs }, id numbering every file received, seq the edit
// whose build sent it, kind "glyphs" (page: the decoded glyph page) or "pdf"
// (bytes: a one-page PDF). Shown instead of the whole PDF's page until a
// build ends (settlePageFiles). sameAs is the docGeneration whose page it is
// identical to, once its build has said so; null until then.
const pageFiles = new Map();
let fileCount = 0;
// Edit seq -> the pages its build sent so far (until its result comes).
const sentPages = new Map();
// The fonts of the server's nutex process, for glyph pages.
const glyphFonts = new FontCache();
// slots[pageNumber - 1] = { el, shown, spare, aspect, shows, drawnLayout,
// glyphs, size_pt }, size_pt being the page's { w, h } in points once drawn,
// and shows being what the canvas holds: { kind: "doc", generation } or
// { kind: "file", id }, or null before the first draw. glyphs is
// { page, pxPerSp } when the shown canvas holds a glyph page as drawPage left
// it (the next one is drawn over it, only where lines differ), else null.
const slots = [];
const visiblePages = new Set();
// Page numbers waiting to be drawn, one at a time.
let drawQueue = [];
let drawing = false;
// The draw in progress: { pageNumber, want, layout, task }, task being set
// once pdf.js has started painting.
let currentDraw = null;

// Made by the window that holds the preview (the viewer window may).
let visibilityObserver = makeVisibilityObserver(window);

function makeVisibilityObserver(view) {
  return new view.IntersectionObserver(onVisibilityChange, {
    root: pagesEl,
    rootMargin: `${PRELOAD_MARGIN_PX}px 0px`,
  });
}

// settle is null, or { seq, keep } of the build that wrote this PDF.
async function renderPdf(pdfBytes, settle) {
  loadSeq += 1;
  const seq = loadSeq;
  // enableHWA lets the browser draw the canvas on the GPU: without it pdf.js
  // asks for a canvas kept in main memory, which is drawn on the CPU.
  // ownerDocument: pdf.js registers the PDF's fonts with that document, and
  // a canvas only sees its own document's fonts (the preview may be in the
  // viewer window).
  const loadingTask = pdfjsLib.getDocument({
    data: pdfBytes,
    worker: pdfWorker,
    enableHWA: true,
    ownerDocument: pagesEl.ownerDocument,
  });
  let pdf;
  try {
    pdf = await loadingTask.promise;
  } catch (err) {
    showProblem(`could not read the PDF: ${err.message}`);
    loadingTask.destroy();
    return;
  }
  if (seq !== loadSeq) {
    loadingTask.destroy();
    return;
  }

  const previous = current;
  current = { loadingTask: loadingTask, pdf: pdf, loadSeq: seq };
  docGeneration += 1;
  if (settle !== null && settle.unchanged !== null && previous !== null && previous.loadSeq === seq - 1) {
    // The PDF on screen is the one the server compared with (none came in
    // between): the pages it did not send are as they were.
    keepUnchangedPages(settle.unchanged, Math.min(slots.length, pdf.numPages));
  }
  for (const [pageNumber, file] of [...pageFiles]) {
    if (file.sameAs !== null) {
      // Identical to the previous PDF, which this one replaces.
      pageFiles.delete(pageNumber);
    }
  }
  if (previous !== null) {
    previous.loadingTask.destroy();
  }
  setSlotCount(pdf.numPages);
  if (settle !== null) {
    settlePageFiles(settle);
  }
  scheduleVisiblePages();
}

// A slot showing the previous PDF's page, which this build left unchanged,
// now counts as showing the new PDF's page: it is not drawn again.
function keepUnchangedPages(unchanged, pageCount) {
  const last = Math.min(unchanged.last, pageCount);
  for (let pageNumber = unchanged.first; pageNumber <= last; pageNumber++) {
    if (unchanged.sent.has(pageNumber)) {
      continue;
    }
    const slot = slots[pageNumber - 1];
    if (slot.shows !== null && slot.shows.kind === "doc" && slot.shows.generation === docGeneration - 1) {
      slot.shows = { kind: "doc", generation: docGeneration };
    }
  }
}

// A build has ended and `current` is the PDF on disk. A page file that this
// build, or a build it covers (one discarded just before it), sent with
// keep=1 shows exactly what the PDF has, so it is not drawn again from the
// PDF: a slot already showing it now counts as showing the PDF, and one still
// drawing it finishes and then counts so (finishFileDraw). Every other page
// file of this build or an older one is dropped, and its slot is drawn from
// the PDF. Page files of newer builds stay.
function settlePageFiles(settle) {
  for (const [pageNumber, file] of [...pageFiles]) {
    if (file.seq > settle.seq) {
      continue;
    }
    const covered = file.seq >= settle.covers;
    const matches = settle.keep && covered && current !== null && pageNumber <= slots.length;
    if (!matches) {
      pageFiles.delete(pageNumber);
      continue;
    }
    file.sameAs = docGeneration;
    finishFileDraw(pageNumber);
  }
}

// A slot showing a page file that is identical to the PDF's page now counts
// as showing the PDF, and the page file is no longer needed.
function finishFileDraw(pageNumber) {
  const file = pageFiles.get(pageNumber);
  if (file === undefined || file.sameAs === null) {
    return;
  }
  if (file.sameAs !== docGeneration) {
    // A newer PDF came since: the page is drawn from it.
    pageFiles.delete(pageNumber);
    return;
  }
  const slot = slots[pageNumber - 1];
  if (slot.shows !== null && slot.shows.kind === "file" && slot.shows.id === file.id) {
    slot.shows = { kind: "doc", generation: docGeneration };
    pageFiles.delete(pageNumber);
  }
}

// Empties the preview: the document has no pages.
function showNoPages() {
  // Also discards a PDF still being parsed.
  loadSeq += 1;
  if (current !== null) {
    current.loadingTask.destroy();
    current = null;
  }
  docGeneration += 1;
  pageFiles.clear();
  setSlotCount(0);
  cancelStaleDraw();
  showBlankPage();
}

// A document with no pages has no PDF (pdfTeX writes none), and a folder not
// built yet has none either: one blank page stands in until there are pages.
// It is not a slot: nothing is drawn on it.
const blankPageEl = document.createElement("div");
// The shape of the last page drawn (height / width), which a blank page takes.
let lastPageAspect = DEFAULT_PAGE_ASPECT;
blankPageEl.className = "page";

function showBlankPage() {
  sizeBlankPage();
  if (blankPageEl.parentNode !== pagesEl) {
    pagesEl.appendChild(blankPageEl);
  }
}

function hideBlankPage() {
  blankPageEl.remove();
}

function sizeBlankPage() {
  const width_px = pageCssWidth_px();
  blankPageEl.style.width = `${width_px}px`;
  blankPageEl.style.height = `${Math.floor(width_px * lastPageAspect)}px`;
}

// What slot pageNumber should show now, or null if nothing.
function wantedFor(pageNumber) {
  if (pageNumber > slots.length) {
    return null;
  }
  const file = pageFiles.get(pageNumber);
  if (file !== undefined && (file.sameAs === null || file.sameAs === docGeneration)) {
    return { kind: "file", id: file.id };
  }
  if (current !== null) {
    return { kind: "doc", generation: docGeneration };
  }
  return null;
}

function sameContent(a, b) {
  if (a === null || b === null) {
    return false;
  }
  if (a.kind !== b.kind) {
    return false;
  }
  if (a.kind === "file") {
    return a.id === b.id;
  }
  return a.generation === b.generation;
}

function needsDraw(pageNumber) {
  const want = wantedFor(pageNumber);
  if (want === null) {
    return false;
  }
  const slot = slots[pageNumber - 1];
  return !sameContent(slot.shows, want) || slot.drawnLayout !== layoutGeneration;
}

// The width every page is drawn at: the pane's width times the PDF zoom.
function pageCssWidth_px() {
  let fitWidth_px = pagesEl.clientWidth - 2 * PAGE_GAP_PX;
  if (fitWidth_px < 50) {
    fitWidth_px = 50;
  }
  return Math.floor(fitWidth_px * pdfZoom);
}

// Gives every page its size at the current width at once, stretching the
// pixels it has, so the layout and scroll position are right before the pages
// in view are drawn again.
function applyPageSizes() {
  sizeBlankPage();
  const width_px = pageCssWidth_px();
  for (const slot of slots) {
    const height_px = Math.floor(width_px * slot.aspect);
    slot.el.style.width = `${width_px}px`;
    slot.el.style.height = `${height_px}px`;
    slot.shown.style.width = `${width_px}px`;
    slot.shown.style.height = `${height_px}px`;
  }
}

// Draws the pages again at a new size (resize or zoom).
function redrawAll() {
  applyPageSizes();
  layoutGeneration += 1;
  scheduleVisiblePages();
}

function setSlotCount(numPages) {
  if (numPages > 0) {
    hideBlankPage();
  }
  // Made in the document that holds the preview (it may be the viewer
  // window's): a canvas sees only its own document's fonts.
  const doc = pagesEl.ownerDocument;
  while (slots.length < numPages) {
    const el = doc.createElement("div");
    el.className = "page";
    el.dataset.page = String(slots.length + 1);
    // Until it is drawn, a new page takes the shape of the page before it.
    let aspect = DEFAULT_PAGE_ASPECT;
    if (slots.length > 0) {
      aspect = slots[slots.length - 1].aspect;
    }
    const width_px = pageCssWidth_px();
    const height_px = Math.floor(width_px * aspect);
    el.style.width = `${width_px}px`;
    el.style.height = `${height_px}px`;
    const shown = doc.createElement("canvas");
    el.appendChild(shown);
    pagesEl.appendChild(el);
    slots.push({
      el: el,
      shown: shown,
      spare: doc.createElement("canvas"),
      aspect: aspect,
      shows: null,
      drawnLayout: -1,
      glyphs: null,
      size_pt: null,
    });
    visibilityObserver.observe(el);
  }
  while (slots.length > numPages) {
    const slot = slots.pop();
    visibilityObserver.unobserve(slot.el);
    visiblePages.delete(slots.length + 1);
    pageFiles.delete(slots.length + 1);
    slot.el.remove();
  }
  sendView();
}

function onVisibilityChange(entries) {
  for (const entry of entries) {
    const pageNumber = Number(entry.target.dataset.page);
    if (entry.isIntersecting) {
      visiblePages.add(pageNumber);
    } else {
      visiblePages.delete(pageNumber);
    }
  }
  sendView();
  scheduleVisiblePages();
}

// Queues every page on screen that needs drawing, page files first: they are
// the newest text.
function scheduleVisiblePages() {
  cancelStaleDraw();
  const pageNumbers = [...visiblePages].sort((a, b) => a - b);
  const fileFirst = [];
  const docAfter = [];
  for (const pageNumber of pageNumbers) {
    if (!needsDraw(pageNumber)) {
      continue;
    }
    if (wantedFor(pageNumber).kind === "file") {
      fileFirst.push(pageNumber);
    } else {
      docAfter.push(pageNumber);
    }
  }
  drawQueue = fileFirst.concat(docAfter);
  drawPages();
}

// Stops the draw in progress if what it draws is no longer wanted.
function cancelStaleDraw() {
  if (currentDraw === null || currentDraw.task === null) {
    return;
  }
  if (stillWanted(currentDraw)) {
    return;
  }
  currentDraw.task.cancel();
}

function stillWanted(draw) {
  if (draw.layout !== layoutGeneration) {
    return false;
  }
  return sameContent(wantedFor(draw.pageNumber), draw.want);
}

async function drawPages() {
  if (drawing) {
    return;
  }
  drawing = true;
  while (drawQueue.length > 0) {
    const pageNumber = drawQueue.shift();
    if (!needsDraw(pageNumber)) {
      continue;
    }
    await drawSlot(pageNumber);
  }
  drawing = false;
}

// Draws what slot pageNumber should show: a glyph page at once on the canvas
// shown, or a PDF page with pdf.js into the spare canvas, swapped in unless
// what the slot should show changed in the meantime.
async function drawSlot(pageNumber) {
  const draw = { pageNumber: pageNumber, want: wantedFor(pageNumber), layout: layoutGeneration, task: null };
  if (draw.want.kind === "file" && pageFiles.get(pageNumber).kind === "glyphs") {
    drawGlyphSlot(pageNumber, draw);
    return;
  }
  currentDraw = draw;
  let fileTask = null;
  try {
    let page;
    if (draw.want.kind === "file") {
      fileTask = pdfjsLib.getDocument({
        data: pageFiles.get(pageNumber).bytes.slice(),
        worker: pdfWorker,
        enableHWA: true,
        ownerDocument: pagesEl.ownerDocument,
      });
      const filePdf = await fileTask.promise;
      page = await filePdf.getPage(1);
    } else {
      page = await current.pdf.getPage(pageNumber);
    }
    if (!stillWanted(draw)) {
      return;
    }
    const drawn = await paintPage(slots[pageNumber - 1], page, draw);
    if (drawn) {
      const slot = slots[pageNumber - 1];
      slot.shows = draw.want;
      slot.drawnLayout = draw.layout;
      finishFileDraw(pageNumber);
    }
  } catch (err) {
    if (err instanceof pdfjsLib.RenderingCancelledException || !stillWanted(draw)) {
      // Cancelled, or its PDF was replaced while it was read: not an error.
      return;
    }
    showProblem(`could not draw page ${pageNumber}: ${err.message}`);
  } finally {
    if (fileTask !== null) {
      fileTask.destroy();
    }
    if (currentDraw === draw) {
      currentDraw = null;
    }
  }
}

// A glyph page is drawn on the canvas on screen, in one go (no await), so the
// browser never shows it half drawn; over the glyph page it holds, only the
// lines that differ are drawn again.
function drawGlyphSlot(pageNumber, draw) {
  const slot = slots[pageNumber - 1];
  const file = pageFiles.get(pageNumber);
  const page = file.page;
  const geometry = pageGeometry(page.width_sp / SP_PER_BP, page.height_sp / SP_PER_BP);
  const pxPerSp = geometry.pxPerBp / SP_PER_BP;
  const canvas = slot.shown;
  let previous = slot.glyphs;
  if (sizeCanvas(canvas, geometry)) {
    // Resizing cleared it.
    previous = null;
    slot.shows = null;
  }
  const result = drawPage(canvas, page, glyphFonts, pxPerSp, previous);
  if (result.error !== undefined) {
    // The whole PDF shows the page instead.
    showProblem(`could not draw glyph page ${pageNumber}: ${result.error}`);
    pageFiles.delete(pageNumber);
    slot.glyphs = null;
    slot.shows = null;
    scheduleVisiblePages();
    return;
  }
  slot.glyphs = { page: page, pxPerSp: pxPerSp };
  slot.shows = draw.want;
  slot.drawnLayout = draw.layout;
  slot.el.style.width = `${geometry.cssWidth_px}px`;
  slot.el.style.height = `${geometry.cssHeight_px}px`;
  slot.aspect = geometry.aspect;
  notePageSize(slot, page.width_sp / SP_PER_BP, page.height_sp / SP_PER_BP);
  finishFileDraw(pageNumber);
}

// The sizes a page of width_bp x height_bp is drawn at: on screen (CSS
// pixels) and in the canvas (device pixels, pxPerBp of them per big point).
function pageGeometry(width_bp, height_bp) {
  // The window that holds the preview: the viewer window may be on another
  // screen.
  let view = pagesEl.ownerDocument.defaultView;
  if (view === null) {
    view = window;
  }
  let deviceScale = view.devicePixelRatio;
  if (!(deviceScale > 0)) {
    deviceScale = 1;
  }
  const aspect = height_bp / width_bp;
  const cssWidth_px = pageCssWidth_px();
  const cssHeight_px = Math.floor(cssWidth_px * aspect);
  let pxPerBp = (cssWidth_px / width_bp) * deviceScale;
  const pixels = (width_bp * pxPerBp) * (height_bp * pxPerBp);
  if (pixels > MAX_CANVAS_PIXELS) {
    pxPerBp = pxPerBp * Math.sqrt(MAX_CANVAS_PIXELS / pixels);
  }
  return {
    aspect: aspect,
    cssWidth_px: cssWidth_px,
    cssHeight_px: cssHeight_px,
    pxPerBp: pxPerBp,
    width_px: Math.floor(width_bp * pxPerBp),
    height_px: Math.floor(height_bp * pxPerBp),
  };
}

// Gives a canvas the geometry's sizes; true if that cleared it. Setting a
// canvas's size clears and reallocates it: only when it changes.
function sizeCanvas(canvas, geometry) {
  let cleared = false;
  if (canvas.width !== geometry.width_px) {
    canvas.width = geometry.width_px;
    cleared = true;
  }
  if (canvas.height !== geometry.height_px) {
    canvas.height = geometry.height_px;
    cleared = true;
  }
  canvas.style.width = `${geometry.cssWidth_px}px`;
  canvas.style.height = `${geometry.cssHeight_px}px`;
  return cleared;
}

// Returns true if the page was painted and swapped in.
async function paintPage(slot, page, draw) {
  const unscaled = page.getViewport({ scale: 1 });
  const geometry = pageGeometry(unscaled.width, unscaled.height);
  const viewport = page.getViewport({ scale: geometry.pxPerBp });
  const canvas = slot.spare;
  sizeCanvas(canvas, geometry);

  const task = page.render({ canvas: canvas, viewport: viewport });
  // The worker sends a page's drawing operations in chunks, and pdf.js waits
  // for an animation frame before drawing each one: when the last chunk comes
  // after the first frame, the page is finished a whole frame late. Drawing
  // each chunk as it arrives is never later; the browser shows the canvas at
  // its next refresh either way. pdf.js has no option for this, only this
  // field of its render task (pdf.js is pinned, see PDFJS_BASE).
  const internalTask = task._internalRenderTask;
  if (internalTask === undefined || typeof internalTask._useRequestAnimationFrame !== "boolean") {
    task.cancel();
    showProblem("this pdf.js has no _useRequestAnimationFrame field: update paintPage in app.js");
    return false;
  }
  internalTask._useRequestAnimationFrame = false;
  draw.task = task;
  await task.promise;
  if (!stillWanted(draw)) {
    return false;
  }

  slot.el.replaceChild(canvas, slot.shown);
  slot.spare = slot.shown;
  slot.shown = canvas;
  slot.glyphs = null;
  slot.el.style.width = `${geometry.cssWidth_px}px`;
  slot.el.style.height = `${geometry.cssHeight_px}px`;
  slot.aspect = geometry.aspect;
  notePageSize(slot, unscaled.width, unscaled.height);
  return true;
}

// ---------------------------------------------------------------- status

// A problem of the page itself (server unreachable, unreadable PDF), shown in
// the error badge at once; the next clean build clears it.
function showProblem(message) {
  showProblems([{ message: message, context: "", file: null, line: null }]);
}

// ---------------------------------------------------------------- cursor sync

// Where the editor's cursor is on the pages (engine/tex/sync.c):
// { page, x, y, w, h, caret } in points from the page's top-left corner, y
// down; caret: a thin bar at x (a character), else the box of a whole line
// that made no glyph, which is not drawn. null until nutex first answers.
let syncMarker = null;
const CARET_MIN_HEIGHT_PT = 8;
const syncMarkerEl = document.createElement("div");
syncMarkerEl.className = "sync-marker";
syncMarkerEl.hidden = true;

function onSync(meta) {
  if (meta.for === "click") {
    onClickSync(meta);
    return;
  }
  if (meta.for !== "cursor") {
    showProblem(`unexpected sync answer for ${meta.for}`);
    return;
  }
  if (meta.none === true) {
    // The cursor's line made nothing on a page (yet): the marker stays, dimmed.
    syncMarkerEl.classList.add("dim");
    return;
  }
  const numbers = [meta.x, meta.y, meta.w, meta.h];
  for (const value of numbers) {
    if (!Number.isFinite(value)) {
      showProblem("unreadable cursor sync answer from the server");
      return;
    }
  }
  if (!Number.isInteger(meta.page) || meta.page < 1) {
    showProblem("unreadable cursor sync answer from the server");
    return;
  }
  let next;
  if (Number.isInteger(meta.col)) {
    // The glyph made from byte col: the cursor stands before it when that is
    // the byte asked for, else (a space, or inside a command) after it.
    let x = meta.x;
    if (meta.col < meta.asked_col) {
      x = meta.x + meta.w;
      // Spaces typed after the last glyph make no glyph (TeX makes a run of
      // them one space, and none at a paragraph's end): the caret steps on a
      // space for each, so that it follows the typing.
      x = x + spacesAfterGlyph(meta) * SPACE_ESTIMATE_PT;
    }
    // A caret as tall as a capital at least, whatever the letter: grown
    // upwards from the glyph's bottom.
    let y = meta.y;
    let h = meta.h;
    if (h < CARET_MIN_HEIGHT_PT) {
      y = meta.y + meta.h - CARET_MIN_HEIGHT_PT;
      h = CARET_MIN_HEIGHT_PT;
    }
    next = { page: meta.page, x: x, y: y, w: 0, h: h, caret: true };
  } else {
    next = { page: meta.page, x: meta.x, y: meta.y, w: meta.w, h: meta.h, caret: false };
  }
  let moved = true;
  if (syncMarker !== null) {
    moved = syncMarker.page !== next.page || syncMarker.x !== next.x || syncMarker.y !== next.y;
  }
  syncMarker = next;
  syncMarkerEl.classList.remove("dim");
  placeSyncMarker();
  // Follows the cursor while typing or moving in the editor; a build that
  // leaves the marker where it was does not scroll the PDF back to it.
  if (moved && editor.hasFocus) {
    revealSyncMarker();
  }
}

// An interword space of a 10-12pt text font (nutex does not say the
// space's width).
const SPACE_ESTIMATE_PT = 3.5;

// The number of spaces (and tabs) between the glyph's character (byte
// meta.col) and the cursor (byte meta.asked_col) of the line asked about;
// 0 unless there is nothing else between them.
function spacesAfterGlyph(meta) {
  if (meta.asked_file !== currentFile || !Number.isInteger(meta.asked_line)) {
    return 0;
  }
  const doc = editor.state.doc;
  if (meta.asked_line < 1 || meta.asked_line > doc.lines) {
    return 0;
  }
  const text = doc.line(meta.asked_line).text;
  const glyphAt = utf16Column(text, meta.col);
  const cursorAt = utf16Column(text, meta.asked_col);
  if (glyphAt >= cursorAt) {
    return 0;
  }
  const glyphChar = String.fromCodePoint(text.codePointAt(glyphAt));
  const after = text.slice(glyphAt + glyphChar.length, cursorAt);
  if (!/^[ \t]+$/.test(after)) {
    return 0;
  }
  return after.length;
}

// A click on a page: put the editor's cursor at the text it came from.
function onClickSync(meta) {
  if (meta.none === true) {
    return;
  }
  if (typeof meta.file !== "string" || !Number.isInteger(meta.line) || meta.line < 1) {
    showProblem("unreadable click sync answer from the server");
    return;
  }
  if (meta.file.startsWith("/")) {
    // A file outside the project (a package): nothing to open.
    return;
  }
  let col = null;
  if (Number.isInteger(meta.col) && meta.col >= 0) {
    col = meta.col;
  }
  jumpTo(meta.file, meta.line, col);
}

// Places the marker on its page, in percent of the page, so that it follows
// the page through zooming and redrawing; hidden while the page's size is
// unknown (not drawn yet).
function placeSyncMarker() {
  if (syncMarker === null) {
    syncMarkerEl.hidden = true;
    return;
  }
  const slot = slots[syncMarker.page - 1];
  if (slot === undefined || slot.size_pt === null) {
    syncMarkerEl.hidden = true;
    return;
  }
  if (syncMarkerEl.parentNode !== slot.el) {
    slot.el.appendChild(syncMarkerEl);
  }
  if (!syncMarker.caret) {
    // A line with no glyph of its own (\[, a display's line): nothing is
    // drawn; the PDF still follows it (revealSyncMarker).
    syncMarkerEl.hidden = true;
    return;
  }
  const size = slot.size_pt;
  syncMarkerEl.style.left = `${(syncMarker.x / size.w) * 100}%`;
  syncMarkerEl.style.top = `${(syncMarker.y / size.h) * 100}%`;
  syncMarkerEl.style.height = `${(syncMarker.h / size.h) * 100}%`;
  syncMarkerEl.hidden = false;
}

// Scrolls the PDF to the marker when it is out of view (or nearly).
const SYNC_REVEAL_MARGIN_PX = 40;
function revealSyncMarker() {
  const slot = slots[syncMarker.page - 1];
  if (slot === undefined) {
    return;
  }
  let offset_px = 0;
  if (slot.size_pt !== null) {
    offset_px = (syncMarker.y / slot.size_pt.h) * slot.el.offsetHeight;
  }
  const markerTop_px = slot.el.offsetTop + offset_px;
  const viewTop_px = pagesEl.scrollTop + SYNC_REVEAL_MARGIN_PX;
  const viewBottom_px = pagesEl.scrollTop + pagesEl.clientHeight - SYNC_REVEAL_MARGIN_PX;
  if (markerTop_px >= viewTop_px && markerTop_px <= viewBottom_px) {
    return;
  }
  pagesEl.scrollTop = markerTop_px - pagesEl.clientHeight / 3;
}

// Called when a page is drawn: its size in points, for placing markers and
// reading clicks.
function notePageSize(slot, width_pt, height_pt) {
  slot.size_pt = { w: width_pt, h: height_pt };
  lastPageAspect = height_pt / width_pt;
  if (syncMarker !== null && slots[syncMarker.page - 1] === slot) {
    placeSyncMarker();
  }
}

pagesEl.addEventListener("click", (event) => {
  if (event.button !== 0) {
    return;
  }
  const pageEl = event.target.closest(".page");
  if (pageEl === null || socket === null) {
    return;
  }
  const pageNumber = Number(pageEl.dataset.page);
  const slot = slots[pageNumber - 1];
  if (slot === undefined || slot.size_pt === null) {
    return;
  }
  const rect = pageEl.getBoundingClientRect();
  const x_pt = ((event.clientX - rect.left) / rect.width) * slot.size_pt.w;
  const y_pt = ((event.clientY - rect.top) / rect.height) * slot.size_pt.h;
  if (!(x_pt >= 0) || !(y_pt >= 0)) {
    return;
  }
  socket.send(JSON.stringify({ type: "click", page: pageNumber, x: x_pt, y: y_pt }));
});

// ---------------------------------------------------------------- editor

// The project and the text of the file the editor shows first.
let initialSource = "";
// Shown once the editor exists: the error badge also marks editor lines.
let loadProblem = null;
try {
  const response = await fetch("/api/project");
  if (!response.ok) {
    throw new Error(`HTTP ${response.status}`);
  }
  project = await response.json();
  currentFile = project.open;
  if (currentFile !== null) {
    initialSource = await fetchFileText(currentFile);
  }
} catch (err) {
  loadProblem = `could not load the project: ${err.message}`;
  currentFile = null;
}

async function fetchFileText(file) {
  const response = await fetch(`/api/file?path=${encodeURIComponent(file)}`);
  if (!response.ok) {
    let reason = `HTTP ${response.status}`;
    try {
      reason = (await response.json()).error;
    } catch (err) {
      // Not JSON: the status says enough.
    }
    throw new Error(reason);
  }
  return response.text();
}

// The editor's colours: a scheme of schemes.js, or "auto", which follows the
// system's light or dark setting, live (One Dark brings its own syntax
// colours; the default ones are made for white).
const darkQuery = window.matchMedia("(prefers-color-scheme: dark)");
const themeCompartment = new Compartment();
const EDITOR_SCHEME_STORAGE_KEY = "live-latex.editorScheme";
const PDF_SCHEME_STORAGE_KEY = "live-latex.pdfScheme";
let editorScheme = readStoredChoice(EDITOR_SCHEME_STORAGE_KEY, EDITOR_SCHEMES, "auto");
let pdfScheme = readStoredChoice(PDF_SCHEME_STORAGE_KEY, PDF_SCHEMES, "paper");

function readStoredChoice(key, choices, fallback) {
  let value = null;
  try {
    value = localStorage.getItem(key);
  } catch (err) {
    // Storage off (a private window): the default.
    return fallback;
  }
  if (value === null || !Object.hasOwn(choices, value)) {
    return fallback;
  }
  return value;
}

function storeChoice(key, value) {
  try {
    localStorage.setItem(key, value);
  } catch (err) {
    // Storage off: the choice holds until the page is reloaded.
  }
}

// The CodeMirror extensions for an editor scheme (built once each).
const schemeThemes = new Map();
function editorTheme() {
  if (editorScheme === "auto") {
    return themeFor(darkQuery.matches);
  }
  const cached = schemeThemes.get(editorScheme);
  if (cached !== undefined) {
    return cached;
  }
  const scheme = EDITOR_SCHEMES[editorScheme];
  const ui = scheme.ui;
  const ed = scheme.editor;
  const syn = scheme.syntax;
  const theme = EditorView.theme({
    "&": { color: ui.fg, backgroundColor: ui.bg },
    ".cm-content": { caretColor: ed.cursor },
    ".cm-cursor, .cm-dropCursor": { borderLeftColor: ed.cursor },
    // The vim block cursor.
    ".cm-fat-cursor": { background: ed.cursor, color: ui.bg },
    "&:not(.cm-focused) .cm-fat-cursor": { background: "none", outline: `solid 1px ${ed.cursor}`, color: "transparent" },
    "&.cm-focused > .cm-scroller > .cm-selectionLayer .cm-selectionBackground, .cm-selectionBackground, .cm-content ::selection": {
      backgroundColor: ed.selection,
    },
    ".cm-activeLine": { backgroundColor: ed.activeLine },
    ".cm-activeLineGutter": { backgroundColor: ed.activeLine, color: ui.fg },
    ".cm-gutters": { backgroundColor: ed.gutter, color: ed.gutterFg, borderRight: `1px solid ${ui.border}` },
    ".cm-selectionMatch": { backgroundColor: ed.selection },
    "&.cm-focused .cm-matchingBracket": { backgroundColor: ed.selection, outline: `1px solid ${ui.muted}` },
    ".cm-panels": { backgroundColor: ui.sidebar, color: ui.fg },
    ".cm-panels.cm-panels-bottom": { borderTop: `1px solid ${ui.border}` },
    ".cm-searchMatch": { backgroundColor: ed.selection, outline: `1px solid ${ui.accent}` },
    ".cm-tooltip": { backgroundColor: ui.popup, color: ui.fg, border: `1px solid ${ui.border}` },
  }, { dark: scheme.dark });
  const highlight = HighlightStyle.define([
    { tag: tags.tagName, color: syn.command },
    { tag: tags.keyword, color: syn.keyword },
    { tag: tags.atom, color: syn.atom },
    { tag: tags.bracket, color: syn.bracket },
    { tag: tags.comment, color: syn.comment, fontStyle: "italic" },
    { tag: tags.number, color: syn.number },
    { tag: tags.invalid, color: syn.error },
  ]);
  const extensions = [theme, syntaxHighlighting(highlight)];
  schemeThemes.set(editorScheme, extensions);
  return extensions;
}

// The colours of the panes around the editor (style.css's variables): the
// scheme's, or style.css's own for "auto".
const UI_VARIABLES = {
  bg: "--bg", fg: "--fg", muted: "--muted", border: "--border", preview: "--preview-bg",
  sidebar: "--sidebar-bg", popup: "--popup-bg", accent: "--accent",
};
// Colours that only depend on whether the scheme is dark.
const DARK_DEPENDENT = {
  "--error-fg": ["#b42318", "#e88690"],
  "--error-line": ["rgba(207, 34, 46, 0.55)", "rgba(224, 108, 117, 0.6)"],
  "--error-line-bg": ["rgba(207, 34, 46, 0.05)", "rgba(224, 108, 117, 0.06)"],
  "--row-hover": ["rgba(0, 0, 0, 0.05)", "rgba(255, 255, 255, 0.05)"],
  "--row-current": ["rgba(9, 105, 218, 0.12)", "rgba(97, 175, 239, 0.18)"],
};

function applyUiColours() {
  const style = document.documentElement.style;
  if (editorScheme === "auto") {
    for (const name of Object.values(UI_VARIABLES)) {
      style.removeProperty(name);
    }
    for (const name of Object.keys(DARK_DEPENDENT)) {
      style.removeProperty(name);
    }
    style.removeProperty("color-scheme");
    return;
  }
  const scheme = EDITOR_SCHEMES[editorScheme];
  for (const [key, name] of Object.entries(UI_VARIABLES)) {
    style.setProperty(name, scheme.ui[key]);
  }
  let index = 0;
  if (scheme.dark) {
    index = 1;
  }
  for (const [name, values] of Object.entries(DARK_DEPENDENT)) {
    style.setProperty(name, values[index]);
  }
  // Scrollbars and form controls in the scheme's lightness.
  if (scheme.dark) {
    style.setProperty("color-scheme", "dark");
  } else {
    style.setProperty("color-scheme", "light");
  }
}

// The PDF's paper and ink, through the SVG filter of index.html; no filter
// for the paper as printed.
// The filter's parts, found while they are in this document (the preview,
// which holds them, may move to the viewer window).
const pdfSchemeHue = document.getElementById("pdf-scheme-hue");
const pdfSchemeChannels = [
  document.getElementById("pdf-scheme-r"),
  document.getElementById("pdf-scheme-g"),
  document.getElementById("pdf-scheme-b"),
];

function applyPdfColours() {
  let paper = PDF_SCHEMES[pdfScheme].paper;
  let ink = PDF_SCHEMES[pdfScheme].ink;
  if (pdfScheme === "editor") {
    const computed = getComputedStyle(document.documentElement);
    paper = computed.getPropertyValue("--bg").trim();
    ink = computed.getPropertyValue("--fg").trim();
  }
  if (paper === null) {
    pagesEl.classList.remove("recoloured");
    document.documentElement.style.removeProperty("--paper");
    copyRootStyle();
    return;
  }
  let paperRgb;
  let inkRgb;
  try {
    paperRgb = rgb(paper);
    inkRgb = rgb(ink);
  } catch (err) {
    showProblem(`PDF colour scheme: ${err.message}`);
    pagesEl.classList.remove("recoloured");
    return;
  }
  for (let i = 0; i < 3; i++) {
    const func = pdfSchemeChannels[i];
    // out = ink + (paper - ink) * in: black -> ink, white -> paper.
    func.setAttribute("slope", String(paperRgb[i] - inkRgb[i]));
    func.setAttribute("intercept", String(inkRgb[i]));
  }
  let hue = "0";
  if (luminance(paper) < luminance(ink)) {
    hue = "180";
  }
  pdfSchemeHue.setAttribute("values", hue);
  document.documentElement.style.setProperty("--paper", paper);
  pagesEl.classList.add("recoloured");
  copyRootStyle();
}

function setEditorScheme(name) {
  editorScheme = name;
  storeChoice(EDITOR_SCHEME_STORAGE_KEY, name);
  applyUiColours();
  editor.dispatch({ effects: themeCompartment.reconfigure(editorTheme()) });
  applyPdfColours();
}

function setPdfScheme(name) {
  pdfScheme = name;
  storeChoice(PDF_SCHEME_STORAGE_KEY, name);
  applyPdfColours();
}
// The code zoom. Set through the editor's configuration, not plain CSS: a new
// configuration makes CodeMirror measure line heights again, so the line
// numbers stay level with their lines.
const fontSizeCompartment = new Compartment();
// With no file open (a folder without .tex files) there is nothing to edit.
const readOnlyCompartment = new Compartment();

function readOnlyFor(isReadOnly) {
  return [EditorState.readOnly.of(isReadOnly), EditorView.editable.of(!isReadOnly)];
}

function fontSizeTheme(font_px) {
  return EditorView.theme({ ".cm-scroller": { fontSize: `${font_px}px` } });
}

function themeFor(isDark) {
  if (isDark) {
    return oneDark;
  }
  return syntaxHighlighting(defaultHighlightStyle);
}

// The lines a failed build's errors point at, marked with a bar in the margin.
// The marks follow the text as it is edited, until the next build replaces them.
const setErrorLines = StateEffect.define();
const errorLineMark = Decoration.line({ class: "cm-error-line" });
const errorLineField = StateField.define({
  create() {
    return Decoration.none;
  },
  update(marks, transaction) {
    let next = marks.map(transaction.changes);
    for (const effect of transaction.effects) {
      if (effect.is(setErrorLines)) {
        next = effect.value;
      }
    }
    return next;
  },
  provide(field) {
    return EditorView.decorations.from(field);
  },
});

function markErrorLines(lineNumbers) {
  const doc = editor.state.doc;
  const wanted = new Set();
  for (const lineNumber of lineNumbers) {
    if (lineNumber >= 1 && lineNumber <= doc.lines) {
      wanted.add(lineNumber);
    }
  }
  const sorted = [...wanted].sort((a, b) => a - b);
  const ranges = [];
  for (const lineNumber of sorted) {
    ranges.push(errorLineMark.range(doc.line(lineNumber).from));
  }
  editor.dispatch({ effects: setErrorLines.of(Decoration.set(ranges)) });
}

// Every file opened gets a fresh state (its own undo history) with these.
function editorExtensions() {
  return [
    // First, so its keys take precedence over the default keymap.
    vim({ status: true }),
    lineNumbers(),
    highlightActiveLineGutter(),
    highlightActiveLine(),
    history(),
    drawSelection(),
    bracketMatching(),
    highlightSelectionMatches(),
    StreamLanguage.define(stex),
    themeCompartment.of(editorTheme()),
    fontSizeCompartment.of(fontSizeTheme(codeFont_px)),
    readOnlyCompartment.of(readOnlyFor(currentFile === null)),
    EditorView.lineWrapping,
    errorLineField,
    keymap.of([...defaultKeymap, ...historyKeymap, ...searchKeymap, indentWithTab]),
    EditorView.updateListener.of((update) => {
      if (update.docChanged) {
        onEdit(update);
      }
      if (update.docChanged || update.selectionSet) {
        sendCursor();
      }
    }),
  ];
}

const editor = new EditorView({
  parent: document.getElementById("editor"),
  state: EditorState.create({ doc: initialSource, extensions: editorExtensions() }),
});

// Shows another file of the project; false if it could not be read.
async function openFile(file) {
  let text;
  try {
    text = await fetchFileText(file);
  } catch (err) {
    showProblem(`could not open ${file}: ${err.message}`);
    return false;
  }
  currentFile = file;
  editor.setState(EditorState.create({ doc: text, extensions: editorExtensions() }));
  sentCursor = null;
  sendSource();
  sendCursor();
  markProblemLines();
  renderFileList();
  return true;
}

if (loadProblem !== null) {
  showProblem(loadProblem);
}

darkQuery.addEventListener("change", () => {
  if (editorScheme !== "auto") {
    return;
  }
  editor.dispatch({ effects: themeCompartment.reconfigure(editorTheme()) });
  applyPdfColours();
});

function fillSchemeSelect(selectEl, schemes, chosen, onChange) {
  for (const [name, scheme] of Object.entries(schemes)) {
    const option = document.createElement("option");
    option.value = name;
    option.textContent = scheme.label;
    selectEl.appendChild(option);
  }
  selectEl.value = chosen;
  selectEl.addEventListener("change", () => {
    onChange(selectEl.value);
  });
}

// Rounded page corners, remembered in this browser.
const ROUNDED_PAGES_STORAGE_KEY = "live-latex.roundedPages";
const roundedPagesEl = document.getElementById("rounded-pages");
function setRoundedPages(isRounded) {
  pagesEl.classList.toggle("rounded", isRounded);
  roundedPagesEl.checked = isRounded;
}
setRoundedPages(readStoredChoice(ROUNDED_PAGES_STORAGE_KEY, { true: true, false: true }, "false") === "true");
roundedPagesEl.addEventListener("change", () => {
  setRoundedPages(roundedPagesEl.checked);
  storeChoice(ROUNDED_PAGES_STORAGE_KEY, String(roundedPagesEl.checked));
});

fillSchemeSelect(document.getElementById("editor-scheme"), EDITOR_SCHEMES, editorScheme, setEditorScheme);
fillSchemeSelect(document.getElementById("pdf-scheme-select"), PDF_SCHEMES, pdfScheme, setPdfScheme);
applyUiColours();
applyPdfColours();

// Every edit is saved by the server once typing pauses, so :w has nothing to
// do; it is defined so that habit does not print "Not an editor command".
Vim.defineEx("write", "w", () => {});

// ---------------------------------------------------------------- zooming

const editorEl = document.getElementById("editor");
const previewPane = document.getElementById("preview-pane");

function setCodeFont(font_px) {
  codeFont_px = clamp(font_px, CODE_FONT_MIN_PX, CODE_FONT_MAX_PX);
  editor.dispatch({ effects: fontSizeCompartment.reconfigure(fontSizeTheme(codeFont_px)) });
  storeNumber(CODE_FONT_STORAGE_KEY, codeFont_px);
}

// Keeps the point of the PDF at (clientX, clientY) where it is on screen.
function setPdfZoom(zoom, clientX, clientY) {
  const newZoom = clamp(zoom, PDF_ZOOM_MIN, PDF_ZOOM_MAX);
  if (newZoom === pdfZoom) {
    return;
  }
  const rect = pagesEl.getBoundingClientRect();
  const x_px = clientX - rect.left;
  const y_px = clientY - rect.top;
  const contentX_px = pagesEl.scrollLeft + x_px;
  const contentY_px = pagesEl.scrollTop + y_px;
  const ratio = newZoom / pdfZoom;
  pdfZoom = newZoom;
  redrawAll();
  pagesEl.scrollLeft = contentX_px * ratio - x_px;
  pagesEl.scrollTop = contentY_px * ratio - y_px;
  storeNumber(PDF_ZOOM_STORAGE_KEY, pdfZoom);
}

function zoomPdfAtCentre(zoom) {
  const rect = pagesEl.getBoundingClientRect();
  setPdfZoom(zoom, rect.left + rect.width / 2, rect.top + rect.height / 2);
}

function wheelDelta_px(event) {
  if (event.deltaMode === WheelEvent.DOM_DELTA_LINE) {
    return event.deltaY * 16;
  }
  if (event.deltaMode === WheelEvent.DOM_DELTA_PAGE) {
    return event.deltaY * 800;
  }
  return event.deltaY;
}

// Not passive: Ctrl+wheel must not also zoom the whole browser page.
editorEl.addEventListener("wheel", (event) => {
  if (!event.ctrlKey) {
    return;
  }
  event.preventDefault();
  setCodeFont(codeFont_px * Math.exp(-wheelDelta_px(event) * ZOOM_WHEEL_RATE_PER_PX));
}, { passive: false });

previewPane.addEventListener("wheel", (event) => {
  if (!event.ctrlKey) {
    return;
  }
  event.preventDefault();
  setPdfZoom(pdfZoom * Math.exp(-wheelDelta_px(event) * ZOOM_WHEEL_RATE_PER_PX), event.clientX, event.clientY);
}, { passive: false });

function zoomPdfByKey(action) {
  if (action === "in") {
    zoomPdfAtCentre(pdfZoom * ZOOM_KEY_STEP);
  } else if (action === "out") {
    zoomPdfAtCentre(pdfZoom / ZOOM_KEY_STEP);
  } else if (action === "reset") {
    zoomPdfAtCentre(PDF_ZOOM_DEFAULT);
  } else {
    throw new Error(`unknown zoom action ${action}`);
  }
}

function zoomCodeByKey(action) {
  if (action === "in") {
    setCodeFont(codeFont_px * ZOOM_KEY_STEP);
  } else if (action === "out") {
    setCodeFont(codeFont_px / ZOOM_KEY_STEP);
  } else if (action === "reset") {
    setCodeFont(CODE_FONT_DEFAULT_PX);
  } else {
    throw new Error(`unknown zoom action ${action}`);
  }
}

// "in", "out" or "reset" for a zoom key, else null.
function zoomActionFor(event) {
  if (!(event.ctrlKey || event.metaKey) || event.altKey) {
    return null;
  }
  if (event.key === "=" || event.key === "+") {
    return "in";
  }
  if (event.key === "-" || event.key === "_") {
    return "out";
  }
  if (event.key === "0") {
    return "reset";
  }
  return null;
}

// Capture phase, so the editor's own keys never see a zoom key.
window.addEventListener("keydown", (event) => {
  const action = zoomActionFor(event);
  if (action === null) {
    return;
  }
  event.preventDefault();
  event.stopPropagation();
  if (pointerOverPreview && viewerWindow === null) {
    zoomPdfByKey(action);
  } else {
    zoomCodeByKey(action);
  }
}, { capture: true });

// The keys zoom the pane under the pointer (a click on the PDF moves the
// editor's cursor and focus, so the focus cannot say which pane).
let pointerOverPreview = false;
previewPane.addEventListener("pointerenter", () => {
  pointerOverPreview = true;
});
previewPane.addEventListener("pointerleave", () => {
  pointerOverPreview = false;
});

setCodeFont(codeFont_px);

// ---------------------------------------------------------------- panning

// Dragging with the middle button moves the PDF like grabbing the page.
// null when no drag is in progress.
let pan = null;

pagesEl.addEventListener("pointerdown", (event) => {
  if (event.button !== 1) {
    return;
  }
  // Instead of the browser's own middle-click autoscroll.
  event.preventDefault();
  pagesEl.setPointerCapture(event.pointerId);
  pan = {
    pointerId: event.pointerId,
    startX_px: event.clientX,
    startY_px: event.clientY,
    scrollLeft_px: pagesEl.scrollLeft,
    scrollTop_px: pagesEl.scrollTop,
  };
  pagesEl.classList.add("panning");
});

pagesEl.addEventListener("pointermove", (event) => {
  if (pan === null || event.pointerId !== pan.pointerId) {
    return;
  }
  pagesEl.scrollLeft = pan.scrollLeft_px - (event.clientX - pan.startX_px);
  pagesEl.scrollTop = pan.scrollTop_px - (event.clientY - pan.startY_px);
});

function endPan(event) {
  if (pan === null || event.pointerId !== pan.pointerId) {
    return;
  }
  pan = null;
  pagesEl.classList.remove("panning");
}

pagesEl.addEventListener("pointerup", endPan);
pagesEl.addEventListener("pointercancel", endPan);
pagesEl.addEventListener("lostpointercapture", endPan);

// Firefox starts autoscroll from mousedown and pastes on a middle click: the
// middle button belongs to panning here.
pagesEl.addEventListener("mousedown", (event) => {
  if (event.button === 1) {
    event.preventDefault();
  }
});
pagesEl.addEventListener("auxclick", (event) => {
  if (event.button === 1) {
    event.preventDefault();
  }
});

// ---------------------------------------------------------------- divider

const divider = document.getElementById("divider");
const editorPane = document.getElementById("editor-pane");
divider.addEventListener("pointerdown", (event) => {
  divider.setPointerCapture(event.pointerId);
  const onMove = (moveEvent) => {
    const left_px = editorPane.getBoundingClientRect().left;
    editorPane.style.width = `${moveEvent.clientX - left_px}px`;
  };
  const onUp = () => {
    divider.removeEventListener("pointermove", onMove);
    divider.removeEventListener("pointerup", onUp);
  };
  divider.addEventListener("pointermove", onMove);
  divider.addEventListener("pointerup", onUp);
});

// The pages are drawn to the pane's width: draw them again when it changes.
// Made by the window that holds the preview.
let lastPaneWidth_px = pagesEl.clientWidth;
let paneResizeObserver = new ResizeObserver(onPaneResize);
paneResizeObserver.observe(pagesEl);

function onPaneResize() {
  if (pagesEl.clientWidth === lastPaneWidth_px) {
    return;
  }
  lastPaneWidth_px = pagesEl.clientWidth;
  redrawAll();
}

// ---------------------------------------------------------------- viewer window

// ⧉ moves the preview (its pages, canvases and listeners, as they are) into
// a window of its own, viewer.html, and back. The page keeps its one
// connection to the server; only where the preview is shown changes.
const splitEl = document.getElementById("split");
const popoutEl = document.getElementById("popout");
const VIEWER_FEATURES = "popup,width=820,height=1000";

popoutEl.addEventListener("click", () => {
  if (viewerWindow !== null) {
    // Closing it brings the preview back (pagehide below).
    viewerWindow.close();
    return;
  }
  const opened = window.open("/static/viewer.html", "live-latex-viewer", VIEWER_FEATURES);
  if (opened === null) {
    showProblem("the browser blocked the PDF window: allow pop-ups for this page");
  }
});

// Called by viewer.html once it has loaded (also when it is reloaded).
window.liveLatexViewerReady = (win) => {
  viewerWindow = win;
  win.document.body.appendChild(previewPane);
  splitEl.classList.add("popped");
  copyRootStyle();
  attachPreviewTo(win);
  popoutEl.title = "Put the PDF back beside the editor";
  win.addEventListener("keydown", onViewerKey, { capture: true });
  win.addEventListener("pagehide", () => {
    if (viewerWindow === win) {
      dockPreview();
    }
  });
};

function dockPreview() {
  viewerWindow = null;
  splitEl.appendChild(previewPane);
  splitEl.classList.remove("popped");
  attachPreviewTo(window);
  popoutEl.title = "Open the PDF in its own window";
}

// Observers belong to a window: the preview's are made again by the window
// that now holds it, and every page is drawn again at its new size.
function attachPreviewTo(view) {
  pointerOverPreview = false;
  // The spare canvases are not on the page, so they did not move with it:
  // pdf.js draws into them, with the fonts of their document.
  for (const slot of slots) {
    view.document.adoptNode(slot.spare);
  }
  visibilityObserver.disconnect();
  visiblePages.clear();
  visibilityObserver = makeVisibilityObserver(view);
  for (const slot of slots) {
    visibilityObserver.observe(slot.el);
  }
  paneResizeObserver.disconnect();
  paneResizeObserver = new view.ResizeObserver(onPaneResize);
  paneResizeObserver.observe(pagesEl);
  lastPaneWidth_px = pagesEl.clientWidth;
  if (current === null) {
    redrawAll();
    return;
  }
  // The PDF's fonts are registered with the document it was loaded for:
  // load it again for this one (renderPdf draws the pages again).
  loadExistingPdf();
}

// The colour variables live on the root element: the viewer's gets the same.
function copyRootStyle() {
  if (viewerWindow === null || viewerWindow.closed) {
    return;
  }
  let style = document.documentElement.getAttribute("style");
  if (style === null) {
    style = "";
  }
  viewerWindow.document.documentElement.setAttribute("style", style);
}

// In the viewer window the zoom keys zoom the PDF, and Esc closes the errors.
function onViewerKey(event) {
  if (event.key === "Escape" && !problemListEl.hidden) {
    problemListEl.hidden = true;
    return;
  }
  const action = zoomActionFor(event);
  if (action === null) {
    return;
  }
  event.preventDefault();
  event.stopPropagation();
  zoomPdfByKey(action);
}

// The viewer goes when the editor's page does.
window.addEventListener("pagehide", () => {
  if (viewerWindow !== null) {
    viewerWindow.close();
  }
});

// ---------------------------------------------------------------- sidebar

// The files of the project; "Open folder…" opens another. Closed entirely,
// or open; remembered.
const SIDEBAR_STORAGE_KEY = "live-latex.sidebarOpen";
// Folders of the project the user closed in the list (paths).
const closedFolders = new Set();

function setSidebarOpen(isOpen) {
  sidebarEl.hidden = !isOpen;
  // The way back while it is closed: the window's left edge, on hover.
  sidebarEdgeEl.hidden = isOpen;
  try {
    localStorage.setItem(SIDEBAR_STORAGE_KEY, String(isOpen));
  } catch (err) {
    // Storage off (a private window): it is only not remembered.
  }
  if (isOpen) {
    refreshProject();
  }
}

function storedSidebarOpen() {
  try {
    return localStorage.getItem(SIDEBAR_STORAGE_KEY) === "true";
  } catch (err) {
    return false;
  }
}

sidebarEdgeEl.addEventListener("click", () => {
  setSidebarOpen(true);
});

// Ctrl+\ shows or hides the files from anywhere (capture: before the editor's
// keys; neither Firefox nor vim mode uses it).
window.addEventListener("keydown", (event) => {
  if (!event.ctrlKey || event.altKey || event.shiftKey || event.metaKey || event.key !== "\\") {
    return;
  }
  event.preventDefault();
  event.stopPropagation();
  setSidebarOpen(sidebarEl.hidden);
}, { capture: true });
sidebarHideEl.addEventListener("click", () => {
  setSidebarOpen(false);
});

// Lists the project's files again (files may have been added outside).
async function refreshProject() {
  let response;
  try {
    response = await fetch("/api/project");
  } catch (err) {
    showProblem(`could not list the project: ${err.message}`);
    return;
  }
  if (!response.ok) {
    showProblem(`could not list the project: HTTP ${response.status}`);
    return;
  }
  project = await response.json();
  renderFileList();
}

function renderFileList() {
  if (project === null) {
    return;
  }
  // The folder's name; its whole path on hover.
  const slash = project.root.lastIndexOf("/");
  projectNameEl.textContent = project.root.slice(slash + 1);
  projectNameEl.title = project.root;
  fileListEl.replaceChildren();
  if (project.main === null) {
    fileListEl.appendChild(sidebarNote("No .tex file here has \\documentclass: nothing is built. Open a .tex file and make it main."));
  }
  // A closed folder hides everything deeper than it until the next entry at
  // its depth or above.
  let hiddenBelow = null;
  for (const entry of project.entries) {
    if (hiddenBelow !== null) {
      if (entry.depth > hiddenBelow) {
        continue;
      }
      hiddenBelow = null;
    }
    const item = document.createElement("li");
    const row = document.createElement("button");
    row.type = "button";
    row.className = "row";
    row.style.paddingLeft = `${8 + entry.depth * 14}px`;
    row.title = entry.path;
    const twisty = document.createElement("span");
    twisty.className = "twisty";
    const name = document.createElement("span");
    name.className = "name";
    name.textContent = entry.name;
    row.append(twisty, name);
    if (entry.kind === "dir") {
      const isClosed = closedFolders.has(entry.path);
      if (isClosed) {
        twisty.textContent = "▸";
        hiddenBelow = entry.depth;
      } else {
        twisty.textContent = "▾";
      }
      row.addEventListener("click", () => {
        if (closedFolders.has(entry.path)) {
          closedFolders.delete(entry.path);
        } else {
          closedFolders.add(entry.path);
        }
        renderFileList();
      });
    } else if (entry.editable) {
      if (entry.path === currentFile) {
        row.classList.add("current");
      }
      row.addEventListener("click", () => {
        openFile(entry.path);
      });
    } else {
      // Not text the editor opens (an image, a PDF), or a name nutex
      // cannot take (a space in it).
      row.disabled = true;
    }
    item.appendChild(row);
    if (entry.path === project.main) {
      const badge = document.createElement("span");
      badge.className = "badge";
      badge.textContent = "main";
      badge.title = "The file that is built";
      row.appendChild(badge);
    } else if (entry.kind === "file" && entry.editable && entry.name.endsWith(".tex")) {
      const makeMain = document.createElement("span");
      makeMain.className = "set-main";
      makeMain.textContent = "make main";
      makeMain.title = "Build this file instead";
      makeMain.addEventListener("click", (event) => {
        event.stopPropagation();
        sendProjectMessage({ type: "set-main", file: entry.path });
      });
      row.appendChild(makeMain);
    }
    fileListEl.appendChild(item);
  }
  if (project.truncated) {
    fileListEl.appendChild(sidebarNote("Too many files: the list stops here."));
  }
  if (currentFile !== null) {
    document.title = `${currentFile} · Live LaTeX`;
  }
}

function sidebarNote(text) {
  const item = document.createElement("li");
  item.className = "sidebar-note";
  item.textContent = text;
  return item;
}

// Opening a folder or changing the main file restarts the build there; the
// server saves every file first and then asks this page to reload.
function sendProjectMessage(message) {
  if (socket === null) {
    showProblem("not connected to the server: try again in a moment");
    return;
  }
  socket.send(JSON.stringify(message));
}

// The system's folder dialog, shown by the server (so that it has the
// folder's real path); the page reloads once a folder is chosen.
const OPEN_FOLDER_LABEL = "Open…";
openFolderEl.addEventListener("click", () => {
  if (socket === null) {
    showProblem("not connected to the server: try again in a moment");
    return;
  }
  openFolderEl.disabled = true;
  openFolderEl.textContent = "Choosing…";
  socket.send(JSON.stringify({ type: "pick-folder" }));
});

function onPickDone() {
  openFolderEl.disabled = false;
  openFolderEl.textContent = OPEN_FOLDER_LABEL;
}

renderFileList();
// With no file to edit, the files are what there is to look at.
setSidebarOpen(storedSidebarOpen() || currentFile === null);

// Show the PDF on disk at once, then connect: the connection builds the text.
// Ready to type on arrival.
editor.focus();
await loadExistingPdf();
connect();

