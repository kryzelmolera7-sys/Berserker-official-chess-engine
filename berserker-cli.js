#!/usr/bin/env node

/**
 * ============================================================================
 * Berserker v0.8.0 Standalone C++17 SFNNv16 UCI Chess Engine Bridge
 * ============================================================================
 * Launches the native C++17 Bitboard + Auto-Loading NNUE engine binary
 * (`berserker_standalone/berserker`, auto-compiled if absent) for maximum speed.
 * Exports programmatic wrappers for Node.js test & benchmark harnesses.
 * ============================================================================
 */

import fs from 'node:fs';
import path from 'node:path';
import { execFileSync, spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { Chess } from 'chess.js';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const CPP_DIR = path.join(__dirname, 'berserker_standalone');
const CPP_BINARY = path.join(CPP_DIR, 'berserker');

export const ENGINE_NAME = 'Berserker v0.8.0';
export const ENGINE_VERSION = '0.8.0';
export const ENGINE_AUTHOR = 'Berserker Engine Team';
export const DEFAULT_NET = 'nn-684d0e60e71d.nnue';

export const TT_FLAG = {
  EXACT: 0,
  LOWERBOUND: 1,
  UPPERBOUND: 2
};

let evalMode = 'nnue';
let searchMode = 'Pure-PVS';
let threads = 1;

export function setEvalMode(mode) {
  evalMode = mode;
}

export function setSearchMode(mode) {
  searchMode = mode;
}

export function getCppBinaryPath() {
  if (!fs.existsSync(CPP_BINARY)) {
    const res = spawnSync('make', ['-C', CPP_DIR], { stdio: 'inherit' });
    if (res.status !== 0 || !fs.existsSync(CPP_BINARY)) {
      throw new Error(`Failed to build native C++ engine at ${CPP_BINARY}`);
    }
  }
  return CPP_BINARY;
}

export function evaluatePosition(chess, mode = evalMode) {
  const bin = getCppBinaryPath();
  const fen = typeof chess === 'string' ? chess : chess.fen();
  const modeArg = mode === 'hce' ? 'hce' : 'nnue';
  const out = execFileSync(bin, ['--eval', fen, modeArg], { encoding: 'utf8' }).trim();
  const parsed = parseInt(out, 10);
  return Number.isFinite(parsed) ? parsed : 0;
}

export function searchBestMove(chess, targetDepth = 6, maxTimeMs = 500, silent = true) {
  const chessObj = typeof chess === 'string' ? new Chess(chess) : chess;
  const legalMoves = chessObj.moves({ verbose: true });
  if (legalMoves.length === 0) {
    return { bestMoveUci: '0000', scoreCp: 0, depth: 0, nodes: 0, nps: 0, pv: [] };
  }

  const bin = getCppBinaryPath();
  const out = execFileSync(
    bin,
    ['--search', chessObj.fen(), String(targetDepth), String(maxTimeMs), String(threads)],
    { encoding: 'utf8' }
  ).trim();

  let bestMoveUci = `${legalMoves[0].from}${legalMoves[0].to}${legalMoves[0].promotion || ''}`;
  let scoreCp = 0;
  let depth = 1;
  let nodes = 0;
  let nps = 0;
  let pv = [];

  const tokens = out.split(/\s+/);
  for (let i = 0; i < tokens.length; i++) {
    if (tokens[i] === 'BESTMOVE' && tokens[i + 1]) bestMoveUci = tokens[++i];
    else if (tokens[i] === 'SCORE' && tokens[i + 1]) scoreCp = parseInt(tokens[++i], 10) || 0;
    else if (tokens[i] === 'DEPTH' && tokens[i + 1]) depth = parseInt(tokens[++i], 10) || 1;
    else if (tokens[i] === 'NODES' && tokens[i + 1]) nodes = parseInt(tokens[++i], 10) || 0;
    else if (tokens[i] === 'NPS' && tokens[i + 1]) nps = parseInt(tokens[++i], 10) || 0;
    else if (tokens[i] === 'PV') {
      pv = tokens.slice(i + 1);
      break;
    }
  }

  if (!silent) {
    process.stdout.write(
      `info depth ${depth} score cp ${scoreCp} nodes ${nodes} nps ${nps} pv ${pv.join(' ')}\n`
    );
  }

  return {
    bestMoveUci: bestMoveUci !== '0000' ? bestMoveUci : `${legalMoves[0].from}${legalMoves[0].to}${legalMoves[0].promotion || ''}`,
    scoreCp,
    depth,
    nodes,
    nps,
    pv: pv.length > 0 ? pv : [bestMoveUci],
    searchMode
  };
}

export function searchRoot(chess, targetDepth = 16, maxTimeMs = 3000) {
  const res = searchBestMove(chess, targetDepth, maxTimeMs, false);
  process.stdout.write(`bestmove ${res.bestMoveUci}\n`);
  return res;
}

export function initUciLoop() {
  const bin = getCppBinaryPath();
  const child = spawnSync(bin, process.argv.slice(2), { stdio: 'inherit' });
  process.exit(child.status ?? 0);
}

const isDirectRun = process.argv[1] && (
  process.argv[1] === fileURLToPath(import.meta.url) ||
  process.argv[1].endsWith('berserker-cli.js')
);

if (isDirectRun) {
  initUciLoop();
}
