# NuTeX desktop prototype

Build `nutex` at the project root, then run `make -C editor/desktop HELIOS=/absolute/path/to/new_browser` with a packaged Helios browser (FFmpeg not needed), Rust 1.82+, pkg-config, a C compiler and Poppler GLib and libpng development headers. Output: `build/desktop/nutex-editor`.

Run `nutex-editor [folder|main.tex]`. Without arguments the explorer starts at home. Open a trusted .tex file and choose Set main. Build PDF saves and compiles it; use Ctrl+S to save changes and Ctrl+Enter to build. Save before closing. Use the explorer to open chapters while keeping the same main file. Use a UTF-8 project with simple file names. Light and Dark switch the syntax palette. Use a Helios renderer with wrap=off, textarea caret-color and CSS line-height hit testing.

**Live preview:** Click Build PDF (Ctrl+Enter) to save, compile, and start incremental rebuilding. Alternatively click Live off to enable it without saving. The editor waits 40 ms after typing and sends the open buffer to the running compiler. This updates the actual PDF and auxiliary files, not the source. Use Ctrl+S to save the source before switching files or closing. Click Live on to pause. For live edits, use files within the main document folder, with relative names up to 200 bytes and no spaces or control characters.

Scroll the PDF pane with the wheel or trackpad. Click Fit to cycle through 125%, 150%, 200% and fit width. It renders visible pages at the display scale, keeping the scroll position across edits. A failed compile leaves the last successful preview in place.

One Linux executable contains the UI, browser, compiler and preview helper. It unpacks helpers in a private temporary directory under the user's cache and serves the UI over a random loopback port. Requires an executable cache filesystem, Wayland with linux-dmabuf v4, browser and compiler system libraries and Poppler GLib. No Python, Node or CDN required. NuTeX may fetch packages on first use. Only open trusted projects. Verify dependencies and browser distribution terms before redistributing a build.
