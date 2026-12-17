// Loaded only when Vim mode is enabled. The normal editor stays native.
import {EditorState, Compartment} from '@codemirror/state';
import {EditorView, keymap, lineNumbers, drawSelection} from '@codemirror/view';
import {history, defaultKeymap, historyKeymap, indentWithTab} from '@codemirror/commands';
import {HighlightStyle, syntaxHighlighting, StreamLanguage, bracketMatching} from '@codemirror/language';
import {stex} from '@codemirror/legacy-modes/mode/stex';
import {tags} from '@lezer/highlight';
import {vim, Vim} from '@replit/codemirror-vim';

const syntax = HighlightStyle.define([
  {tag: tags.keyword, class: 'keyword'}, {tag: tags.comment, class: 'comment'},
  {tag: [tags.atom, tags.tagName, tags.function(tags.variableName)], class: 'command'},
  {tag: tags.bracket, class: 'brace'}, {tag: tags.number, class: 'number'},
  {tag: tags.string, class: 'math'}, {tag: tags.variableName, class: 'variable'}
]);
Vim.defineEx('write', 'w', () => document.getElementById('save').click());
export function create(parent, doc, anchor, head, numbers, changed) {
  const gutter = new Compartment();
  const view = new EditorView({parent, state: EditorState.create({
    doc, selection: {anchor, head}, extensions: [
      vim({status: true}), history(), drawSelection(), bracketMatching(),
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
