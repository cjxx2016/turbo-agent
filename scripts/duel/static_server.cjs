'use strict';
// Tiny loopback static file server shared by web_smoke.cjs / web_shot.cjs.
//
// Why: a multi-file web deliverable (ES modules, importmap, fetch() of local
// assets, textures, workers) cannot be loaded from file:// in Chromium/Edge:
// module scripts are CORS-blocked for the opaque "null" origin, so every such
// project would fail the smoke check regardless of code quality. Serving the
// project root over http://127.0.0.1 reproduces how it will actually run.
const http = require('http');
const fs = require('fs');
const path = require('path');

const MIME = {
  '.html': 'text/html; charset=utf-8', '.htm': 'text/html; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8', '.mjs': 'text/javascript; charset=utf-8',
  '.cjs': 'text/javascript; charset=utf-8', '.css': 'text/css; charset=utf-8',
  '.json': 'application/json; charset=utf-8', '.map': 'application/json',
  '.png': 'image/png', '.jpg': 'image/jpeg', '.jpeg': 'image/jpeg',
  '.gif': 'image/gif', '.svg': 'image/svg+xml', '.webp': 'image/webp',
  '.ico': 'image/x-icon', '.wasm': 'application/wasm', '.txt': 'text/plain; charset=utf-8',
  '.glb': 'model/gltf-binary', '.gltf': 'model/gltf+json', '.bin': 'application/octet-stream',
  '.woff': 'font/woff', '.woff2': 'font/woff2', '.ttf': 'font/ttf',
  '.mp3': 'audio/mpeg', '.ogg': 'audio/ogg', '.wav': 'audio/wav',
};

// Project root = nearest ancestor containing .git (a worktree has a .git file),
// else the deliverable's own directory.
function findRoot(abs) {
  const start = path.dirname(abs);
  for (let p = start; ;) {
    try { if (fs.existsSync(path.join(p, '.git'))) return p; } catch (_) {}
    const up = path.dirname(p);
    if (up === p) break;
    p = up;
  }
  return start;
}

function start(absFile) {
  const root = findRoot(absFile);
  const rootResolved = path.resolve(root);
  const server = http.createServer((req, res) => {
    try {
      let rel = decodeURIComponent((req.url || '/').split('?')[0].split('#')[0]);
      if (rel.endsWith('/')) rel += 'index.html';
      const target = path.resolve(rootResolved, '.' + rel);
      if (target !== rootResolved && !target.startsWith(rootResolved + path.sep)) {
        res.writeHead(403); res.end('forbidden'); return;
      }
      if (target.split(path.sep).includes('.git')) { res.writeHead(403); res.end('forbidden'); return; }
      fs.stat(target, (err, st) => {
        if (err || !st.isFile()) { res.writeHead(404); res.end('not found'); return; }
        const ext = path.extname(target).toLowerCase();
        res.writeHead(200, {
          'Content-Type': MIME[ext] || 'application/octet-stream',
          'Cache-Control': 'no-store',
          'Content-Length': st.size,
        });
        fs.createReadStream(target).pipe(res);
      });
    } catch (e) {
      res.writeHead(500); res.end(String(e && e.message || e));
    }
  });
  return new Promise((resolve, reject) => {
    server.on('error', reject);
    server.listen(0, '127.0.0.1', () => {
      const port = server.address().port;
      const rel = path.relative(rootResolved, path.resolve(absFile)).split(path.sep).map(encodeURIComponent).join('/');
      resolve({
        url: `http://127.0.0.1:${port}/${rel}`,
        root: rootResolved,
        close: () => { try { server.close(); } catch (_) {} },
      });
    });
  });
}

// Node < 22 has no global WebSocket; Node 20.10+/21 expose it behind a flag.
// Re-run the calling script once with the flag instead of failing the gate.
function ensureWebSocket() {
  if (typeof WebSocket !== 'undefined') return false;
  if (process.env.TA_WS_REEXEC) return false;
  const { spawnSync } = require('child_process');
  const r = spawnSync(process.execPath, ['--experimental-websocket', ...process.argv.slice(1)], {
    stdio: 'inherit', env: Object.assign({}, process.env, { TA_WS_REEXEC: '1' }),
  });
  if (r.error) return false;
  process.exit(r.status === null ? 2 : r.status);
}

module.exports = { start, findRoot, ensureWebSocket };
