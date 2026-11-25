// Issue 22: select, send now, edit, and remove a queued prompt. Pure operations, no TUI.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { selectQueue, moveQueue, sendNow, editQueue, removeQueue, queueAction } from '../src/tui/queue.ts';

const item = (text, images = []) => ({ text, images });

test('select clamps; arrows enter at the end and fall off either end', () => {
  assert.equal(selectQueue(0, 0), -1);
  assert.equal(selectQueue(3, 5), 2);
  assert.equal(selectQueue(3, -2), 0);
  assert.equal(selectQueue(3, 1.9), 1);
  assert.equal(selectQueue(3, Number.NaN), 0);
  assert.equal(moveQueue(3, -1, -1), 2);
  assert.equal(moveQueue(3, -1, 1), -1);
  assert.equal(moveQueue(3, 1, -1), 0);
  assert.equal(moveQueue(3, 1, 1), 2);
  assert.equal(moveQueue(3, 0, -1), -1);
  assert.equal(moveQueue(3, 2, 1), -1);
  assert.equal(moveQueue(0, 0, -1), -1);
});

test('send now, edit, and remove take that item out and leave the rest in order', () => {
  const items = [item('a', ['img-a']), item('b', ['img-b']), item('c')];
  const sent = sendNow(items, 1);
  assert.equal(sent.item, items[1]);
  assert.equal(sent.item.text, 'b');
  assert.deepEqual(sent.item.images, ['img-b']);
  assert.deepEqual(sent.items.map((x) => x.text), ['a', 'c']);
  assert.equal(sent.index, 1);
  assert.deepEqual(items.map((x) => x.text), ['a', 'b', 'c']);

  const edited = editQueue(items, 0);
  assert.equal(edited.text, 'a');
  assert.deepEqual(edited.item.images, ['img-a']);
  assert.deepEqual(edited.items.map((x) => x.text), ['b', 'c']);
  assert.equal(edited.index, 0);

  const removed = removeQueue(items, 2);
  assert.equal(removed.item.text, 'c');
  assert.deepEqual(removed.items.map((x) => x.text), ['a', 'b']);
  assert.equal(removed.index, 1);

  const only = sendNow([item('only')], 0);
  assert.deepEqual(only.items, []);
  assert.equal(only.index, -1);
  assert.equal(only.item.text, 'only');

  for (const fn of [sendNow, editQueue, removeQueue]) {
    assert.equal(fn(items, -1), null);
    assert.equal(fn(items, 3), null);
    assert.equal(fn(items, 1.5), null);
    assert.deepEqual(items.map((x) => x.text), ['a', 'b', 'c']);
  }
});

test('queue keys: Enter sends now, e edits, x or Backspace removes, Esc leaves, chords are not queue keys', () => {
  assert.equal(queueAction({ upArrow: true }), 'up');
  assert.equal(queueAction({}, 'k'), 'up');
  assert.equal(queueAction({ downArrow: true }), 'down');
  assert.equal(queueAction({}, 'j'), 'down');
  assert.equal(queueAction({ return: true }), 'send-now');
  assert.equal(queueAction({}, 'e'), 'edit');
  assert.equal(queueAction({}, 'x'), 'remove');
  assert.equal(queueAction({ backspace: true }), 'remove');
  assert.equal(queueAction({ delete: true }), 'remove');
  assert.equal(queueAction({ escape: true }), 'leave');
  assert.equal(queueAction({ ctrl: true, return: true }, 'x'), null);
  assert.equal(queueAction({ meta: true }, 'e'), null);
  assert.equal(queueAction({}, 'a'), null);
});
