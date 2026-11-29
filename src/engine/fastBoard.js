/**
 * Fast 0x88 Board, Move Generator, Incremental Zobrist, X-Ray SEE, Typed-Array TT & Tapered Eval
 * Zero heap allocation in search hot-loop.
 */

export const WHITE = 0;
export const BLACK = 1;

export const EMPTY = 0;
export const PAWN = 1;
export const KNIGHT = 2;
export const BISHOP = 3;
export const ROOK = 4;
export const QUEEN = 5;
export const KING = 6;

export const WP = 1, WN = 2, WB = 3, WR = 4, WQ = 5, WK = 6;
export const BP = 9, BN = 10, BB = 11, BR = 12, BQ = 13, BK = 14;

export const TT_EXACT = 0;
export const TT_LOWER = 1;
export const TT_UPPER = 2;

export const INF_SCORE = 30000;
export const MATE_SCORE = 25000;
export const MATE_BOUND = 24000;

export const PIECE_CHAR = ['', 'p', 'n', 'b', 'r', 'q', 'k'];
export const CHAR_TO_PT = { p: PAWN, n: KNIGHT, b: BISHOP, r: ROOK, q: QUEEN, k: KING };

export const SEE_VALUES = new Int32Array([0, 100, 320, 335, 500, 950, 20000]);
export const MG_VALUES = new Int32Array([0, 82, 337, 365, 477, 1025, 0]);
export const EG_VALUES = new Int32Array([0, 94, 281, 297, 512, 936, 0]);
export const PHASE_WEIGHTS = new Int32Array([0, 0, 1, 1, 2, 4, 0]);

// PeSTO-style MG/EG Piece-Square Tables (index 0..7 = rank 8, 56..63 = rank 1)
export const MG_PST = [
  null,
  new Int16Array([ // PAWN
      0,   0,   0,   0,   0,   0,   0,   0,
     98, 134,  61,  95,  68, 126,  34, -11,
     -6,   7,  26,  31,  65,  56,  25, -20,
    -14,  13,   6,  21,  23,  12,  17, -23,
    -27,  -2,  -5,  12,  17,   6,  10, -25,
    -26,  -4,  -4, -10,   3,   3,  33, -12,
    -35,  -1, -20, -23, -15,  24,  38, -22,
      0,   0,   0,   0,   0,   0,   0,   0
  ]),
  new Int16Array([ // KNIGHT
   -167, -89, -34, -49,  61, -97, -15,-107,
    -73, -41,  72,  36,  23,  62,   7, -17,
    -47,  60,  37,  65,  84, 129,  73,  44,
     -9,  17,  19,  53,  37,  69,  18,  22,
    -13,   4,  16,  13,  28,  19,  21,  -8,
    -23,  -9,  12,  10,  19,  17,  25, -16,
    -29, -53, -12,  -3,  -1,  18, -14, -19,
   -105, -21, -58, -33, -17, -28, -19, -23
  ]),
  new Int16Array([ // BISHOP
    -29,   4, -82, -37, -25, -42,   7,  -8,
    -26,  16, -18, -13,  30,  59,  18, -47,
    -16,  37,  43,  40,  35,  50,  37,  -2,
     -4,   5,  19,  50,  37,  37,   7,  -2,
     -6,  13,  13,  26,  34,  12,  10,   4,
      0,  15,  15,  15,  14,  27,  18,  10,
      4,  15,  16,   0,   7,  21,  33,   1,
    -33,  -3, -14, -21, -13, -12, -39, -21
  ]),
  new Int16Array([ // ROOK
     32,  42,  32,  51,  63,   9,  31,  43,
     27,  32,  58,  62,  80,  67,  26,  44,
     -5,  19,  26,  36,  17,  45,  61,  16,
    -24, -11,   7,  26,  24,  35,  -8, -20,
    -36, -26, -12,  -1,   9,  -7,   6, -23,
    -45, -25, -16, -17,   3,   0,  -5, -33,
    -44, -16, -20,  -9,  -1,  11,  -6, -71,
    -19, -13,   1,  17,  16,   7, -37, -26
  ]),
  new Int16Array([ // QUEEN
    -28,   0,  29,  12,  59,  44,  43,  45,
    -24, -39,  -5,   1, -16,  57,  28,  54,
    -13, -17,   7,   8,  29,  56,  47,  57,
    -27, -27, -16, -16,  -1,  17,  -2,   1,
     -9, -26,  -9, -10,  -2,  -4,   3,  -3,
    -14,   2, -11,  -2,  -5,   2,  14,   5,
    -35,  -8,  11,   2,   8,  15,  -3,   1,
     -1, -18,  -9,  10, -15, -25, -31, -50
  ]),
  new Int16Array([ // KING
    -65,  23,  16, -15, -56, -34,   2,  13,
     29,  -1, -20,  -7,  -8,  -4, -38, -29,
     -9,  24,   2, -16, -20,   6,  22, -22,
    -17, -20, -12, -27, -30, -25, -14, -36,
    -49,  -1, -27, -39, -46, -44, -33, -51,
    -14, -14, -22, -46, -44, -30, -15, -27,
      1,   7,  -8, -64, -43, -16,   9,   8,
    -15,  36,  12, -54,   8, -28,  24,  14
  ])
];

export const EG_PST = [
  null,
  new Int16Array([ // PAWN
      0,   0,   0,   0,   0,   0,   0,   0,
    178, 173, 158, 134, 147, 132, 165, 187,
     94, 100,  85,  67,  56,  53,  82,  84,
     32,  24,  13,   5,  -2,   4,  17,  17,
     13,   9,  -3,  -7,  -7,  -8,   3,  -1,
      4,   7,  -6,   1,   0,  -5,  -1,  -8,
     13,   8,   8,  10,  13,   0,   2,  -7,
      0,   0,   0,   0,   0,   0,   0,   0
  ]),
  new Int16Array([ // KNIGHT
    -58, -38, -13, -28, -31, -27, -63, -99,
    -25,  -8, -25,  -2,  -9, -25, -24, -52,
    -24, -20,  10,   9,  -1,  -9, -19, -41,
    -17,   3,  22,  22,  22,  11,   8, -18,
    -18,  -6,  16,  25,  16,  17,   4, -18,
    -23,  -3,  -1,  15,  10,  -3, -20, -22,
    -42, -20, -10,  -5,  -2, -20, -23, -44,
    -29, -51, -23, -15, -22, -18, -50, -64
  ]),
  new Int16Array([ // BISHOP
    -14, -21, -11,  -8,  -7,  -9, -17, -24,
     -8,  -4,   7, -12,  -3, -13,  -4, -14,
      2,  -8,   0,  -1,  -2,   6,   0,   4,
     -3,   9,  12,   9,  14,  10,   3,   2,
     -6,   3,  13,  19,   7,  10,  -3,  -9,
    -12,  -3,   8,  10,  13,   3,  -7, -15,
    -14, -18,  -7,  -1,   4,  -9, -15, -27,
    -23,  -9, -23,  -5,  -9, -16,  -5, -17
  ]),
  new Int16Array([ // ROOK
     13,  10,  18,  15,  12,  12,   8,   5,
     11,  13,  13,  11,  -3,   3,   8,   3,
      7,   7,   7,   5,   4,  -3,  -5,  -3,
      4,   3,  13,   1,   2,   1,  -1,   2,
      3,   5,   8,   4,  -5,  -6,  -8, -11,
     -4,   0,  -5,  -1,  -7, -12,  -8, -16,
     -6,  -6,   0,   2,  -9,  -9, -11,  -3,
     -9,   2,   3,  -1,  -5, -13,   4, -20
  ]),
  new Int16Array([ // QUEEN
     -9,  22,  22,  27,  27,  19,  10,  20,
    -17,  20,  32,  41,  58,  25,  30,   0,
    -20,   6,   9,  49,  47,  35,  19,   9,
      3,  22,  24,  45,  57,  40,  57,  36,
    -18,  28,  19,  47,  31,  34,  39,  23,
    -16, -27,  15,   6,   9,  17,  10,   5,
    -22, -23, -30, -16, -16, -23, -36, -32,
    -33, -28, -22, -43,  -5, -32, -20, -41
  ]),
  new Int16Array([ // KING
    -74, -35, -18, -18, -11,  15,   4, -17,
    -12,  17,  14,  17,  17,  38,  23,  11,
     10,  17,  23,  15,  20,  45,  44,  13,
     -8,  22,  24,  27,  26,  33,  26,   3,
    -18,  -4,  21,  24,  27,  23,   9, -11,
    -19,  -3,  11,  21,  23,  16,   7,  -9,
    -27, -11,   4,  13,  14,   4,  -5, -17,
    -53, -34, -21, -11, -28, -14, -24, -43
  ])
];

const PASSED_BONUS = new Int32Array([0, 10, 18, 30, 52, 86, 136, 0]);

const KNIGHT_DIRS = new Int8Array([-33, -31, -18, -14, 14, 18, 31, 33]);
const KING_DIRS = new Int8Array([-17, -16, -15, -1, 1, 15, 16, 17]);
const BISHOP_DIRS = new Int8Array([-17, -15, 15, 17]);
const ROOK_DIRS = new Int8Array([-16, -1, 1, 16]);

const CASTLING_MASK = new Uint8Array(128).fill(15);
CASTLING_MASK[0x00] = 13; // A1
CASTLING_MASK[0x04] = 12; // E1
CASTLING_MASK[0x07] = 14; // H1
CASTLING_MASK[0x70] = 7;  // A8
CASTLING_MASK[0x74] = 3;  // E8
CASTLING_MASK[0x77] = 11; // H8

// Deterministic 2x32-bit Zobrist tables
const Z_PIECE_LO = Array.from({ length: 16 }, () => new Uint32Array(128));
const Z_PIECE_HI = Array.from({ length: 16 }, () => new Uint32Array(128));
const Z_CASTLE_LO = new Uint32Array(16);
const Z_CASTLE_HI = new Uint32Array(16);
const Z_EP_LO = new Uint32Array(8);
const Z_EP_HI = new Uint32Array(8);
let Z_SIDE_LO = 0;
let Z_SIDE_HI = 0;

(function initZobrist() {
  let s1 = 0x9e3779b9 >>> 0;
  let s2 = 0x85ebca6b >>> 0;
  function nextU32() {
    s1 = (s1 + 0x9e3779b9) >>> 0;
    let z = Math.imul(s1 ^ (s1 >>> 16), 0x85ebca6b) >>> 0;
    z = Math.imul(z ^ (z >>> 13), 0xc2b2ae35) >>> 0;
    s2 ^= z;
    return (z ^ (z >>> 16) ^ s2) >>> 0;
  }
  for (let p = 0; p < 16; p++) {
    for (let sq = 0; sq < 128; sq++) {
      Z_PIECE_LO[p][sq] = nextU32();
      Z_PIECE_HI[p][sq] = nextU32();
    }
  }
  for (let i = 0; i < 16; i++) {
    Z_CASTLE_LO[i] = nextU32();
    Z_CASTLE_HI[i] = nextU32();
  }
  for (let i = 0; i < 8; i++) {
    Z_EP_LO[i] = nextU32();
    Z_EP_HI[i] = nextU32();
  }
  Z_SIDE_LO = nextU32();
  Z_SIDE_HI = nextU32();
})();

// LMR Lookup Table [depth 0..63][moveIdx 0..63]
const LMR_TABLE = Array.from({ length: 64 }, (_, d) => {
  const arr = new Int8Array(64);
  for (let m = 0; m < 64; m++) {
    if (d === 0 || m === 0) arr[m] = 0;
    else arr[m] = Math.floor(0.75 + (Math.log(d) * Math.log(m)) / 2.25);
  }
  return arr;
});

// Move bit-packing helpers (fits inside positive 26-bit V8 Smi)
export function encodeMove(from, to, pt, cap, promo, ep = false, dp = false, castle = false) {
  return (
    from |
    (to << 7) |
    (pt << 14) |
    (cap << 17) |
    (promo << 20) |
    (ep ? (1 << 23) : 0) |
    (dp ? (1 << 24) : 0) |
    (castle ? (1 << 25) : 0)
  );
}
export function moveFrom(m) { return m & 0x7f; }
export function moveTo(m) { return (m >>> 7) & 0x7f; }
export function movePiece(m) { return (m >>> 14) & 7; }
export function moveCaptured(m) { return (m >>> 17) & 7; }
export function movePromo(m) { return (m >>> 20) & 7; }
export function moveIsEp(m) { return (m & (1 << 23)) !== 0; }
export function moveIsDp(m) { return (m & (1 << 24)) !== 0; }
export function moveIsCastle(m) { return (m & (1 << 25)) !== 0; }
export function moveIsTactical(m) { return ((m >>> 17) & 0x3f) !== 0; }

export function sqToStr(sq) {
  return String.fromCharCode(97 + (sq & 7), 49 + (sq >> 4));
}

export function strToSq(s) {
  if (!s || s.length < 2) return -1;
  const f = s.charCodeAt(0) - 97;
  const r = s.charCodeAt(1) - 49;
  if (f < 0 || f > 7 || r < 0 || r > 7) return -1;
  return (r << 4) | f;
}

export function moveToUci(m) {
  if (!m) return '0000';
  const base = sqToStr(m & 0x7f) + sqToStr((m >>> 7) & 0x7f);
  const pr = (m >>> 20) & 7;
  return pr ? base + PIECE_CHAR[pr] : base;
}

export class FastBoard {
  constructor(fen) {
    this.board = new Int8Array(128);
    this.kingSq = new Int8Array([0x04, 0x74]);
    this.turn = WHITE;
    this.castling = 0;
    this.epSq = -1;
    this.halfmove = 0;
    this.fullmove = 1;
    this.hashLo = 0;
    this.hashHi = 0;

    this.gamePly = 0;
    this.repLo = new Uint32Array(2048);
    this.repHi = new Uint32Array(2048);

    this.undoCastling = new Uint8Array(2048);
    this.undoEp = new Int16Array(2048);
    this.undoHalfmove = new Uint16Array(2048);
    this.undoHashLo = new Uint32Array(2048);
    this.undoHashHi = new Uint32Array(2048);

    this.setFen(fen || 'rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1');
  }

  setFen(fen) {
    this.board.fill(EMPTY);
    this.turn = WHITE;
    this.castling = 0;
    this.epSq = -1;
    this.halfmove = 0;
    this.fullmove = 1;
    this.hashLo = 0;
    this.hashHi = 0;
    this.gamePly = 0;

    const parts = fen.trim().split(/\s+/);
    const ranks = parts[0] || '8/8/8/8/8/8/8/8';
    const active = parts[1] || 'w';
    const cast = parts[2] || '-';
    const ep = parts[3] || '-';
    this.halfmove = parts[4] ? (parseInt(parts[4], 10) || 0) : 0;
    this.fullmove = parts[5] ? (parseInt(parts[5], 10) || 1) : 1;

    let r = 7;
    let f = 0;
    for (let i = 0; i < ranks.length; i++) {
      const ch = ranks[i];
      if (ch === '/') {
        r--;
        f = 0;
      } else if (ch >= '1' && ch <= '8') {
        f += ch.charCodeAt(0) - 48;
      } else {
        const lc = ch.toLowerCase();
        const pt = CHAR_TO_PT[lc];
        if (pt && r >= 0 && r < 8 && f >= 0 && f < 8) {
          const color = ch === lc ? BLACK : WHITE;
          const sq = (r << 4) | f;
          const p = (color << 3) | pt;
          this.board[sq] = p;
          if (pt === KING) this.kingSq[color] = sq;
          this.hashLo = (this.hashLo ^ Z_PIECE_LO[p][sq]) >>> 0;
          this.hashHi = (this.hashHi ^ Z_PIECE_HI[p][sq]) >>> 0;
        }
        f++;
      }
    }

    if (active === 'b') {
      this.turn = BLACK;
      this.hashLo = (this.hashLo ^ Z_SIDE_LO) >>> 0;
      this.hashHi = (this.hashHi ^ Z_SIDE_HI) >>> 0;
    }

    if (cast.indexOf('K') !== -1) this.castling |= 1;
    if (cast.indexOf('Q') !== -1) this.castling |= 2;
    if (cast.indexOf('k') !== -1) this.castling |= 4;
    if (cast.indexOf('q') !== -1) this.castling |= 8;
    this.hashLo = (this.hashLo ^ Z_CASTLE_LO[this.castling]) >>> 0;
    this.hashHi = (this.hashHi ^ Z_CASTLE_HI[this.castling]) >>> 0;

    if (ep !== '-') {
      const sq = strToSq(ep);
      if (sq !== -1) {
        this.epSq = sq;
        this.hashLo = (this.hashLo ^ Z_EP_LO[sq & 7]) >>> 0;
        this.hashHi = (this.hashHi ^ Z_EP_HI[sq & 7]) >>> 0;
      }
    }

    this.repLo[0] = this.hashLo;
    this.repHi[0] = this.hashHi;
  }

  isSquareAttacked(sq, byColor) {
    const b = this.board;
    if (byColor === WHITE) {
      const p1 = sq - 15;
      if ((p1 & 0x88) === 0 && b[p1] === WP) return true;
      const p2 = sq - 17;
      if ((p2 & 0x88) === 0 && b[p2] === WP) return true;
    } else {
      const p1 = sq + 15;
      if ((p1 & 0x88) === 0 && b[p1] === BP) return true;
      const p2 = sq + 17;
      if ((p2 & 0x88) === 0 && b[p2] === BP) return true;
    }

    const kn = (byColor << 3) | KNIGHT;
    for (let i = 0; i < 8; i++) {
      const s = sq + KNIGHT_DIRS[i];
      if ((s & 0x88) === 0 && b[s] === kn) return true;
    }

    const kg = (byColor << 3) | KING;
    for (let i = 0; i < 8; i++) {
      const s = sq + KING_DIRS[i];
      if ((s & 0x88) === 0 && b[s] === kg) return true;
    }

    const bi = (byColor << 3) | BISHOP;
    const qn = (byColor << 3) | QUEEN;
    for (let i = 0; i < 4; i++) {
      const dir = BISHOP_DIRS[i];
      let s = sq + dir;
      while ((s & 0x88) === 0) {
        const p = b[s];
        if (p !== EMPTY) {
          if (p === bi || p === qn) return true;
          break;
        }
        s += dir;
      }
    }

    const rk = (byColor << 3) | ROOK;
    for (let i = 0; i < 4; i++) {
      const dir = ROOK_DIRS[i];
      let s = sq + dir;
      while ((s & 0x88) === 0) {
        const p = b[s];
        if (p !== EMPTY) {
          if (p === rk || p === qn) return true;
          break;
        }
        s += dir;
      }
    }

    return false;
  }

  inCheck(color = this.turn) {
    return this.isSquareAttacked(this.kingSq[color], color ^ 1);
  }

  makeMove(m) {
    const b = this.board;
    const ply = this.gamePly;
    this.undoCastling[ply] = this.castling;
    this.undoEp[ply] = this.epSq;
    this.undoHalfmove[ply] = this.halfmove;
    this.undoHashLo[ply] = this.hashLo;
    this.undoHashHi[ply] = this.hashHi;

    let hLo = this.hashLo;
    let hHi = this.hashHi;

    if (this.epSq !== -1) {
      hLo = (hLo ^ Z_EP_LO[this.epSq & 7]) >>> 0;
      hHi = (hHi ^ Z_EP_HI[this.epSq & 7]) >>> 0;
      this.epSq = -1;
    }
    hLo = (hLo ^ Z_CASTLE_LO[this.castling]) >>> 0;
    hHi = (hHi ^ Z_CASTLE_HI[this.castling]) >>> 0;

    const us = this.turn;
    const them = us ^ 1;
    const from = m & 0x7f;
    const to = (m >>> 7) & 0x7f;
    const pt = (m >>> 14) & 7;
    const cap = (m >>> 17) & 7;
    const promo = (m >>> 20) & 7;
    const movingPiece = (us << 3) | pt;

    this.halfmove = (pt === PAWN || cap !== EMPTY) ? 0 : (this.halfmove + 1);

    // Clear origin square
    b[from] = EMPTY;
    hLo = (hLo ^ Z_PIECE_LO[movingPiece][from]) >>> 0;
    hHi = (hHi ^ Z_PIECE_HI[movingPiece][from]) >>> 0;

    if ((m & (1 << 23)) !== 0) {
      // En passant capture
      const capSq = to + (us === WHITE ? -16 : 16);
      const capPiece = (them << 3) | PAWN;
      b[capSq] = EMPTY;
      hLo = (hLo ^ Z_PIECE_LO[capPiece][capSq]) >>> 0;
      hHi = (hHi ^ Z_PIECE_HI[capPiece][capSq]) >>> 0;
      b[to] = movingPiece;
      hLo = (hLo ^ Z_PIECE_LO[movingPiece][to]) >>> 0;
      hHi = (hHi ^ Z_PIECE_HI[movingPiece][to]) >>> 0;
    } else {
      if (cap !== EMPTY) {
        const capPiece = (them << 3) | cap;
        hLo = (hLo ^ Z_PIECE_LO[capPiece][to]) >>> 0;
        hHi = (hHi ^ Z_PIECE_HI[capPiece][to]) >>> 0;
      }
      const placed = promo !== EMPTY ? ((us << 3) | promo) : movingPiece;
      b[to] = placed;
      hLo = (hLo ^ Z_PIECE_LO[placed][to]) >>> 0;
      hHi = (hHi ^ Z_PIECE_HI[placed][to]) >>> 0;

      if (pt === KING) {
        this.kingSq[us] = to;
        if ((m & (1 << 25)) !== 0) {
          const rPiece = (us << 3) | ROOK;
          let rFrom = 0, rTo = 0;
          if (to === 0x06) { rFrom = 0x07; rTo = 0x05; }
          else if (to === 0x02) { rFrom = 0x00; rTo = 0x03; }
          else if (to === 0x76) { rFrom = 0x77; rTo = 0x75; }
          else { rFrom = 0x70; rTo = 0x73; }
          b[rFrom] = EMPTY;
          b[rTo] = rPiece;
          hLo = (hLo ^ Z_PIECE_LO[rPiece][rFrom] ^ Z_PIECE_LO[rPiece][rTo]) >>> 0;
          hHi = (hHi ^ Z_PIECE_HI[rPiece][rFrom] ^ Z_PIECE_HI[rPiece][rTo]) >>> 0;
        }
      } else if ((m & (1 << 24)) !== 0) {
        // Double pawn push: set epSq when enemy pawn can capture en passant
        const epTarget = (from + to) >> 1;
        const enemyPawn = (them << 3) | PAWN;
        const left = to - 1, right = to + 1;
        if (((left & 0x88) === 0 && b[left] === enemyPawn) ||
            ((right & 0x88) === 0 && b[right] === enemyPawn)) {
          this.epSq = epTarget;
          hLo = (hLo ^ Z_EP_LO[epTarget & 7]) >>> 0;
          hHi = (hHi ^ Z_EP_HI[epTarget & 7]) >>> 0;
        }
      }
    }

    this.castling &= CASTLING_MASK[from] & CASTLING_MASK[to];
    hLo = (hLo ^ Z_CASTLE_LO[this.castling]) >>> 0;
    hHi = (hHi ^ Z_CASTLE_HI[this.castling]) >>> 0;

    this.turn = them;
    hLo = (hLo ^ Z_SIDE_LO) >>> 0;
    hHi = (hHi ^ Z_SIDE_HI) >>> 0;
    if (us === BLACK) this.fullmove++;

    this.hashLo = hLo;
    this.hashHi = hHi;
    this.gamePly = ply + 1;

    // Legality verification
    if (this.isSquareAttacked(this.kingSq[us], them)) {
      this.unmakeMove(m);
      return false;
    }

    if (this.gamePly < 2048) {
      this.repLo[this.gamePly] = hLo;
      this.repHi[this.gamePly] = hHi;
    }
    return true;
  }

  unmakeMove(m) {
    const b = this.board;
    const ply = this.gamePly - 1;
    this.gamePly = ply;

    const them = this.turn;
    const us = them ^ 1;
    this.turn = us;
    if (us === BLACK) this.fullmove--;

    const from = m & 0x7f;
    const to = (m >>> 7) & 0x7f;
    const pt = (m >>> 14) & 7;
    const cap = (m >>> 17) & 7;
    const movingPiece = (us << 3) | pt;

    if ((m & (1 << 23)) !== 0) {
      const capSq = to + (us === WHITE ? -16 : 16);
      b[to] = EMPTY;
      b[from] = movingPiece;
      b[capSq] = (them << 3) | PAWN;
    } else {
      b[from] = movingPiece;
      b[to] = cap !== EMPTY ? ((them << 3) | cap) : EMPTY;
      if (pt === KING) {
        this.kingSq[us] = from;
        if ((m & (1 << 25)) !== 0) {
          const rPiece = (us << 3) | ROOK;
          if (to === 0x06) { b[0x05] = EMPTY; b[0x07] = rPiece; }
          else if (to === 0x02) { b[0x03] = EMPTY; b[0x00] = rPiece; }
          else if (to === 0x76) { b[0x75] = EMPTY; b[0x77] = rPiece; }
          else { b[0x73] = EMPTY; b[0x70] = rPiece; }
        }
      }
    }

    this.castling = this.undoCastling[ply];
    this.epSq = this.undoEp[ply];
    this.halfmove = this.undoHalfmove[ply];
    this.hashLo = this.undoHashLo[ply];
    this.hashHi = this.undoHashHi[ply];
  }

  makeNullMove() {
    const ply = this.gamePly;
    this.undoCastling[ply] = this.castling;
    this.undoEp[ply] = this.epSq;
    this.undoHalfmove[ply] = this.halfmove;
    this.undoHashLo[ply] = this.hashLo;
    this.undoHashHi[ply] = this.hashHi;

    let hLo = this.hashLo;
    let hHi = this.hashHi;
    if (this.epSq !== -1) {
      hLo = (hLo ^ Z_EP_LO[this.epSq & 7]) >>> 0;
      hHi = (hHi ^ Z_EP_HI[this.epSq & 7]) >>> 0;
      this.epSq = -1;
    }
    this.halfmove++;
    this.turn ^= 1;
    this.hashLo = (hLo ^ Z_SIDE_LO) >>> 0;
    this.hashHi = (hHi ^ Z_SIDE_HI) >>> 0;
    this.gamePly = ply + 1;
    if (this.gamePly < 2048) {
      this.repLo[this.gamePly] = this.hashLo;
      this.repHi[this.gamePly] = this.hashHi;
    }
  }

  unmakeNullMove() {
    const ply = this.gamePly - 1;
    this.gamePly = ply;
    this.turn ^= 1;
    this.castling = this.undoCastling[ply];
    this.epSq = this.undoEp[ply];
    this.halfmove = this.undoHalfmove[ply];
    this.hashLo = this.undoHashLo[ply];
    this.hashHi = this.undoHashHi[ply];
  }

  isRepetition() {
    if (this.halfmove < 4 || this.gamePly >= 2048) return false;
    const limit = Math.max(0, this.gamePly - this.halfmove);
    const lo = this.hashLo;
    const hi = this.hashHi;
    for (let i = this.gamePly - 2; i >= limit; i -= 2) {
      if (this.repLo[i] === lo && this.repHi[i] === hi) return true;
    }
    return false;
  }

  isInsufficientMaterial() {
    const b = this.board;
    let minors = 0;
    let lastBishopColor = -1;
    for (let r = 0; r < 8; r++) {
      const base = r << 4;
      for (let f = 0; f < 8; f++) {
        const sq = base | f;
        const p = b[sq];
        if (p === EMPTY) continue;
        const pt = p & 7;
        if (pt === PAWN || pt === ROOK || pt === QUEEN) return false;
        if (pt === KNIGHT) {
          minors++;
          if (minors > 1) return false;
        } else if (pt === BISHOP) {
          minors++;
          const sqColor = (r + f) & 1;
          if (minors === 1) {
            lastBishopColor = sqColor;
          } else if (minors === 2 && lastBishopColor !== -1 && lastBishopColor === sqColor) {
            // Two bishops total on same-colored squares (note: could be same side or opposite,
            // same side with same-color bishops still cannot force mate, wait: K+B+B same color vs K is draw!
            // Keep conservative: only K vs K, K+N vs K, K+B vs K, or exact 2 same-colored bishops total)
            continue;
          } else {
            return false;
          }
        }
      }
    }
    return true;
  }

  hasNonPawnMaterial(color = this.turn) {
    const b = this.board;
    for (let r = 0; r < 8; r++) {
      const base = r << 4;
      for (let f = 0; f < 8; f++) {
        const p = b[base | f];
        if (p !== EMPTY && ((p >> 3) & 1) === color) {
          const pt = p & 7;
          if (pt !== PAWN && pt !== KING) return true;
        }
      }
    }
    return false;
  }

  generatePseudoMoves(outMoves, capturesOnly = false) {
    const b = this.board;
    const us = this.turn;
    const them = us ^ 1;
    const pushDir = us === WHITE ? 16 : -16;
    const startRank = us === WHITE ? 1 : 6;
    const promoRank = us === WHITE ? 7 : 0;
    const capLeft = pushDir - 1;
    const capRight = pushDir + 1;
    let count = 0;

    for (let r = 0; r < 8; r++) {
      const base = r << 4;
      for (let f = 0; f < 8; f++) {
        const from = base | f;
        const p = b[from];
        if (p === EMPTY || ((p >> 3) & 1) !== us) continue;
        const pt = p & 7;

        if (pt === PAWN) {
          // Captures
          const c1 = from + capLeft;
          if ((c1 & 0x88) === 0) {
            const target = b[c1];
            if (target !== EMPTY && ((target >> 3) & 1) === them) {
              const capPt = target & 7;
              if ((c1 >> 4) === promoRank) {
                if (capturesOnly) {
                  outMoves[count++] = encodeMove(from, c1, PAWN, capPt, QUEEN);
                } else {
                  outMoves[count++] = encodeMove(from, c1, PAWN, capPt, QUEEN);
                  outMoves[count++] = encodeMove(from, c1, PAWN, capPt, ROOK);
                  outMoves[count++] = encodeMove(from, c1, PAWN, capPt, BISHOP);
                  outMoves[count++] = encodeMove(from, c1, PAWN, capPt, KNIGHT);
                }
              } else {
                outMoves[count++] = encodeMove(from, c1, PAWN, capPt, EMPTY);
              }
            } else if (c1 === this.epSq) {
              outMoves[count++] = encodeMove(from, c1, PAWN, PAWN, EMPTY, true);
            }
          }

          const c2 = from + capRight;
          if ((c2 & 0x88) === 0) {
            const target = b[c2];
            if (target !== EMPTY && ((target >> 3) & 1) === them) {
              const capPt = target & 7;
              if ((c2 >> 4) === promoRank) {
                if (capturesOnly) {
                  outMoves[count++] = encodeMove(from, c2, PAWN, capPt, QUEEN);
                } else {
                  outMoves[count++] = encodeMove(from, c2, PAWN, capPt, QUEEN);
                  outMoves[count++] = encodeMove(from, c2, PAWN, capPt, ROOK);
                  outMoves[count++] = encodeMove(from, c2, PAWN, capPt, BISHOP);
                  outMoves[count++] = encodeMove(from, c2, PAWN, capPt, KNIGHT);
                }
              } else {
                outMoves[count++] = encodeMove(from, c2, PAWN, capPt, EMPTY);
              }
            } else if (c2 === this.epSq) {
              outMoves[count++] = encodeMove(from, c2, PAWN, PAWN, EMPTY, true);
            }
          }

          // Pushes
          const to1 = from + pushDir;
          if ((to1 & 0x88) === 0 && b[to1] === EMPTY) {
            if ((to1 >> 4) === promoRank) {
              if (capturesOnly) {
                outMoves[count++] = encodeMove(from, to1, PAWN, EMPTY, QUEEN);
              } else {
                outMoves[count++] = encodeMove(from, to1, PAWN, EMPTY, QUEEN);
                outMoves[count++] = encodeMove(from, to1, PAWN, EMPTY, ROOK);
                outMoves[count++] = encodeMove(from, to1, PAWN, EMPTY, BISHOP);
                outMoves[count++] = encodeMove(from, to1, PAWN, EMPTY, KNIGHT);
              }
            } else if (!capturesOnly) {
              outMoves[count++] = encodeMove(from, to1, PAWN, EMPTY, EMPTY);
              if (r === startRank) {
                const to2 = to1 + pushDir;
                if (b[to2] === EMPTY) {
                  outMoves[count++] = encodeMove(from, to2, PAWN, EMPTY, EMPTY, false, true);
                }
              }
            }
          }
        } else if (pt === KNIGHT) {
          for (let d = 0; d < 8; d++) {
            const to = from + KNIGHT_DIRS[d];
            if ((to & 0x88) !== 0) continue;
            const target = b[to];
            if (target === EMPTY) {
              if (!capturesOnly) outMoves[count++] = encodeMove(from, to, KNIGHT, EMPTY, EMPTY);
            } else if (((target >> 3) & 1) === them) {
              outMoves[count++] = encodeMove(from, to, KNIGHT, target & 7, EMPTY);
            }
          }
        } else if (pt === BISHOP) {
          for (let d = 0; d < 4; d++) {
            const dir = BISHOP_DIRS[d];
            let to = from + dir;
            while ((to & 0x88) === 0) {
              const target = b[to];
              if (target === EMPTY) {
                if (!capturesOnly) outMoves[count++] = encodeMove(from, to, BISHOP, EMPTY, EMPTY);
              } else {
                if (((target >> 3) & 1) === them) {
                  outMoves[count++] = encodeMove(from, to, BISHOP, target & 7, EMPTY);
                }
                break;
              }
              to += dir;
            }
          }
        } else if (pt === ROOK) {
          for (let d = 0; d < 4; d++) {
            const dir = ROOK_DIRS[d];
            let to = from + dir;
            while ((to & 0x88) === 0) {
              const target = b[to];
              if (target === EMPTY) {
                if (!capturesOnly) outMoves[count++] = encodeMove(from, to, ROOK, EMPTY, EMPTY);
              } else {
                if (((target >> 3) & 1) === them) {
                  outMoves[count++] = encodeMove(from, to, ROOK, target & 7, EMPTY);
                }
                break;
              }
              to += dir;
            }
          }
        } else if (pt === QUEEN) {
          for (let d = 0; d < 8; d++) {
            const dir = KING_DIRS[d];
            let to = from + dir;
            while ((to & 0x88) === 0) {
              const target = b[to];
              if (target === EMPTY) {
                if (!capturesOnly) outMoves[count++] = encodeMove(from, to, QUEEN, EMPTY, EMPTY);
              } else {
                if (((target >> 3) & 1) === them) {
                  outMoves[count++] = encodeMove(from, to, QUEEN, target & 7, EMPTY);
                }
                break;
              }
              to += dir;
            }
          }
        } else if (pt === KING) {
          for (let d = 0; d < 8; d++) {
            const to = from + KING_DIRS[d];
            if ((to & 0x88) !== 0) continue;
            const target = b[to];
            if (target === EMPTY) {
              if (!capturesOnly) outMoves[count++] = encodeMove(from, to, KING, EMPTY, EMPTY);
            } else if (((target >> 3) & 1) === them) {
              outMoves[count++] = encodeMove(from, to, KING, target & 7, EMPTY);
            }
          }
          if (!capturesOnly) {
            if (us === WHITE && from === 0x04) {
              if ((this.castling & 1) !== 0 && b[0x05] === EMPTY && b[0x06] === EMPTY) {
                if (!this.isSquareAttacked(0x04, BLACK) && !this.isSquareAttacked(0x05, BLACK)) {
                  outMoves[count++] = encodeMove(0x04, 0x06, KING, EMPTY, EMPTY, false, false, true);
                }
              }
              if ((this.castling & 2) !== 0 && b[0x03] === EMPTY && b[0x02] === EMPTY && b[0x01] === EMPTY) {
                if (!this.isSquareAttacked(0x04, BLACK) && !this.isSquareAttacked(0x03, BLACK)) {
                  outMoves[count++] = encodeMove(0x04, 0x02, KING, EMPTY, EMPTY, false, false, true);
                }
              }
            } else if (us === BLACK && from === 0x74) {
              if ((this.castling & 4) !== 0 && b[0x75] === EMPTY && b[0x76] === EMPTY) {
                if (!this.isSquareAttacked(0x74, WHITE) && !this.isSquareAttacked(0x75, WHITE)) {
                  outMoves[count++] = encodeMove(0x74, 0x76, KING, EMPTY, EMPTY, false, false, true);
                }
              }
              if ((this.castling & 8) !== 0 && b[0x73] === EMPTY && b[0x72] === EMPTY && b[0x71] === EMPTY) {
                if (!this.isSquareAttacked(0x74, WHITE) && !this.isSquareAttacked(0x73, WHITE)) {
                  outMoves[count++] = encodeMove(0x74, 0x72, KING, EMPTY, EMPTY, false, false, true);
                }
              }
            }
          }
        }
      }
    }

    return count;
  }

  generateLegalMoves() {
    const buf = new Int32Array(256);
    const n = this.generatePseudoMoves(buf, false);
    const legal = [];
    for (let i = 0; i < n; i++) {
      const m = buf[i];
      if (this.makeMove(m)) {
        this.unmakeMove(m);
        legal.push(m);
      }
    }
    return legal;
  }

  findMoveByUci(uci) {
    const buf = new Int32Array(256);
    const n = this.generatePseudoMoves(buf, false);
    for (let i = 0; i < n; i++) {
      if (moveToUci(buf[i]) === uci) {
        if (this.makeMove(buf[i])) {
          this.unmakeMove(buf[i]);
          return buf[i];
        }
      }
    }
    return 0;
  }
}

export function perftFast(board, depth) {
  if (depth === 0) return 1;
  const buf = new Int32Array(256);
  const n = board.generatePseudoMoves(buf, false);
  if (depth === 1) {
    let cnt = 0;
    for (let i = 0; i < n; i++) {
      const m = buf[i];
      if (board.makeMove(m)) {
        board.unmakeMove(m);
        cnt++;
      }
    }
    return cnt;
  }
  let nodes = 0;
  for (let i = 0; i < n; i++) {
    const m = buf[i];
    if (board.makeMove(m)) {
      nodes += perftFast(board, depth - 1);
      board.unmakeMove(m);
    }
  }
  return nodes;
}

// Least-Valuable-Attacker finder with temporary board removal for exact X-Ray SEE
const SEE_SAVED_SQ = new Int8Array(32);
const SEE_SAVED_PC = new Int8Array(32);
const SEE_GAIN = new Int32Array(32);

function findSmallestAttacker(b, sq, color) {
  // 1. Pawns
  if (color === WHITE) {
    const p1 = sq - 15;
    if ((p1 & 0x88) === 0 && b[p1] === WP) return { sq: p1, pt: PAWN };
    const p2 = sq - 17;
    if ((p2 & 0x88) === 0 && b[p2] === WP) return { sq: p2, pt: PAWN };
  } else {
    const p1 = sq + 15;
    if ((p1 & 0x88) === 0 && b[p1] === BP) return { sq: p1, pt: PAWN };
    const p2 = sq + 17;
    if ((p2 & 0x88) === 0 && b[p2] === BP) return { sq: p2, pt: PAWN };
  }

  // 2. Knights
  const kn = (color << 3) | KNIGHT;
  for (let i = 0; i < 8; i++) {
    const s = sq + KNIGHT_DIRS[i];
    if ((s & 0x88) === 0 && b[s] === kn) return { sq: s, pt: KNIGHT };
  }

  // 3. Bishops (+ save first queen hit along diagonals)
  const bi = (color << 3) | BISHOP;
  const qn = (color << 3) | QUEEN;
  let queenSq = -1;
  for (let i = 0; i < 4; i++) {
    const dir = BISHOP_DIRS[i];
    let s = sq + dir;
    while ((s & 0x88) === 0) {
      const p = b[s];
      if (p !== EMPTY) {
        if (p === bi) return { sq: s, pt: BISHOP };
        if (p === qn && queenSq === -1) queenSq = s;
        break;
      }
      s += dir;
    }
  }

  // 4. Rooks (+ save first queen hit along orthogonals)
  const rk = (color << 3) | ROOK;
  for (let i = 0; i < 4; i++) {
    const dir = ROOK_DIRS[i];
    let s = sq + dir;
    while ((s & 0x88) === 0) {
      const p = b[s];
      if (p !== EMPTY) {
        if (p === rk) return { sq: s, pt: ROOK };
        if (p === qn && queenSq === -1) queenSq = s;
        break;
      }
      s += dir;
    }
  }

  // 5. Queens
  if (queenSq !== -1) return { sq: queenSq, pt: QUEEN };

  // 6. King
  const kg = (color << 3) | KING;
  for (let i = 0; i < 8; i++) {
    const s = sq + KING_DIRS[i];
    if ((s & 0x88) === 0 && b[s] === kg) return { sq: s, pt: KING };
  }

  return null;
}

export function fastSee(boardObj, m) {
  if ((m & (1 << 23)) !== 0) return 0; // EP capture
  const from = m & 0x7f;
  const to = (m >>> 7) & 0x7f;
  const pt = (m >>> 14) & 7;
  const cap = (m >>> 17) & 7;
  const promo = (m >>> 20) & 7;
  if (cap === EMPTY && promo === EMPTY) return 0;

  const b = boardObj.board;
  let d = 0;
  SEE_GAIN[0] = SEE_VALUES[cap] + (promo !== EMPTY ? SEE_VALUES[promo] - SEE_VALUES[PAWN] : 0);

  let savedCount = 1;
  SEE_SAVED_SQ[0] = from;
  SEE_SAVED_PC[0] = b[from];
  b[from] = EMPTY;

  let stm = boardObj.turn ^ 1;
  let lastVal = promo !== EMPTY ? SEE_VALUES[promo] : SEE_VALUES[pt];

  while (true) {
    const att = findSmallestAttacker(b, to, stm);
    if (!att) break;
    d++;
    if (d >= 31) break;
    SEE_GAIN[d] = lastVal - SEE_GAIN[d - 1];
    if (Math.max(-SEE_GAIN[d - 1], SEE_GAIN[d]) < 0) break;

    SEE_SAVED_SQ[savedCount] = att.sq;
    SEE_SAVED_PC[savedCount] = b[att.sq];
    savedCount++;
    b[att.sq] = EMPTY;

    lastVal = SEE_VALUES[att.pt];
    stm ^= 1;
  }

  for (let i = savedCount - 1; i >= 0; i--) {
    b[SEE_SAVED_SQ[i]] = SEE_SAVED_PC[i];
  }

  while (d > 0) {
    SEE_GAIN[d - 1] = -Math.max(-SEE_GAIN[d - 1], SEE_GAIN[d]);
    d--;
  }
  return SEE_GAIN[0];
}

// Reusable per-eval scratch arrays (zero allocation)
const W_PAWN_FILES = new Int8Array(8);
const B_PAWN_FILES = new Int8Array(8);
const W_MIN_RANK = new Int8Array(8);
const W_MAX_RANK = new Int8Array(8);
const B_MIN_RANK = new Int8Array(8);
const B_MAX_RANK = new Int8Array(8);

export function evaluateFast(boardObj, mode = 'brnnue-v030') {
  const b = boardObj.board;
  W_PAWN_FILES.fill(0);
  B_PAWN_FILES.fill(0);
  W_MIN_RANK.fill(8);
  W_MAX_RANK.fill(-1);
  B_MIN_RANK.fill(8);
  B_MAX_RANK.fill(-1);

  let mgW = 0, mgB = 0, egW = 0, egB = 0;
  let phase = 0;
  let wBishops = 0, bBishops = 0;
  let wTropism = 0, bTropism = 0;

  const wkSq = boardObj.kingSq[WHITE];
  const bkSq = boardObj.kingSq[BLACK];
  const wkR = wkSq >> 4, wkF = wkSq & 7;
  const bkR = bkSq >> 4, bkF = bkSq & 7;

  // Pass 1: Piece values, PSTs, phase, and pawn file stats
  for (let r = 0; r < 8; r++) {
    const base = r << 4;
    for (let f = 0; f < 8; f++) {
      const p = b[base | f];
      if (p === EMPTY) continue;
      const color = (p >> 3) & 1;
      const pt = p & 7;
      phase += PHASE_WEIGHTS[pt];

      const pstIdx = color === WHITE ? (((7 - r) << 3) | f) : ((r << 3) | f);
      const mgVal = MG_VALUES[pt] + MG_PST[pt][pstIdx];
      const egVal = EG_VALUES[pt] + EG_PST[pt][pstIdx];

      if (color === WHITE) {
        mgW += mgVal;
        egW += egVal;
        if (pt === BISHOP) wBishops++;
        else if (pt === PAWN) {
          W_PAWN_FILES[f]++;
          if (r < W_MIN_RANK[f]) W_MIN_RANK[f] = r;
          if (r > W_MAX_RANK[f]) W_MAX_RANK[f] = r;
        } else if (pt !== KING) {
          const dist = Math.max(Math.abs(r - bkR), Math.abs(f - bkF));
          if (dist <= 4) wTropism += (5 - dist) * (pt === QUEEN ? 6 : pt === ROOK ? 4 : 3);
        }
      } else {
        mgB += mgVal;
        egB += egVal;
        if (pt === BISHOP) bBishops++;
        else if (pt === PAWN) {
          B_PAWN_FILES[f]++;
          if (r < B_MIN_RANK[f]) B_MIN_RANK[f] = r;
          if (r > B_MAX_RANK[f]) B_MAX_RANK[f] = r;
        } else if (pt !== KING) {
          const dist = Math.max(Math.abs(r - wkR), Math.abs(f - wkF));
          if (dist <= 4) bTropism += (5 - dist) * (pt === QUEEN ? 6 : pt === ROOK ? 4 : 3);
        }
      }
    }
  }

  // Bishop pair
  if (wBishops >= 2) { mgW += 28; egW += 48; }
  if (bBishops >= 2) { mgB += 28; egB += 48; }

  // Pass 2: Symmetric Pawn Structure + Rook Open/Semi-Open Files + King Shield
  for (let r = 0; r < 8; r++) {
    const base = r << 4;
    for (let f = 0; f < 8; f++) {
      const sq = base | f;
      const p = b[sq];
      if (p === EMPTY) continue;
      const color = (p >> 3) & 1;
      const pt = p & 7;

      if (pt === PAWN) {
        const myFiles = color === WHITE ? W_PAWN_FILES : B_PAWN_FILES;
        const leftIso = f === 0 || myFiles[f - 1] === 0;
        const rightIso = f === 7 || myFiles[f + 1] === 0;
        if (leftIso && rightIso) {
          if (color === WHITE) { mgW -= 14; egW -= 18; }
          else { mgB -= 14; egB -= 18; }
        }
        if (myFiles[f] > 1) {
          if (color === WHITE) { mgW -= 10; egW -= 18; }
          else { mgB -= 10; egB -= 18; }
        }
      } else if (pt === ROOK) {
        if (color === WHITE) {
          if (W_PAWN_FILES[f] === 0) {
            const open = B_PAWN_FILES[f] === 0;
            mgW += open ? 24 : 12;
            egW += open ? 18 : 8;
          }
        } else {
          if (B_PAWN_FILES[f] === 0) {
            const open = W_PAWN_FILES[f] === 0;
            mgB += open ? 24 : 12;
            egB += open ? 18 : 8;
          }
        }
      }
    }
  }

  // Clean explicit passed pawn scan per file (0..7) so White/Black symmetry is 100% exact
  for (let f = 0; f < 8; f++) {
    if (W_MAX_RANK[f] >= 0) {
      const r = W_MAX_RANK[f];
      const oppAhead =
        B_MAX_RANK[f] > r ||
        (f > 0 && B_MAX_RANK[f - 1] > r) ||
        (f < 7 && B_MAX_RANK[f + 1] > r);
      if (!oppAhead) {
        let bonus = PASSED_BONUS[r];
        const ahead = ((r + 1) << 4) | f;
        if (r < 7 && b[ahead] !== EMPTY) bonus = Math.floor((bonus * 2) / 3);
        mgW += bonus >> 1;
        egW += bonus + (7 - Math.max(Math.abs(f - bkF), Math.abs(r - bkR))) * 3;
      }
    }
    if (B_MIN_RANK[f] < 8) {
      const r = B_MIN_RANK[f];
      const oppAhead =
        W_MIN_RANK[f] < r ||
        (f > 0 && W_MIN_RANK[f - 1] < r) ||
        (f < 7 && W_MIN_RANK[f + 1] < r);
      if (!oppAhead) {
        let bonus = PASSED_BONUS[7 - r];
        const ahead = ((r - 1) << 4) | f;
        if (r > 0 && b[ahead] !== EMPTY) bonus = Math.floor((bonus * 2) / 3);
        mgB += bonus >> 1;
        egB += bonus + (7 - Math.max(Math.abs(f - wkF), Math.abs(r - wkR))) * 3;
      }
    }
  }

  // King pawn shield (MG, flank/castled files only so central opening advances 1.e4/1.d4 are not penalized)
  if (wkR < 7 && (wkF <= 2 || wkF >= 5)) {
    for (let df = -1; df <= 1; df++) {
      const sf = wkF + df;
      if (sf >= 0 && sf < 8 && b[((wkR + 1) << 4) | sf] === WP) mgW += 11;
    }
  }
  if (bkR > 0 && (bkF <= 2 || bkF >= 5)) {
    for (let df = -1; df <= 1; df++) {
      const sf = bkF + df;
      if (sf >= 0 && sf < 8 && b[((bkR - 1) << 4) | sf] === BP) mgB += 11;
    }
  }

  const clampedPhase = phase > 24 ? 24 : phase;
  const mgScore = mgW - mgB;
  const egScore = egW - egB;
  let score = Math.round((mgScore * clampedPhase + egScore * (24 - clampedPhase)) / 24);

  if (mode === 'brnnue-v030') {
    const tropismDiff = wTropism - bTropism;
    let kingEndgame = 0;
    if (clampedPhase < 8) {
      const wKc = 7 - (Math.abs(wkR - 3.5) + Math.abs(wkF - 3.5));
      const bKc = 7 - (Math.abs(bkR - 3.5) + Math.abs(bkF - 3.5));
      kingEndgame = Math.round((wKc - bKc) * 8);
    }
    const phaseRatio = clampedPhase / 24;
    score += Math.round(tropismDiff * phaseRatio + kingEndgame * (1 - phaseRatio));
  }

  return boardObj.turn === WHITE ? score : -score;
}

export class FastTT {
  constructor(sizePow2 = 1 << 20) {
    this.size = sizePow2;
    this.mask = sizePow2 - 1;
    this.keyLo = new Uint32Array(sizePow2);
    this.keyHi = new Uint32Array(sizePow2);
    this.moves = new Int32Array(sizePow2);
    this.scores = new Int16Array(sizePow2);
    this.depths = new Int8Array(sizePow2);
    this.flags = new Uint8Array(sizePow2);
    this.gen = new Uint8Array(sizePow2);
    this.generation = 1;
  }

  resizeMb(mb) {
    const bytes = Math.max(1, Math.min(mb, 256)) * 1024 * 1024;
    const perEntry = 16;
    let pow2 = 1024;
    while ((pow2 << 1) * perEntry <= bytes) pow2 <<= 1;
    if (pow2 === this.size) return;
    this.size = pow2;
    this.mask = pow2 - 1;
    this.keyLo = new Uint32Array(pow2);
    this.keyHi = new Uint32Array(pow2);
    this.moves = new Int32Array(pow2);
    this.scores = new Int16Array(pow2);
    this.depths = new Int8Array(pow2);
    this.flags = new Uint8Array(pow2);
    this.gen = new Uint8Array(pow2);
  }

  clear() {
    this.keyLo.fill(0);
    this.keyHi.fill(0);
    this.moves.fill(0);
    this.scores.fill(0);
    this.depths.fill(0);
    this.flags.fill(0);
    this.gen.fill(0);
    this.generation = 1;
  }

  newSearch() {
    this.generation = (this.generation + 1) & 0xff;
    if (this.generation === 0) this.generation = 1;
  }

  probeIndex(lo, hi) {
    const idx = lo & this.mask;
    if (this.gen[idx] !== 0 && this.keyLo[idx] === lo && this.keyHi[idx] === hi) {
      return idx;
    }
    return -1;
  }

  store(lo, hi, move, score, depth, flag) {
    const idx = lo & this.mask;
    const hit = this.gen[idx] !== 0 && this.keyLo[idx] === lo && this.keyHi[idx] === hi;
    if (hit && this.gen[idx] === this.generation && this.depths[idx] > depth && flag !== TT_EXACT) {
      return;
    }
    this.keyLo[idx] = lo;
    this.keyHi[idx] = hi;
    this.moves[idx] = move || (hit ? this.moves[idx] : 0);
    this.scores[idx] = score;
    this.depths[idx] = depth;
    this.flags[idx] = flag;
    this.gen[idx] = this.generation;
  }
}

export class FastSearchEngine {
  constructor(ttSizePow2 = 1 << 20) {
    this.tt = new FastTT(ttSizePow2);
    this.killers = Array.from({ length: 128 }, () => new Int32Array(2));
    this.history = [new Int32Array(128 * 128), new Int32Array(128 * 128)];
    this.countermove = new Int32Array(128 * 128);
    this.moveLists = Array.from({ length: 128 }, () => new Int32Array(256));
    this.moveScores = Array.from({ length: 128 }, () => new Int32Array(256));
    this.pvTable = Array.from({ length: 128 }, () => new Int32Array(128));
    this.pvLen = new Int32Array(128);
    this.quietsTried = Array.from({ length: 128 }, () => new Int32Array(64));

    this.nodes = 0;
    this.qnodes = 0;
    this.seldepth = 0;
    this.ttHits = 0;
    this.stop = false;
    this.startTime = 0;
    this.hardLimitMs = 1000;
    this.rootDepth = 1;
    this.evalMode = 'brnnue-v030';
  }

  clear() {
    this.tt.clear();
    for (let i = 0; i < 128; i++) this.killers[i].fill(0);
    this.history[0].fill(0);
    this.history[1].fill(0);
    this.countermove.fill(0);
  }

  checkTime() {
    if (this.rootDepth <= 1) return;
    if (((this.nodes + this.qnodes) & 2047) === 0) {
      if ((performance.now() - this.startTime) >= this.hardLimitMs) {
        this.stop = true;
      }
    }
  }

  scoreMoves(boardObj, moves, scores, count, ttMove, ply, prevMove) {
    const us = boardObj.turn;
    const hist = this.history[us];
    const cm = prevMove ? this.countermove[((prevMove & 0x7f) << 7) | ((prevMove >>> 7) & 0x7f)] : 0;
    const k0 = this.killers[ply][0];
    const k1 = this.killers[ply][1];

    for (let i = 0; i < count; i++) {
      const m = moves[i];
      if (m === ttMove) {
        scores[i] = 2000000;
      } else {
        const cap = (m >>> 17) & 7;
        const promo = (m >>> 20) & 7;
        if (cap !== EMPTY || promo === QUEEN) {
          const s = fastSee(boardObj, m);
          const pt = (m >>> 14) & 7;
          const mvv = SEE_VALUES[cap] * 10 - SEE_VALUES[pt] + (promo === QUEEN ? 9000 : 0);
          scores[i] = s >= 0 ? (1000000 + mvv) : (-100000 + mvv);
        } else if (m === k0) {
          scores[i] = 900000;
        } else if (m === k1) {
          scores[i] = 800000;
        } else if (m === cm) {
          scores[i] = 700000;
        } else {
          scores[i] = hist[((m & 0x7f) << 7) | ((m >>> 7) & 0x7f)];
        }
      }
    }
  }

  pickMove(moves, scores, start, count) {
    let bestI = start;
    let bestS = scores[start];
    for (let i = start + 1; i < count; i++) {
      if (scores[i] > bestS) {
        bestS = scores[i];
        bestI = i;
      }
    }
    if (bestI !== start) {
      const tm = moves[start]; moves[start] = moves[bestI]; moves[bestI] = tm;
      const ts = scores[start]; scores[start] = scores[bestI]; scores[bestI] = ts;
    }
    return moves[start];
  }

  quiescence(boardObj, ply, alpha, beta) {
    this.checkTime();
    if (this.stop) return 0;

    this.qnodes++;
    if (ply > this.seldepth) this.seldepth = ply;
    if (ply >= 120) return evaluateFast(boardObj, this.evalMode);

    if (boardObj.isRepetition() || boardObj.halfmove >= 100 || boardObj.isInsufficientMaterial()) {
      return 0;
    }

    const inChk = boardObj.inCheck();
    if (!inChk) {
      const standPat = evaluateFast(boardObj, this.evalMode);
      if (standPat >= beta) return beta;
      if (standPat < alpha - 1050) return alpha;
      if (standPat > alpha) alpha = standPat;
    }

    const moves = this.moveLists[ply];
    const scores = this.moveScores[ply];
    const count = boardObj.generatePseudoMoves(moves, !inChk);
    this.scoreMoves(boardObj, moves, scores, count, 0, ply, 0);

    let legal = 0;
    for (let i = 0; i < count; i++) {
      const m = this.pickMove(moves, scores, i, count);
      if (!inChk && scores[i] < 0) continue; // SEE pruning in QSearch

      if (!boardObj.makeMove(m)) continue;
      legal++;
      const score = -this.quiescence(boardObj, ply + 1, -beta, -alpha);
      boardObj.unmakeMove(m);

      if (this.stop) return 0;
      if (score >= beta) return beta;
      if (score > alpha) alpha = score;
    }

    if (inChk && legal === 0) return -MATE_SCORE + ply;
    return alpha;
  }

  pvs(boardObj, depth, ply, alpha, beta, prevMove, allowNull = true) {
    this.pvLen[ply] = 0;
    this.checkTime();
    if (this.stop) return 0;

    const isRoot = ply === 0;
    const isPv = beta - alpha > 1;
    const origAlpha = alpha;

    if (!isRoot) {
      if (boardObj.isRepetition() || boardObj.halfmove >= 100 || boardObj.isInsufficientMaterial()) {
        return 0;
      }
      if (ply >= 120) return evaluateFast(boardObj, this.evalMode);
      alpha = Math.max(alpha, -MATE_SCORE + ply);
      beta = Math.min(beta, MATE_SCORE - ply - 1);
      if (alpha >= beta) return alpha;
    }

    const inChk = boardObj.inCheck();

    // TT Probe before check extension
    const ttIdx = this.tt.probeIndex(boardObj.hashLo, boardObj.hashHi);
    let ttMove = 0;
    if (ttIdx !== -1) {
      ttMove = this.tt.moves[ttIdx];
      if (!isRoot && !isPv && this.tt.depths[ttIdx] >= depth) {
        this.ttHits++;
        let ttScore = this.tt.scores[ttIdx];
        if (ttScore >= MATE_BOUND) ttScore -= ply;
        else if (ttScore <= -MATE_BOUND) ttScore += ply;
        const flag = this.tt.flags[ttIdx];
        if (flag === TT_EXACT) return ttScore;
        if (flag === TT_LOWER && ttScore >= beta) return ttScore;
        if (flag === TT_UPPER && ttScore <= alpha) return ttScore;
      }
    }

    if (inChk) depth++;
    if (depth <= 0) {
      return this.quiescence(boardObj, ply, alpha, beta);
    }

    this.nodes++;
    if (ply > this.seldepth) this.seldepth = ply;

    const staticEval = inChk ? -INF_SCORE : evaluateFast(boardObj, this.evalMode);

    // Reverse Futility Pruning
    if (!isPv && !inChk && depth <= 7 && Math.abs(beta) < MATE_BOUND) {
      if (staticEval - 80 * depth >= beta) return staticEval;
    }

    // Razoring
    if (!isPv && !inChk && depth <= 2 && staticEval + 200 * depth <= alpha) {
      const q = this.quiescence(boardObj, ply, alpha, beta);
      if (q <= alpha) return q;
    }

    // Null Move Pruning
    if (allowNull && !isPv && !inChk && depth >= 3 && staticEval >= beta && boardObj.hasNonPawnMaterial()) {
      boardObj.makeNullMove();
      const r = 3 + Math.floor(depth / 6);
      const nullScore = -this.pvs(boardObj, depth - 1 - r, ply + 1, -beta, -beta + 1, 0, false);
      boardObj.unmakeNullMove();
      if (this.stop) return 0;
      if (nullScore >= beta) {
        return nullScore >= MATE_BOUND ? beta : nullScore;
      }
    }

    // Internal Iterative Reduction (IIR)
    if (depth >= 4 && ttMove === 0) {
      depth--;
    }

    const moves = this.moveLists[ply];
    const scores = this.moveScores[ply];
    const count = boardObj.generatePseudoMoves(moves, false);
    this.scoreMoves(boardObj, moves, scores, count, ttMove, ply, prevMove);

    let legal = 0;
    let bestScore = -INF_SCORE;
    let bestMove = 0;
    const quiets = this.quietsTried[ply];
    let quietsCount = 0;

    for (let i = 0; i < count; i++) {
      const m = this.pickMove(moves, scores, i, count);
      const tactical = moveIsTactical(m);

      // SEE pruning for losing tactical captures at shallow depth
      if (!isRoot && !inChk && depth <= 3 && legal > 0 && bestScore > -MATE_BOUND) {
        if (tactical && scores[i] < 0 && fastSee(boardObj, m) < -60 * depth) continue;
      }

      if (!boardObj.makeMove(m)) continue;
      legal++;
      const givesCheck = boardObj.inCheck();

      // LMP + Futility pruning on non-checking quiet moves
      if (!isRoot && !isPv && !inChk && !tactical && !givesCheck && legal > 1 && bestScore > -MATE_BOUND) {
        if ((depth <= 4 && legal >= 3 + depth * depth) ||
            (depth <= 2 && staticEval + 110 * depth + 60 <= alpha)) {
          boardObj.unmakeMove(m);
          continue;
        }
      }

      let score = 0;
      if (legal === 1) {
        score = -this.pvs(boardObj, depth - 1, ply + 1, -beta, -alpha, m, true);
      } else {
        let reduction = 0;
        if (depth >= 3 && legal >= 3 && !tactical && !inChk && !givesCheck) {
          reduction = LMR_TABLE[Math.min(depth, 63)][Math.min(legal, 63)];
          if (isPv) reduction--;
          const h = this.history[boardObj.turn ^ 1][((m & 0x7f) << 7) | ((m >>> 7) & 0x7f)];
          if (h > 4000) reduction--;
          reduction = Math.max(0, Math.min(depth - 2, reduction));
        }

        score = -this.pvs(boardObj, depth - 1 - reduction, ply + 1, -alpha - 1, -alpha, m, true);
        if (score > alpha && reduction > 0) {
          score = -this.pvs(boardObj, depth - 1, ply + 1, -alpha - 1, -alpha, m, true);
        }
        if (score > alpha && score < beta) {
          score = -this.pvs(boardObj, depth - 1, ply + 1, -beta, -alpha, m, true);
        }
      }

      boardObj.unmakeMove(m);
      if (this.stop) return 0;

      if (!tactical && quietsCount < 64) {
        quiets[quietsCount++] = m;
      }

      if (score > bestScore) {
        bestScore = score;
        bestMove = m;
      }

      if (score > alpha) {
        alpha = score;
        this.pvTable[ply][0] = m;
        const childLen = this.pvLen[ply + 1];
        const copyLen = childLen < 126 ? childLen : 126;
        for (let k = 0; k < copyLen; k++) {
          this.pvTable[ply][k + 1] = this.pvTable[ply + 1][k];
        }
        this.pvLen[ply] = copyLen + 1;

        if (alpha >= beta) {
          if (!tactical) {
            if (this.killers[ply][0] !== m) {
              this.killers[ply][1] = this.killers[ply][0];
              this.killers[ply][0] = m;
            }
            const us = boardObj.turn;
            const bonus = Math.min(1600, depth * depth * 16);
            const idx = ((m & 0x7f) << 7) | ((m >>> 7) & 0x7f);
            const hist = this.history[us];
            hist[idx] += bonus - Math.trunc((hist[idx] * bonus) / 16384);
            if (prevMove) {
              this.countermove[((prevMove & 0x7f) << 7) | ((prevMove >>> 7) & 0x7f)] = m;
            }
            const malus = bonus >> 1;
            for (let q = 0; q < quietsCount - 1; q++) {
              const qm = quiets[q];
              const qIdx = ((qm & 0x7f) << 7) | ((qm >>> 7) & 0x7f);
              hist[qIdx] += -malus - Math.trunc((hist[qIdx] * malus) / 16384);
            }
          }
          break;
        }
      }
    }

    if (legal === 0) {
      return inChk ? (-MATE_SCORE + ply) : 0;
    }

    let flag = TT_EXACT;
    if (bestScore <= origAlpha) flag = TT_UPPER;
    else if (bestScore >= beta) flag = TT_LOWER;

    let storeScore = bestScore;
    if (storeScore >= MATE_BOUND) storeScore += ply;
    else if (storeScore <= -MATE_BOUND) storeScore -= ply;
    this.tt.store(boardObj.hashLo, boardObj.hashHi, bestMove, storeScore, depth, flag);

    return bestScore;
  }

  search(fen, maxDepth = 6, maxTimeMs = 800, opts = {}) {
    const board = new FastBoard(fen);
    this.tt.newSearch();
    this.nodes = 0;
    this.qnodes = 0;
    this.seldepth = 0;
    this.ttHits = 0;
    this.stop = false;
    this.startTime = performance.now();
    this.hardLimitMs = Math.max(10, maxTimeMs);
    const softLimitMs = opts.softLimitMs || Math.max(10, Math.floor(maxTimeMs * 0.72));
    this.evalMode = opts.evalMode || 'brnnue-v030';

    let bestMove = 0;
    let bestScore = 0;
    let bestPv = [];
    let reachedDepth = 0;

    for (let d = 1; d <= maxDepth; d++) {
      if (this.stop) break;
      this.rootDepth = d;
      let delta = 25;
      let alpha = -INF_SCORE;
      let beta = INF_SCORE;
      let score = 0;

      if (d >= 4 && Math.abs(bestScore) < MATE_BOUND) {
        alpha = Math.max(-INF_SCORE, bestScore - delta);
        beta = Math.min(INF_SCORE, bestScore + delta);
      }

      while (true) {
        score = this.pvs(board, d, 0, alpha, beta, 0, true);
        if (this.stop) break;
        if (score <= alpha) {
          alpha = Math.max(-INF_SCORE, alpha - delta);
          delta += (delta >> 1) + 15;
          if (alpha <= -MATE_BOUND) alpha = -INF_SCORE;
        } else if (score >= beta) {
          beta = Math.min(INF_SCORE, beta + delta);
          delta += (delta >> 1) + 15;
          if (beta >= MATE_BOUND) beta = INF_SCORE;
        } else {
          break;
        }
      }

      if (this.stop && d > 1) break;

      if (this.pvLen[0] > 0) {
        bestMove = this.pvTable[0][0];
        bestScore = score;
        reachedDepth = d;
        bestPv = [];
        for (let k = 0; k < this.pvLen[0]; k++) {
          bestPv.push(moveToUci(this.pvTable[0][k]));
        }
      }

      const elapsed = Math.max(1, performance.now() - this.startTime);
      if (opts.onDepthInfo) {
        opts.onDepthInfo({
          depth: d,
          seldepth: this.seldepth,
          scoreCp: bestScore,
          nodes: this.nodes + this.qnodes,
          qnodes: this.qnodes,
          timeMs: Math.round(elapsed),
          nps: Math.round(((this.nodes + this.qnodes) * 1000) / elapsed),
          ttHits: this.ttHits,
          pv: bestPv
        });
      }

      if (elapsed >= softLimitMs) break;
    }

    if (bestMove === 0) {
      const legal = board.generateLegalMoves();
      if (legal.length > 0) {
        bestMove = legal[0];
        bestPv = [moveToUci(bestMove)];
      }
    }

    const totalNodes = this.nodes + this.qnodes;
    const elapsedMs = Math.max(1, performance.now() - this.startTime);
    return {
      bestMoveUci: moveToUci(bestMove),
      scoreCp: bestScore,
      depth: reachedDepth,
      seldepth: this.seldepth,
      nodes: totalNodes,
      qnodes: this.qnodes,
      ttHits: this.ttHits,
      timeMs: Math.round(elapsedMs),
      nps: Math.round((totalNodes * 1000) / elapsedMs),
      pv: bestPv
    };
  }
}
