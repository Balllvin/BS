import { readdirSync, rmSync, statSync } from 'node:fs';
import { join } from 'node:path';
import { paths } from './config.js';

/**
 * ~/.bs/kv-cache holds KV-cache slot dumps a local model server writes (llama.cpp
 * `--slot-save-path`, via POST /slots/{id}?action=save). The server does the offload;
 * BS owns the expiry: files untouched for kv_cache_ttl hours are dead context and are
 * removed, so a long-idle session does not leave gigabytes on the SSD. ttlHours 0 or
 * less keeps everything. Returns how many files went away.
 */
export function sweepKvCache(ttlHours: number, now = Date.now()): number {
  if (ttlHours <= 0) return 0;
  let names: string[];
  try { names = readdirSync(paths.kvCache); } catch { return 0; }
  const cutoff = now - ttlHours * 3600_000;
  let gone = 0;
  for (const name of names) {
    const file = join(paths.kvCache, name);
    try {
      if (statSync(file).mtimeMs < cutoff) { rmSync(file, { force: true }); gone++; }
    } catch { /* a file the server is writing right now — leave it */ }
  }
  return gone;
}
