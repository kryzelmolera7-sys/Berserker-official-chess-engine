export const WHITE: 0;
export const BLACK: 1;
export const EMPTY: 0;
export const PAWN: 1;
export const KNIGHT: 2;
export const BISHOP: 3;
export const ROOK: 4;
export const QUEEN: 5;
export const KING: 6;

export const TT_EXACT: 0;
export const TT_LOWER: 1;
export const TT_UPPER: 2;
export const MATE_SCORE: number;
export const MATE_BOUND: number;

export function encodeMove(
  from: number,
  to: number,
  pt: number,
  cap: number,
  promo: number,
  ep?: boolean,
  dp?: boolean,
  castle?: boolean
): number;

export function moveFrom(m: number): number;
export function moveTo(m: number): number;
export function movePiece(m: number): number;
export function moveCaptured(m: number): number;
export function movePromo(m: number): number;
export function moveIsEp(m: number): boolean;
export function moveIsDp(m: number): boolean;
export function moveIsCastle(m: number): boolean;
export function moveIsTactical(m: number): boolean;
export function sqToStr(sq: number): string;
export function strToSq(s: string): number;
export function moveToUci(m: number): string;

export class FastBoard {
  board: Int8Array;
  kingSq: Int8Array;
  turn: number;
  castling: number;
  epSq: number;
  halfmove: number;
  fullmove: number;
  hashLo: number;
  hashHi: number;
  gamePly: number;

  constructor(fen?: string);
  setFen(fen: string): void;
  isSquareAttacked(sq: number, byColor: number): boolean;
  inCheck(color?: number): boolean;
  makeMove(m: number): boolean;
  unmakeMove(m: number): void;
  makeNullMove(): void;
  unmakeNullMove(): void;
  isRepetition(): boolean;
  isInsufficientMaterial(): boolean;
  hasNonPawnMaterial(color?: number): boolean;
  generatePseudoMoves(outMoves: Int32Array, capturesOnly?: boolean): number;
  generateLegalMoves(): number[];
  findMoveByUci(uci: string): number;
}

export function perftFast(board: FastBoard, depth: number): number;
export function fastSee(board: FastBoard, m: number): number;
export function evaluateFast(board: FastBoard, mode?: string): number;

export class FastTT {
  constructor(sizePow2?: number);
  resizeMb(mb: number): void;
  clear(): void;
  newSearch(): void;
}

export interface FastDepthInfo {
  depth: number;
  seldepth: number;
  scoreCp: number;
  nodes: number;
  qnodes: number;
  timeMs: number;
  nps: number;
  ttHits: number;
  pv: string[];
}

export interface FastSearchOptions {
  softLimitMs?: number;
  evalMode?: string;
  onDepthInfo?: (info: FastDepthInfo) => void;
}

export interface FastSearchResult {
  bestMoveUci: string;
  scoreCp: number;
  depth: number;
  seldepth: number;
  nodes: number;
  qnodes: number;
  ttHits: number;
  timeMs: number;
  nps: number;
  pv: string[];
}

export class FastSearchEngine {
  tt: FastTT;
  stop: boolean;
  constructor(ttSizePow2?: number);
  clear(): void;
  search(fen: string, maxDepth?: number, maxTimeMs?: number, opts?: FastSearchOptions): FastSearchResult;
}
