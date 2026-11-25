/**
 * Queued prompts (issue 22). Pure: the caller owns the array and the selected index.
 * Send-now only takes the item out. The caller must cancel the running turn, then run
 * the returned text. Do not use the Ctrl+C / Ctrl+X path for that: it clears the whole queue.
 */
export interface QueueKey {
  upArrow?: boolean;
  downArrow?: boolean;
  return?: boolean;
  escape?: boolean;
  backspace?: boolean;
  delete?: boolean;
  ctrl?: boolean;
  meta?: boolean;
}

export type QueueAction = 'up' | 'down' | 'send-now' | 'edit' | 'remove' | 'leave';

export interface QueueOp<T> {
  /** The item that left the queue. Same object the caller stored. */
  item: T;
  /** The queue without that item. The input array is not mutated. */
  items: T[];
  /** Selection after the removal: the item that slid into this slot, the new last, or -1. */
  index: number;
}

/** Highlight `index`, clamped. Empty queue is -1. A non-finite index highlights the first item. */
export function selectQueue(length: number, index: number): number {
  if (length <= 0) return -1;
  if (!Number.isFinite(index)) return 0;
  return Math.min(length - 1, Math.max(0, Math.trunc(index)));
}

/**
 * ↑ is -1, ↓ is +1. No selection is -1. Up from none enters at the last item (nearest the prompt).
 * Moving off either end returns -1 so the caller can leave the list.
 */
export function moveQueue(length: number, index: number, dir: -1 | 1): number {
  if (length <= 0) return -1;
  if (!Number.isInteger(index) || index < 0 || index >= length) return dir < 0 ? length - 1 : -1;
  const next = index + dir;
  return next < 0 || next >= length ? -1 : next;
}

function take<T>(items: readonly T[], index: number): QueueOp<T> | null {
  if (!Number.isInteger(index) || index < 0 || index >= items.length) return null;
  const next = items.slice(0, index).concat(items.slice(index + 1));
  return { item: items[index], items: next, index: next.length ? Math.min(index, next.length - 1) : -1 };
}

/** That item leaves the queue and is the one to send. A bad index removes nothing. */
export function sendNow<T extends { text: string }>(items: readonly T[], index: number): QueueOp<T> | null {
  return take(items, index);
}

/** Enter on an empty prompt sends the selected row, or the top row. A typed prompt is a normal submit. */
export function enterQueue(input: string, length: number, index: number, _busy = false): number | null {
  if (input.trim() || length <= 0) return null;
  if (index >= 0 && index < length) return index;
  return 0;
}

/** Send-now chord: the draft, else the selected row, else the top row. */
export function injectTarget(input: string, length: number, index: number): { kind: 'composer' } | { kind: 'item'; index: number } | null {
  if (input.trim()) return { kind: 'composer' };
  if (length <= 0) return null;
  return { kind: 'item', index: index >= 0 && index < length ? index : 0 };
}

/** That item leaves the queue. `text` is what the prompt should show. */
export function editQueue<T extends { text: string }>(items: readonly T[], index: number): (QueueOp<T> & { text: string }) | null {
  const op = take(items, index);
  if (!op) return null;
  return { ...op, text: op.item.text };
}

/** That item leaves the queue. */
export function removeQueue<T extends { text: string }>(items: readonly T[], index: number): QueueOp<T> | null {
  return take(items, index);
}

/**
 * Keys while a queued item is selected and the prompt is empty. Null means not a queue key.
 * Chords are never queue keys, so Ctrl+X still stops the turn.
 */
export function queueAction(key: QueueKey, ch = ''): QueueAction | null {
  if (key.ctrl || key.meta) return null;
  if (key.upArrow || ch === 'k') return 'up';
  if (key.downArrow || ch === 'j') return 'down';
  if (key.return) return 'send-now';
  if (key.escape) return 'leave';
  if (key.backspace || key.delete || ch === 'x') return 'remove';
  if (ch === 'e') return 'edit';
  return null;
}
