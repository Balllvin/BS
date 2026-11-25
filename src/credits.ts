import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { PACKAGE_ROOT, NAME, VERSION } from './brand.js';

/** The about screen shows CREDITS.md verbatim so attribution lives in one file. */
export const CREDITS_TEXT: string = (() => {
  try { return `${NAME} v${VERSION}\n\n` + readFileSync(join(PACKAGE_ROOT, 'CREDITS.md'), 'utf8'); }
  catch { return `${NAME} v${VERSION}\n\nSee CREDITS.md in the package.`; }
})();
