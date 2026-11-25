import { test } from 'node:test';
import assert from 'node:assert/strict';
import { clickOffset } from '../src/tui/keymap.ts';

test('a click on a later wrapped row lands in that row', () => {
  const text = '0123456789ABCDEF';
  assert.equal(clickOffset(text, 10, 1, 2), 12);
  assert.equal(clickOffset(text, 10, 0, 3), 3);
});

test('an explicit newline is its own row', () => {
  const text = 'ab\ncd';
  assert.equal(clickOffset(text, 10, 1, 1), 4);
});

test('a wide character takes two columns', () => {
  const text = 'a你b';
  assert.equal(clickOffset(text, 10, 0, 1), 1);
  assert.equal(clickOffset(text, 10, 0, 3), 2);
});
