// Optional Node test: run the editor's actual line index against a fresh split.
const assert = require('node:assert/strict');
const html = require('node:fs').readFileSync(__dirname + '/app.html', 'utf8');
const src = {style: {}}, area = {width: 400, height: 490};
const gutter = 56, inset = 20, lineStep = 24, advance = 9.03;
const painted = new Map();
let rows = [], starts = [], activeLine = 0, sourceText = '';
function highlight() {
  painted.clear();
  rows.forEach((s, i) => painted.set(i, s));
}
function updateRow(i) { painted.set(i, rows[i]); }
const math = html.slice(html.indexOf('const mathAt='), html.indexOf('function colourLine'));
const code = math + html.slice(html.indexOf('let longest=0;'), html.indexOf('// The transparent textarea'));
const editor = eval(code + '\n({mathAt, mathAfter, refreshCode, editCode, cursor, lineStart, width:()=>longest})');
src.value = 'Text\n\\[\na^2=1 % \\]\n\\frac{1}{2}\n\\]\nDone';
editor.refreshCode(area);
assert.deepEqual(editor.mathAt, ['', '', '\\]', '\\]', '\\]', '', '']);
activeLine = 1;
src.value = src.value.replace('\\[', '\\\\[');
editor.editCode(area);
assert.ok(editor.mathAt.every(mode => !mode));
let seed = 1234;
function random(n) {
  seed = seed * 16807 % 2147483647;
  return seed % n;
}
src.value = 'abc\ndef\nxyz';
editor.refreshCode(area);
for (let j = 0; j < 10000; j++) {
  activeLine = random(rows.length);
  let at = editor.lineStart(activeLine) + random(rows[activeLine].length + 1);
  if (random(10) === 0) at = random(src.value.length + 1);
  const edits = ['x', 'α', '🌙', '\n', 'u\nv', '', '', '%', '{}', 'foo', '\\[', '\\]', '$', '\\%'];
  const insert = edits[random(edits.length)];
  src.value = src.value.slice(0, at) + insert + src.value.slice(at + random(4));
  src.selectionEnd = at + insert.length;
  editor.editCode(area);
  const expected = src.value.split('\n');
  assert.deepEqual(rows, expected);
  assert.equal(sourceText, src.value);
  let mode = '';
  let offset = 0;
  expected.forEach((line, i) => {
    assert.equal(painted.get(i), line);
    assert.equal(editor.lineStart(i), offset);
    mode = editor.mathAfter(line, mode);
    assert.equal(editor.mathAt[i + 1], mode);
    offset += line.length + 1;
  });
  assert.equal(editor.width(), Math.max(...expected.map(s => s.length)));
  const prefix = src.value.slice(0, src.selectionEnd).split('\n');
  assert.deepEqual(editor.cursor(), {row: prefix.length - 1, column: prefix.at(-1).length});
}
