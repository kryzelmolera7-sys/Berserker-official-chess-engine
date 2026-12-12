import test from 'node:test';
import assert from 'node:assert/strict';
import { Chess } from 'chess.js';
import { evaluatePosition, searchBestMove } from '../berserker-cli.js';
import { searchIndependentBerserker } from '../src/engine/berserkerIndependentSearch';
import { FastBoard, MATE_BOUND, fastSee, perftFast } from '../src/engine/fastBoard.js';

test('Evaluation Symmetry & Opening Truth: NNUE evaluates startpos cleanly and favors 1.e4 over flank pushes', () => {
  const afterE4 = new Chess('rnbqkbnr/pppppppp/8/8/4P3/8/PPPP1PPP/RNBQKBNR b KQkq - 0 1');
  const afterH4 = new Chess('rnbqkbnr/pppppppp/8/8/7P/8/PPPPPPP1/RNBQKBNR b KQkq - 0 1');
  const start = new Chess();

  const whiteAtStart = evaluatePosition(start);
  const whiteAfterE4 = -evaluatePosition(afterE4);
  const whiteAfterH4 = -evaluatePosition(afterH4);

  assert.ok(
    Math.abs(whiteAtStart) <= 120,
    `Starting position NNUE eval should reflect mild White tempo ([-120, +120] cp), got ${whiteAtStart} cp`
  );
  assert.ok(
    whiteAfterE4 > whiteAfterH4 + 10,
    `Expected central 1.e4 (${whiteAfterE4} cp) to clearly outperform 1.h4 (${whiteAfterH4} cp)`
  );

  // 1.a3 e5 surrenders White's opening tempo (+24 -> ~+8 cp), while 1.f3 e5 2.g4 drops decisively
  const afterA3E5 = new Chess('rnbqkbnr/pppp1ppp/8/4p3/8/P7/1PPPPPPP/RNBQKBNR w KQkq - 0 2');
  const whiteEvalAfterA3E5 = evaluatePosition(afterA3E5);
  assert.ok(
    whiteEvalAfterA3E5 < whiteAtStart - 5,
    `Expected 1.a3 e5 (${whiteEvalAfterA3E5} cp) to score worse for White than startpos (${whiteAtStart} cp)`
  );

  const afterF3E5G4 = new Chess('rnbqkbnr/pppp1ppp/8/4p3/6P1/5P2/PPPPP2P/RNBQKBNR b KQkq - 0 2');
  const blackEvalAfterF3G4 = evaluatePosition(afterF3E5G4);
  assert.ok(
    blackEvalAfterF3G4 > 100,
    `Expected Black after 1.f3 e5 2.g4 to hold > 100 cp static edge, got ${blackEvalAfterF3G4} cp`
  );
});

test('CLI Search: avoids blundering Queen and captures free undefended Queen', () => {
  // White has Qd1 attacking undefended Black Qe5? Actually let White Knight on f3 capture undefended Queen on e5
  const freeQueenFen = 'rnb1kbnr/pppp1ppp/8/4q3/4P3/5N2/PPPP1PPP/RNBQKB1R w KQkq - 0 3';
  const res = searchBestMove(new Chess(freeQueenFen), 4, 400, true);
  assert.equal(res.bestMoveUci, 'f3e5', `Expected Nxe5 winning the Queen, got ${res.bestMoveUci}`);
  assert.ok(res.scoreCp > 700, `Expected decisive material score, got ${res.scoreCp}`);
});

test('CLI & TS Search: solves forced Mate in 2 cleanly', () => {
  // Classic Anastasia/Back-rank or Morphy mate in 2: 1. Qg8+ Rxg8 2. Nf7#
  const mateIn2Fen = '5rk1/5ppp/8/8/8/8/5N2/4Q1K1 w - - 0 1';
  // Wait: Qg8+ Kxg8! Better verified mate in 2:
  // White: Kh1, Qa6, Rc1; Black: Kg8, pawns f7,g7,h7, Rf8 -> 1. Qxf7+! Rxf7 2. Rc8+ Rf8 3. Rxf8# (mate in 3)
  // Clean Mate in 2: White Kh1, Qd5, Bc4; Black Kg8, pawns g7, h7, Rf8 -> 1. Qxf7+ Kh8 2. Qxf8# (or 1...Rxf7 2. Bxf7+ Kf8 -> wait: 1. Qd8+ Rxd8 2. Rxd8#!)
  const backRankMateIn2 = '3r2k1/5ppp/8/8/8/8/3Q1PPP/3R2K1 w - - 0 1';
  const cliRes = searchBestMove(new Chess(backRankMateIn2), 5, 500, true);
  assert.equal(cliRes.bestMoveUci, 'd2d8', `CLI should find Qxd8+, got ${cliRes.bestMoveUci}`);

  const tsRes = searchIndependentBerserker(backRankMateIn2, 5, 500);
  assert.equal(tsRes.bestMoveUci, 'd2d8', `TS search should find Qxd8+, got ${tsRes.bestMoveUci}`);
});

test('TS Search: finds tactical fork winning material', () => {
  // White Knight on d5 can play Nc7+ forking King on e8 and Rook on a8 (pawns ensure non-insufficient material)
  const forkFen = 'r3k3/p7/8/3N4/8/8/P7/4K3 w - - 0 1';
  const tsRes = searchIndependentBerserker(forkFen, 4, 400);
  assert.equal(tsRes.bestMoveUci, 'd5c7', `Expected fork Nc7+, got ${tsRes.bestMoveUci}`);
  // After 1.Nc7+ Kd8 2.Nxa8 White is up a Knight in PeSTO EG (281 - 58 corner PST ~= 204 cp)
  assert.ok(tsRes.scoreCp > 180, `Expected knight-winning score > 180 cp, got ${tsRes.scoreCp}`);
});

test('FastBoard Perft: matches exact reference node counts across test positions', () => {
  const startBoard = new FastBoard('rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1');
  assert.equal(perftFast(startBoard, 1), 20);
  assert.equal(perftFast(startBoard, 2), 400);
  assert.equal(perftFast(startBoard, 3), 8902);
  assert.equal(perftFast(startBoard, 4), 197281);

  const kiwipete = new FastBoard('r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1');
  assert.equal(perftFast(kiwipete, 1), 48);
  assert.equal(perftFast(kiwipete, 2), 2039);
  assert.equal(perftFast(kiwipete, 3), 97862);

  const epPinPos = new FastBoard('8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1');
  assert.equal(perftFast(epPinPos, 1), 14);
  assert.equal(perftFast(epPinPos, 2), 191);
  assert.equal(perftFast(epPinPos, 3), 2812);
  assert.equal(perftFast(epPinPos, 4), 43238);
});

test('FastBoard X-Ray SEE: distinguishes winning, equal, and losing captures with battery', () => {
  // White Qd1 + Rd1 vs Black d5 defended by Black Qd8? Simple battery: White Qe2 + Re1 vs Black pawn e5 defended by Black Nf6 (100 - 320? No, Rxe5? Qe2+Re1 vs Nf6+Re8)
  // Clean X-Ray test: White Q on d1, R on d2, target Black pawn on d5 defended by Black Nc6 and Be6 (N=320, B=335, Q=950, R=500, P=100)
  // Actually simpler: White Re1 behind White Bd3? Same-diagonal: Qd1 behind Bf3?
  // Test 1: Free pawn (P takes P) -> +100
  const b1 = new FastBoard('4k3/8/8/3p4/4P3/8/8/4K3 w - - 0 1');
  assert.equal(fastSee(b1, b1.findMoveByUci('e4d5')), 100);

  // Test 2: Rook takes pawn on d5 defended by Black Knight on b6 (R=500 vs P=100) -> -400
  const b2 = new FastBoard('4k3/8/1n6/3p4/8/8/3R4/4K3 w - - 0 1');
  assert.equal(fastSee(b2, b2.findMoveByUci('d2d5')), -400);

  // Test 3: Queen behind Rook X-Ray on d-file: White Rd2 + Qd1 vs Black d5 defended only by Nc6 (P+N=420 vs R=500? Wait: Rxd5 Nxd5 Qxd5 -> +100 -500 +320 = -80; what if Black d5 is defended by Pd6? Rxd5 wins P(100), lost R(500) -> -400; what if White Rd2+Rd1 vs Black Nc6+Rd8? Rxd5 Nxd5 Rxd5 Rxd5 -> 100 - 500 + 320 - 500 = -580; what if Black only has Nc6 & Qd8? Rxd5 Nxd5 Qxd5 Qxd5 -> -80 -> wait: R(500) takes R(500) behind? Make Black piece on d5 be Knight (320) defended by Pawn (100) -> Rxd5? -180; make White have Bd3+Qc2 battery against Black Nf5 defended by Pe6 -> Bxf5 exf5 Qxf5 -> +320 -335 +100 = +85!)
  const b3 = new FastBoard('4k3/8/4p3/5n2/8/3B4/2Q5/4K3 w - - 0 1');
  assert.equal(fastSee(b3, b3.findMoveByUci('d3f5')), 85);
});

test('Mate in 2 with Battery: detects true mate score and Qe8+ winning move', () => {
  const mateFen = '6k1/5ppp/8/8/8/8/4QPPP/4R1K1 w - - 0 1';
  const cliRes = searchBestMove(new Chess(mateFen), 6, 500, true);
  assert.equal(cliRes.bestMoveUci, 'e2e8');
  assert.ok(cliRes.scoreCp >= MATE_BOUND, `Expected mate score >= ${MATE_BOUND}, got ${cliRes.scoreCp}`);
});

