/**
 * Image attachments: by path (@file.png, a pasted or dropped path, /image <path>,
 * --image), or from the clipboard (wl-paste/xclip on Linux, pngpaste/osascript on macOS).
 * Images are read locally and sent inline (base64) to the selected model provider only.
 */
import { execFileSync } from 'node:child_process';
import { existsSync, readFileSync, statSync, mkdtempSync, rmSync } from 'node:fs';
import { homedir, tmpdir } from 'node:os';
import { basename, extname, isAbsolute, join, resolve } from 'node:path';

export interface ImageAttachment { path: string; name: string; mimeType: string; data: string; bytes: number }

export const IMAGE_MIME: Record<string, string> = { '.png': 'image/png', '.jpg': 'image/jpeg', '.jpeg': 'image/jpeg', '.webp': 'image/webp', '.gif': 'image/gif' };
/** Providers reject very large inline images; keep well under the common 20 MB request limits. */
export const MAX_IMAGE_BYTES = 8 * 1024 * 1024;

export function isImagePath(p: string): boolean { return extname(p).toLowerCase() in IMAGE_MIME; }

/** Sniff the real type from magic bytes so a renamed file is labelled correctly. */
export function sniffMime(buf: Buffer): string | undefined {
  if (buf.length >= 8 && buf.subarray(0, 8).equals(Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]))) return 'image/png';
  if (buf.length >= 3 && buf[0] === 0xff && buf[1] === 0xd8 && buf[2] === 0xff) return 'image/jpeg';
  if (buf.length >= 6 && /^GIF8[79]a$/.test(buf.subarray(0, 6).toString('latin1'))) return 'image/gif';
  if (buf.length >= 12 && buf.subarray(0, 4).toString('latin1') === 'RIFF' && buf.subarray(8, 12).toString('latin1') === 'WEBP') return 'image/webp';
  return undefined;
}

/** Normalize a typed, pasted or dropped path: quotes, file:// URLs, backslash-escaped spaces, ~. */
export function cleanPath(raw: string, cwd: string): string {
  let p = raw.trim();
  if ((p.startsWith("'") && p.endsWith("'")) || (p.startsWith('"') && p.endsWith('"'))) p = p.slice(1, -1);
  if (p.startsWith('file://')) { try { p = decodeURIComponent(new URL(p).pathname); } catch { p = p.slice(7); } }
  p = p.replace(/\\ /g, ' ');
  if (p === '~' || p.startsWith('~/')) p = join(homedir(), p.slice(1));
  return isAbsolute(p) ? p : resolve(cwd, p);
}

export function loadImage(raw: string, cwd: string): ImageAttachment {
  const path = cleanPath(raw, cwd);
  if (!existsSync(path)) throw new Error(`image not found: ${raw}`);
  const st = statSync(path);
  if (!st.isFile()) throw new Error(`not a file: ${raw}`);
  if (st.size > MAX_IMAGE_BYTES) throw new Error(`image too large (${(st.size / 1048576).toFixed(1)} MB, max ${MAX_IMAGE_BYTES / 1048576} MB): ${basename(path)}`);
  const buf = readFileSync(path);
  const mimeType = sniffMime(buf) ?? IMAGE_MIME[extname(path).toLowerCase()];
  if (!mimeType || !sniffMime(buf)) throw new Error(`not a PNG, JPEG, WebP or GIF image: ${basename(path)}`);
  return { path, name: basename(path), mimeType, data: buf.toString('base64'), bytes: st.size };
}

const AT_TOKEN = /(^|\s)@((?:"[^"]+"|'[^']+'|(?:\\ |[^\s])+))/g;

/**
 * Pull image references out of prompt text: `@path.png` tokens, and a prompt that is just a
 * pasted/dropped image path (or several). Returns the remaining text and the paths found.
 * Non-image @tokens (e.g. @file.ts) are left in the text untouched.
 */
export function extractImageRefs(text: string, cwd: string): { text: string; paths: string[] } {
  const paths: string[] = [];
  let out = text.replace(AT_TOKEN, (m, lead: string, tok: string) => {
    const p = cleanPath(tok, cwd);
    if (isImagePath(p) && existsSync(p)) { paths.push(tok); return lead; }
    return m;
  });
  // Drag-and-drop pastes a bare path (often quoted or with escaped spaces).
  const pieces = out.trim().match(/(?:'[^']+'|"[^"]+"|file:\/\/\S+|(?:\\ |[^\s])+)/g) ?? [];
  const bare = pieces.filter((t) => { const p = cleanPath(t, cwd); return isImagePath(p) && existsSync(p); });
  for (const t of bare) { paths.push(t); out = out.replace(t, ''); }
  return { text: out.replace(/[ \t]{2,}/g, ' ').trim(), paths };
}

function has(cmd: string): boolean {
  try { execFileSync(process.platform === 'win32' ? 'where' : 'which', [cmd], { stdio: 'ignore' }); return true; } catch { return false; }
}

/** Read an image from the system clipboard into a temp file. Returns undefined when it holds no image. */
export function clipboardImage(): ImageAttachment | undefined {
  const dir = mkdtempSync(join(tmpdir(), 'bscode-clip-'));
  const file = join(dir, 'clipboard.png');
  try {
    let buf: Buffer | undefined;
    if (process.platform === 'darwin') {
      if (has('pngpaste')) { execFileSync('pngpaste', [file], { stdio: 'ignore', timeout: 5000 }); buf = readFileSync(file); }
      else {
        const script = `set f to POSIX file "${file}"\ntry\nset d to the clipboard as «class PNGf»\nset h to open for access f with write permission\nwrite d to h\nclose access h\nend try`;
        execFileSync('osascript', ['-e', script], { stdio: 'ignore', timeout: 5000 });
        if (existsSync(file)) buf = readFileSync(file);
      }
    } else if (process.platform === 'linux') {
      const wayland = !!process.env.WAYLAND_DISPLAY;
      if (wayland && has('wl-paste')) {
        const types = execFileSync('wl-paste', ['--list-types'], { timeout: 3000 }).toString();
        const t = types.split('\n').find((x) => /^image\/(png|jpeg|webp|gif)$/.test(x.trim()));
        if (t) buf = execFileSync('wl-paste', ['--type', t.trim()], { timeout: 5000, maxBuffer: MAX_IMAGE_BYTES + 1 });
      } else if (process.env.DISPLAY && has('xclip')) {
        const types = execFileSync('xclip', ['-selection', 'clipboard', '-t', 'TARGETS', '-o'], { timeout: 3000 }).toString();
        const t = types.split('\n').find((x) => /^image\/(png|jpeg|webp|gif)$/.test(x.trim()));
        if (t) buf = execFileSync('xclip', ['-selection', 'clipboard', '-t', t.trim(), '-o'], { timeout: 5000, maxBuffer: MAX_IMAGE_BYTES + 1 });
      } else throw new Error('clipboard images need wl-paste (Wayland) or xclip (X11); attach by path instead: /image <path>');
    } else throw new Error('clipboard images are supported on Linux and macOS; attach by path instead');
    if (!buf || !buf.length) return undefined;
    const mimeType = sniffMime(buf);
    if (!mimeType) return undefined;
    if (buf.length > MAX_IMAGE_BYTES) throw new Error('clipboard image too large');
    return { path: '(clipboard)', name: 'clipboard image', mimeType, data: buf.toString('base64'), bytes: buf.length };
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
}

export function describeAttachment(a: ImageAttachment): string {
  return `${a.name} (${a.mimeType.slice(6)}, ${a.bytes < 1024 ? `${a.bytes} B` : `${Math.round(a.bytes / 1024)} KB`})`;
}
