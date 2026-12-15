# editor (temporary)

A live LaTeX editor in the browser on top of NuTeX: code on the left (CodeMirror, vim mode), the PDF on the right,
rebuilt as you type. It is a stopgap that will be replaced; expect rough edges.

## You need

- Python 3 (standard library only) and Firefox or Chrome.
- A C compiler and what the root `Makefile` needs to build `nutex`.
- TeX Live's files. NuTeX downloads what a document uses from TeX Live 2026 on first use, into `~/.cache/nutex`
  (or `NUTEX_CACHE_DIR`), so no TeX installation is needed, only a network connection the first time. To use a
  TeX Live tree already on disk instead, set `NUTEX_TEXMF` to its folders, separated by `:`.
- Internet access in the browser: the page loads CodeMirror and pdf.js from CDNs.

## Run it

    make                                         # at the repository's root: builds ./nutex
    python3 editor/server.py --doc path/to/main.tex

Then open http://127.0.0.1:8000/. Options: `--port N`, `--nutex PATH` (default: the `nutex` at the repository's
root). The server listens on 127.0.0.1 only, so nobody else on the network can reach it.

The first build of a document may take a while: the LaTeX format is made and packages are downloaded (the
preview says so). Later builds take milliseconds.

## Using it

- Every edit is saved to disk about a second after you stop typing, and when the server stops (Ctrl+C).
- Errors show as a badge at the bottom right of the preview and as bars beside the lines; click the badge for the
  list, click an error to jump to it.
- A blue caret on the PDF shows where the cursor is; click the PDF to move the cursor there.
- Ctrl+\ shows the file list. "Open..." (needs `zenity`) opens another folder.
- Ctrl+wheel or Ctrl+= / Ctrl+- / Ctrl+0 zoom the pane under the pointer.

The protocol between the page, `server.py` and `nutex serve` is described at the top of `server.py`.
