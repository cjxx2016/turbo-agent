#!/usr/bin/env node
// Bounded headless browser smoke check for web/HTML deliverables.
// Usage: node web_smoke.cjs <file-or-url>
// Opens the page in headless Edge via CDP, reports page exceptions/console
// messages, clicks the first visible button (or sends Enter/Space if none),
// waits for the primary flow to run, and checks that a canvas actually draws.
// Exit codes: 0 = clean, 1 = page/runtime failure, 2 = environment/tool error.
'use strict';
const fs = require('fs');
const os = require('os');
const path = require('path');
const net = require('net');
const { spawn } = require('child_process');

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

async function main() {
  const arg = process.argv[2];
  if (!arg) {
    console.log(JSON.stringify({ ok: false, error: 'usage: node web_smoke.cjs <file-path-or-url>' }));
    process.exit(2);
  }
  let url = arg;
  if (!/^[a-zA-Z]+:\/\//.test(arg)) {
    const abs = path.resolve(arg);
    if (!fs.existsSync(abs)) {
      console.log(JSON.stringify({ ok: false, error: 'file not found: ' + abs }));
      process.exit(2);
    }
    url = 'file:///' + abs.replace(/\\/g, '/').replace(/^\/+/, '');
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
  const profile = fs.mkdtempSync(path.join(os.tmpdir(), 'ta-web-smoke-'));
  const child = spawn(edge, [
    '--headless=new', '--disable-gpu', '--no-sandbox',
    '--no-first-run', '--no-default-browser-check', '--disable-extensions',
    `--remote-debugging-port=${port}`, `--user-data-dir=${profile}`,
    '--window-size=1000,800', 'about:blank',
  ], { stdio: 'ignore', windowsHide: true });

  let ws = null;
  const result = {
    ok: true, url, exceptions: [], console: [], failures: [],
  };
  const cleanup = () => {
    try { if (ws) ws.close(); } catch (_) {}
    try { child.kill(); } catch (_) {}
    try { fs.rmSync(profile, { recursive: true, force: true }); } catch (_) {}
  };
  try {
    let targets = [];
    for (let i = 0; i < 50; i++) {
      if (child.exitCode !== null) throw new Error('Edge exited early: ' + child.exitCode);
      try {
        const r = await fetch(`http://127.0.0.1:${port}/json`);
        targets = await r.json();
        if (Array.isArray(targets) && targets.some((t) => t.type === 'page')) break;
      } catch (_) {}
      await sleep(200);
    }
    const page = (targets || []).find((t) => t.type === 'page');
    if (!page) throw new Error('no page target');

    ws = new WebSocket(page.webSocketDebuggerUrl);
    let nextId = 1;
    const pending = new Map();
    const events = [];
    ws.onmessage = (ev) => {
      const m = JSON.parse(ev.data);
      if (m.id && pending.has(m.id)) {
        pending.get(m.id)(m);
        pending.delete(m.id);
      } else {
        events.push(m);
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
      if (r.exceptionDetails) {
        return { __error: r.exceptionDetails.text + ' ' + (r.exceptionDetails.exception && r.exceptionDetails.exception.description || '') };
      }
      return r.result ? r.result.value : undefined;
    };
    await send('Page.enable');
    await send('Runtime.enable');
    await send('Log.enable').catch(() => {});
    // Capture in-page error events even when the page installs its own
    // window.onerror / error listener that calls preventDefault() (which can
    // hide the exception from CDP Runtime.exceptionThrown and the console).
    await send('Page.addScriptToEvaluateOnNewDocument', {
      source: `(function () {
        window.__ta_page_errors = window.__ta_page_errors || [];
        window.addEventListener('error', function (e) {
          try {
            var msg = e && (e.message || (e.error && (e.error.stack || e.error.message))) || 'error event';
            window.__ta_page_errors.push(String(msg));
          } catch (_) {}
        }, true);
        window.addEventListener('unhandledrejection', function (e) {
          try {
            var r = e && e.reason;
            window.__ta_page_errors.push('unhandledrejection: ' + String(r && (r.stack || r.message) || r));
          } catch (_) {}
        });
      })();`,
    });
    await send('Page.navigate', { url });
    for (let i = 0; i < 60; i++) {
      const rs = await evalJs('document.readyState');
      if (rs === 'complete') break;
      await sleep(100);
    }
    await sleep(400);

    const summaryJs = `(() => {
      const c = document.getElementById('game') || document.querySelector('canvas');
      // Do not call canvas.getContext() here: probing with a different context
      // type (e.g. 2d on a WebGL canvas) makes the browser/three.js log a
      // context-creation error and can break the page's own renderer. Blank
      // rendering is assessed from the captured screenshot size instead.
      const canvasDrawn = null;
      const buttons = Array.from(document.querySelectorAll('button'));
      const ov = document.getElementById('overlay') || document.querySelector('.overlay');
      let overlayVisible = false;
      let overlayText = '';
      if (ov) {
        const s = getComputedStyle(ov);
        const r = ov.getBoundingClientRect();
        overlayVisible = s.display !== 'none' && s.visibility !== 'hidden' && r.width > 0 && r.height > 0;
        overlayText = String(ov.innerText || ov.textContent || '').replace(/\s+/g, ' ').trim().slice(0, 300);
      }
      return {
        title: document.title || '',
        readyState: document.readyState,
        hasCanvas: !!c,
        canvasDrawn,
        buttons: buttons.length,
        overlayClass: ov ? ov.className : '',
        overlayVisible,
        overlayText,
      };
    })()`;
    const initial = await evalJs(summaryJs);

    // Drive the primary entry: click the first visible button; only if no
    // button was clicked, press Enter/Space. (In games Space may toggle
    // pause, so do not send it after a button already started the flow.)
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
    await sleep(400);
    if (clicked !== 'clicked') {
      await evalJs(`(() => {
        for (const code of ['Enter', 'Space']) {
          document.dispatchEvent(new KeyboardEvent('keydown', { code, key: code === 'Space' ? ' ' : code, bubbles: true }));
        }
        window.dispatchEvent(new KeyboardEvent('keydown', { code: 'Enter', key: 'Enter', bubbles: true }));
        return 'ok';
      })()`);
    }
    await sleep(900);
    const after = await evalJs(summaryJs);
    // Bounded runtime-performance sample: animation frame throughput, worst
    // frame gap, load timing, long tasks and JS heap. Reported generically so
    // evaluators can detect lag/complexity regressions, not only crashes.
    const perf = await evalJs(`(async () => {
      const out = {};
      try {
        const n = performance.getEntriesByType('navigation')[0];
        if (n) {
          out.loadMs = Math.round(n.loadEventEnd || n.domContentLoadedEventEnd || 0);
          out.domMs = Math.round(n.domContentLoadedEventEnd || 0);
        }
      } catch (_) {}
      try {
        out.longTasks = 0; out.longTaskMs = 0;
        const obs = new PerformanceObserver((list) => {
          for (const e of list.getEntries()) {
            out.longTasks++; out.longTaskMs += Math.round(e.duration);
          }
        });
        obs.observe({ type: 'longtask', buffered: true });
      } catch (_) {}
      let frames = 0, worst = 0, last = performance.now();
      const start = last;
      await new Promise((resolve) => {
        let done = false;
        const finish = () => { if (!done) { done = true; resolve(); } };
        function loop(t) {
          frames++;
          const gap = t - last;
          if (gap > worst) worst = gap;
          last = t;
          if (t - start < 1500) requestAnimationFrame(loop); else finish();
        }
        requestAnimationFrame(loop);
        setTimeout(finish, 4000);
      });
      const elapsed = Math.max(1, performance.now() - start);
      out.frames = frames;
      out.elapsedMs = Math.round(elapsed);
      out.fps = Math.round(frames * 1000 / elapsed);
      out.worstGapMs = Math.round(worst);
      try {
        if (performance.memory) out.jsHeapMB = Math.round(performance.memory.usedJSHeapSize / 1048576);
      } catch (_) {}
      return out;
    })()`);
    result.perf = perf && typeof perf === 'object' ? perf : { error: String(perf) };
    try {
      const shot = await send('Page.captureScreenshot', { format: 'png' });
      result.renderBytes = Buffer.from(shot.data, 'base64').length;
    } catch (_) {}
    const rawPageErrors = await evalJs('(window.__ta_page_errors || []).slice(0, 10)');
    const pageErrors = Array.isArray(rawPageErrors) ? rawPageErrors : (rawPageErrors ? [String(rawPageErrors)] : []);

    result.initial = initial;
    result.after = after;
    result.pageErrors = pageErrors;
    const exceptions = events.filter((e) => e.method === 'Runtime.exceptionThrown').map((e) => {
      const d = e.params && e.params.exceptionDetails || {};
      return (d.text || 'exception') + ' ' + (d.exception && d.exception.description || '');
    });
    const consoleMsgs = events.filter((e) => e.method === 'Runtime.consoleAPICalled')
      .map((e) => (e.params.type || 'log') + ': ' + (e.params.args || []).map((a) => a.value !== undefined ? String(a.value) : (a.description || '')).join(' '));
    result.exceptions = exceptions.concat(pageErrors.map((e) => 'page_error_event: ' + e));
    result.console = consoleMsgs;
    if (exceptions.length) result.failures.push('page_exception');
    if (pageErrors.length) result.failures.push('page_error_event');
    if (consoleMsgs.length) result.failures.push('console_messages');
    if (after && after.hasCanvas && result.renderBytes && result.renderBytes < 2500) result.failures.push('canvas_blank');
    if (result.perf && typeof result.perf === 'object') {
      if (typeof result.perf.fps === 'number' && result.perf.fps < 8) {
        result.failures.push('performance_low_fps');
      }
      if (typeof result.perf.worstGapMs === 'number' && result.perf.worstGapMs > 1500) {
        result.failures.push('performance_frame_stall');
      }
      if (typeof result.perf.loadMs === 'number' && result.perf.loadMs > 20000) {
        result.failures.push('performance_slow_load');
      }
    }
    const errRe = /(出错|错误|异常|error|exception|failed|失败)/i;
    if (after && after.overlayText && errRe.test(after.overlayText) &&
        !(initial && initial.overlayText && errRe.test(initial.overlayText))) {
      result.failures.push('visible_error_text');
    }
    if (result.failures.length) result.ok = false;
    // Keep ok/perf/failures first so clipped evidence still carries the
    // runtime metrics evaluators need for performance comparison.
    const ordered = {
      ok: result.ok,
      perf: result.perf,
      renderBytes: result.renderBytes,
      failures: result.failures,
      exceptions: result.exceptions,
      console: result.console,
      initial: result.initial,
      after: result.after,
      pageErrors: result.pageErrors,
      url: result.url,
    };
    console.log(JSON.stringify(ordered));
    process.exitCode = result.ok ? 0 : 1;
  } catch (e) {
    console.log(JSON.stringify({ ok: false, url, error: String(e && e.stack || e), failures: ['tool_error'] }));
    process.exitCode = 2;
  } finally {
    cleanup();
  }
}

main();
