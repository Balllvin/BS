/**
 * Opt-in startup trace: BS_PERF_TRACE=<file> appends "<ms since process start> <phase>" lines.
 * Off by default (one env read); used by scripts/bench.mjs and when chasing a slow start.
 */
import { appendFileSync } from 'node:fs';

const file = process.env.BS_PERF_TRACE;
export function mark(phase: string): void {
  if (!file) return;
  try { appendFileSync(file, `${(performance.timeOrigin + performance.now()).toFixed(1)} ${process.pid} ${phase}\n`); } catch { /* tracing only */ }
}
