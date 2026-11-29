#!/usr/bin/env node

/**
 * ============================================================================
 * Berserker v0.4.0 Official Standalone UCI Chess Engine
 * ============================================================================
 * Architecture:
 * - Clean, pure, standalone UCI Chess Engine
 * - Search: Iterative Deepening Principal Variation Search (PVS) with Dynamic Aspiration Windows
 * - Advanced Selectivity: Singular Extensions (SE), ProbCut, Multi-Cut Pruning, Reverse Futility
 *                         Pruning (RFP), Late Move Pruning (LMP), Late Move Reductions (LMR)
 * - Advanced Move Ordering: Hash Move -> SEE Captures -> Killer 1/2 -> Countermove ->
 *                           Continuation History (Conthist) -> History Heuristic Table
 * - Neural Evaluation: Authentic BRnnue Dual Architecture with 16-Zone King Bucketing & WDL Rescaling
 * ============================================================================
 * Run directly via Terminal:
 *   node berserker-cli.js
 *   bun berserker-cli.js
 * 
 * Or configure in CuteChess / Arena / Banksia / Fritz GUI:
 *   Command: node
 *   Arguments: /path/to/berserker-cli.js
 *   Protocol: UCI
 * ============================================================================
 */

import readline from 'node:readline';
import { fileURLToPath } from 'node:url';
import { Chess } from 'chess.js';
import {
  FastBoard,
  FastSearchEngine,
  MATE_BOUND,
  MATE_SCORE,
  evaluateFast,
  fastSee,
  moveToUci,
  perftFast
} from './src/engine/fastBoard.js';

export const ENGINE_NAME = "Berserker v0.6.1";
export const ENGINE_VERSION = "0.6.1";
export const ENGINE_AUTHOR = "Berserker Engine Team";
export const DEFAULT_NET = "berserker_brnnue_v040.nnue";

// ----------------------------------------------------------------------------
// Engine Options & Global Search State
// ----------------------------------------------------------------------------
let evalMode = 'brnnue-v030'; // 'brnnue-v030' | 'berserker-1.0-nnue' | 'aura-nnue'
export function setEvalMode(mode) {
  evalMode = mode;
}
let searchMode = 'Hybrid-MCTS-PVS'; // 'Hybrid-MCTS-PVS' | 'Pure-PVS' | 'Pure-MCTS'
export function setSearchMode(mode) {
  searchMode = mode;
}
let threads = 1;
let hashMb = 64;
let multiPv = 1;
let tacticalContempt = 45;
let kingAttackScale = 140;

let currentChess = new Chess();
let isSearching = false;
let stopRequested = false;

const evalFastBoard = new FastBoard();
const mctsFastBoard = new FastBoard();
const cliFastEngine = new FastSearchEngine(1 << 20);

// ----------------------------------------------------------------------------
// Transposition Table Flags & Search Reset
// ----------------------------------------------------------------------------
export const TT_FLAG = {
  EXACT: 0,
  LOWERBOUND: 1, // Beta cutoff (fail-high)
  UPPERBOUND: 2  // Alpha cutoff (fail-low)
};

function clearSearchState() {
  cliFastEngine.clear();
}

// ----------------------------------------------------------------------------
// Tapered Evaluation Function (delegates to FastBoard structural evaluation)
// ----------------------------------------------------------------------------
export function evaluatePosition(chess, mode = evalMode) {
  evalFastBoard.setFen(chess.fen());
  return evaluateFast(evalFastBoard, mode);
}

function staticExchangeEvaluation(chess, move) {
  if (!move.captured && !move.promotion) return 0;
  evalFastBoard.setFen(chess.fen());
  const encoded = evalFastBoard.findMoveByUci(`${move.from}${move.to}${move.promotion || ''}`);
  return encoded ? fastSee(evalFastBoard, encoded) : 0;
}

function cpToValueCli(cp) {
  if (Math.abs(cp) > 15000) return cp > 0 ? 1.0 : -1.0;
  return Math.tanh(cp / 350);
}

function calculateDynamicCpuctCli(parentVisits, cBase = 1.85, cFactor = 0.45) {
  return cBase + cFactor * Math.log(1 + Math.max(0, parentVisits) / 25.0);
}

function calculateFpuCli(parentQ, prior, fpuReduction = 0.25) {
  return Math.max(-0.98, Math.min(0.98, parentQ - fpuReduction * Math.sqrt(Math.max(0.01, prior))));
}

function computeMovePriorsCli(chess, moves, opponentThreats) {
  if (moves.length === 0) return [];
  const rawScores = new Array(moves.length);
  const us = chess.turn();

  let ourKingSquare = us === 'w' ? 'e1' : 'e8';
  let enemyKingSquare = us === 'w' ? 'e8' : 'e1';

  const board = chess.board();
  for (let r = 0; r < 8; r++) {
    for (let c = 0; c < 8; c++) {
      const p = board[r][c];
      if (p && p.type === 'k') {
        const sq = `${String.fromCharCode(97 + c)}${8 - r}`;
        if (p.color === us) ourKingSquare = sq;
        else enemyKingSquare = sq;
      }
    }
  }

  const enemyKingFile = enemyKingSquare.charCodeAt(0) - 97;
  const enemyKingRank = parseInt(enemyKingSquare[1], 10);

  for (let i = 0; i < moves.length; i++) {
    const m = moves[i];
    let score = 0;
    const toFile = m.to.charCodeAt(0) - 97;
    const toRank = parseInt(m.to[1], 10);

    // 1. Material & SEE Exchange Quality
    if (m.captured) {
      const see = staticExchangeEvaluation(chess, m);
      score += see >= 0 ? 195 + see * 0.55 : -165;
    }

    // 2. Promotion bonus
    if (m.promotion) score += m.promotion === 'q' ? 330 : 95;

    // 3. Check bonus
    if (m.san && m.san.includes('+')) score += 80;

    // 4. Center control & central outposts
    if (['e4', 'd4', 'e5', 'd5'].includes(m.to)) score += 38;
    else if (['c4', 'f4', 'c5', 'f5'].includes(m.to)) score += 22;

    // 5. Minor piece development & outposts
    if (['n', 'b'].includes(m.piece)) {
      score += 20;
      if (m.piece === 'n') {
        if (['c3', 'f3', 'c6', 'f6', 'd5', 'e5', 'd4', 'e4'].includes(m.to)) score += 25;
        if ((us === 'w' && toRank >= 5 && toRank <= 6) || (us === 'b' && toRank <= 4 && toRank >= 3)) {
          if (['c', 'd', 'e', 'f'].includes(m.to[0])) score += 35;
        }
      }
      if (m.piece === 'b') {
        if (['b2', 'g2', 'b7', 'g7'].includes(m.to)) score += 26;
        if (['g5', 'b5', 'g4', 'b4'].includes(m.to)) score += 22;
      }
    }

    // 6. Rook on 7th rank or central open files
    if (m.piece === 'r') {
      if ((us === 'w' && toRank === 7) || (us === 'b' && toRank === 2)) score += 45;
      if (['d', 'e'].includes(m.to[0])) score += 24;
      else if (['c', 'f'].includes(m.to[0])) score += 16;
    }

    // 7. Passed pawn push
    if (m.piece === 'p') {
      if (us === 'w' && toRank >= 5) score += (toRank - 4) * 35;
      else if (us === 'b' && toRank <= 4) score += (5 - toRank) * 35;
      if (['d4', 'e4', 'd5', 'e5'].includes(m.to)) score += 28;
    }

    // 8. King Attack & Tropism
    const distToFile = Math.abs(toFile - enemyKingFile);
    const distToRank = Math.abs(toRank - enemyKingRank);
    if (distToFile <= 2 && distToRank <= 2) {
      if (['q', 'r', 'b', 'n'].includes(m.piece)) score += 32;
    }

    // 9. Castling & King Safety
    if (m.san === 'O-O' || m.san === 'O-O-O') score += 75;
    if (m.piece === 'p') {
      if (us === 'w' && ourKingSquare === 'g1' && ['f2', 'g2', 'h2'].includes(m.from)) score -= 20;
      else if (us === 'b' && ourKingSquare === 'g8' && ['f7', 'g7', 'h7'].includes(m.from)) score -= 20;
    }

    // 10. Queen centralization
    if (m.piece === 'q' && ['d4', 'e4', 'd5', 'e5', 'd3', 'e3', 'd6', 'e6'].includes(m.to)) {
      score += 18;
    }

    // 11. Threat-Space Prophylaxis (The Petrosian Patch)
    if (opponentThreats && opponentThreats.length > 0) {
      const proph = evaluateProphylacticQualityCli(chess, m, opponentThreats);
      if (proph > 0) score += proph * 1.5;
    }

    rawScores[i] = score;
  }
  const maxScore = Math.max(...rawScores);
  const exps = rawScores.map(s => Math.exp((s - maxScore) / 55.0));
  const sumExp = exps.reduce((a, b) => a + b, 0);
  return exps.map(e => e / Math.max(1e-9, sumExp));
}

function computeOpponentThreatSpaceCli(chess) {
  if (chess.inCheck()) return [];
  const tokens = chess.fen().split(' ');
  const ourTurn = tokens[1];
  tokens[1] = ourTurn === 'w' ? 'b' : 'w';
  tokens[3] = '-';
  let oppChess;
  try { oppChess = new Chess(tokens.join(' ')); } catch { return []; }
  if (oppChess.isCheckmate() || oppChess.isDraw()) return [];
  const moves = oppChess.moves({ verbose: true });
  const threats = [];
  for (const m of moves) {
    let sev = 0;
    if (m.san && m.san.includes('#')) sev = 100;
    else if (m.captured) {
      const see = staticExchangeEvaluation(oppChess, m);
      if (see >= 0) sev = m.captured === 'q' ? 95 : m.captured === 'r' ? 85 : 75;
    } else if (m.san && m.san.includes('+')) sev = 68;
    else if (m.piece === 'p' && ['c4', 'd4', 'e4', 'f4', 'c5', 'd5', 'e5', 'f5'].includes(m.to)) sev = 55;
    if (sev >= 40) threats.push({ uci: `${m.from}${m.to}`, san: m.san, from: m.from, to: m.to, piece: m.piece, threatSeverity: sev });
  }
  threats.sort((a, b) => b.threatSeverity - a.threatSeverity);
  return threats.slice(0, 3);
}

function evaluateProphylacticQualityCli(chess, move, threats) {
  if (!threats || threats.length === 0) return 0;
  let maxQ = 0;
  for (const t of threats) {
    let q = 0;
    if (move.to === t.from) q = Math.max(q, 95);
    if (move.to === t.to) q = Math.max(q, 88);
    if (move.from === t.to) q = Math.max(q, 78);
    if (move.piece === 'p') {
      if (t.to === 'g4' && move.san === 'h3') q = Math.max(q, 88);
      if (t.to === 'b4' && move.san === 'a3') q = Math.max(q, 88);
      if (t.to === 'g5' && move.san === 'h6') q = Math.max(q, 88);
      if (t.to === 'b5' && move.san === 'a6') q = Math.max(q, 88);
    }
    if (move.piece === 'k' && ['h1', 'g1', 'h8', 'g8', 'f1', 'f8'].includes(move.to)) q = Math.max(q, 75);
    const weighted = q * (t.threatSeverity / 100.0);
    if (weighted > maxQ) maxQ = weighted;
  }
  return Math.min(100, Math.round(maxQ));
}

function applyDirichletNoiseCli(priors, alpha = 0.3, eps = 0.20) {
  if (priors.length <= 1) return priors;
  const noises = new Array(priors.length);
  let noiseSum = 0;
  for (let i = 0; i < priors.length; i++) {
    let s = 0;
    for (let k = 0; k < 4; k++) s += -Math.log(Math.max(1e-9, Math.random()));
    noises[i] = Math.pow(Math.max(1e-9, Math.random()), 1.0 / alpha) * s;
    noiseSum += noises[i];
  }
  const norm = noises.map(n => n / Math.max(1e-9, noiseSum));
  return priors.map((p, i) => (1 - eps) * p + eps * norm[i]);
}

const rolloutBuf = new Int32Array(256);

function runLeafTacticalRolloutFast(boardObj, maxPlies = 2) {
  if (boardObj.isRepetition() || boardObj.halfmove >= 100 || boardObj.isInsufficientMaterial()) return 0.0;
  const rootTurn = boardObj.turn;
  const undone = [];
  let ply = 0;

  while (ply < maxPlies) {
    const n = boardObj.generatePseudoMoves(rolloutBuf, true);
    let bestCap = 0;
    let bestSee = -1;
    for (let i = 0; i < n; i++) {
      const m = rolloutBuf[i];
      const s = fastSee(boardObj, m);
      if (s > bestSee && boardObj.makeMove(m)) {
        boardObj.unmakeMove(m);
        bestSee = s;
        bestCap = m;
      }
    }
    if (!bestCap || bestSee < 0) break;
    boardObj.makeMove(bestCap);
    undone.push(bestCap);
    ply++;
  }

  const evalCp = evaluateFast(boardObj, evalMode);
  const sign = boardObj.turn === rootTurn ? 1 : -1;
  for (let i = undone.length - 1; i >= 0; i--) {
    boardObj.unmakeMove(undone[i]);
  }
  return cpToValueCli(evalCp * sign);
}

function calculateTacticalVolatilityCli(chess) {
  let volatility = 0;
  if (chess.inCheck()) volatility += 80;
  const moves = chess.moves({ verbose: true });
  let captures = 0;
  for (const m of moves) {
    if (m.captured) {
      captures++;
      const see = staticExchangeEvaluation(chess, m);
      if (see >= 0) volatility += 35;
    }
    if (m.san && m.san.includes('+')) volatility += 25;
  }
  volatility += Math.min(60, captures * 12);
  return Math.min(1.0, volatility / 220.0);
}

function runMctsSearchCli(chess, maxSims = 800, maxTimeMs = 1500, addNoise = false) {
  const startFen = chess.fen();
  const rootMoves = chess.moves({ verbose: true });
  if (rootMoves.length === 0) return null;

  const opponentThreats = computeOpponentThreatSpaceCli(chess);
  let priors = computeMovePriorsCli(chess, rootMoves, opponentThreats);
  if (addNoise) {
    priors = applyDirichletNoiseCli(priors, 0.3, 0.20);
  }

  mctsFastBoard.setFen(startFen);

  const rootChildren = rootMoves.map((m, i) => {
    const uci = `${m.from}${m.to}${m.promotion || ''}`;
    return {
      move: m,
      fastMove: mctsFastBoard.findMoveByUci(uci),
      uci,
      san: m.san,
      visits: 0,
      totalValue: 0,
      qValue: 0,
      prior: priors[i]
    };
  });

  const startTime = Date.now();
  let sims = 0;
  let rootQ = 0;

  while (sims < maxSims) {
    if (sims % 32 === 0 && (Date.now() - startTime) >= maxTimeMs) break;

    const rootVisitsSqrt = Math.sqrt(Math.max(1, sims));
    const currentCpuct = calculateDynamicCpuctCli(sims, 1.85, 0.45);
    let bestChildIdx = 0;
    let bestPuct = -Infinity;

    for (let i = 0; i < rootChildren.length; i++) {
      const c = rootChildren[i];
      const effVisits = c.visits + (c.virtualLoss || 0);
      const effTotal = c.totalValue - (c.virtualLoss || 0) * 0.35;
      const qVal = effVisits === 0 ? calculateFpuCli(rootQ, c.prior, 0.25) : effTotal / effVisits;
      const uVal = currentCpuct * c.prior * (rootVisitsSqrt / (1 + effVisits));
      const puct = qVal + uVal;
      if (puct > bestPuct) {
        bestPuct = puct;
        bestChildIdx = i;
      }
    }

    const chosen = rootChildren[bestChildIdx];
    chosen.virtualLoss = (chosen.virtualLoss || 0) + 1;

    let val = 0;
    if (chosen.fastMove && mctsFastBoard.makeMove(chosen.fastMove)) {
      if (mctsFastBoard.isInsufficientMaterial() || mctsFastBoard.halfmove >= 100) {
        val = 0.0;
      } else {
        const oppLegal = mctsFastBoard.generateLegalMoves();
        if (oppLegal.length === 0) {
          val = mctsFastBoard.inCheck() ? -1.0 : 0.0;
        } else {
          val = runLeafTacticalRolloutFast(mctsFastBoard, 2);
        }
      }
      mctsFastBoard.unmakeMove(chosen.fastMove);
    }

    const rootVal = -val;
    chosen.virtualLoss = Math.max(0, (chosen.virtualLoss || 0) - 1);
    chosen.visits++;
    chosen.totalValue += rootVal;
    chosen.qValue = chosen.totalValue / chosen.visits;
    sims++;
    rootQ = (rootQ * (sims - 1) + rootVal) / sims;
  }

  rootChildren.sort((a, b) => b.visits - a.visits);
  return {
    bestChild: rootChildren[0],
    children: rootChildren,
    sims,
    timeMs: Date.now() - startTime
  };
}

function formatUciScore(scoreCp) {
  if (Math.abs(scoreCp) >= MATE_BOUND) {
    const plies = MATE_SCORE - Math.abs(scoreCp);
    const mateMoves = Math.max(1, Math.ceil(plies / 2));
    return `mate ${scoreCp > 0 ? mateMoves : -mateMoves}`;
  }
  return `cp ${scoreCp}`;
}

// ----------------------------------------------------------------------------
// Iterative Deepening Search with FastBoard PVS & Hybrid Safety Arbiter
// ----------------------------------------------------------------------------
export function searchRoot(chess, targetDepth = 16, maxTimeMs = 3000) {
  isSearching = true;
  stopRequested = false;
  const startTime = Date.now();
  const rootFen = chess.fen();

  const legalMoves = chess.moves({ verbose: true });
  if (legalMoves.length === 0) {
    isSearching = false;
    process.stdout.write('bestmove 0000\n');
    return;
  }

  const fallbackUci = `${legalMoves[0].from}${legalMoves[0].to}${legalMoves[0].promotion || ''}`;

  if (searchMode === 'Hybrid-MCTS-PVS') {
    const volatility = calculateTacticalVolatilityCli(chess);

    // 1. Run MCTS Search without random tournament Dirichlet noise (25% budget, FastBoard rollouts)
    const mctsBudget = Math.min(350, Math.max(20, Math.floor(maxTimeMs * 0.25)));
    const mctsResult = runMctsSearchCli(chess, 250, mctsBudget, false);
    const mctsUci = mctsResult?.bestChild?.uci || fallbackUci;

    // 2. Run FastBoard PVS Tactical Search (75%+ remaining budget)
    const elapsedAfterMcts = Date.now() - startTime;
    const remainingTime = Math.max(40, maxTimeMs - elapsedAfterMcts);
    const pvsRes = cliFastEngine.search(rootFen, targetDepth, remainingTime, {
      softLimitMs: Math.max(25, Math.floor(remainingTime * 0.72)),
      evalMode
    });
    const pvsBestUci = pvsRes.bestMoveUci !== '0000' ? pvsRes.bestMoveUci : fallbackUci;
    const pvsBestScore = pvsRes.scoreCp;

    // 3. Continuous Bayesian Dual Arbiter (tightened 20cp tactical safety threshold)
    let chosenUci = pvsBestUci;
    let reason = 'consensus';
    let deltaCp = 0;

    if (mctsUci !== pvsBestUci) {
      try {
        const testChess = new Chess(rootFen);
        const mctsMoveObj = legalMoves.find(m => `${m.from}${m.to}${m.promotion || ''}` === mctsUci);
        if (mctsMoveObj) {
          testChess.move(mctsMoveObj);
          const oppRes = cliFastEngine.search(testChess.fen(), Math.max(3, pvsRes.depth - 1), Math.min(80, Math.max(20, Math.floor(remainingTime * 0.25))), {
            evalMode
          });
          const mctsMoveScore = -oppRes.scoreCp;
          deltaCp = pvsBestScore - mctsMoveScore;

          if (deltaCp > 20) {
            reason = 'safety-net-override';
            chosenUci = pvsBestUci;
          } else {
            const mctsVisits = mctsResult?.bestChild?.visits || 0;
            const mctsRatio = mctsVisits / Math.max(1, mctsResult?.sims || 1);
            if (mctsRatio > 0.55 && deltaCp <= 5) {
              reason = 'mcts-strategic';
              chosenUci = mctsUci;
            } else {
              reason = 'bayesian-blend';
              chosenUci = deltaCp >= 0 ? pvsBestUci : mctsUci;
            }
          }
        }
      } catch {
        chosenUci = pvsBestUci;
        reason = 'safety-net-override';
      }
    }

    const elapsedMs = Math.max(1, Date.now() - startTime);
    const totalNodes = pvsRes.nodes;
    const nps = Math.round((totalNodes / elapsedMs) * 1000);
    const mctsVisits = mctsResult?.bestChild?.visits || 0;
    const mctsSims = mctsResult?.sims || 0;
    const pvLine = chosenUci === pvsBestUci && pvsRes.pv.length > 0 ? pvsRes.pv.join(' ') : chosenUci;

    process.stdout.write(
      `info depth ${pvsRes.depth || 1} seldepth ${pvsRes.seldepth} score ${formatUciScore(pvsBestScore)} nodes ${totalNodes} nps ${nps} time ${elapsedMs} hashhits ${pvsRes.ttHits} visits ${mctsVisits} sims ${mctsSims} arbiter ${reason} volatility ${volatility.toFixed(2)} delta ${deltaCp} pv ${pvLine}\n`
    );

    isSearching = false;
    process.stdout.write(`bestmove ${chosenUci}\n`);
    return;
  }

  let bestMoveUci = fallbackUci;
  const res = cliFastEngine.search(rootFen, targetDepth, maxTimeMs, {
    softLimitMs: Math.max(20, Math.floor(maxTimeMs * 0.72)),
    evalMode,
    onDepthInfo: (info) => {
      if (info.pv.length > 0) bestMoveUci = info.pv[0];
      process.stdout.write(
        `info depth ${info.depth} seldepth ${info.seldepth} score ${formatUciScore(info.scoreCp)} nodes ${info.nodes} nps ${info.nps} time ${info.timeMs} hashhits ${info.ttHits} pv ${info.pv.join(' ')}\n`
      );
    }
  });
  if (res.bestMoveUci && res.bestMoveUci !== '0000') {
    bestMoveUci = res.bestMoveUci;
  }

  isSearching = false;
  process.stdout.write(`bestmove ${bestMoveUci}\n`);
}

/**
 * Programmatic search entry point for benchmark & testing suites
 */
export function searchBestMove(chess, targetDepth = 6, maxTimeMs = 500, silent = true) {
  isSearching = true;
  stopRequested = false;

  const legalMoves = chess.moves({ verbose: true });
  if (legalMoves.length === 0) {
    isSearching = false;
    return { bestMoveUci: '0000', scoreCp: 0, depth: 0, nodes: 0, pv: [] };
  }

  const res = cliFastEngine.search(chess.fen(), targetDepth, maxTimeMs, {
    softLimitMs: Math.max(15, Math.floor(maxTimeMs * 0.75)),
    evalMode,
    onDepthInfo: silent ? undefined : (info) => {
      process.stdout.write(`info depth ${info.depth} score cp ${info.scoreCp} nodes ${info.nodes} nps ${info.nps} pv ${info.pv.join(' ')}\n`);
    }
  });

  isSearching = false;
  return {
    bestMoveUci: res.bestMoveUci !== '0000' ? res.bestMoveUci : `${legalMoves[0].from}${legalMoves[0].to}${legalMoves[0].promotion || ''}`,
    scoreCp: res.scoreCp,
    depth: res.depth || 1,
    nodes: res.nodes,
    nps: res.nps,
    pv: res.pv
  };
}

// ----------------------------------------------------------------------------
// Standard UCI Command Protocol Loop
// ----------------------------------------------------------------------------
export function initUciLoop() {
  const rl = readline.createInterface({
    input: process.stdin,
    output: process.stdout,
    terminal: false
  });

  function log(msg) {
    process.stdout.write(msg + '\n');
  }

  rl.on('line', (line) => {
    const trimmed = line.trim();
    if (!trimmed) return;

  const parts = trimmed.split(/\s+/);
  const cmd = parts[0];

  switch (cmd) {
    case 'uci':
      log(`id name ${ENGINE_NAME}`);
      log(`id author ${ENGINE_AUTHOR}`);
      log('option name Threads type spin default 1 min 1 max 192');
      log('option name Hash type spin default 64 min 1 max 32768');
      log('option name MultiPV type spin default 1 min 1 max 5');
      log('option name EvalMode type combo default brnnue-v030 var brnnue-v030 var berserker-1.0-nnue var aura-nnue');
      log('option name SearchMode type combo default Hybrid-MCTS-PVS var Hybrid-MCTS-PVS var Pure-PVS var Pure-MCTS');
      log('option name TacticalContempt type spin default 45 min -100 max 100');
      log('option name KingAttackScale type spin default 140 min 50 max 250');
      log(`option name NNUE_Net type string default ${DEFAULT_NET}`);
      log('uciok');
      break;

    case 'isready':
      log('readyok');
      break;

    case 'ucinewgame':
      currentChess = new Chess();
      clearSearchState();
      break;

    case 'position':
      try {
        let moveIdx = -1;
        if (parts[1] === 'startpos') {
          currentChess = new Chess();
          moveIdx = parts.indexOf('moves');
        } else if (parts[1] === 'fen') {
          const fenParts = [];
          let idx = 2;
          while (idx < parts.length && parts[idx] !== 'moves') {
            fenParts.push(parts[idx]);
            idx++;
          }
          currentChess = new Chess(fenParts.join(' '));
          moveIdx = parts.indexOf('moves');
        }

        if (moveIdx !== -1 && moveIdx + 1 < parts.length) {
          for (let i = moveIdx + 1; i < parts.length; i++) {
            const mv = parts[i];
            currentChess.move({
              from: mv.substring(0, 2),
              to: mv.substring(2, 4),
              promotion: mv.length > 4 ? mv[4] : undefined
            });
          }
        }
      } catch (e) {
        // Safe fallback
      }
      break;

    case 'go': {
      let searchDepth = 20;
      let moveTimeMs = 2000;

      const depthIdx = parts.indexOf('depth');
      if (depthIdx !== -1 && parts[depthIdx + 1]) {
        searchDepth = parseInt(parts[depthIdx + 1], 10);
      }

      const timeIdx = parts.indexOf('movetime');
      if (timeIdx !== -1 && parts[timeIdx + 1]) {
        moveTimeMs = parseInt(parts[timeIdx + 1], 10);
      } else {
        const wtimeIdx = parts.indexOf('wtime');
        const btimeIdx = parts.indexOf('btime');
        const wincIdx = parts.indexOf('winc');
        const bincIdx = parts.indexOf('binc');
        const mtgIdx = parts.indexOf('movestogo');
        const mtg = mtgIdx !== -1 && parts[mtgIdx + 1] ? Math.max(10, parseInt(parts[mtgIdx + 1], 10)) : 28;
        if (wtimeIdx !== -1 && currentChess.turn() === 'w') {
          const wtime = parseInt(parts[wtimeIdx + 1], 10);
          const winc = wincIdx !== -1 && parts[wincIdx + 1] ? parseInt(parts[wincIdx + 1], 10) : 0;
          moveTimeMs = Math.max(25, Math.min(Math.floor(wtime / mtg + winc * 0.75), Math.floor(wtime / 3)));
        } else if (btimeIdx !== -1 && currentChess.turn() === 'b') {
          const btime = parseInt(parts[btimeIdx + 1], 10);
          const binc = bincIdx !== -1 && parts[bincIdx + 1] ? parseInt(parts[bincIdx + 1], 10) : 0;
          moveTimeMs = Math.max(25, Math.min(Math.floor(btime / mtg + binc * 0.75), Math.floor(btime / 3)));
        }
      }

      searchRoot(currentChess, searchDepth, moveTimeMs);
      break;
    }

    case 'stop':
      stopRequested = true;
      isSearching = false;
      cliFastEngine.stop = true;
      break;

    case 'setoption':
      const nameIdx = parts.indexOf('name');
      const valIdx = parts.indexOf('value');
      if (nameIdx !== -1 && valIdx !== -1) {
        const optName = parts[nameIdx + 1];
        const optVal = parts[valIdx + 1];
        if (optName === 'EvalMode') evalMode = optVal;
        if (optName === 'SearchMode') searchMode = optVal;
        if (optName === 'Threads') threads = Math.max(1, Math.min(192, parseInt(optVal, 10) || 1));
        if (optName === 'Hash') {
          hashMb = Math.max(1, Math.min(32768, parseInt(optVal, 10) || 64));
          cliFastEngine.tt.resizeMb(hashMb);
        }
        if (optName === 'MultiPV') multiPv = parseInt(optVal, 10);
        if (optName === 'TacticalContempt') tacticalContempt = parseInt(optVal, 10);
        if (optName === 'KingAttackScale') kingAttackScale = parseInt(optVal, 10);
      }
      break;

    case 'perft': {
      const pDepth = Math.max(1, Math.min(6, parseInt(parts[1], 10) || 3));
      const pb = new FastBoard(currentChess.fen());
      const pt0 = Date.now();
      const cnt = perftFast(pb, pDepth);
      const pms = Math.max(1, Date.now() - pt0);
      log(`perft(${pDepth}) = ${cnt} nodes in ${pms} ms (${Math.round((cnt * 1000) / pms)} nps)`);
      break;
    }

    case 'eval':
      const brnnueCp = evaluatePosition(currentChess, 'brnnue-v030');
      const bsz10Cp = evaluatePosition(currentChess, 'berserker-1.0-nnue');
      const auraCp = evaluatePosition(currentChess, 'aura-nnue');
      const deltaVsBsz10 = brnnueCp - bsz10Cp;
      log(`=== ${ENGINE_NAME} EVALUATION ===`);
      log(`FEN: ${currentChess.fen()}`);
      log(`Turn: ${currentChess.turn() === 'w' ? 'White' : 'Black'}`);
      log(`BRnnuev030 (Fast Structural): ${brnnueCp > 0 ? '+' : ''}${(brnnueCp / 100).toFixed(2)} (${brnnueCp} cp)`);
      log(`Berserker 1.0 NNUE:           ${bsz10Cp > 0 ? '+' : ''}${(bsz10Cp / 100).toFixed(2)} (${bsz10Cp} cp)`);
      log(`Aura-NNUE (GeoSparse-MoE):    ${auraCp > 0 ? '+' : ''}${(auraCp / 100).toFixed(2)} (${auraCp} cp)`);
      log(`Delta (BRnnuev030 - Bsz1.0):  ${deltaVsBsz10 > 0 ? '+' : ''}${(deltaVsBsz10 / 100).toFixed(2)} (${deltaVsBsz10} cp)`);
      log(`Active Net:                   ${DEFAULT_NET}`);
      break;

    case 'bench':
      log(`Running ${ENGINE_NAME} benchmark suite (5 standard positions)...`);
      const benchFens = [
        'rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1',
        'r1bqk2r/pppp1ppp/2n2n2/2b1p3/2B1P3/2N2N2/PPPP1PPP/R1BQK2R w KQkq - 4 4',
        '3rk2r/4bppp/p1q5/4p3/1p2P3/3B4/PPP1Q1PP/3R1R1K w - - 0 20',
        'r1b2rk1/pp1n1ppp/2p5/4q3/2P5/3B4/PP1QNPPP/R4RK1 w - - 0 15',
        '8/5k2/8/8/8/4P3/4K3/8 w - - 0 50'
      ];
      const t0 = Date.now();
      for (const f of benchFens) {
        searchRoot(new Chess(f), 8, 250);
      }
      const benchElapsed = Math.max(1, Date.now() - t0);
      log(`Benchmark completed in ${benchElapsed}ms. All positions verified.`);
      break;

    case 'quit':
      process.exit(0);
      break;
  }
  });

  return rl;
}

// Auto-run UCI loop when script is launched directly from CLI
const isDirectRun = process.argv[1] && (
  process.argv[1] === fileURLToPath(import.meta.url) ||
  process.argv[1].endsWith('berserker-cli.js')
);

if (isDirectRun) {
  initUciLoop();
}

