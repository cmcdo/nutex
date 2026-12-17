# NuTeX desktop prototype

Build `nutex` at the project root, then run `make -C editor/desktop HELIOS=/absolute/path/to/new_browser` with a packaged Helios browser (including its FFmpeg libraries), Rust 1.82+, pkg-config, a C compiler and Poppler GLib development headers. Output: `build/desktop/nutex-editor`.

Run `nutex-editor [folder|main.tex]`. Without arguments the explorer starts at home. Open a trusted .tex file and choose Set main. Build PDF saves and compiles it; use Ctrl+S to save changes and Ctrl+Enter to build. Save before closing. Use the explorer to open chapters while keeping the same main file. Use a UTF-8 project with simple file names. This prototype uses a plain text area, not CodeMirror. It does not auto-build on typing.

One Linux executable contains the UI, browser, compiler and preview helper. It unpacks helpers in a private temporary directory under the user's cache and serves the UI over a random loopback port. Requires an executable cache filesystem, Wayland with linux-dmabuf v4, browser and compiler system libraries and Poppler GLib. No Python, Node or CDN required. NuTeX may fetch packages on first use. Only open trusted projects. Verify dependencies, browser and FFmpeg distribution terms before redistributing a build.
