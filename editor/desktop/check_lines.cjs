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

// The native editor must replay an exact replacement even if the changed
// range differs from the selection (e.g. multiline indent or Backspace).
const historyCode = html.slice(html.indexOf('const past=[]'), html.indexOf("src.addEventListener('beforeinput'"));
const saved = '';
const edits = eval(historyCode + '\n({rememberSelection, recordEdit, replayEdit, resetHistory})');
src.setSelectionRange = (a,b) => {src.selectionStart=a;src.selectionEnd=b};
src.setRangeText = (value,a,b) => {src.value=src.value.slice(0,a)+value+src.value.slice(b)};
src.oninput = event => assert.equal(event.replay,true);
for (let i=0;i<1000;i++) {
  const original = 'abc\n\\[\nx+y\n\\]\nend';
  edits.resetHistory();
  src.value=original;
  const a=random(original.length), b=a+random(original.length-a+1);
  src.setSelectionRange(a,b);edits.rememberSelection();
  const start=random(a+1),stop=b+random(original.length-b+1);
  const insert=['','\n','β','🌙','  x\n  y'][random(5)];
  src.setRangeText(insert,start,stop);
  const result=src.value;
  src.setSelectionRange(start+insert.length,start+insert.length);
  edits.recordEdit(original,result);
  edits.replayEdit(false);assert.equal(src.value,original);
  edits.replayEdit(true);assert.equal(src.value,result);
}
