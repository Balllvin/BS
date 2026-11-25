import { test } from 'node:test';
import assert from 'node:assert/strict';
import React from 'react';
import { Box, Text, render } from 'ink';
import { EventEmitter } from 'node:events';
import { commandMatches, modelSearchQuery, MenuSlot } from '../dist/tui/menu.js';
import { FullscreenOutput } from '../dist/tui/screen.js';

const strip = (s) => s.replace(/\x1b\[[0-9;?]*[A-Za-z]/g, '').replace(/\x1b\[\?[0-9]+[hl]/g, '');

const COMMANDS = [
  { name: '/mode', desc: 'pick a mode' },
  { name: '/model', desc: 'choose the model' },
  { name: '/provider', desc: 'switch provider' },
];

test('a prefix longer than five characters still matches', () => {
  assert.equal(commandMatches(COMMANDS, '/model')[0].name, '/model');
  assert.equal(commandMatches(COMMANDS, '/provi')[0].name, '/provider');
  assert.equal(commandMatches(COMMANDS, '/provider')[0].name, '/provider');
  assert.equal(modelSearchQuery('/mode'), null);
  assert.equal(modelSearchQuery('/model'), '');
  assert.equal(modelSearchQuery('/model flint'), 'flint');
});

test('the match is the row directly above the prompt at 80 and 120 columns', async () => {
  for (const width of [80, 120]) {
    for (const query of ['/mode', '/model', '/prov', '/provi', '/provider']) {
      const hit = commandMatches(COMMANDS, query)[0];
      assert.ok(hit, `${query} matched nothing`);
      const el = React.createElement(Box, { flexDirection: 'column', width, height: 12 },
        React.createElement(MenuSlot, { width, rows: [`❯ ${hit.name}  ${hit.desc}`] }),
        React.createElement(Box, { borderStyle: 'round', width, height: 3, flexShrink: 0 },
          React.createElement(Text, null, `› ${query}`)));
      const term = Object.assign(new EventEmitter(), { columns: width, rows: 24, isTTY: true, write() { return true; } });
      const rows = new Array(24).fill('');
      const stdout = new FullscreenOutput(term, (s) => {
        for (const m of s.matchAll(/\x1b\[(\d+);1H([^\x1b]*)/g)) rows[Number(m[1]) - 1] = strip(m[2]);
      });
      const stdin = Object.assign(new EventEmitter(), { isTTY: true, setRawMode() {}, setEncoding() {}, ref() {}, unref() {} });
      const app = render(el, { stdout, stdin, patchConsole: false, exitOnCtrlC: false });
      await new Promise((r) => setTimeout(r, 50));
      const lines = rows.map((l) => l.trimEnd());
      const frame = lines.join('\n');
      app.unmount();
      const prompt = lines.findIndex((l) => l.includes(`› ${query}`));
      assert.ok(prompt > 1, `${query} @${width} prompt missing\n${frame}`);
      const above = lines[prompt - 2] ?? '';
      assert.ok(above.includes(hit.name), `${query} @${width} expected ${hit.name} on the row above the box, got ${JSON.stringify(above)}\n${frame}`);
    }
  }
});
