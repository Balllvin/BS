// Scriptable OpenAI-compatible endpoint for BS tests (not shipped).
// GET  /models, /v1/models        -> MOCK_MODELS (comma list) or a default set
// POST /chat/completions          -> by model id / prompt:
//   model matches MOCK_402 / MOCK_429 / MOCK_404 (regex) -> that HTTP error
//   model contains "loop"          -> the same bash call forever
//   last user text has "@tool <name> <json>" lines -> those tool calls once, then "done" with the tool results
//   "@narrate" in the prompt       -> text before each tool call (step narration)
//   "@think" in the prompt         -> a reasoning delta before the answer
//   "@slow" in the prompt          -> the answer 2.5 s late
//   else                           -> "PONG from <model>"
// Every request is appended to MOCK_LOG as one JSON line (model, tools offered, image parts, last user text).
import { createServer } from 'node:http';
import { appendFileSync, writeFileSync } from 'node:fs';
// The test that started this server holds our stdin pipe. When it dies, for any reason, the pipe closes and so do we.
process.stdin.resume();
process.stdin.on('end', () => process.exit(0));

const port = Number(process.env.MOCK_PORT ?? 18790);
const log = process.env.MOCK_LOG;
const re = (v) => (v ? new RegExp(v) : null);
const R402 = re(process.env.MOCK_402), R429 = re(process.env.MOCK_429), R404 = re(process.env.MOCK_404), R400 = re(process.env.MOCK_400);
const temp400 = { left: Number(process.env.MOCK_400_TIMES ?? 0) };
const models = (process.env.MOCK_MODELS ?? 'mock-1,mock-vl,mock-text,mock-loop').split(',');
const text = (c) => (typeof c === 'string' ? c : Array.isArray(c) ? c.filter((p) => p.type === 'text').map((p) => p.text).join('\n') : '');

createServer((req, res) => {
  let body = '';
  req.on('data', (c) => (body += c));
  req.on('end', () => {
    if (req.method === 'GET' && /\/models$/.test(req.url)) {
      res.writeHead(200, { 'content-type': 'application/json' });
      res.end(JSON.stringify({ data: models.map((id) => ({ id, context_length: 131072, supported_parameters: /think|reason/.test(id) ? ['tools', 'reasoning'] : ['tools'], architecture: { input_modalities: /vl|vision/.test(id) ? ['text', 'image'] : ['text'] } })) }));
      return;
    }
    let j = {};
    try { j = JSON.parse(body || '{}'); } catch { /* empty */ }
    if (process.env.MOCK_DUMP) writeFileSync(process.env.MOCK_DUMP, JSON.stringify(j, null, 1));
    const model = String(j.model ?? '');
    const msgs = j.messages ?? [];
    // The prompt: the last user message that is not a harness reminder.
    let lastUserIdx = -1;
    msgs.forEach((m, i) => { if (m.role === 'user' && !/<system-reminder>|^Current runtime context/.test(text(m.content))) lastUserIdx = i; });
    const lastUser = lastUserIdx >= 0 ? text(msgs[lastUserIdx].content) : '';
    const images = msgs.flatMap((m) => (Array.isArray(m.content) ? m.content : [])).filter((p) => p.type === 'image_url').length;
    const toolResults = msgs.slice(lastUserIdx + 1).filter((m) => m.role === 'tool');
    const tools = (j.tools ?? []).map((t) => t.function?.name);
    if (log) appendFileSync(log, JSON.stringify({ at: new Date().toISOString(), path: req.url, model, auth: req.headers.authorization ? 'Bearer <set>' : 'none', tools, images, reasoning: j.reasoning_effort ?? j.reasoning ?? null, lastUser: lastUser.slice(0, 200), toolResults: toolResults.length }) + '\n');
    const err = (code, message, extra = {}) => { res.writeHead(code, { 'content-type': 'application/json' }); res.end(JSON.stringify({ error: { code, message, ...extra } })); };
    if (R402?.test(model)) return err(402, 'Insufficient credits. Add more using https://openrouter.ai/settings/credits');
    if (R404?.test(model)) return err(404, `No endpoints found for ${model}.`);
    if (R400?.test(model) && temp400.left > 0) { temp400.left--; return err(400, 'Provider returned a temporary error. Please retry.'); }
    if (R429?.test(model)) {
      if (process.env.MOCK_DAILY) return err(429, 'Rate limit exceeded: free-models-per-day. Add 10 credits to unlock 1000 free model requests per day', { metadata: { headers: { 'X-RateLimit-Limit': '50', 'X-RateLimit-Reset': String(Date.now() + 3600e3) } } });
      return err(429, `${model} is temporarily rate-limited upstream. Please retry shortly.`, { metadata: { raw: `${model} is temporarily rate-limited upstream`, provider_name: 'Mock' } });
    }
    res.writeHead(200, { 'content-type': 'text/event-stream' });
    const base = { id: 'c1', object: 'chat.completion.chunk', created: Math.floor(Date.now() / 1000), model };
    const chunk = (d) => res.write(`data: ${JSON.stringify({ ...base, ...d })}\n\n`);
    const finish = (reason) => { chunk({ choices: [{ index: 0, delta: {}, finish_reason: reason }], usage: { prompt_tokens: 10, completion_tokens: 5, total_tokens: 15 } }); res.end('data: [DONE]\n\n'); };
    const say = (s) => chunk({ choices: [{ index: 0, delta: { role: 'assistant', content: s }, finish_reason: null }] });
    const call = (i, name, args) => chunk({ choices: [{ index: 0, delta: { tool_calls: [{ index: i, id: `call_${Date.now()}_${i}`, type: 'function', function: { name, arguments: JSON.stringify(args) } }] }, finish_reason: null }] });
    if (/loop/.test(model)) { say('Checking again.'); call(0, 'bash', { command: 'echo again', description: 'again' }); return finish('tool_calls'); }
    const script = [...lastUser.matchAll(/@tool (\w+) (\{.*?\})(?=\s*(?:@|$))/gm)].map((m) => ({ name: m[1], args: JSON.parse(m[2]) }));
    const narrate = /@narrate/.test(lastUser);
    const step = toolResults.length;
    if (script.length && step < script.length) {
      if (narrate) say(`Step ${step + 1}: running ${script[step].name}.`);
      call(0, script[step].name, script[step].args);
      return finish('tool_calls');
    }
    if (script.length) { say(`done after ${step} tool call(s): ${toolResults.map((t) => text(t.content).replace(/\s+/g, ' ').slice(0, 80)).join(' | ')}`); return finish('stop'); }
    if (/@think/.test(lastUser)) chunk({ choices: [{ index: 0, delta: { role: 'assistant', content: '', reasoning: 'Let me think about this step by step.' }, finish_reason: null }] });
    const pong = () => { say(`PONG from ${model}${images ? ` (saw ${images} image)` : ''}`); finish('stop'); };
    if (/@slow/.test(lastUser)) { setTimeout(pong, 2500); return; }
    pong();
  });
}).listen(port, '127.0.0.1', () => { if (process.env.MOCK_PIDFILE) writeFileSync(process.env.MOCK_PIDFILE, String(process.pid)); process.stderr.write(`mock-llm on ${port} pid ${process.pid}\n`); });
