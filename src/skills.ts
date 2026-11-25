import { existsSync, readdirSync, readFileSync } from 'node:fs';
import { homedir } from 'node:os';
import { dirname, join, resolve } from 'node:path';
import yaml from 'js-yaml';
import { PACKAGE_ROOT } from './brand.js';
import { paths } from './config.js';

export function bundledSkillsDir(): string { return join(PACKAGE_ROOT, 'skills'); }

export type SkillSource = 'bundled' | 'user' | 'project' | 'agents';
export interface SkillInfo { name: string; description: string; dir: string; source: SkillSource }
export interface SkillRoot { path: string; source: SkillSource }

/** Nearest ancestor with a .git entry, else the directory itself. */
export function projectRoot(cwd: string): string {
  let cur = resolve(cwd);
  for (;;) {
    if (existsSync(join(cur, '.git'))) return cur;
    const up = dirname(cur);
    if (up === cur) return resolve(cwd);
    cur = up;
  }
}

/**
 * Skill folders BS hands the harness, highest priority first. By default only BS's own:
 * project .bs/skills, ~/.bs/skills, and the bundled set. The shared ~/.agents/skills and
 * project .agents/skills folders are opt-in (`--agents-skills`, BS_AGENTS_SKILLS=1, or
 * `bscode config set agentsSkills true`).
 */
export function skillRoots(cwd: string, agentsSkills: boolean): SkillRoot[] {
  const root = projectRoot(cwd);
  const roots: SkillRoot[] = [
    { path: join(root, '.bs', 'skills'), source: 'project' },
    { path: paths.userSkills, source: 'user' },
  ];
  if (agentsSkills) {
    roots.push({ path: join(root, '.agents', 'skills'), source: 'agents' });
    roots.push({ path: join(process.env.AGENTS_HOME || join(homedir(), '.agents'), 'skills'), source: 'agents' });
  }
  roots.push({ path: bundledSkillsDir(), source: 'bundled' });
  // De-duplicate (e.g. cwd == home).
  return roots.filter((r, i) => roots.findIndex((x) => x.path === r.path) === i);
}

function readSkill(dir: string, source: SkillSource): SkillInfo | undefined {
  const file = join(dir, 'SKILL.md');
  if (!existsSync(file)) return undefined;
  const text = readFileSync(file, 'utf8');
  const fm = /^---\n([\s\S]*?)\n---/.exec(text)?.[1] ?? '';
  let meta: Record<string, unknown> = {};
  try { meta = (yaml.load(fm) as Record<string, unknown>) ?? {}; } catch { /* fall through to defaults */ }
  const name = typeof meta.name === 'string' ? meta.name.trim() : dir.split('/').pop()!;
  const description = typeof meta.description === 'string' ? meta.description.replace(/\s+/g, ' ').trim() : '';
  return { name, description, dir, source };
}

/** Skills visible to the agent; a name found in a higher-priority root shadows later ones. */
export function listSkills(cwd = process.cwd(), agentsSkills = false): SkillInfo[] {
  const out = new Map<string, SkillInfo>();
  for (const { path: root, source } of skillRoots(cwd, agentsSkills)) {
    if (!existsSync(root)) continue;
    for (const d of readdirSync(root, { withFileTypes: true })) {
      if (!d.isDirectory() && !d.isSymbolicLink()) continue;
      const s = readSkill(join(root, d.name), source);
      if (s && !out.has(s.name)) out.set(s.name, s);
    }
  }
  return [...out.values()].sort((a, b) => a.name.localeCompare(b.name));
}
