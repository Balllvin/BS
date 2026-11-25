/**
 * Chat viewport scroll state (v0.2.24). The chat is a list of already-wrapped rows; the viewport shows
 * `height` of them. `fromBottom` is how many rows sit below the viewport. At 0 the view follows the stream;
 * once the user scrolls up, new rows no longer move what they are reading (fromBottom grows with them) and
 * are counted in `unseen` for the "new messages" hint, until they come back to the bottom.
 */
export interface ScrollState { fromBottom: number; total: number; unseen: number }

export const SCROLL_START: ScrollState = { fromBottom: 0, total: 0, unseen: 0 };
/** Rows one mouse-wheel notch moves. */
export const WHEEL_ROWS = 3;

const maxFrom = (total: number, height: number) => Math.max(0, total - height);

/** The transcript now has `total` rows: keep a scrolled-up view where it is, follow the stream otherwise. */
export function syncTotal(s: ScrollState, total: number, height: number): ScrollState {
  if (total === s.total) {
    const fb = Math.min(s.fromBottom, maxFrom(total, height));
    return fb === s.fromBottom ? s : { ...s, fromBottom: fb, unseen: fb ? s.unseen : 0 };
  }
  if (s.fromBottom === 0) return { fromBottom: 0, total, unseen: 0 };
  const grew = total - s.total;
  const fb = Math.max(0, Math.min(s.fromBottom + grew, maxFrom(total, height)));
  return { fromBottom: fb, total, unseen: fb ? Math.max(0, s.unseen + Math.max(0, grew)) : 0 };
}

/** Scroll by `rows` (positive = up, toward older rows). */
export function scrollBy(s: ScrollState, rows: number, height: number): ScrollState {
  const fb = Math.max(0, Math.min(s.fromBottom + rows, maxFrom(s.total, height)));
  if (fb === s.fromBottom) return s;
  // Scrolling down past what was new counts it as seen.
  const unseen = fb === 0 ? 0 : Math.min(s.unseen, fb);
  return { ...s, fromBottom: fb, unseen };
}

export function pageRows(height: number): number { return Math.max(1, height - 2); }
export function toTop(s: ScrollState, height: number): ScrollState { return scrollBy(s, s.total, height); }
export function toBottom(s: ScrollState): ScrollState { return s.fromBottom || s.unseen ? { ...s, fromBottom: 0, unseen: 0 } : s; }

/** Index range [start, end) of the rows on screen. */
export function windowOf(s: ScrollState, height: number): { start: number; end: number } {
  const fb = Math.min(s.fromBottom, maxFrom(s.total, height));
  const end = s.total - fb;
  return { start: Math.max(0, end - height), end };
}

/** Scrollbar thumb as [first row, row count] inside a track of `height` rows, or null when everything fits. */
export function thumbOf(s: ScrollState, height: number): [number, number] | null {
  if (s.total <= height || height < 2) return null;
  const size = Math.max(1, Math.round((height * height) / s.total));
  const { start } = windowOf(s, height);
  const span = s.total - height;
  const pos = Math.round(((height - size) * start) / span);
  return [Math.min(height - size, Math.max(0, pos)), size];
}
