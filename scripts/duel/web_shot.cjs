#!/usr/bin/env node
// Bounded headless-browser screenshot helper for visual/UI inspection.
// Usage: node web_shot.cjs <file-or-url> <output.png> [waitMs]
// Opens the page in headless Edge, clicks the primary visible button (if any),
// waits for the primary flow/render, and writes a PNG screenshot to the given
// path (put output under system temp or the agent's ignored directory).
// Prints a JSON line: {"ok":true,"path":...,"bytes":...,"clicked":...}.
'use strict';
const fs = require('fs');
const path = require('path');
const net = require('net');
const os = require('os');
const { spawn } = require('child_process');
const zlib = require('zlib');
const staticServer = require('./static_server.cjs');

function findEdge() {
  const candidates = [
    process.env.EDGE,
    'C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe',
    'C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe',
  ].filter(Boolean);
  for (const p of candidates) {
    try { if (fs.existsSync(p)) return p; } catch (_) {}
  }
  return '';
}
function freePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.on('error', reject);
    srv.listen(0, '127.0.0.1', () => {
      const port = srv.address().port;
      srv.close(() => resolve(port));
    });
  });
}
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// Objective composition metrics from the captured PNG: foreground coverage,
// top-edge subject cropping indicator, isolated small debris/confetti islands
// and color-bucket count. Works without a vision model so text-only reviewers
// have measurable signals; semantics still require actual image review.
function analyzePng(buf) {
  if (!buf || buf.length < 33) return null;
  if (buf.readUInt32BE(0) !== 0x89504e47) return null;
  let pos = 8, w = 0, h = 0, bitDepth = 0, colorType = 0;
  const idat = [];
  while (pos + 8 <= buf.length) {
    const len = buf.readUInt32BE(pos);
    const type = buf.toString('ascii', pos + 4, pos + 8);
    const data = buf.subarray(pos + 8, pos + 8 + len);
    if (type === 'IHDR') {
      w = data.readUInt32BE(0); h = data.readUInt32BE(4);
      bitDepth = data[8]; colorType = data[9];
    } else if (type === 'IDAT') idat.push(data);
    else if (type === 'IEND') break;
    pos += 12 + len;
  }
  if (!w || !h || bitDepth !== 8) return null;
  const channels = colorType === 6 ? 4 : colorType === 2 ? 3 : colorType === 4 ? 2 : colorType === 0 ? 1 : 0;
  if (!channels) return null;
  let raw;
  try { raw = zlib.inflateSync(Buffer.concat(idat)); } catch (_) { return null; }
  const stride = w * channels;
  if (raw.length < (stride + 1) * h) return null;
  const out = Buffer.alloc(stride * h);
  const paeth = (a, b, c) => {
    const p = a + b - c, pa = Math.abs(p - a), pb = Math.abs(p - b), pc = Math.abs(p - c);
    return (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
  };
  for (let y = 0; y < h; y++) {
    const f = raw[y * (stride + 1)];
    const rowIn = y * (stride + 1) + 1;
    const rowOut = y * stride;
    for (let x = 0; x < stride; x++) {
      const v = raw[rowIn + x];
      const a = x >= channels ? out[rowOut + x - channels] : 0;
      const b = y > 0 ? out[rowOut - stride + x] : 0;
      const c = (x >= channels && y > 0) ? out[rowOut - stride + x - channels] : 0;
      let r;
      if (f === 1) r = (v + a) & 255;
      else if (f === 2) r = (v + b) & 255;
      else if (f === 3) r = (v + ((a + b) >> 1)) & 255;
      else if (f === 4) r = (v + paeth(a, b, c)) & 255;
      else r = v;
      out[rowOut + x] = r;
    }
  }
  const px = (x, y) => {
    const i = y * stride + x * channels;
    if (channels === 1) return [out[i], out[i], out[i]];
    return [out[i], out[i + 1], out[i + 2]];
  };
  // Background = dominant color among the four image corners (quantized).
  const cornerCount = new Map();
  const cornerPts = [[0, 0], [w - 1, 0], [0, h - 1], [w - 1, h - 1], [Math.floor(w / 2), 0]];
  for (const [cx, cy] of cornerPts) {
    const [r, g, b] = px(cx, cy);
    const k = (r >> 4) + ',' + (g >> 4) + ',' + (b >> 4);
    cornerCount.set(k, (cornerCount.get(k) || 0) + 1);
  }
  let bgKey = '';
  for (const [k, n] of cornerCount) if (!bgKey || n > cornerCount.get(bgKey)) bgKey = k;
  const bgParts = bgKey.split(',').map(Number);
  const bg = [bgParts[0] * 16 + 8, bgParts[1] * 16 + 8, bgParts[2] * 16 + 8];
  const step = 2;
  const gw = Math.ceil(w / step), gh = Math.ceil(h / step);
  const mask = new Uint8Array(gw * gh);
  let fg = 0, total = 0, topFg = 0, topTotal = 0;
  const buckets = new Set();
  for (let gy = 0, y = 0; y < h; y += step, gy++) {
    for (let gx = 0, x = 0; x < w; x += step, gx++) {
      const [r, g, b] = px(x, y);
      total++;
      const d = Math.abs(r - bg[0]) + Math.abs(g - bg[1]) + Math.abs(b - bg[2]);
      if (d > 72) {
        fg++; mask[gy * gw + gx] = 1;
        if (y < Math.min(12, h)) { topFg++; }
        buckets.add((r >> 5) + ',' + (g >> 5) + ',' + (b >> 5));
      }
      if (y < Math.min(12, h)) topTotal++;
    }
  }
  // Connected components on the sampled foreground mask.
  const seen = new Uint8Array(gw * gh);
  let comps = 0, smallIslands = 0, largest = 0;
  const stack = [];
  for (let i = 0; i < mask.length; i++) {
    if (!mask[i] || seen[i]) continue;
    comps++;
    let area = 0;
    stack.length = 0; stack.push(i); seen[i] = 1;
    while (stack.length) {
      const q = stack.pop(); area++;
      const qx = q % gw, qy = Math.floor(q / gw);
      const nb = [qx > 0 ? q - 1 : -1, qx + 1 < gw ? q + 1 : -1,
                  qy > 0 ? q - gw : -1, qy + 1 < gh ? q + gw : -1];
      for (const n of nb) {
        if (n >= 0 && mask[n] && !seen[n]) { seen[n] = 1; stack.push(n); }
      }
    }
    if (area > largest) largest = area;
    if (area >= 2 && area <= 120) smallIslands++;
  }
  return {
    width: w, height: h,
    fgCoveragePct: Math.round(1000 * fg / Math.max(1, total)) / 10,
    topEdgeFgPct: Math.round(1000 * topFg / Math.max(1, topTotal)) / 10,
    smallIslands,
    largestComponentPct: Math.round(1000 * largest / Math.max(1, total)) / 10,
    colorBuckets: buckets.size,
  };
}

async function main() {
  const arg = process.argv[2];
  const out = process.argv[3];
  const waitMs = Math.max(200, Math.min(15000, Number(process.argv[4] || 1400)));
  if (!arg || !out) {
    console.log(JSON.stringify({ ok: false, error: 'usage: node web_shot.cjs <file-or-url> <output.png> [waitMs]' }));
    process.exit(2);
  }
  const outAbs = path.resolve(out);
  fs.mkdirSync(path.dirname(outAbs), { recursive: true });
  staticServer.ensureWebSocket();
  let url = arg;
  let served = null;
  if (!/^[a-zA-Z]+:\/\//.test(arg)) {
    const abs = path.resolve(arg);
    if (!fs.existsSync(abs)) {
      console.log(JSON.stringify({ ok: false, error: 'file not found: ' + abs }));
      process.exit(2);
    }
    // Serve local deliverables over loopback http so ES modules, importmaps
    // and local texture/model fetches work exactly as in a real deployment.
    served = await staticServer.start(abs);
    url = served.url;
  }
  const edge = findEdge();
  if (!edge) {
    console.log(JSON.stringify({ ok: false, error: 'msedge not found (set EDGE env var)' }));
    process.exit(2);
  }
  if (typeof WebSocket === 'undefined') {
    console.log(JSON.stringify({ ok: false, error: 'Node WebSocket unavailable; need Node 22+' }));
    process.exit(2);
  }
  const port = await freePort();
  const profile = fs.mkdtempSync(path.join(os.tmpdir(), 'ta-shot-'));
  const child = spawn(edge, [
    '--headless=new', '--disable-gpu', '--no-sandbox',
    // Software WebGL: headless Edge has no GPU; without these a three.js /
    // WebGL deliverable cannot create a context and renders blank.
    '--use-angle=swiftshader', '--enable-unsafe-swiftshader', '--ignore-gpu-blocklist',
    '--no-first-run', '--no-default-browser-check', '--disable-extensions',
    `--remote-debugging-port=${port}`, `--user-data-dir=${profile}`,
    '--window-size=1280,900', 'about:blank',
  ], { stdio: 'ignore', windowsHide: true });
  let ws = null;
  try {
    let targets = [];
    for (let i = 0; i < 60; i++) {
      try {
        const r = await fetch(`http://127.0.0.1:${port}/json`);
        targets = await r.json();
        if (Array.isArray(targets) && targets.some((t) => t.type === 'page')) break;
      } catch (_) {}
      await sleep(150);
    }
    const page = (targets || []).find((t) => t.type === 'page');
    if (!page) throw new Error('no page target');
    ws = new WebSocket(page.webSocketDebuggerUrl);
    let nextId = 1;
    const pending = new Map();
    ws.onmessage = (ev) => {
      const m = JSON.parse(ev.data);
      if (m.id && pending.has(m.id)) {
        pending.get(m.id)(m);
        pending.delete(m.id);
      }
    };
    await new Promise((res, rej) => { ws.onopen = res; ws.onerror = rej; });
    const send = (method, params = {}) => new Promise((res, rej) => {
      const id = nextId++;
      pending.set(id, (m) => m.error ? rej(new Error(method + ': ' + JSON.stringify(m.error))) : res(m.result));
      ws.send(JSON.stringify({ id, method, params }));
    });
    const evalJs = async (expr) => {
      const r = await send('Runtime.evaluate', { expression: expr, returnByValue: true, awaitPromise: true });
      if (r.exceptionDetails) return undefined;
      return r.result ? r.result.value : undefined;
    };
    await send('Page.enable');
    await send('Runtime.enable');
    await send('Page.addScriptToEvaluateOnNewDocument', {
      source: `(function () {
        window.__ta_page_errors = window.__ta_page_errors || [];
        window.addEventListener('error', function (e) {
          try { window.__ta_page_errors.push(String(e && (e.message || (e.error && e.error.message)) || 'error event')); } catch (_) {}
        }, true);
        window.addEventListener('unhandledrejection', function (e) {
          try { window.__ta_page_errors.push('unhandledrejection: ' + String(e && e.reason || '')); } catch (_) {}
        });
      })();`,
    });
    await send('Page.navigate', { url });
    for (let i = 0; i < 150; i++) {
      if (await evalJs('document.readyState') === 'complete') break;
      await sleep(100);
    }
    await sleep(600);
    const clicked = await evalJs(`(() => {
      const btns = Array.from(document.querySelectorAll('button'));
      const vis = btns.find((b) => {
        const r = b.getBoundingClientRect();
        const s = getComputedStyle(b);
        return r.width > 0 && r.height > 0 && s.visibility !== 'hidden' && s.display !== 'none';
      });
      if (vis) { vis.click(); return 'clicked'; }
      return 'none';
    })()`);
    if (clicked !== 'clicked') {
      await evalJs(`(() => {
        for (const code of ['Enter', 'Space']) {
          document.dispatchEvent(new KeyboardEvent('keydown', { code, key: code === 'Space' ? ' ' : code, bubbles: true }));
        }
        window.dispatchEvent(new KeyboardEvent('keydown', { code: 'Enter', key: 'Enter', bubbles: true }));
        return 'ok';
      })()`);
    }
    await sleep(waitMs);
    const glInfo = await evalJs(`(() => { try { const c = document.createElement('canvas'); const g = c.getContext('webgl') || c.getContext('experimental-webgl'); if (!g) return { webgl: false, renderer: '' }; const e = g.getExtension('WEBGL_debug_renderer_info'); return { webgl: true, renderer: e ? String(g.getParameter(e.UNMASKED_RENDERER_WEBGL)) : '' }; } catch (_) { return { webgl: false, renderer: '' }; } })()`);
    const pageErrors = await evalJs('(window.__ta_page_errors && window.__ta_page_errors.slice(0, 8)) || []');
    const img = await send('Page.captureScreenshot', { format: 'png' });
    const buf = Buffer.from(img.data, 'base64');
    fs.writeFileSync(outAbs, buf);
    const metrics = analyzePng(buf);
    console.log(JSON.stringify({ ok: true, path: outAbs, bytes: buf.length, clicked, url, glInfo, pageErrors: Array.isArray(pageErrors) ? pageErrors : [], metrics }));
  } catch (e) {
    console.log(JSON.stringify({ ok: false, error: String(e && e.stack || e) }));
    process.exitCode = 1;
  } finally {
    try { if (ws) ws.close(); } catch (_) {}
    try { child.kill(); } catch (_) {}
    try { if (served) served.close(); } catch (_) {}
    try { fs.rmSync(profile, { recursive: true, force: true }); } catch (_) {}
  }
}
main();
