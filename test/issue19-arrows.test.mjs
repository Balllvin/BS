// Issue 19: ↑/↓ move by visual row when a width is passed. Only the first or last visual row falls through to history.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { historyKey, verticalMove } from '../src/tui/keymap.ts';

const H = ['third', 'second'];

test('soft wrap: width 10, text longer than 10, no newline', () => {
  const text = '0123456789ABCDEF'; // 16 columns, no newline
  assert.ok(text.length > 10);
  assert.equal(text.includes('\n'), false);

  assert.equal(verticalMove(text, 12, -1), null, 'no width: one logical line, up falls through');
  assert.equal(verticalMove(text, 12, -1, 10), 2, 'up one visual row, column kept');
  assert.equal(verticalMove(text, 2, 1, 10), 12, 'down one visual row, column kept');
  assert.equal(verticalMove(text, 2, -1, 10), null, 'first visual row: up falls through');
  assert.equal(verticalMove(text, 12, 1, 10), null, 'last visual row: down falls through');
  assert.equal(verticalMove(text, 9, 1, 10), 16, 'column clamps to the shorter visual row');
});

test('historyKey uses the width: a middle visual row does not enter history', () => {
  const text = '0123456789ABCDEF';
  let s = historyKey({ input: text, cursor: 12, histIdx: -1, draft: '' }, 'up', H, 10);
  assert.deepEqual(s, { input: text, cursor: 2, histIdx: -1, draft: '' });

  s = historyKey(s, 'up', H, 10);
  assert.equal(s.cursor, 0, 'first visual row, not at column 0: to the start before history');
  assert.equal(s.histIdx, -1);
  s = historyKey(s, 'up', H, 10);
  assert.deepEqual([s.input, s.histIdx, s.draft], ['third', 0, text], 'only then history');

  s = historyKey({ input: text, cursor: 12, histIdx: -1, draft: '' }, 'down', H, 10);
  assert.equal(s.cursor, text.length, 'last visual row: down goes to the end, not history');
  assert.equal(s.histIdx, -1);
  assert.equal(historyKey(s, 'down', H, 10), null, 'already at the end: nothing to do');
});

test('width still walks hard newlines, and only the edge visual row leaves a history entry', () => {
  // "0123456789AB\nxy" — first logical line wraps, then a short line.
  assert.equal(verticalMove('0123456789AB\nxy', 14, -1, 10), 11, 'up across a newline keeps the column');
  assert.equal(verticalMove('ab\ncdef', 6, -1, 80), 2, 'width wider than the line: same as a logical move');

  const text = '0123456789ABCDEF';
  let s = historyKey({ input: text, cursor: 3, histIdx: 0, draft: 'draft' }, 'down', H, 10);
  assert.equal(s.cursor, 13);
  assert.equal(s.histIdx, 0, 'middle visual row stays on this history entry');
  s = historyKey(s, 'down', H, 10);
  assert.deepEqual([s.input, s.histIdx], ['draft', -1], 'last visual row falls through to the draft');
});
