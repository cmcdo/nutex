// Draws nutex's glyph pages (engine/tex/glyphs.c).
//
// pdf.js prepares every new PDF from scratch (its content stream, then its
// fonts converted and loaded), about 8 ms for a dense page before a pixel is
// drawn. A glyph page is the same page as a list of positioned glyphs, rules
// and fill colours; the outlines of each font come once, as their own file,
// and are kept here as Path2D. A page already on screen is not drawn again
// whole: its lines are compared with the new page's, and only the area of the
// lines that differ is cleared and drawn (about 0.2 ms for an edit in a
// paragraph, against 5 ms for a whole dense page).
//
// Both files are little-endian. Lengths in a page are TeX scaled points (sp),
// from the page's top-left corner, y down; outlines are in glyph units, y up.

// Changed areas covering more than this part of the page are not worth
// clearing one by one: the whole page is drawn instead.
const FULL_REDRAW_AREA_FRACTION = 0.5;

// One big point in scaled points: 65,536 sp = 1 pt, 72.27 pt = 72 bp.
export const SP_PER_BP = (65536 * 72.27) / 72;

const PAGE_HEADER_BYTES = 32;
const FONT_HEADER_BYTES = 44;
const RECORD_BYTES = 12;
const FONT_GLYPH_BYTES = 20;
const SLOT_RULE = 0xff01;
const SLOT_COLOR = 0xff02;
const FIRST_SPECIAL_SLOT = 0xff00;
const COMMAND_MOVETO = 0;
const COMMAND_LINETO = 1;
const COMMAND_CURVETO = 2;
const COMMAND_CLOSEPATH = 3;

function magicOf(view) {
  return String.fromCharCode(view.getUint8(0), view.getUint8(1), view.getUint8(2), view.getUint8(3));
}

// ---------------------------------------------------------------- fonts

// The fonts of one nutex process, by the id its `font` lines give.
export class FontCache {
  constructor() {
    // font id -> { matrix, glyphs: Map(code -> { path, x0, y0, x1, y1, empty }) }
    this.fonts = new Map();
  }

  // Decodes a font file (NUGF). Throws on a damaged file: a font drawn wrong
  // is worse than a page drawn by pdf.js.
  add(fontId, buffer) {
    this.fonts.set(fontId, decodeFont(buffer));
  }

  // A new nutex process numbers its fonts from 1 again.
  clear() {
    this.fonts.clear();
  }

  get(fontId) {
    const font = this.fonts.get(fontId);
    if (font === undefined) {
      return null;
    }
    return font;
  }
}

function decodeFont(buffer) {
  if (buffer.byteLength < FONT_HEADER_BYTES) {
    throw new Error(`font file of ${buffer.byteLength} bytes is too short`);
  }
  const view = new DataView(buffer);
  if (magicOf(view) !== "NUGF") {
    throw new Error("not a font file (magic is not NUGF)");
  }
  const version = view.getUint32(4, true);
  if (version !== 1) {
    throw new Error(`font file version ${version}, expected 1`);
  }
  const glyphCount = view.getUint32(8, true);
  const commandCount = view.getUint32(12, true);
  const coordinateCount = view.getUint32(16, true);
  const coordinatesAt = FONT_HEADER_BYTES + FONT_GLYPH_BYTES * glyphCount;
  const commandsAt = coordinatesAt + 4 * coordinateCount;
  const expectedBytes = commandsAt + commandCount;
  if (buffer.byteLength !== expectedBytes) {
    throw new Error(`font file is ${buffer.byteLength} bytes, its header says ${expectedBytes}`);
  }
  const matrix = [];
  for (let i = 0; i < 6; i++) {
    const value = view.getFloat32(20 + 4 * i, true);
    if (!Number.isFinite(value)) {
      throw new Error("font matrix is not finite");
    }
    matrix.push(value);
  }
  const coordinates = new Float32Array(buffer.slice(coordinatesAt, commandsAt));
  const commands = new Uint8Array(buffer, commandsAt, commandCount);

  const glyphs = new Map();
  for (let i = 0; i < glyphCount; i++) {
    const at = FONT_HEADER_BYTES + FONT_GLYPH_BYTES * i;
    const code = view.getUint16(at, true);
    const firstCommand = view.getUint32(at + 8, true);
    const ownCommands = view.getUint32(at + 12, true);
    const firstCoordinate = view.getUint32(at + 16, true);
    if (firstCommand + ownCommands > commandCount) {
      throw new Error(`glyph ${code}: commands beyond the file`);
    }
    glyphs.set(code, buildOutline(code, commands, firstCommand, ownCommands, coordinates, firstCoordinate));
  }
  return { matrix: matrix, glyphs: glyphs };
}

// A glyph's commands as a Path2D, with the box around every point of it,
// control points included (a curve stays inside its control points).
function buildOutline(code, commands, firstCommand, ownCommands, coordinates, firstCoordinate) {
  const path = new Path2D();
  let at = firstCoordinate;
  let x0 = Infinity;
  let y0 = Infinity;
  let x1 = -Infinity;
  let y1 = -Infinity;
  const take = (count) => {
    if (at + count > coordinates.length) {
      throw new Error(`glyph ${code}: coordinates beyond the file`);
    }
    const values = coordinates.subarray(at, at + count);
    for (let i = 0; i < count; i += 2) {
      if (!Number.isFinite(values[i]) || !Number.isFinite(values[i + 1])) {
        throw new Error(`glyph ${code}: a coordinate is not finite`);
      }
      x0 = Math.min(x0, values[i]);
      x1 = Math.max(x1, values[i]);
      y0 = Math.min(y0, values[i + 1]);
      y1 = Math.max(y1, values[i + 1]);
    }
    at += count;
    return values;
  };
  for (let i = firstCommand; i < firstCommand + ownCommands; i++) {
    const command = commands[i];
    if (command === COMMAND_MOVETO) {
      const p = take(2);
      path.moveTo(p[0], p[1]);
    } else if (command === COMMAND_LINETO) {
      const p = take(2);
      path.lineTo(p[0], p[1]);
    } else if (command === COMMAND_CURVETO) {
      const p = take(6);
      path.bezierCurveTo(p[0], p[1], p[2], p[3], p[4], p[5]);
    } else if (command === COMMAND_CLOSEPATH) {
      path.closePath();
    } else {
      throw new Error(`glyph ${code}: unknown path command ${command}`);
    }
  }
  if (x0 === Infinity) {
    // No ink (a space).
    return { path: path, x0: 0, y0: 0, x1: 0, y1: 0, empty: true };
  }
  return { path: path, x0: x0, y0: y0, x1: x1, y1: y1, empty: false };
}

// ---------------------------------------------------------------- pages

// Decodes a page file (NUGP) into
//   { width_sp, height_sp, faces: [{ font, size, hscale }], items }
// items in drawing order:
//   { kind: "glyph", face, code, x, y, color }   origin on the baseline
//   { kind: "rule", x, y, w, h, color }          (x, y) its top-left corner
// color is a CSS colour. Throws on a damaged file.
export function decodePage(buffer) {
  if (buffer.byteLength < PAGE_HEADER_BYTES) {
    throw new Error(`page file of ${buffer.byteLength} bytes is too short`);
  }
  const view = new DataView(buffer);
  if (magicOf(view) !== "NUGP") {
    throw new Error("not a glyph page (magic is not NUGP)");
  }
  const version = view.getUint32(4, true);
  if (version !== 1) {
    throw new Error(`glyph page version ${version}, expected 1`);
  }
  const width_sp = view.getInt32(8, true);
  const height_sp = view.getInt32(12, true);
  const faceCount = view.getUint32(16, true);
  const slotCount = view.getUint32(20, true);
  if (!(width_sp > 0) || !(height_sp > 0)) {
    throw new Error(`glyph page of ${width_sp} x ${height_sp} sp`);
  }
  const expectedBytes = PAGE_HEADER_BYTES + RECORD_BYTES * (faceCount + slotCount);
  if (buffer.byteLength !== expectedBytes) {
    throw new Error(`glyph page is ${buffer.byteLength} bytes, its header says ${expectedBytes}`);
  }

  const faces = [];
  for (let i = 0; i < faceCount; i++) {
    const at = PAGE_HEADER_BYTES + RECORD_BYTES * i;
    faces.push({
      font: view.getUint16(at, true),
      size: view.getInt32(at + 4, true),
      hscale: view.getInt32(at + 8, true),
    });
  }

  const items = [];
  let color = "#000000";
  const slotsAt = PAGE_HEADER_BYTES + RECORD_BYTES * faceCount;
  for (let i = 0; i < slotCount; i++) {
    const at = slotsAt + RECORD_BYTES * i;
    const a = view.getUint16(at, true);
    const b = view.getUint16(at + 2, true);
    const c = view.getInt32(at + 4, true);
    const d = view.getInt32(at + 8, true);
    if (a < FIRST_SPECIAL_SLOT) {
      if (a >= faceCount) {
        throw new Error(`slot ${i}: face ${a} of ${faceCount}`);
      }
      items.push({ kind: "glyph", face: a, code: b, x: c, y: d, color: color });
    } else if (a === SLOT_RULE) {
      if (i + 1 >= slotCount) {
        throw new Error(`slot ${i}: a rule without its size`);
      }
      const w = view.getInt32(at + 16, true);
      const h = view.getInt32(at + 20, true);
      if (view.getUint32(at + 12, true) !== 0 || w < 0 || h < 0) {
        throw new Error(`slot ${i}: a bad rule size`);
      }
      items.push({ kind: "rule", x: c, y: d, w: w, h: h, color: color });
      i += 1;
    } else if (a === SLOT_COLOR) {
      color = "#" + (c >>> 0).toString(16).padStart(6, "0");
    } else {
      throw new Error(`slot ${i}: unknown kind 0x${a.toString(16)}`);
    }
  }
  return { width_sp: width_sp, height_sp: height_sp, faces: faces, items: items };
}

// Per page: its items' ink boxes and its lines, worked out once per page and
// font cache.
const prepared = new WeakMap();

// A page ready to draw: { boxes, lines } or { error }.
//   boxes[i]: the ink box of items[i] in sp, { x0, y0, x1, y1 }, y down;
//     null for a glyph without ink (a space, or a code its font has no
//     outline for: the PDF draws nothing for it either).
//   lines: Map(signature -> { count, boxes }): a line is the glyphs on one
//     baseline (or one rule); its signature says everything about how it
//     looks, so two lines with the same signature draw the same pixels.
function prepare(page, fonts) {
  const done = prepared.get(page);
  if (done !== undefined && done.fonts === fonts) {
    return done.result;
  }
  const result = prepareNow(page, fonts);
  prepared.set(page, { fonts: fonts, result: result });
  return result;
}

function prepareNow(page, fonts) {
  const boxes = [];
  // baseline y -> { parts, box }
  const byBaseline = new Map();
  const rules = [];
  for (const item of page.items) {
    if (item.kind === "rule") {
      const box = { x0: item.x, y0: item.y, x1: item.x + item.w, y1: item.y + item.h };
      boxes.push(box);
      rules.push({ signature: `r${item.x},${item.y},${item.w},${item.h},${item.color}`, box: box });
      continue;
    }
    const face = page.faces[item.face];
    const font = fonts.get(face.font);
    if (font === null) {
      return { error: `font ${face.font} was never announced` };
    }
    const glyph = font.glyphs.get(item.code);
    if (glyph === undefined || glyph.empty) {
      boxes.push(null);
      continue;
    }
    const box = glyphBox(item, face, font.matrix, glyph);
    boxes.push(box);
    let line = byBaseline.get(item.y);
    if (line === undefined) {
      line = { parts: [`g${item.y}`], box: { x0: box.x0, y0: box.y0, x1: box.x1, y1: box.y1 } };
      byBaseline.set(item.y, line);
    } else {
      growBox(line.box, box);
    }
    line.parts.push(`${face.font},${face.size},${face.hscale},${item.code},${item.x},${item.color}`);
  }

  const lines = new Map();
  for (const line of byBaseline.values()) {
    addLine(lines, line.parts.join(";"), line.box);
  }
  for (const rule of rules) {
    addLine(lines, rule.signature, rule.box);
  }
  return { boxes: boxes, lines: lines };
}

// The four corners of the glyph's outline box, placed on the page:
//   X = x + S h (a gx + c gy + e),  Y = y - S (b gx + d gy + f).
function glyphBox(item, face, matrix, glyph) {
  const sx = face.size * (face.hscale / 1000);
  const sy = face.size;
  const box = { x0: Infinity, y0: Infinity, x1: -Infinity, y1: -Infinity };
  for (const gx of [glyph.x0, glyph.x1]) {
    for (const gy of [glyph.y0, glyph.y1]) {
      const x = item.x + sx * (matrix[0] * gx + matrix[2] * gy + matrix[4]);
      const y = item.y - sy * (matrix[1] * gx + matrix[3] * gy + matrix[5]);
      box.x0 = Math.min(box.x0, x);
      box.x1 = Math.max(box.x1, x);
      box.y0 = Math.min(box.y0, y);
      box.y1 = Math.max(box.y1, y);
    }
  }
  return box;
}

function addLine(lines, signature, box) {
  let entry = lines.get(signature);
  if (entry === undefined) {
    entry = { count: 0, boxes: [] };
    lines.set(signature, entry);
  }
  entry.count += 1;
  entry.boxes.push(box);
}

function growBox(box, other) {
  box.x0 = Math.min(box.x0, other.x0);
  box.y0 = Math.min(box.y0, other.y0);
  box.x1 = Math.max(box.x1, other.x1);
  box.y1 = Math.max(box.y1, other.y1);
}

// The boxes of the lines one page has and the other does not (counted, so
// two identical lines on a page are matched one for one).
function changedBoxes(oldLines, newLines) {
  const changed = [];
  collectUnmatched(oldLines, newLines, changed);
  collectUnmatched(newLines, oldLines, changed);
  return changed;
}

function collectUnmatched(from, against, out) {
  for (const [signature, entry] of from) {
    const other = against.get(signature);
    let matched = 0;
    if (other !== undefined) {
      matched = other.count;
    }
    // Lines with one signature are drawn at the same place (the baseline and
    // every position are in it), so which copies count as unmatched does not
    // matter: their boxes are the same.
    for (let i = matched; i < entry.count; i++) {
      out.push(entry.boxes[i]);
    }
  }
}

// ---------------------------------------------------------------- drawing

// Draws `page` (from decodePage) on `canvas`, already sized, at pxPerSp
// device pixels per scaled point. `previous` is what the canvas shows:
// { page, pxPerSp } drawn by drawPage with the same fonts, or null; when it is
// a page of the same size at the same scale, only what changed is drawn.
//
// Returns { mode: "full" | "changed" | "same", items } on success, or
// { error } when the page cannot be drawn (a font never announced); on error
// the canvas is untouched.
export function drawPage(canvas, page, fonts, pxPerSp, previous) {
  const next = prepare(page, fonts);
  if (next.error !== undefined) {
    return { error: next.error };
  }
  const ctx = canvas.getContext("2d");

  let canDiff = previous !== null && previous.pxPerSp === pxPerSp;
  if (canDiff) {
    canDiff = previous.page.width_sp === page.width_sp && previous.page.height_sp === page.height_sp;
  }
  let old = null;
  if (canDiff) {
    old = prepare(previous.page, fonts);
    if (old.error !== undefined) {
      canDiff = false;
    }
  }
  if (!canDiff) {
    return drawWhole(ctx, canvas, page, next, fonts, pxPerSp);
  }

  const changed = changedBoxes(old.lines, next.lines);
  if (changed.length === 0) {
    return { mode: "same", items: 0 };
  }
  // Snap each box outward to whole device pixels, one pixel more for the
  // anti-aliased edge of the ink.
  const rects = [];
  let area = 0;
  for (const box of changed) {
    const rect = {
      x0: Math.max(0, Math.floor(box.x0 * pxPerSp) - 1),
      y0: Math.max(0, Math.floor(box.y0 * pxPerSp) - 1),
      x1: Math.min(canvas.width, Math.ceil(box.x1 * pxPerSp) + 1),
      y1: Math.min(canvas.height, Math.ceil(box.y1 * pxPerSp) + 1),
    };
    if (rect.x1 <= rect.x0 || rect.y1 <= rect.y0) {
      continue;
    }
    rects.push(rect);
    area += (rect.x1 - rect.x0) * (rect.y1 - rect.y0);
  }
  if (area > FULL_REDRAW_AREA_FRACTION * canvas.width * canvas.height) {
    return drawWhole(ctx, canvas, page, next, fonts, pxPerSp);
  }

  const clip = new Path2D();
  for (const rect of rects) {
    clip.rect(rect.x0, rect.y0, rect.x1 - rect.x0, rect.y1 - rect.y0);
  }
  ctx.save();
  ctx.setTransform(1, 0, 0, 1, 0, 0);
  ctx.clip(clip);
  ctx.fillStyle = "#ffffff";
  ctx.fill(clip);
  // Every item whose ink (with its anti-aliased edge) reaches a cleared
  // rectangle is drawn again, in page order, so each cleared pixel ends up
  // as a whole-page draw would leave it.
  const keep = [];
  for (let i = 0; i < page.items.length; i++) {
    const box = next.boxes[i];
    if (box !== null && touchesAny(box, pxPerSp, rects)) {
      keep.push(i);
    }
  }
  drawItems(ctx, page, keep, fonts, pxPerSp);
  ctx.restore();
  return { mode: "changed", items: keep.length };
}

function drawWhole(ctx, canvas, page, next, fonts, pxPerSp) {
  ctx.save();
  ctx.setTransform(1, 0, 0, 1, 0, 0);
  ctx.fillStyle = "#ffffff";
  ctx.fillRect(0, 0, canvas.width, canvas.height);
  const all = [];
  for (let i = 0; i < page.items.length; i++) {
    if (next.boxes[i] !== null) {
      all.push(i);
    }
  }
  drawItems(ctx, page, all, fonts, pxPerSp);
  ctx.restore();
  return { mode: "full", items: all.length };
}

function touchesAny(box, pxPerSp, rects) {
  const x0 = Math.floor(box.x0 * pxPerSp) - 1;
  const y0 = Math.floor(box.y0 * pxPerSp) - 1;
  const x1 = Math.ceil(box.x1 * pxPerSp) + 1;
  const y1 = Math.ceil(box.y1 * pxPerSp) + 1;
  for (const rect of rects) {
    if (x0 < rect.x1 && x1 > rect.x0 && y0 < rect.y1 && y1 > rect.y0) {
      return true;
    }
  }
  return false;
}

// The transform per glyph is the one nutex documents: with k = pxPerSp and
// h = H/1000, setTransform(k S h a, -k S b, k S h c, -k S d, k (x + S h e),
// k (y - S f)), filled with the nonzero rule.
function drawItems(ctx, page, indices, fonts, pxPerSp) {
  const k = pxPerSp;
  let color = null;
  for (const i of indices) {
    const item = page.items[i];
    if (item.color !== color) {
      ctx.fillStyle = item.color;
      color = item.color;
    }
    if (item.kind === "rule") {
      ctx.setTransform(1, 0, 0, 1, 0, 0);
      ctx.fillRect(item.x * k, item.y * k, item.w * k, item.h * k);
      continue;
    }
    const face = page.faces[item.face];
    const font = fonts.get(face.font);
    const glyph = font.glyphs.get(item.code);
    const m = font.matrix;
    const s = face.size;
    const h = face.hscale / 1000;
    ctx.setTransform(
      k * s * h * m[0],
      -k * s * m[1],
      k * s * h * m[2],
      -k * s * m[3],
      k * (item.x + s * h * m[4]),
      k * (item.y - s * m[5]),
    );
    ctx.fill(glyph.path, "nonzero");
  }
}
