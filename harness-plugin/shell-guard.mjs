/**
 * shell-guard: a small shell parser that decides whether a command needs the user's approval.
 *
 * It looks through wrappers instead of matching the first word: `bash -c`, `sh -c`, `eval`,
 * `env`, `xargs`, `sudo`, `nohup`, `timeout`, `find -exec`, command substitution `$(...)` and
 * backticks, process substitution, subshells, heredocs and here-strings fed to a shell, and
 * every list or pipe operator (`; && || | & newline`). Inner scripts are parsed again,
 * recursively. Anything it cannot read with confidence (unbalanced quotes, a command name
 * computed at run time, `eval` of dynamic text, a script piped into a shell, inline
 * interpreter code that spawns processes) is reported as `unknown`, and BS asks for those too.
 *
 * Pure and dependency-free; exported for tests.
 */

const MAX_DEPTH = 12;
const SHELLS = new Set(['bash', 'sh', 'zsh', 'dash', 'ksh', 'ash', 'mksh', 'busybox', 'fish']);
const INTERPRETERS = new Set(['python', 'python2', 'python3', 'node', 'nodejs', 'deno', 'bun', 'perl', 'ruby', 'php', 'lua', 'osascript', 'pwsh', 'powershell']);
const KEYWORDS = new Set(['!', '{', '}', 'if', 'then', 'elif', 'else', 'fi', 'while', 'until', 'do', 'done', 'case', 'esac', 'function', 'select', 'coproc']);
/** Placeholder for text only known at run time ($VAR, $(...), `...`). */
const DYN = '\u0000dyn\u0000';

/** Wrappers that run the rest of their argv as a command, with the options that take a value. */
const WRAPPERS = {
  sudo: { valued: new Set(['-u', '-g', '-C', '-D', '-h', '-p', '-r', '-t', '-U', '-T', '--user', '--group', '--chdir', '--prompt', '--host', '--role', '--type', '--other-user', '--close-from', '--command-timeout']), privileged: true },
  doas: { valued: new Set(['-u', '-C']), privileged: true },
  run0: { valued: new Set(['-u', '--user', '-g', '--group', '--chdir', '-D']), privileged: true },
  pkexec: { valued: new Set(['--user']), privileged: true },
  command: { valued: new Set() },
  builtin: { valued: new Set() },
  exec: { valued: new Set(['-a']) },
  nohup: { valued: new Set() },
  time: { valued: new Set(['-f', '-o', '--format', '--output']) },
  nice: { valued: new Set(['-n', '--adjustment']) },
  ionice: { valued: new Set(['-c', '-n', '-p', '-P', '-u', '--class', '--classdata']) },
  setsid: { valued: new Set() },
  stdbuf: { valued: new Set(['-i', '-o', '-e']) },
  unbuffer: { valued: new Set() },
  chronic: { valued: new Set() },
  caffeinate: { valued: new Set(['-t', '-w']) },
  chroot: { valued: new Set(['--userspec', '--groups']), positional: 1, privileged: true },
  timeout: { valued: new Set(['-k', '-s', '--kill-after', '--signal']), positional: 1 },
  flock: { valued: new Set(['-w', '-E', '--timeout', '--conflict-exit-code']), positional: 1 },
  xargs: { valued: new Set(['-I', '-i', '-n', '-P', '-L', '-l', '-d', '-E', '-e', '-s', '-a', '--max-args', '--max-procs', '--max-lines', '--delimiter', '--arg-file', '--replace', '--eof', '--max-chars']) },
  strace: { valued: new Set(['-o', '-e', '-p', '-s', '-u']) },
  ltrace: { valued: new Set(['-o', '-e', '-p', '-s', '-u']) },
  watch: { valued: new Set(['-n', '-d', '--interval']), joinAsScript: true },
  sg: { positional: 1, valued: new Set(), joinAsScript: true },
  su: { valued: new Set(['-c', '-s', '-g', '-G', '--command', '--shell']), privileged: true, su: true },
};

const DEVICE = /^\/dev\/(sd|nvme|disk|hd|vd|xvd|mmcblk|rdisk)/;

/**
 * Lex a shell script into simple commands. Returns { commands, unknown } where each command is
 * { words: string[], redirects: string[], heredocs: string[], herestrings: string[], pipedInto: boolean }
 * and inner scripts ($(...), backticks, <(...), (subshells)) are collected separately in `inner`.
 */
export function lex(src) {
  const out = { commands: [], inner: [], unknown: [] };
  let i = 0;
  const n = src.length;
  let cmd = newCmd(false);
  let word = null; // current word text (null = no word started)
  let pendingHeredocs = []; // { delim, strip, cmd }
  let nextRedirect = null; // redirect operator waiting for its target word
  let nextHerestring = false;

  function newCmd(pipedInto) { return { words: [], redirects: [], heredocs: [], herestrings: [], pipedInto }; }
  function pushWord() {
    if (word === null) return;
    if (nextRedirect) { cmd.redirects.push(word); nextRedirect = null; }
    else if (nextHerestring) { cmd.herestrings.push(word); nextHerestring = false; }
    else cmd.words.push(word);
    word = null;
  }
  function endCmd(pipe) {
    pushWord();
    if (cmd.words.length || cmd.redirects.length || cmd.heredocs.length) out.commands.push(cmd);
    cmd = newCmd(pipe);
  }
  /** Index just past the `)` that closes a `(` opened right before `start`, quote-aware. */
  function matchParen(start) {
    let depth = 1; let j = start;
    while (j < n) {
      const c = src[j];
      if (c === '\\') { j += 2; continue; }
      if (c === "'") { const e = src.indexOf("'", j + 1); if (e < 0) return -1; j = e + 1; continue; }
      if (c === '"') { const e = matchDouble(j + 1); if (e < 0) return -1; j = e + 1; continue; }
      if (c === '`') { const e = matchBacktick(j + 1); if (e < 0) return -1; j = e + 1; continue; }
      if (c === '(') depth++;
      else if (c === ')') { depth--; if (depth === 0) return j + 1; }
      j++;
    }
    return -1;
  }
  function matchDouble(start) {
    let j = start;
    while (j < n) {
      const c = src[j];
      if (c === '\\') { j += 2; continue; }
      if (c === '"') return j;
      if (c === '$' && src[j + 1] === '(') { const e = matchParen(j + 2); if (e < 0) return -1; j = e; continue; }
      if (c === '`') { const e = matchBacktick(j + 1); if (e < 0) return -1; j = e + 1; continue; }
      j++;
    }
    return -1;
  }
  function matchBacktick(start) {
    let j = start;
    while (j < n) { if (src[j] === '\\') { j += 2; continue; } if (src[j] === '`') return j; j++; }
    return -1;
  }
  const add = (s) => { word = (word ?? '') + s; };

  while (i < n) {
    const c = src[i];
    // heredoc bodies start after the newline that ends their command line
    if (c === '\n') {
      endCmd(false);
      i++;
      for (const h of pendingHeredocs) {
        const lines = [];
        let found = false;
        while (i < n) {
          let e = src.indexOf('\n', i); if (e < 0) e = n;
          const line = src.slice(i, e);
          i = e + 1;
          if ((h.strip ? line.replace(/^\t+/, '') : line) === h.delim) { found = true; break; }
          lines.push(line);
        }
        if (!found) out.unknown.push(`heredoc ${h.delim} is not closed`);
        h.cmd.heredocs.push(lines.join('\n'));
      }
      pendingHeredocs = [];
      continue;
    }
    if (c === ' ' || c === '\t' || c === '\r') { pushWord(); i++; continue; }
    if (c === '#' && word === null) { const e = src.indexOf('\n', i); i = e < 0 ? n : e; continue; }
    if (c === '\\') { if (src[i + 1] === '\n') { i += 2; continue; } add(src[i + 1] ?? ''); i += 2; continue; }
    if (c === "'") {
      const e = src.indexOf("'", i + 1);
      if (e < 0) { out.unknown.push('unbalanced single quote'); add(src.slice(i + 1)); i = n; continue; }
      add(src.slice(i + 1, e)); i = e + 1; continue;
    }
    if (c === '"') {
      const e = matchDouble(i + 1);
      if (e < 0) { out.unknown.push('unbalanced double quote'); add(src.slice(i + 1)); i = n; continue; }
      add(unquoteDouble(src.slice(i + 1, e), out)); i = e + 1; continue;
    }
    if (c === '`') {
      const e = matchBacktick(i + 1);
      if (e < 0) { out.unknown.push('unbalanced backtick'); i = n; continue; }
      out.inner.push(src.slice(i + 1, e).replace(/\\`/g, '`')); add(DYN); i = e + 1; continue;
    }
    if (c === '$') {
      if (src[i + 1] === '(' && src[i + 2] === '(') { // arithmetic $(( ))
        const e = matchParen(i + 2); if (e < 0) { out.unknown.push('unbalanced $(( ))'); i = n; continue; }
        const e2 = src[e] === ')' ? e + 1 : e; add('0'); i = e2; continue;
      }
      if (src[i + 1] === '(') {
        const e = matchParen(i + 2);
        if (e < 0) { out.unknown.push('unbalanced $( )'); i = n; continue; }
        out.inner.push(src.slice(i + 2, e - 1)); add(DYN); i = e; continue;
      }
      if (src[i + 1] === '{') { const e = src.indexOf('}', i + 2); if (e < 0) { out.unknown.push('unbalanced ${ }'); i = n; continue; } add(DYN); i = e + 1; continue; }
      if (/[A-Za-z_0-9@*#?$!-]/.test(src[i + 1] ?? '')) { let j = i + 1; if (/[A-Za-z_]/.test(src[j])) { while (j < n && /\w/.test(src[j])) j++; } else j++; add(DYN); i = j; continue; }
      if (src[i + 1] === "'") { // $'...' ANSI-C quoting
        const e = src.indexOf("'", i + 2); if (e < 0) { out.unknown.push('unbalanced $\''); i = n; continue; }
        add(src.slice(i + 2, e).replace(/\\(.)/g, '$1')); i = e + 1; continue;
      }
      add('$'); i++; continue;
    }
    if ((c === '<' || c === '>') && src[i + 1] === '(' && word === null) {
      const e = matchParen(i + 2);
      if (e < 0) { out.unknown.push('unbalanced process substitution'); i = n; continue; }
      out.inner.push(src.slice(i + 2, e - 1)); add(DYN); i = e; continue;
    }
    if (c === '(' && word === null) {
      // subshell or function body `name() {`; a subshell's contents are parsed as their own script
      if (src[i + 1] === ')') { i += 2; continue; }
      const e = matchParen(i + 1);
      if (e < 0) { out.unknown.push('unbalanced ( )'); i = n; continue; }
      out.inner.push(src.slice(i + 1, e - 1)); i = e; continue;
    }
    if (c === ')') { pushWord(); i++; continue; }
    if (c === ';' || c === '&' || c === '|') {
      const two = src.slice(i, i + 2);
      if (c === '&' && src[i + 1] === '>') { pushWord(); nextRedirect = '&>'; i += src[i + 2] === '>' ? 3 : 2; continue; }
      if (two === ';;' || two === '&&' || two === '||') { endCmd(false); i += 2; continue; }
      if (two === '|&') { endCmd(true); i += 2; continue; }
      endCmd(c === '|'); i++; continue;
    }
    if (c === '<' || c === '>') {
      // redirections: [n]> >> < <> >& <& >| <<< << <<-
      const numeric = word !== null && /^\d+$/.test(word);
      if (word !== null && !numeric) pushWord(); else word = null;
      if (src.startsWith('<<<', i)) { nextHerestring = true; i += 3; continue; }
      if (src.startsWith('<<', i)) {
        let j = i + 2; const strip = src[j] === '-'; if (strip) j++;
        while (src[j] === ' ' || src[j] === '\t') j++;
        let delim = '';
        while (j < n && !/[\s;&|<>()]/.test(src[j])) { if (src[j] !== "'" && src[j] !== '"' && src[j] !== '\\') delim += src[j]; j++; }
        if (!delim) { out.unknown.push('heredoc without delimiter'); i = j; continue; }
        pendingHeredocs.push({ delim, strip, cmd });
        i = j; continue;
      }
      let j = i + 1;
      if (src[j] === '>' || src[j] === '&' || src[j] === '|') j++;
      if (src[j - 1] === '&' && /[\d-]/.test(src[j] ?? '')) { // >&2, 2>&1, >&-
        while (j < n && /[\d-]/.test(src[j])) j++;
        i = j; continue;
      }
      nextRedirect = src.slice(i, j); i = j; continue;
    }
    add(c); i++;
  }
  endCmd(false);
  for (const h of pendingHeredocs) { out.unknown.push(`heredoc ${h.delim} has no body`); h.cmd.heredocs.push(''); }
  return out;
}

function unquoteDouble(s, out) {
  let r = '';
  for (let i = 0; i < s.length; i++) {
    const c = s[i];
    if (c === '\\' && /[$`"\\\n]/.test(s[i + 1] ?? '')) { r += s[i + 1]; i++; continue; }
    if (c === '$' && s[i + 1] === '(' && s[i + 2] !== '(') {
      let depth = 1; let j = i + 2;
      for (; j < s.length && depth; j++) { if (s[j] === '(') depth++; else if (s[j] === ')') depth--; }
      out.inner.push(s.slice(i + 2, j - 1)); r += DYN; i = j - 1; continue;
    }
    if (c === '`') { const e = s.indexOf('`', i + 1); if (e > 0) { out.inner.push(s.slice(i + 1, e)); r += DYN; i = e; continue; } }
    if (c === '$' && /[A-Za-z_{@*#?0-9]/.test(s[i + 1] ?? '')) {
      let j = i + 1;
      if (s[j] === '{') { const e = s.indexOf('}', j); j = e < 0 ? s.length : e + 1; }
      else if (/[A-Za-z_]/.test(s[j])) { while (j < s.length && /\w/.test(s[j])) j++; } else j++;
      r += DYN; i = j - 1; continue;
    }
    r += c;
  }
  return r;
}

const base = (w) => w.replace(/^.*\//, '');
const isDyn = (w) => w.includes(DYN);
const shown = (w) => w.split(DYN).join('$…');

/**
 * Analyze a shell command. Returns sorted, de-duplicated reasons:
 *   destructive: deletes or irreversibly rewrites data
 *   network: talks to the network (blocked in the tool sandbox unless allowed)
 *   unknown: BS cannot tell what it does (so it asks)
 *   privileged: runs as another user (sudo, doas, su)
 */
export function analyzeCommand(command) {
  const r = { destructive: new Set(), network: new Set(), unknown: new Set(), privileged: new Set() };
  if (typeof command !== 'string' || !command.trim()) return finish(r);
  script(command, r, 0);
  return finish(r);
}
function finish(r) {
  const o = {};
  for (const k of Object.keys(r)) o[k] = [...r[k]].sort();
  o.ask = o.destructive.length > 0 || o.unknown.length > 0 || o.privileged.length > 0;
  return o;
}

function script(src, r, depth) {
  if (depth > MAX_DEPTH) { r.unknown.add('nesting is too deep to read'); return; }
  const lx = lex(src);
  for (const u of lx.unknown) r.unknown.add(u);
  for (const inner of lx.inner) script(inner, r, depth + 1);
  for (const c of lx.commands) {
    for (const t of c.redirects) if (DEVICE.test(t)) r.destructive.add(`writes to a raw device (${t})`);
    simple(c.words, c, r, depth);
  }
}

function simple(words, c, r, depth) {
  let w = [...words];
  // leading assignments, keywords, `for x in …` heads
  while (w.length && (/^[A-Za-z_][A-Za-z0-9_]*(\[[^\]]*\])?\+?=/.test(w[0]) || KEYWORDS.has(w[0]))) w.shift();
  if (w[0] === 'for' || w[0] === 'in') return;
  if (!w.length) { if (c?.heredocs?.length || c?.herestrings?.length) { /* input to nothing */ } return; }
  if (isDyn(w[0])) { r.unknown.add(`command name is computed at run time (${shown(w[0])})`); return; }
  const name = base(w[0]);

  // ---- wrappers that run the rest of argv ----
  if (name === 'env') {
    let j = 1;
    for (; j < w.length; j++) {
      const a = w[j];
      if (a === '--') { j++; break; }
      if (a === '-S' || a === '--split-string') { script(w.slice(j + 1).join(' '), r, depth + 1); return; }
      if (a.startsWith('--split-string=')) { script(a.slice(15) + ' ' + w.slice(j + 1).join(' '), r, depth + 1); return; }
      if (a.startsWith('-S')) { script(a.slice(2) + ' ' + w.slice(j + 1).join(' '), r, depth + 1); return; }
      if (a === '-u' || a === '-C' || a === '--unset' || a === '--chdir') { j++; continue; }
      if (a.startsWith('-')) continue;
      if (/^[A-Za-z_][A-Za-z0-9_]*=/.test(a)) continue;
      break;
    }
    return simple(w.slice(j), undefined, r, depth + 1);
  }
  const wrap = WRAPPERS[name];
  if (wrap) {
    if (wrap.privileged) r.privileged.add(`runs as another user (${name})`);
    let j = 1; let positional = wrap.positional ?? 0;
    for (; j < w.length; j++) {
      const a = w[j];
      if (a === '--') { j++; break; }
      if (wrap.su && (a === '-c' || a === '--command')) { script(w[j + 1] ?? '', r, depth + 1); return; }
      if (wrap.valued.has(a)) { j++; continue; }
      if (/^--?[A-Za-z][\w-]*=/.test(a)) continue;
      if (a.startsWith('-') && a.length > 1) {
        // short option clusters whose last letter takes a value (e.g. sudo -Eu root)
        if (!a.startsWith('--') && a.length > 2 && wrap.valued.has('-' + a[a.length - 1])) j++;
        continue;
      }
      if (positional > 0) { positional--; continue; }
      break;
    }
    const rest = w.slice(j);
    if (wrap.su) return; // `su user` opens a shell: privileged already flagged
    if (!rest.length) return;
    if (wrap.joinAsScript) { script(rest.join(' '), r, depth + 1); return; }
    return simple(rest, undefined, r, depth + 1);
  }
  if (name === 'eval') {
    const text = w.slice(1).join(' ');
    if (isDyn(text)) r.unknown.add(`eval of text only known at run time (${shown(text).slice(0, 60)})`);
    script(text.split(DYN).join('x'), r, depth + 1);
    return;
  }
  if (SHELLS.has(name)) {
    let j = 1; let inline;
    if (name === 'busybox') { return simple(w.slice(1), c, r, depth + 1); }
    for (; j < w.length; j++) {
      const a = w[j];
      if (a === '-c' || (/^-[a-zA-Z]*c[a-zA-Z]*$/.test(a) && !a.startsWith('--'))) { inline = w[j + 1] ?? ''; break; }
      if (a === '-o' || a === '+o' || a === '--rcfile' || a === '--init-file') { j++; continue; }
      if (a.startsWith('-') || a.startsWith('+')) continue;
      break;
    }
    if (inline !== undefined) {
      if (isDyn(inline)) r.unknown.add(`${name} -c runs text only known at run time`);
      script(inline.split(DYN).join('x'), r, depth + 1);
      return;
    }
    const scriptFile = j < w.length ? w[j] : undefined;
    for (const h of c?.heredocs ?? []) script(h, r, depth + 1);
    for (const h of c?.herestrings ?? []) { if (isDyn(h)) r.unknown.add(`${name} reads text only known at run time`); script(h.split(DYN).join('x'), r, depth + 1); }
    if (!scriptFile && !(c?.heredocs?.length) && !(c?.herestrings?.length) && c?.pipedInto) r.unknown.add(`pipes a script into ${name}`);
    if (!scriptFile && !c?.pipedInto && !(c?.heredocs?.length) && !(c?.herestrings?.length) && c?.redirects?.length) r.unknown.add(`${name} reads a script from a file redirect`);
    return;
  }
  if (INTERPRETERS.has(name.replace(/[\d.]+$/, '')) || INTERPRETERS.has(name)) return interpreter(name, w, c, r);

  // ---- find -exec / -delete ----
  if (name === 'find') {
    for (let j = 1; j < w.length; j++) {
      if (w[j] === '-delete') r.destructive.add('find -delete');
      if (/^-(exec|execdir|ok|okdir)$/.test(w[j])) {
        let k = j + 1; const inner = [];
        while (k < w.length && w[k] !== ';' && w[k] !== '+') inner.push(w[k++]);
        simple(inner.map((x) => (x === '{}' ? 'FILE' : x)), undefined, r, depth + 1);
        j = k;
      }
    }
    return;
  }

  destructive(name, w, r);
  network(name, w, r);
}

function shortFlags(w) { return w.filter((a) => /^-[A-Za-z]/.test(a) && !a.startsWith('--')).map((a) => a.slice(1)).join(''); }

function destructive(name, w, r) {
  const args = w.slice(1);
  const short = shortFlags(args);
  if (['rm', 'rmdir', 'unlink', 'shred', 'wipefs', 'srm', 'blkdiscard'].includes(name) || /^mkfs(\.\w+)?$/.test(name)) r.destructive.add(`${name} deletes data`);
  if (name === 'dd' && args.some((a) => a.startsWith('of='))) r.destructive.add('dd writes over a file or device');
  if (name === 'truncate') r.destructive.add('truncate rewrites a file');
  if (['chmod', 'chown', 'chgrp'].includes(name) && (short.includes('R') || args.includes('--recursive'))) r.destructive.add(`${name} -R changes a whole tree`);
  if (name === 'mv' && args.length >= 2 && /^(\/|~|\/\*)$/.test(args[args.length - 1])) r.destructive.add('mv into / or ~');
  if (name === 'rsync' && args.some((a) => a.startsWith('--delete') || a === '--remove-source-files')) r.destructive.add('rsync --delete');
  if (name === 'crontab' && short.includes('r')) r.destructive.add('crontab -r');
  if (name === 'git') {
    const g = gitArgs(args);
    const sub = g[0]; const rest = g.slice(1); const gs = shortFlags(rest);
    const hit = (why) => r.destructive.add(`git ${why}`);
    if (sub === 'reset' && rest.includes('--hard')) hit('reset --hard');
    if (sub === 'clean' && (gs.includes('f') || rest.includes('--force'))) hit('clean -f');
    if (sub === 'push' && (rest.includes('--force') || gs.includes('f') || rest.some((a) => a.startsWith('--force-with-lease') || a === '--mirror' || a === '--delete' || /^\+/.test(a)) || gs.includes('d'))) hit('push --force/--delete');
    if (sub === 'checkout' && (rest.includes('--') || rest.includes('.') || rest.includes('-f') || rest.includes('--force'))) hit('checkout discards changes');
    if (sub === 'restore') hit('restore discards changes');
    if (sub === 'switch' && (rest.includes('--discard-changes') || gs.includes('f') || rest.includes('--force'))) hit('switch --discard-changes');
    if (sub === 'branch' && (gs.includes('D') || (gs.includes('d') && gs.includes('f')) || rest.includes('--force'))) hit('branch -D');
    if (sub === 'stash' && (rest[0] === 'drop' || rest[0] === 'clear')) hit(`stash ${rest[0]}`);
    if (sub === 'filter-branch' || sub === 'filter-repo') hit(sub);
    if (sub === 'update-ref' && gs.includes('d')) hit('update-ref -d');
    if (sub === 'reflog' && (rest[0] === 'expire' || rest[0] === 'delete')) hit(`reflog ${rest[0]}`);
    if (sub === 'gc' && rest.some((a) => a.startsWith('--prune'))) hit('gc --prune');
    if (sub === 'rm') hit('rm');
  }
}

/** git argv after global options (-C dir, -c k=v, --git-dir=…). */
function gitArgs(args) {
  let j = 0;
  for (; j < args.length; j++) {
    const a = args[j];
    if (a === '-C' || a === '-c' || a === '--git-dir' || a === '--work-tree' || a === '--namespace' || a === '--exec-path') { j++; continue; }
    if (a.startsWith('-')) continue;
    break;
  }
  return args.slice(j);
}

const NET_TOOLS = new Set(['curl', 'wget', 'wget2', 'nc', 'ncat', 'netcat', 'socat', 'telnet', 'ssh', 'scp', 'sftp', 'ftp', 'lftp', 'aria2c', 'http', 'https', 'httpie', 'xh', 'dig', 'nslookup', 'host', 'ping', 'ping6', 'traceroute', 'mtr', 'whois', 'gh', 'aws', 'gcloud', 'gsutil', 'az', 'kubectl', 'helm', 'terraform', 'npx', 'pnpx', 'bunx', 'yt-dlp', 'openssl']);
const PKG = {
  npm: ['install', 'i', 'add', 'ci', 'update', 'up', 'upgrade', 'publish', 'exec', 'x', 'login', 'adduser', 'view', 'info', 'outdated', 'audit', 'dlx', 'create', 'init'],
  pnpm: ['install', 'i', 'add', 'update', 'up', 'publish', 'dlx', 'fetch', 'create', 'outdated', 'audit'],
  yarn: ['install', 'add', 'up', 'upgrade', 'publish', 'dlx', 'create', 'outdated', 'audit', 'npm'],
  bun: ['install', 'i', 'add', 'update', 'publish', 'x', 'create', 'outdated', 'upgrade'],
  pip: ['install', 'download', 'index', 'search'], pip3: ['install', 'download', 'index', 'search'],
  uv: ['add', 'sync', 'lock', 'pip', 'run', 'tool', 'python'], poetry: ['install', 'add', 'update', 'lock', 'publish'], pipx: ['install', 'run', 'upgrade'],
  cargo: ['install', 'fetch', 'update', 'publish', 'search', 'add'], go: ['get', 'install', 'mod'],
  gem: ['install', 'update', 'push', 'fetch'], bundle: ['install', 'update'], composer: ['install', 'update', 'require'],
  apt: ['install', 'update', 'upgrade', 'download', 'full-upgrade'], 'apt-get': ['install', 'update', 'upgrade', 'download', 'dist-upgrade', 'source'],
  brew: ['install', 'update', 'upgrade', 'fetch', 'tap', 'reinstall'], dnf: ['install', 'update', 'upgrade', 'download'], yum: ['install', 'update', 'upgrade'],
  pacman: ['-S', '-Sy', '-Syu', '-Su'], apk: ['add', 'update', 'upgrade', 'fetch'], snap: ['install', 'refresh'], flatpak: ['install', 'update'],
  docker: ['pull', 'push', 'login', 'search', 'build'], podman: ['pull', 'push', 'login', 'search', 'build'],
  git: ['clone', 'fetch', 'pull', 'push', 'ls-remote', 'submodule', 'remote', 'archive'], hg: ['clone', 'pull', 'push'], svn: ['checkout', 'co', 'update', 'up', 'commit'],
};
/** git subcommands that reach a remote only in some forms: `git remote -v`, `git submodule status` and `git archive HEAD` stay local. */
const GIT_LOCAL_FORM = {
  remote: (rest) => {
    const op = rest.find((a) => !a.startsWith('-'));
    if (op === 'update' || op === 'prune') return false;
    if (op === 'show') return rest.includes('-n');
    if (op === 'set-head') return !rest.some((a) => a === '-a' || a === '--auto');
    return true; // list, -v, add, rename, remove, set-url, get-url, set-branches
  },
  submodule: (rest) => !['update', 'add', 'sync'].includes(rest.find((a) => !a.startsWith('-')) ?? ''),
  archive: (rest) => !rest.some((a) => a.startsWith('--remote')),
};

function network(name, w, r) {
  if (NET_TOOLS.has(name)) { r.network.add(name); return; }
  if (name === 'rsync' && w.slice(1).some((a) => /^[^/.~-][^/]*:/.test(a) || a.startsWith('rsync://'))) { r.network.add('rsync to a remote host'); return; }
  const subs = PKG[name];
  if (!subs) return;
  const args = name === 'git' ? gitArgs(w.slice(1)) : w.slice(1).filter((a, k, all) => !(a.startsWith('-') && name !== 'pacman') && !(k > 0 && ['--prefix', '-C', '--dir', '--cwd'].includes(all[k - 1])));
  const sub = name === 'pacman' ? w.slice(1).find((a) => a.startsWith('-S')) : args[0];
  if (name === 'git' && sub && GIT_LOCAL_FORM[sub]?.(args.slice(1))) return;
  if (sub && subs.includes(sub)) r.network.add(`${name} ${sub}`);
  else if (name === 'yarn' && args.length === 0) r.network.add('yarn install');
}

const INLINE_FLAG = { python: ['-c'], node: ['-e', '--eval', '-p', '--print'], deno: ['eval'], bun: ['-e', '--eval'], perl: ['-e', '-E'], ruby: ['-e'], php: ['-r'], lua: ['-e'], osascript: ['-e'], pwsh: ['-c', '-Command'], powershell: ['-c', '-Command'] };
const CODE_DELETE = /\b(rmtree|os\.remove|os\.unlink|os\.rmdir|removedirs|Path\([^)]*\)\.unlink|\.unlink\(|unlinkSync|rmSync|rmdirSync|fs\.rm\b|fs\.unlink|promises\.rm|rimraf|FileUtils\.rm|File\.delete|Remove-Item|truncate\(|shutil\.move)/;
const CODE_SPAWN = /\b(os\.system|subprocess|popen|Popen|child_process|execSync|spawnSync|exec\(|spawn\(|system\(|`[^`]*`|Bun\.spawn|Deno\.Command|IO\.popen|Open3|shell_exec|passthru|proc_open|do shell script|Start-Process|Invoke-Expression)/;
const CODE_NET = /\b(urllib|requests\.|http\.client|httpx|aiohttp|socket\.|fetch\(|https?\.(get|request)|net\.connect|XMLHttpRequest|Net::HTTP|open-uri|LWP::|IO::Socket|curl_|file_get_contents\(\s*['"]https?:|Invoke-WebRequest|Invoke-RestMethod|websocket)/i;
function interpreter(name, w, c, r) {
  const fam = name.replace(/[\d.]+$/, '');
  const flags = INLINE_FLAG[fam] ?? [];
  let code;
  for (let j = 1; j < w.length; j++) {
    const a = w[j];
    if (flags.includes(a)) { code = w[j + 1] ?? ''; break; }
    const glued = flags.find((f) => f.length === 2 && a.startsWith(f) && a.length > 2);
    if (glued) { code = a.slice(2); break; }
    if (fam === 'python' && /^-[A-Za-z]*c$/.test(a)) { code = w[j + 1] ?? ''; break; }
    if (!a.startsWith('-')) break;
  }
  const bodies = [...(code !== undefined ? [code] : []), ...(c?.heredocs ?? []), ...(c?.herestrings ?? [])];
  if (!bodies.length) {
    if (c?.pipedInto && !w.slice(1).some((a) => !a.startsWith('-'))) r.unknown.add(`pipes a script into ${name}`);
    return;
  }
  for (const b of bodies) {
    if (isDyn(b)) r.unknown.add(`${name} runs code only known at run time`);
    if (CODE_DELETE.test(b)) r.destructive.add(`${name} code deletes files`);
    if (CODE_SPAWN.test(b)) r.unknown.add(`${name} code starts other programs`);
    if (CODE_NET.test(b)) r.network.add(`${name} code uses the network`);
  }
}

/** True when the command deletes or rewrites data (seen through wrappers). */
export function isDestructive(command) { return analyzeCommand(command).destructive.length > 0; }
/** True when BS should ask in ASK mode: destructive, unreadable, or privileged. */
export function needsApproval(command) { return analyzeCommand(command).ask; }
/** True when the command looks like it needs the network. */
export function needsNetwork(command) { return analyzeCommand(command).network.length > 0; }
