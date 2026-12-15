// Colour schemes: for the editor (and the panes around it), and for the PDF.
//
// An editor scheme gives the page's colours (the CSS variables of style.css),
// the editor's own (background, cursor, selection, gutter) and the colours of
// LaTeX's tokens (the stex mode marks commands as tags, $ and \begin as
// keywords, environment names as atoms). "auto" follows the system's light or
// dark setting with style.css's own colours.
//
// A PDF scheme gives the paper and the ink: black is drawn as the ink, white
// as the paper, greys between them. Colours keep their hue on a dark paper.

export const EDITOR_SCHEMES = {
  auto: { label: "Auto (system)" },
  light: {
    label: "Light",
    dark: false,
    ui: { bg: "#ffffff", fg: "#1f2328", muted: "#656d76", border: "#d0d7de", preview: "#e6e8eb", sidebar: "#f6f8fa", popup: "#ffffff", accent: "#0969da" },
    editor: { cursor: "#1f2328", selection: "#b6d5f7", activeLine: "#f3f6fa", gutter: "#f6f8fa", gutterFg: "#8c959f" },
    syntax: { command: "#0550ae", keyword: "#cf222e", atom: "#8250df", bracket: "#6e7781", comment: "#6e7781", number: "#0a3069", error: "#cf222e" },
  },
  oneDark: {
    label: "One Dark",
    dark: true,
    ui: { bg: "#282c34", fg: "#abb2bf", muted: "#7d8590", border: "#181a1f", preview: "#21252b", sidebar: "#21252b", popup: "#2c313a", accent: "#61afef" },
    editor: { cursor: "#528bff", selection: "#3e4451", activeLine: "#2c313c", gutter: "#282c34", gutterFg: "#636d83" },
    syntax: { command: "#e06c75", keyword: "#c678dd", atom: "#d19a66", bracket: "#abb2bf", comment: "#7f848e", number: "#d19a66", error: "#f44747" },
  },
  solarizedLight: {
    label: "Solarized Light",
    dark: false,
    ui: { bg: "#fdf6e3", fg: "#586e75", muted: "#93a1a1", border: "#e4dcc5", preview: "#eee8d5", sidebar: "#eee8d5", popup: "#fdf6e3", accent: "#268bd2" },
    editor: { cursor: "#657b83", selection: "#e8dfc4", activeLine: "#f5eedb", gutter: "#eee8d5", gutterFg: "#93a1a1" },
    syntax: { command: "#268bd2", keyword: "#859900", atom: "#b58900", bracket: "#93a1a1", comment: "#93a1a1", number: "#d33682", error: "#dc322f" },
  },
  solarizedDark: {
    label: "Solarized Dark",
    dark: true,
    ui: { bg: "#002b36", fg: "#93a1a1", muted: "#657b83", border: "#00212b", preview: "#073642", sidebar: "#073642", popup: "#073642", accent: "#268bd2" },
    editor: { cursor: "#93a1a1", selection: "#0f4554", activeLine: "#05323e", gutter: "#002b36", gutterFg: "#586e75" },
    syntax: { command: "#268bd2", keyword: "#859900", atom: "#b58900", bracket: "#839496", comment: "#586e75", number: "#d33682", error: "#dc322f" },
  },
  gruvbox: {
    label: "Gruvbox Dark",
    dark: true,
    ui: { bg: "#282828", fg: "#ebdbb2", muted: "#a89984", border: "#1d2021", preview: "#1d2021", sidebar: "#32302f", popup: "#3c3836", accent: "#83a598" },
    editor: { cursor: "#ebdbb2", selection: "#504945", activeLine: "#32302f", gutter: "#282828", gutterFg: "#7c6f64" },
    syntax: { command: "#83a598", keyword: "#fb4934", atom: "#fabd2f", bracket: "#a89984", comment: "#928374", number: "#d3869b", error: "#fb4934" },
  },
  nord: {
    label: "Nord",
    dark: true,
    ui: { bg: "#2e3440", fg: "#d8dee9", muted: "#7b88a1", border: "#242933", preview: "#272c36", sidebar: "#3b4252", popup: "#3b4252", accent: "#88c0d0" },
    editor: { cursor: "#d8dee9", selection: "#434c5e", activeLine: "#343b48", gutter: "#2e3440", gutterFg: "#616e88" },
    syntax: { command: "#88c0d0", keyword: "#81a1c1", atom: "#ebcb8b", bracket: "#a3abb9", comment: "#616e88", number: "#b48ead", error: "#bf616a" },
  },
  dracula: {
    label: "Dracula",
    dark: true,
    ui: { bg: "#282a36", fg: "#f8f8f2", muted: "#9aa0bf", border: "#191a21", preview: "#21222c", sidebar: "#21222c", popup: "#343746", accent: "#bd93f9" },
    editor: { cursor: "#f8f8f0", selection: "#44475a", activeLine: "#313442", gutter: "#282a36", gutterFg: "#6272a4" },
    syntax: { command: "#8be9fd", keyword: "#ff79c6", atom: "#f1fa8c", bracket: "#bfbfbf", comment: "#6272a4", number: "#bd93f9", error: "#ff5555" },
  },
  sepia: {
    label: "Sepia",
    dark: false,
    ui: { bg: "#f4ecd8", fg: "#4b3b2a", muted: "#8a7357", border: "#dccfb0", preview: "#e8dcc0", sidebar: "#ece1c6", popup: "#f8f1e0", accent: "#9a5b2e" },
    editor: { cursor: "#4b3b2a", selection: "#e0cfa6", activeLine: "#efe4ca", gutter: "#ece1c6", gutterFg: "#a8916f" },
    syntax: { command: "#8b3a1f", keyword: "#3f6b3a", atom: "#7a4f9a", bracket: "#8a7357", comment: "#a8916f", number: "#2f5d8a", error: "#b3261e" },
  },
};

// paper, ink: the colours white and black become; null for the PDF as it is.
// "editor" takes the editor scheme's background and text colours.
export const PDF_SCHEMES = {
  paper: { label: "Paper (as printed)", paper: null, ink: null },
  editor: { label: "Match the editor", paper: null, ink: null },
  sepia: { label: "Sepia", paper: "#f4ecd8", ink: "#4b3b2a" },
  cream: { label: "Cream", paper: "#fbf7ec", ink: "#2b2b2b" },
  grey: { label: "Soft grey", paper: "#e4e4e4", ink: "#202020" },
  dark: { label: "Dark", paper: "#1e1e1e", ink: "#d4d4d4" },
  night: { label: "Night (blue)", paper: "#2e3440", ink: "#d8dee9" },
  solarizedLight: { label: "Solarized Light", paper: "#fdf6e3", ink: "#586e75" },
  solarizedDark: { label: "Solarized Dark", paper: "#002b36", ink: "#93a1a1" },
  gruvbox: { label: "Gruvbox Dark", paper: "#282828", ink: "#ebdbb2" },
};

// [r, g, b] in 0..1 from "#rrggbb".
export function rgb(hex) {
  if (typeof hex !== "string" || !/^#[0-9a-fA-F]{6}$/.test(hex)) {
    throw new Error(`not a #rrggbb colour: ${hex}`);
  }
  const value = parseInt(hex.slice(1), 16);
  return [((value >> 16) & 255) / 255, ((value >> 8) & 255) / 255, (value & 255) / 255];
}

// Relative luminance, for telling dark paper from light.
export function luminance(hex) {
  const [r, g, b] = rgb(hex);
  return 0.2126 * r + 0.7152 * g + 0.0722 * b;
}
