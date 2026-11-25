// Imported first by cli.ts: turns on Node's V8 code cache so the modules BS loads after startup
// (the TUI's React/ink and the ACP client) skip recompiling on every launch. The cache lives in BS's
// own home (cache/v8, mode 0700), never the shared temp folder, and sandboxed tools cannot see it
// (bs-bridge hides it like the keys). Skipped until the BS home exists; BS_NO_COMPILE_CACHE=1 turns it off.
import * as mod from 'node:module';
import { existsSync, mkdirSync } from 'node:fs';
import { homedir } from 'node:os';
import { join } from 'node:path';

const home = process.env.BS_HOME || join(homedir(), '.bs');
if (!process.env.BS_NO_COMPILE_CACHE && typeof mod.enableCompileCache === 'function' && existsSync(home)) {
  const dir = join(home, 'cache', 'v8');
  try { mkdirSync(dir, { recursive: true, mode: 0o700 }); mod.enableCompileCache(dir); } catch { /* a cold start is fine */ }
  // Write new cache entries once startup is over, not at exit: a first run otherwise spends ~100 ms
  // writing the whole cache while it shuts down. (Later loads are still written at exit.)
  setTimeout(() => { try { mod.flushCompileCache?.(); } catch { /* best effort */ } }, 1500).unref();
}
