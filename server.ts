import http from 'node:http';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { Chess } from 'chess.js';
import { getCppBinaryPath } from './berserker-cli.js';

const execFileAsync = promisify(execFile);
const PORT = Number(process.env.PORT || 3000);
const HOST = '0.0.0.0';
const PROJECT_ROOT = process.cwd();

function sendJson(res: http.ServerResponse, status: number, payload: unknown): void {
  const body = JSON.stringify(payload);
  res.writeHead(status, {
    'Content-Type': 'application/json; charset=utf-8',
    'Content-Length': Buffer.byteLength(body)
  });
  res.end(body);
}

async function readJsonBody(req: http.IncomingMessage): Promise<Record<string, unknown>> {
  const chunks: Buffer[] = [];
  let total = 0;
  for await (const chunk of req) {
    const buf = Buffer.isBuffer(chunk) ? chunk : Buffer.from(chunk);
    total += buf.length;
    if (total > 65536) {
      throw new Error('Request payload too large');
    }
    chunks.push(buf);
  }
  const raw = Buffer.concat(chunks).toString('utf8').trim();
  return raw ? (JSON.parse(raw) as Record<string, unknown>) : {};
}

function validateFen(rawFen: unknown): string {
  const fallback = 'rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1';
  const fen = typeof rawFen === 'string' && rawFen.trim() ? rawFen.trim() : fallback;
  const board = new Chess(fen);
  return board.fen();
}

const INDEX_HTML = `<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <title>Berserker v0.10.0-dev — UCI Neural Chess Engine</title>
  <meta name="description" content="Berserker v0.10.0-dev native C++17 SFNNv16 NNUE chess engine analysis server." />
  <style>
    :root {
      --bg: #0d1017;
      --surface: #151a24;
      --border: #252d3d;
      --text: #e6ebf5;
      --muted: #8b95a7;
      --accent: #e06c3a;
      --accent-hover: #f07b47;
      --ok: #3fbf7f;
    }
    * { box-sizing: border-box; }
    body {
      margin: 0;
      min-height: 100vh;
      background: var(--bg);
      color: var(--text);
      font-family: ui-sans-serif, system-ui, -apple-system, Segoe UI, Roboto, sans-serif;
      display: grid;
      place-items: center;
      padding: 24px;
    }
    .panel {
      width: 100%;
      max-width: 760px;
      background: var(--surface);
      border: 1px solid var(--border);
      border-radius: 12px;
      padding: 24px;
    }
    h1 { margin: 0 0 6px; font-size: 20px; letter-spacing: -0.01em; }
    p { margin: 0 0 18px; color: var(--muted); font-size: 14px; }
    label { display: block; font-size: 12px; color: var(--muted); margin-bottom: 6px; text-transform: uppercase; letter-spacing: 0.04em; }
    input, select {
      width: 100%;
      padding: 10px 12px;
      border-radius: 8px;
      border: 1px solid var(--border);
      background: #0b0e14;
      color: var(--text);
      font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
      font-size: 13px;
    }
    .row { display: grid; grid-template-columns: 1fr 140px 140px; gap: 12px; margin-bottom: 14px; }
    @media (max-width: 640px) { .row { grid-template-columns: 1fr; } }
    .actions { display: flex; gap: 10px; margin-bottom: 16px; flex-wrap: wrap; }
    button {
      border: 0;
      border-radius: 8px;
      padding: 10px 16px;
      font-weight: 600;
      font-size: 13px;
      cursor: pointer;
      background: var(--accent);
      color: #fff;
    }
    button:hover { background: var(--accent-hover); }
    button.secondary { background: #222938; color: var(--text); }
    button.secondary:hover { background: #2d364a; }
    pre {
      margin: 0;
      padding: 14px;
      border-radius: 8px;
      background: #0b0e14;
      border: 1px solid var(--border);
      font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
      font-size: 13px;
      line-height: 1.5;
      white-space: pre-wrap;
      word-break: break-word;
      min-height: 110px;
    }
    .badge { color: var(--ok); font-size: 12px; font-weight: 600; margin-left: 8px; }
  </style>
</head>
<body>
  <main class="panel">
    <h1>Berserker v0.10.0-dev <span class="badge">Ready</span></h1>
    <p>Native C++17 SFNNv16 NNUE analysis &amp; PVS/PUCT search endpoint.</p>
    <div style="margin-bottom: 12px;">
      <label for="fen">Position FEN</label>
      <input id="fen" value="rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1" />
    </div>
    <div class="row">
      <div>
        <label for="depth">Target Depth</label>
        <input id="depth" type="number" min="1" max="32" value="10" />
      </div>
      <div>
        <label for="movetime">Movetime (ms)</label>
        <input id="movetime" type="number" min="20" max="5000" value="350" />
      </div>
      <div>
        <label for="threads">Threads</label>
        <input id="threads" type="number" min="1" max="16" value="1" />
      </div>
    </div>
    <div class="actions">
      <button id="btn-search">Run Search</button>
      <button id="btn-eval" class="secondary">Static NNUE Eval</button>
      <button id="btn-kiwi" class="secondary">Load Kiwipete</button>
    </div>
    <pre id="out">Click "Run Search" or "Static NNUE Eval" to query Berserker.</pre>
  </main>
  <script>
    const out = document.getElementById('out');
    const fenEl = document.getElementById('fen');
    const depthEl = document.getElementById('depth');
    const timeEl = document.getElementById('movetime');
    const threadsEl = document.getElementById('threads');

    document.getElementById('btn-kiwi').onclick = () => {
      fenEl.value = 'r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1';
    };

    document.getElementById('btn-eval').onclick = async () => {
      out.textContent = 'Evaluating...';
      try {
        const res = await fetch('/api/eval', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ fen: fenEl.value })
        });
        out.textContent = JSON.stringify(await res.json(), null, 2);
      } catch (e) {
        out.textContent = 'Error: ' + e.message;
      }
    };

    document.getElementById('btn-search').onclick = async () => {
      out.textContent = 'Searching...';
      try {
        const res = await fetch('/api/search', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({
            fen: fenEl.value,
            depth: Number(depthEl.value || 10),
            movetime: Number(timeEl.value || 350),
            threads: Number(threadsEl.value || 1)
          })
        });
        out.textContent = JSON.stringify(await res.json(), null, 2);
      } catch (e) {
        out.textContent = 'Error: ' + e.message;
      }
    };
  </script>
</body>
</html>
`;

const server = http.createServer(async (req, res) => {
  const urlPath = (req.url || '/').split('?')[0];

  if (req.method === 'GET' && urlPath === '/') {
    res.writeHead(200, {
      'Content-Type': 'text/html; charset=utf-8',
      'Content-Length': Buffer.byteLength(INDEX_HTML)
    });
    res.end(INDEX_HTML);
    return;
  }

  if (req.method === 'GET' && urlPath === '/health') {
    sendJson(res, 200, { status: 'ok', engine: 'Berserker v0.10.0-dev' });
    return;
  }

  if (req.method === 'POST' && urlPath === '/api/eval') {
    try {
      const body = await readJsonBody(req);
      const fen = validateFen(body.fen);
      const mode = body.mode === 'hce' ? 'hce' : 'nnue';
      const bin = getCppBinaryPath();
      const { stdout } = await execFileAsync(bin, ['--eval', fen, mode], {
        cwd: PROJECT_ROOT,
        timeout: 5000
      });
      const evalCp = parseInt(stdout.trim(), 10);
      sendJson(res, 200, { fen, mode, evalCp: Number.isFinite(evalCp) ? evalCp : 0 });
    } catch (err) {
      sendJson(res, 400, { error: err instanceof Error ? err.message : 'Invalid eval request' });
    }
    return;
  }

  if (req.method === 'POST' && urlPath === '/api/search') {
    try {
      const body = await readJsonBody(req);
      const fen = validateFen(body.fen);
      const depth = Math.max(1, Math.min(32, Math.floor(Number(body.depth) || 8)));
      const movetime = Math.max(20, Math.min(5000, Math.floor(Number(body.movetime) || 300)));
      const threads = Math.max(1, Math.min(16, Math.floor(Number(body.threads) || 1)));
      const bin = getCppBinaryPath();
      const { stdout } = await execFileAsync(
        bin,
        ['--search', fen, String(depth), String(movetime), String(threads)],
        { cwd: PROJECT_ROOT, timeout: movetime + 5000 }
      );
      const tokens = stdout.trim().split(/\s+/);
      let bestMove = '0000';
      let scoreCp = 0;
      let reachedDepth = 1;
      let nodes = 0;
      let nps = 0;
      let pv: string[] = [];
      for (let i = 0; i < tokens.length; i++) {
        if (tokens[i] === 'BESTMOVE' && tokens[i + 1]) bestMove = tokens[++i];
        else if (tokens[i] === 'SCORE' && tokens[i + 1]) scoreCp = parseInt(tokens[++i], 10) || 0;
        else if (tokens[i] === 'DEPTH' && tokens[i + 1]) reachedDepth = parseInt(tokens[++i], 10) || 1;
        else if (tokens[i] === 'NODES' && tokens[i + 1]) nodes = parseInt(tokens[++i], 10) || 0;
        else if (tokens[i] === 'NPS' && tokens[i + 1]) nps = parseInt(tokens[++i], 10) || 0;
        else if (tokens[i] === 'PV') {
          pv = tokens.slice(i + 1);
          break;
        }
      }
      sendJson(res, 200, { fen, bestMove, scoreCp, depth: reachedDepth, nodes, nps, pv });
    } catch (err) {
      sendJson(res, 400, { error: err instanceof Error ? err.message : 'Invalid search request' });
    }
    return;
  }

  sendJson(res, 404, { error: 'Not found' });
});

server.listen(PORT, HOST, () => {
  console.log(`Berserker dev server listening on http://${HOST}:${PORT}`);
});
