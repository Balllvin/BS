import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { dirname, join } from 'node:path';

export const NAME = 'BS';
/** The terminal command. `bs` collides with BSD battleship (/usr/games/bs) and the npm `bs` package, so the command is `bscode`. */
export const COMMAND = 'bscode';
export const PACKAGE_ROOT = join(dirname(fileURLToPath(import.meta.url)), '..');

export const VERSION: string = (() => {
  try {
    return JSON.parse(readFileSync(join(PACKAGE_ROOT, 'package.json'), 'utf8')).version;
  } catch {
    return '0.0.0';
  }
})();

/** The BS wordmark. Block letters, 6 rows, drawn for the welcome hero box. */
export const LOGO: string[] = [
  '██████╗ ███████╗',
  '██╔══██╗██╔════╝',
  '██████╔╝███████╗',
  '██╔══██╗╚════██║',
  '██████╔╝███████║',
  '╚═════╝ ╚══════╝',
];

/** Plain-ASCII fallback for terminals without box-drawing glyphs (BS_ASCII=1). */
export const LOGO_ASCII: string[] = [
  ' ____   ____ ',
  '| __ ) / ___|',
  '|  _ \\ \\___ \\',
  '| |_) | ___) |',
  '|____/ |____/ ',
];

export const SUBTITLE = 'Type a task, or /help for commands. Shift+Tab switches mode.';
