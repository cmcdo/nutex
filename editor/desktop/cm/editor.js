// Loaded only when Vim mode is enabled. The normal editor stays native.
import {EditorState, Compartment, Prec} from '@codemirror/state';
import {EditorView, keymap, lineNumbers, drawSelection} from '@codemirror/view';
import {history, undo, redo, defaultKeymap, historyKeymap, indentWithTab} from '@codemirror/commands';
import {HighlightStyle, indentService, syntaxHighlighting, StreamLanguage, bracketMatching} from '@codemirror/language';
import {stex} from '@codemirror/legacy-modes/mode/stex';
import {tags} from '@lezer/highlight';
import {vim, Vim, getCM} from '@replit/codemirror-vim';

const syntax = HighlightStyle.define([
  {tag: tags.keyword, class: 'keyword'}, {tag: tags.comment, class: 'comment'},
  {tag: [tags.atom, tags.tagName, tags.function(tags.variableName)], class: 'command'},
  {tag: tags.bracket, class: 'brace'}, {tag: tags.number, class: 'number'},
  {tag: tags.string, class: 'math'}, {tag: tags.variableName, class: 'variable'}
]);
// A non-empty indentation also gives Helios a text position for the caret
// on the newly opened line instead of the zero-width empty-line break.
const displayIndent = indentService.of((context, pos) => {
  const line = context.state.doc.lineAt(pos);
  if (pos === line.to && /^\s*\\\[\s*$/.test(line.text)) {
    return context.lineIndent(line.from) + context.unit;
  }
  return null;
});

// Normal-mode `o` after a complete empty pair would normally open a line
// *below* the closing delimiter. Expand only this specific inline form.
function openDisplay(view) {
  const cm = getCM(view), mode = cm?.state.vim;
  const {state} = view, selection = state.selection.main;
  if (!mode || mode.insertMode || mode.visualMode || !selection.empty ||
      state.selection.ranges.length !== 1 || state.readOnly) return false;
  const line = state.doc.lineAt(selection.head);
  const pair = /^(\s*)\\\[\s*\\\]\s*$/.exec(line.text);
  if (!pair) return false;
  const from = line.from + pair[1].length + 2;
  const to = line.from + line.text.lastIndexOf('\\]');
  const body = '\n' + pair[1] + '  ';
  Vim.handleKey(cm, 'i', 'user');
  view.dispatch({changes: {from, to, insert: body + '\n' + pair[1]},
    selection: {anchor: from + body.length}, scrollIntoView: true, userEvent: 'input'});
  return true;
}
Vim.defineEx('write', 'w', () => document.getElementById('save').click());
export function create(parent, doc, anchor, head, numbers, changed) {
  const gutter = new Compartment();
  const view = new EditorView({parent, state: EditorState.create({
    doc, selection: {anchor, head}, extensions: [
      Prec.highest(keymap.of([
        {key: 'Ctrl-z', run: undo, shift: redo},
        {key: 'o', run: openDisplay}
      ])),
      displayIndent, vim({status: true}), history(), drawSelection(), bracketMatching(),
      StreamLanguage.define(stex), syntaxHighlighting(syntax),
      gutter.of(numbers ? lineNumbers() : []),
      keymap.of([...defaultKeymap, ...historyKeymap, indentWithTab]),
      EditorView.updateListener.of(update => {
        if (!update.docChanged && !update.selectionSet) return;
        const {anchor, head} = update.state.selection.main;
        changed(update.docChanged ? update.state.doc.toString() : null, anchor, head);
      })
    ]
  })});
  return {
    focus: () => view.focus(), destroy: () => view.destroy(),
    resize: () => view.requestMeasure(),
    numbers: on => view.dispatch({effects: gutter.reconfigure(on ? lineNumbers() : [])}),
    jump(pos) {
      view.dispatch({selection: {anchor: pos}, scrollIntoView: true});
      view.focus();
    }
  };
}
