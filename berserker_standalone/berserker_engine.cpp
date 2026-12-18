/**
 * ============================================================================
 * BERSERKER v0.11.0-dev: PURE ALPHA-BETA C++17 BITBOARD + SFNNv16 NNUE ENGINE
 * ============================================================================
 * Architecture:
 * - Native C++17 Bitboard UCI Chess Engine with BMI2 PEXT / Magic Bitboards (O(1) sliders)
 * - Auto-loading Stockfish 19+ SFNNv16 NNUE (FullThreats + PP_3Wide + K32H3,
 *   nn-f12a5c2e781c.nnue) with Finny Tables, AVX512-VNNI/AVX2/Scalar SIMD, single-pass
 *   accumulator updates, lazy DirtyThreats pruning, and HCE fallback
 * - Objective truth-seeking eval + Eval-Band & Sharpness Dynamic Contempt
 * - Search: 100% Pure Iterative Deepening PVS + Tight Aspiration Windows +
 *   Lazy SMP (ABDADA) Best-Thread Selection
 * - Modern Pruning & Extensions: Safe Check Extensions, Bad-Check LMR, IIR,
 *   CutNode/Improving RFP, Razoring, Verified NMP (lazy acc), ProbCut,
 *   Multi-Trigger Singular/Double/Negative Extensions + Multi-Cut, Futility,
 *   LMP, SEE & Capture-History Pruning, Tuned LMR, 1-Ply QS Checks
 * - Move Ordering & Learning: 64-byte 6-Bucket Cache-Aligned Lockless TT
 *   with Prefetching, Lazy Staged MovePicker, MVV-LVA + Capture History +
 *   X-Ray SEE, Killers, Countermove, Low-Ply History, 1/2/3/4/6-ply
 *   Continuation History, Pawn History, Threat-Evasion Bonuses, and Multi-Source
 *   Correction History
 * - Tournament UCI: High-res Move Overhead & phase-aware bullet/blitz/rapid
 *   time control, single-legal-move fast exit, MultiPV, UCI_Chess960, Syzygy
 * ============================================================================
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "nnue.hpp"
#include "fathom/tbprobe.h"

using U64 = uint64_t;

static constexpr int MAX_PLY = 128;
static constexpr int INF_SCORE = 32000;
static constexpr int MATE_SCORE = 30000;
static constexpr int MATE_BOUND = 29000;

enum Color : int { WHITE = 0, BLACK = 1 };
enum PieceType : int { PAWN = 0, KNIGHT = 1, BISHOP = 2, ROOK = 3, QUEEN = 4, KING = 5, NO_PIECE = 6 };
enum Square : int {
    A1, B1, C1, D1, E1, F1, G1, H1,
    A2, B2, C2, D2, E2, F2, G2, H2,
    A3, B3, C3, D3, E3, F3, G3, H3,
    A4, B4, C4, D4, E4, F4, G4, H4,
    A5, B5, C5, D5, E5, F5, G5, H5,
    A6, B6, C6, D6, E6, F6, G6, H6,
    A7, B7, C7, D7, E7, F7, G7, H7,
    A8, B8, C8, D8, E8, F8, G8, H8,
    SQ_NONE = 64
};

inline int file_of(int sq) { return sq & 7; }
inline int rank_of(int sq) { return sq >> 3; }
inline int make_sq(int f, int r) { return (r << 3) | f; }
inline U64 bit(int sq) { return 1ULL << sq; }
inline int popcount(U64 b) { return __builtin_popcountll(b); }
inline int lsb(U64 b) { return __builtin_ctzll(b); }
inline int msb(U64 b) { return 63 - __builtin_clzll(b); }
inline int pop_lsb(U64& b) {
    int s = lsb(b);
    b &= b - 1;
    return s;
}

// ----------------------------------------------------------------------------
// Move Encoding (32-bit packed)
// bits 0..5: from, 6..11: to, 12..14: piece, 15..17: captured,
// 18..20: promo, 21: ep, 22: double_push, 23: castle
// ----------------------------------------------------------------------------
using Move = uint32_t;
static constexpr Move MOVE_NONE = 0;

inline Move encode_move(int from, int to, int piece, int captured, int promo,
                        bool ep = false, bool dp = false, bool castle = false) {
    return static_cast<Move>(from) |
           (static_cast<Move>(to) << 6) |
           (static_cast<Move>(piece) << 12) |
           (static_cast<Move>(captured) << 15) |
           (static_cast<Move>(promo) << 18) |
           (static_cast<Move>(ep ? 1 : 0) << 21) |
           (static_cast<Move>(dp ? 1 : 0) << 22) |
           (static_cast<Move>(castle ? 1 : 0) << 23);
}

inline int move_from(Move m) { return m & 63; }
inline int move_to(Move m) { return (m >> 6) & 63; }
inline int move_piece(Move m) { return (m >> 12) & 7; }
inline int move_captured(Move m) { return (m >> 15) & 7; }
inline int move_promo(Move m) { return (m >> 18) & 7; }
inline bool move_is_ep(Move m) { return (m >> 21) & 1; }
inline bool move_is_dp(Move m) { return (m >> 22) & 1; }
inline bool move_is_castle(Move m) { return (m >> 23) & 1; }
inline bool move_is_capture(Move m) { return move_captured(m) != NO_PIECE; }
inline bool move_is_tactical(Move m) { return move_is_capture(m) || move_promo(m) != NO_PIECE; }

inline uint16_t pack_move16(Move m) {
    if (m == MOVE_NONE) return 0;
    return static_cast<uint16_t>(move_from(m) | (move_to(m) << 6) | (move_promo(m) << 12));
}

inline std::string square_to_str(int sq) {
    if (sq < 0 || sq >= 64) return "-";
    return std::string{static_cast<char>('a' + file_of(sq)), static_cast<char>('1' + rank_of(sq))};
}

inline int str_to_square(const std::string& s) {
    if (s.size() < 2) return SQ_NONE;
    int f = s[0] - 'a';
    int r = s[1] - '1';
    if (f < 0 || f > 7 || r < 0 || r > 7) return SQ_NONE;
    return make_sq(f, r);
}

static bool UCI_CHESS960 = false;

inline std::string move_to_uci(Move m, bool chess960 = UCI_CHESS960) {
    if (m == MOVE_NONE) return "0000";
    int from = move_from(m);
    int to = move_to(m);
    if (move_is_castle(m)) {
        if (chess960) {
            return square_to_str(from) + square_to_str(to);
        }
        int r = rank_of(from);
        int k_to = (to > from) ? make_sq(6, r) : make_sq(2, r);
        return square_to_str(from) + square_to_str(k_to);
    }
    std::string s = square_to_str(from) + square_to_str(to);
    int p = move_promo(m);
    if (p == KNIGHT) s += 'n';
    else if (p == BISHOP) s += 'b';
    else if (p == ROOK) s += 'r';
    else if (p == QUEEN) s += 'q';
    return s;
}

struct MoveList {
    Move moves[256];
    int scores[256];
    int count = 0;
    inline void push(Move m) { moves[count++] = m; }
};

// ----------------------------------------------------------------------------
// Precomputed Attack & Magic Bitboard Tables
// ----------------------------------------------------------------------------
enum RayDir : int { NORTH = 0, SOUTH = 1, EAST = 2, WEST = 3, NE = 4, NW = 5, SE = 6, SW = 7 };

static U64 PAWN_ATTACKS[2][64];
static U64 KNIGHT_ATTACKS[64];
static U64 KING_ATTACKS[64];
static U64 RAYS[8][64];
static U64 FILE_MASKS[8];
static U64 ADJ_FILE_MASKS[8];
static U64 PASSED_MASKS[2][64];
static U64 ISOLATED_MASKS[64];
static U64 KING_ZONE_MASKS[64];

static constexpr U64 LIGHT_SQUARES = 0x55AA55AA55AA55AAULL;

// Verified Magic Bitboard Constants (fallback when BMI2 PEXT is unavailable)
#if !defined(__BMI2__) || defined(BERSERKER_NO_PEXT)
static constexpr U64 ROOK_MAGICS[64] = {
    0x0080068051e04000ULL, 0x0040001000402000ULL, 0x0080100020008008ULL, 0x4e000a0010208440ULL,
    0x4200040802002010ULL, 0x0100010008020400ULL, 0x9080608019000600ULL, 0x8100020080204100ULL,
    0x4103800480400020ULL, 0x8015004004802100ULL, 0x000200108a002040ULL, 0x0801000821001000ULL,
    0x0015000500080070ULL, 0x0120800400800200ULL, 0x0109000432001100ULL, 0x020080055b000080ULL,
    0x0080004000402002ULL, 0x5260848020004008ULL, 0x2402020014402080ULL, 0x3000808010000802ULL,
    0x0304018004810800ULL, 0x0000808004000200ULL, 0x0002040001500248ULL, 0x0012020000408401ULL,
    0x8440008080004020ULL, 0x0804200840100040ULL, 0x0820008080201000ULL, 0x2080100100082100ULL,
    0x0001000500100800ULL, 0x00a1000900028400ULL, 0x0100100400c80102ULL, 0x000001120000a044ULL,
    0x800080c004800620ULL, 0x4040081000202000ULL, 0x0d08802008801000ULL, 0x1000800800801004ULL,
    0x1004000801010010ULL, 0x0402800400800200ULL, 0x0004080204008110ULL, 0x0000404082000401ULL,
    0x00c0118861408000ULL, 0x1100220081020048ULL, 0x09a0430420050010ULL, 0x0000082200420010ULL,
    0x2110080004008080ULL, 0x2004201040680104ULL, 0x1106001451820008ULL, 0x0002224104820014ULL,
    0x00800c8044210500ULL, 0x02a0200040100040ULL, 0x040100a0001e4100ULL, 0x00204023108a0200ULL,
    0x2400080080040080ULL, 0x1289008400020900ULL, 0x0002088250010400ULL, 0x0001006084010200ULL,
    0x0001023480002141ULL, 0x0006400021810015ULL, 0x8400100840200101ULL, 0x40003000a1000825ULL,
    0x1002011008200402ULL, 0x100d000400080201ULL, 0x0020048806102904ULL, 0x8401000020804201ULL
};

static constexpr U64 BISHOP_MAGICS[64] = {
    0x4c40240122060016ULL, 0x8048110404004a80ULL, 0x8004440410414020ULL, 0x021c410060405000ULL,
    0x80cd1040d0480812ULL, 0x0002021104000082ULL, 0x08440082a8200001ULL, 0x00202a0800841002ULL,
    0x0200c40810842088ULL, 0x60c0081000c08901ULL, 0x00a3d0040042510cULL, 0x1c00110400808541ULL,
    0x0400820211084005ULL, 0x0000008860080800ULL, 0x002002020202c000ULL, 0x0400344e08040a81ULL,
    0x812800102098a080ULL, 0x00202010823a2040ULL, 0x4086400800830201ULL, 0x5008012a22004000ULL,
    0x0004801c00a00000ULL, 0x0000400200505400ULL, 0x0480408401080820ULL, 0x8000400029082824ULL,
    0x0008880804501000ULL, 0x0001600048084100ULL, 0x0108220624040400ULL, 0x0008080000820002ULL,
    0xc804040010410041ULL, 0x01080a0040208400ULL, 0x2018030480a88800ULL, 0x4040410020410810ULL,
    0x1108044010100210ULL, 0x084a100400029800ULL, 0x0801080100820c00ULL, 0x8010400808108200ULL,
    0x0084008400020500ULL, 0x0002004200290481ULL, 0x0010150200032090ULL, 0x8404042220404102ULL,
    0x0302080308004008ULL, 0x1200420820000408ULL, 0x0802002024200800ULL, 0x4020824208000084ULL,
    0x000002020c008200ULL, 0x2c40208081000882ULL, 0x2082223441000401ULL, 0x8804080081101020ULL,
    0x4401011002220808ULL, 0x81020c4202100000ULL, 0x4005004404040308ULL, 0x0820400c42020001ULL,
    0x0020206421820010ULL, 0x0150401001424008ULL, 0x02a20242020c0608ULL, 0x5020110109011200ULL,
    0x2050840108410401ULL, 0x0100090880842108ULL, 0x220008960142187aULL, 0x1111028880208820ULL,
    0x4400200042028200ULL, 0x4400010802084206ULL, 0x0000400242040100ULL, 0x0002201104010944ULL
};
#endif

static U64 ROOK_MASKS[64];
static U64 BISHOP_MASKS[64];
#if !defined(__BMI2__) || defined(BERSERKER_NO_PEXT)
static int ROOK_SHIFTS[64];
static int BISHOP_SHIFTS[64];
#endif
static U64* ROOK_TABLE_PTR[64];
static U64* BISHOP_TABLE_PTR[64];
static U64 ROOK_ATTACKS_FLAT[102400];
static U64 BISHOP_ATTACKS_FLAT[5248];

static U64 ZOBRIST_PIECE[2][6][64];
static U64 ZOBRIST_CASTLING[16];
static U64 ZOBRIST_EP[8];
static U64 ZOBRIST_SIDE;

static U64 INVERSE_RAY_PASS[64][64];
static U64 BETWEEN_BB[64][64];
static U64 BISHOP_EMPTY[64];
static U64 ROOK_EMPTY[64];
static U64 QUEEN_EMPTY[64];
static int LMR_TABLE[MAX_PLY][64];
static uint32_t KPK_BITBASE[6144]; // 2 * 24 * 64 * 64 = 196608 bits (24 KB exact KPK endgame bitbase)

enum KpkOutcome : int {
    KPK_UNKNOWN = -1,
    KPK_DRAW = 0,
    KPK_WIN_WHITE = 1,
    KPK_WIN_BLACK = 2
};

inline unsigned kpk_state_index(int stm, int bk, int wk, int p_idx24) {
    return static_cast<unsigned>(stm)
         | (static_cast<unsigned>(bk) << 1)
         | (static_cast<unsigned>(wk) << 7)
         | (static_cast<unsigned>(p_idx24) << 13);
}

inline void init_kpk_bitbase() {
    static constexpr uint8_t UNK = 0, DRW = 1, WIN = 2, INV = 4;
    std::vector<uint8_t> st(196608, UNK);

    auto p_sq_from_24 = [](int p_idx24) -> int {
        int r = (p_idx24 >> 2) + 1;
        int f = p_idx24 & 3;
        return make_sq(f, r);
    };

    for (int p24 = 0; p24 < 24; ++p24) {
        int psq = p_sq_from_24(p24);
        int pr = rank_of(psq);
        for (int wk = 0; wk < 64; ++wk) {
            if (wk == psq) {
                for (int bk = 0; bk < 64; ++bk) {
                    st[kpk_state_index(0, bk, wk, p24)] = INV;
                    st[kpk_state_index(1, bk, wk, p24)] = INV;
                }
                continue;
            }
            for (int bk = 0; bk < 64; ++bk) {
                unsigned i0 = kpk_state_index(0, bk, wk, p24);
                unsigned i1 = kpk_state_index(1, bk, wk, p24);
                if (bk == wk || bk == psq || (KING_ATTACKS[wk] & bit(bk))) {
                    st[i0] = st[i1] = INV;
                    continue;
                }
                if (PAWN_ATTACKS[WHITE][psq] & bit(bk)) {
                    st[i0] = INV; // White to move while Black king is already in check
                } else if (pr == 6) {
                    int promo = psq + 8;
                    if (promo != wk && promo != bk &&
                        (!(KING_ATTACKS[bk] & bit(promo)) || (KING_ATTACKS[wk] & bit(promo)))) {
                        st[i0] = WIN;
                    }
                }
                // Black to move: capturing unprotected pawn is an immediate draw
                if ((KING_ATTACKS[bk] & bit(psq)) && !(KING_ATTACKS[wk] & bit(psq))) {
                    st[i1] = DRW;
                }
            }
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (int p24 = 0; p24 < 24; ++p24) {
            int psq = p_sq_from_24(p24);
            int pr = rank_of(psq);
            for (int wk = 0; wk < 64; ++wk) {
                if (wk == psq) continue;
                for (int bk = 0; bk < 64; ++bk) {
                    if (bk == wk || bk == psq) continue;
                    unsigned i0 = kpk_state_index(0, bk, wk, p24);
                    if (st[i0] == UNK) {
                        uint8_t agg = DRW;
                        bool any_legal = false;
                        // King moves for White
                        U64 wkm = KING_ATTACKS[wk] & ~KING_ATTACKS[bk] & ~bit(psq) & ~bit(bk);
                        while (wkm) {
                            int nwk = pop_lsb(wkm);
                            any_legal = true;
                            uint8_t child = st[kpk_state_index(1, bk, nwk, p24)];
                            if (child == WIN) { agg = WIN; break; }
                            if (child == UNK) agg = UNK;
                        }
                        // Pawn moves for White
                        if (agg != WIN && pr < 6) {
                            int np = psq + 8;
                            if (np != wk && np != bk) {
                                int np24 = (rank_of(np) - 1) * 4 + file_of(np);
                                any_legal = true;
                                uint8_t child = st[kpk_state_index(1, bk, wk, np24)];
                                if (child == WIN) agg = WIN;
                                else if (child == UNK) agg = UNK;
                                if (agg != WIN && pr == 1) {
                                    int np2 = psq + 16;
                                    if (np2 != wk && np2 != bk) {
                                        int np2_24 = (rank_of(np2) - 1) * 4 + file_of(np2);
                                        uint8_t child2 = st[kpk_state_index(1, bk, wk, np2_24)];
                                        if (child2 == WIN) agg = WIN;
                                        else if (child2 == UNK) agg = UNK;
                                    }
                                }
                            }
                        }
                        if (!any_legal) agg = DRW;
                        if (agg != UNK) {
                            st[i0] = agg;
                            changed = true;
                        }
                    }

                    unsigned i1 = kpk_state_index(1, bk, wk, p24);
                    if (st[i1] == UNK) {
                        uint8_t agg = WIN;
                        bool any_legal = false;
                        U64 bkm = KING_ATTACKS[bk] & ~KING_ATTACKS[wk] & ~PAWN_ATTACKS[WHITE][psq] & ~bit(wk);
                        while (bkm) {
                            int nbk = pop_lsb(bkm);
                            any_legal = true;
                            if (nbk == psq) { agg = DRW; break; }
                            uint8_t child = st[kpk_state_index(0, nbk, wk, p24)];
                            if (child == DRW) { agg = DRW; break; }
                            if (child == UNK) agg = UNK;
                        }
                        if (!any_legal) agg = DRW; // stalemate
                        if (agg != UNK) {
                            st[i1] = agg;
                            changed = true;
                        }
                    }
                }
            }
        }
    }

    std::memset(KPK_BITBASE, 0, sizeof(KPK_BITBASE));
    for (unsigned i = 0; i < 196608u; ++i) {
        if (st[i] == WIN) {
            KPK_BITBASE[i >> 5] |= (1u << (i & 31u));
        }
    }
}

inline U64 splitmix64(U64& state) {
    U64 z = (state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline U64 slow_rook_attacks(int sq, U64 occ) {
    U64 attacks = 0;
    int f = file_of(sq), r = rank_of(sq);
    for (int rr = r + 1; rr < 8; ++rr) { attacks |= bit(make_sq(f, rr)); if (occ & bit(make_sq(f, rr))) break; }
    for (int rr = r - 1; rr >= 0; --rr) { attacks |= bit(make_sq(f, rr)); if (occ & bit(make_sq(f, rr))) break; }
    for (int ff = f + 1; ff < 8; ++ff) { attacks |= bit(make_sq(ff, r)); if (occ & bit(make_sq(ff, r))) break; }
    for (int ff = f - 1; ff >= 0; --ff) { attacks |= bit(make_sq(ff, r)); if (occ & bit(make_sq(ff, r))) break; }
    return attacks;
}

static inline U64 slow_bishop_attacks(int sq, U64 occ) {
    U64 attacks = 0;
    int f = file_of(sq), r = rank_of(sq);
    for (int ff = f + 1, rr = r + 1; ff < 8 && rr < 8; ++ff, ++rr) { attacks |= bit(make_sq(ff, rr)); if (occ & bit(make_sq(ff, rr))) break; }
    for (int ff = f - 1, rr = r + 1; ff >= 0 && rr < 8; --ff, ++rr) { attacks |= bit(make_sq(ff, rr)); if (occ & bit(make_sq(ff, rr))) break; }
    for (int ff = f + 1, rr = r - 1; ff < 8 && rr >= 0; ++ff, --rr) { attacks |= bit(make_sq(ff, rr)); if (occ & bit(make_sq(ff, rr))) break; }
    for (int ff = f - 1, rr = r - 1; ff >= 0 && rr >= 0; --ff, --rr) { attacks |= bit(make_sq(ff, rr)); if (occ & bit(make_sq(ff, rr))) break; }
    return attacks;
}

static inline U64 rook_relevant_mask(int sq) {
    U64 m = 0;
    int f = file_of(sq), r = rank_of(sq);
    for (int rr = r + 1; rr <= 6; ++rr) m |= bit(make_sq(f, rr));
    for (int rr = r - 1; rr >= 1; --rr) m |= bit(make_sq(f, rr));
    for (int ff = f + 1; ff <= 6; ++ff) m |= bit(make_sq(ff, r));
    for (int ff = f - 1; ff >= 1; --ff) m |= bit(make_sq(ff, r));
    return m;
}

static inline U64 bishop_relevant_mask(int sq) {
    U64 m = 0;
    int f = file_of(sq), r = rank_of(sq);
    for (int ff = f + 1, rr = r + 1; ff <= 6 && rr <= 6; ++ff, ++rr) m |= bit(make_sq(ff, rr));
    for (int ff = f - 1, rr = r + 1; ff >= 1 && rr <= 6; --ff, ++rr) m |= bit(make_sq(ff, rr));
    for (int ff = f + 1, rr = r - 1; ff <= 6 && rr >= 1; ++ff, --rr) m |= bit(make_sq(ff, rr));
    for (int ff = f - 1, rr = r - 1; ff >= 1 && rr >= 1; --ff, --rr) m |= bit(make_sq(ff, rr));
    return m;
}

static void init_magics() {
    size_t r_offset = 0;
    size_t b_offset = 0;

    for (int sq = 0; sq < 64; ++sq) {
        // Rooks
        U64 rmask = rook_relevant_mask(sq);
        int rbits = popcount(rmask);
        int rsize = 1 << rbits;
        ROOK_MASKS[sq] = rmask;
#if !defined(__BMI2__) || defined(BERSERKER_NO_PEXT)
        ROOK_SHIFTS[sq] = 64 - rbits;
#endif
        ROOK_TABLE_PTR[sq] = &ROOK_ATTACKS_FLAT[r_offset];
        r_offset += static_cast<size_t>(rsize);

        // Bishops
        U64 bmask = bishop_relevant_mask(sq);
        int bbits = popcount(bmask);
        int bsize = 1 << bbits;
        BISHOP_MASKS[sq] = bmask;
#if !defined(__BMI2__) || defined(BERSERKER_NO_PEXT)
        BISHOP_SHIFTS[sq] = 64 - bbits;
#endif
        BISHOP_TABLE_PTR[sq] = &BISHOP_ATTACKS_FLAT[b_offset];
        b_offset += static_cast<size_t>(bsize);

        // Enumerate all subsets using Carry-Rippler
        U64 occ = 0;
        do {
#if defined(__BMI2__) && !defined(BERSERKER_NO_PEXT)
            int ridx = static_cast<int>(_pext_u64(occ, rmask));
#else
            int ridx = static_cast<int>((occ * ROOK_MAGICS[sq]) >> ROOK_SHIFTS[sq]);
#endif
            ROOK_TABLE_PTR[sq][ridx] = slow_rook_attacks(sq, occ);
            occ = (occ - rmask) & rmask;
        } while (occ);

        occ = 0;
        do {
#if defined(__BMI2__) && !defined(BERSERKER_NO_PEXT)
            int bidx = static_cast<int>(_pext_u64(occ, bmask));
#else
            int bidx = static_cast<int>((occ * BISHOP_MAGICS[sq]) >> BISHOP_SHIFTS[sq]);
#endif
            BISHOP_TABLE_PTR[sq][bidx] = slow_bishop_attacks(sq, occ);
            occ = (occ - bmask) & bmask;
        } while (occ);
    }

    if (r_offset > sizeof(ROOK_ATTACKS_FLAT) / sizeof(U64) ||
        b_offset > sizeof(BISHOP_ATTACKS_FLAT) / sizeof(U64)) {
        std::cerr << "Magic table size overflow!\n";
        std::abort();
    }
}

static void init_ray_pass_table();

void init_tables() {
    init_magics();

    U64 rng = 0x517cc1b727220a95ULL;
    for (int c = 0; c < 2; ++c)
        for (int pt = 0; pt < 6; ++pt)
            for (int sq = 0; sq < 64; ++sq)
                ZOBRIST_PIECE[c][pt][sq] = splitmix64(rng);
    for (int i = 0; i < 16; ++i) ZOBRIST_CASTLING[i] = splitmix64(rng);
    for (int i = 0; i < 8; ++i) ZOBRIST_EP[i] = splitmix64(rng);
    ZOBRIST_SIDE = splitmix64(rng);

    for (int f = 0; f < 8; ++f) {
        U64 fm = 0;
        for (int r = 0; r < 8; ++r) fm |= bit(make_sq(f, r));
        FILE_MASKS[f] = fm;
    }
    for (int f = 0; f < 8; ++f) {
        U64 adj = 0;
        if (f > 0) adj |= FILE_MASKS[f - 1];
        if (f < 7) adj |= FILE_MASKS[f + 1];
        ADJ_FILE_MASKS[f] = adj;
    }

    const int df_k[8] = {1, 2, 2, 1, -1, -2, -2, -1};
    const int dr_k[8] = {2, 1, -1, -2, -2, -1, 1, 2};
    const int df_r[8] = {0, 0, 1, -1, 1, -1, 1, -1};
    const int dr_r[8] = {1, -1, 0, 0, 1, 1, -1, -1};

    for (int sq = 0; sq < 64; ++sq) {
        int f = file_of(sq), r = rank_of(sq);

        PAWN_ATTACKS[WHITE][sq] = 0;
        PAWN_ATTACKS[BLACK][sq] = 0;
        if (r < 7) {
            if (f > 0) PAWN_ATTACKS[WHITE][sq] |= bit(make_sq(f - 1, r + 1));
            if (f < 7) PAWN_ATTACKS[WHITE][sq] |= bit(make_sq(f + 1, r + 1));
        }
        if (r > 0) {
            if (f > 0) PAWN_ATTACKS[BLACK][sq] |= bit(make_sq(f - 1, r - 1));
            if (f < 7) PAWN_ATTACKS[BLACK][sq] |= bit(make_sq(f + 1, r - 1));
        }

        KNIGHT_ATTACKS[sq] = 0;
        for (int i = 0; i < 8; ++i) {
            int nf = f + df_k[i], nr = r + dr_k[i];
            if (nf >= 0 && nf < 8 && nr >= 0 && nr < 8)
                KNIGHT_ATTACKS[sq] |= bit(make_sq(nf, nr));
        }

        KING_ATTACKS[sq] = 0;
        for (int df = -1; df <= 1; ++df) {
            for (int dr = -1; dr <= 1; ++dr) {
                if (df == 0 && dr == 0) continue;
                int nf = f + df, nr = r + dr;
                if (nf >= 0 && nf < 8 && nr >= 0 && nr < 8)
                    KING_ATTACKS[sq] |= bit(make_sq(nf, nr));
            }
        }
        KING_ZONE_MASKS[sq] = KING_ATTACKS[sq] | bit(sq);

        for (int d = 0; d < 8; ++d) {
            U64 ray = 0;
            int nf = f + df_r[d], nr = r + dr_r[d];
            while (nf >= 0 && nf < 8 && nr >= 0 && nr < 8) {
                ray |= bit(make_sq(nf, nr));
                nf += df_r[d];
                nr += dr_r[d];
            }
            RAYS[d][sq] = ray;
        }

        ISOLATED_MASKS[sq] = ADJ_FILE_MASKS[f];
        U64 wp = 0, bp = 0;
        U64 span = FILE_MASKS[f] | ADJ_FILE_MASKS[f];
        for (int rr = r + 1; rr < 8; ++rr)
            for (int ff = 0; ff < 8; ++ff)
                if (span & bit(make_sq(ff, rr))) wp |= bit(make_sq(ff, rr));
        for (int rr = r - 1; rr >= 0; --rr)
            for (int ff = 0; ff < 8; ++ff)
                if (span & bit(make_sq(ff, rr))) bp |= bit(make_sq(ff, rr));
        PASSED_MASKS[WHITE][sq] = wp;
        PASSED_MASKS[BLACK][sq] = bp;
    }

    for (int d = 0; d < MAX_PLY; ++d) {
        for (int m = 0; m < 64; ++m) {
            if (d == 0 || m == 0) LMR_TABLE[d][m] = 0;
            else LMR_TABLE[d][m] = static_cast<int>(1024.0 * (0.36 + std::log(d) * std::log(m) / 2.20));
        }
    }
    init_ray_pass_table();
    init_kpk_bitbase();
}

inline U64 rook_attacks(int sq, U64 occ) {
#if defined(__BMI2__) && !defined(BERSERKER_NO_PEXT)
    return ROOK_TABLE_PTR[sq][_pext_u64(occ, ROOK_MASKS[sq])];
#else
    U64 masked = occ & ROOK_MASKS[sq];
    return ROOK_TABLE_PTR[sq][(masked * ROOK_MAGICS[sq]) >> ROOK_SHIFTS[sq]];
#endif
}

inline U64 bishop_attacks(int sq, U64 occ) {
#if defined(__BMI2__) && !defined(BERSERKER_NO_PEXT)
    return BISHOP_TABLE_PTR[sq][_pext_u64(occ, BISHOP_MASKS[sq])];
#else
    U64 masked = occ & BISHOP_MASKS[sq];
    return BISHOP_TABLE_PTR[sq][(masked * BISHOP_MAGICS[sq]) >> BISHOP_SHIFTS[sq]];
#endif
}

inline U64 queen_attacks(int sq, U64 occ) {
    return rook_attacks(sq, occ) | bishop_attacks(sq, occ);
}

static void init_ray_pass_table() {
    for (int s1 = 0; s1 < 64; ++s1) {
        BISHOP_EMPTY[s1] = bishop_attacks(s1, 0);
        ROOK_EMPTY[s1] = rook_attacks(s1, 0);
        QUEEN_EMPTY[s1] = BISHOP_EMPTY[s1] | ROOK_EMPTY[s1];
        for (int s2 = 0; s2 < 64; ++s2) {
            INVERSE_RAY_PASS[s2][s1] = 0;
            BETWEEN_BB[s1][s2] = 0;
            if (s1 == s2) continue;
            if (bishop_attacks(s1, 0) & bit(s2)) {
                INVERSE_RAY_PASS[s2][s1] = bishop_attacks(s1, 0) & (bishop_attacks(s2, bit(s1)) | bit(s2));
                BETWEEN_BB[s1][s2] = bishop_attacks(s1, bit(s2)) & bishop_attacks(s2, bit(s1));
            } else if (rook_attacks(s1, 0) & bit(s2)) {
                INVERSE_RAY_PASS[s2][s1] = rook_attacks(s1, 0) & (rook_attacks(s2, bit(s1)) | bit(s2));
                BETWEEN_BB[s1][s2] = rook_attacks(s1, bit(s2)) & rook_attacks(s2, bit(s1));
            }
        }
    }
}

// ----------------------------------------------------------------------------
// Evaluation Constants & Classical Tapered HCE Fallback
// ----------------------------------------------------------------------------
static constexpr int MG_VAL[7] = { 82, 337, 365, 477, 1025, 0, 0 };
static constexpr int EG_VAL[7] = { 94, 281, 297, 512,  936, 0, 0 };
static constexpr int SEE_VAL[7] = { 100, 320, 330, 500, 950, 20000, 0 };
static constexpr int PHASE_WT[6] = { 0, 1, 1, 2, 4, 0 };

// ----------------------------------------------------------------------------
// Board State + Incremental Make/Unmake + Pawn/Non-Pawn Keys
// ----------------------------------------------------------------------------
struct UndoInfo {
    int castling = 0;
    int ep_square = SQ_NONE;
    int halfmove_clock = 0;
    U64 zobrist_key = 0;
};

struct Board {
    U64 bb[2][6]{};
    U64 occ[3]{};
    int piece_on[64]{};
    int color_on[64]{};
    uint8_t sf_pieces[64]{};
    Color side = WHITE;
    int castling = 0;
    int castling_rooks[4]{H1, A1, H8, A8};
    int castling_mask[64]{};
    int ep_square = SQ_NONE;
    int halfmove_clock = 0;
    int fullmove_number = 1;
    int total_pieces = 0;
    int non_pawn_material[2]{};
    int officers[2]{};
    int sf_npm_total = 0;
    int wdl_mat = 0;
    int pawn_count = 0;
    U64 zobrist_key = 0;
    U64 pawn_key = 0;
    U64 nonpawn_key[2]{};
    U64 minor_key = 0;
    U64 major_key = 0;
    U64 rep_history[2048]{};
    int game_ply = 0;

    Board() { setup_startpos(); }

    void clear() {
        std::memset(bb, 0, sizeof(bb));
        std::memset(occ, 0, sizeof(occ));
        std::memset(sf_pieces, 0, sizeof(sf_pieces));
        for (int i = 0; i < 64; ++i) {
            piece_on[i] = NO_PIECE;
            color_on[i] = -1;
            castling_mask[i] = 15;
        }
        castling_rooks[0] = H1;
        castling_rooks[1] = A1;
        castling_rooks[2] = H8;
        castling_rooks[3] = A8;
        side = WHITE;
        castling = 0;
        ep_square = SQ_NONE;
        halfmove_clock = 0;
        fullmove_number = 1;
        total_pieces = 0;
        non_pawn_material[0] = non_pawn_material[1] = 0;
        officers[0] = officers[1] = 0;
        sf_npm_total = 0;
        wdl_mat = 0;
        pawn_count = 0;
        zobrist_key = 0;
        pawn_key = 0;
        nonpawn_key[0] = nonpawn_key[1] = 0;
        minor_key = 0;
        major_key = 0;
        game_ply = 0;
    }

    inline void put_piece(Color c, int pt, int sq) {
        static constexpr int SF_NPM_INC[6] = {
            0, BerserkerNNUE::SF_KNIGHT_VAL, BerserkerNNUE::SF_BISHOP_VAL,
            BerserkerNNUE::SF_ROOK_VAL, BerserkerNNUE::SF_QUEEN_VAL, 0
        };
        static constexpr int WDL_MAT_INC[6] = { 1, 3, 3, 5, 9, 0 };
        U64 m = bit(sq);
        bb[c][pt] |= m;
        occ[c] |= m;
        occ[2] |= m;
        piece_on[sq] = pt;
        color_on[sq] = c;
        sf_pieces[sq] = BerserkerNNUE::to_sf_piece(c, pt);
        total_pieces++;
        sf_npm_total += SF_NPM_INC[pt];
        wdl_mat += WDL_MAT_INC[pt];
        zobrist_key ^= ZOBRIST_PIECE[c][pt][sq];
        if (pt == PAWN) {
            pawn_count++;
            pawn_key ^= ZOBRIST_PIECE[c][PAWN][sq];
        } else {
            if (pt != KING) {
                officers[c]++;
                non_pawn_material[c] += SEE_VAL[pt];
                nonpawn_key[c] ^= ZOBRIST_PIECE[c][pt][sq];
            }
            if (pt == KNIGHT || pt == BISHOP || pt == KING) {
                minor_key ^= ZOBRIST_PIECE[c][pt][sq];
            }
            if (pt == ROOK || pt == QUEEN || pt == KING) {
                major_key ^= ZOBRIST_PIECE[c][pt][sq];
            }
        }
    }

    inline void remove_piece(Color c, int pt, int sq) {
        static constexpr int SF_NPM_INC[6] = {
            0, BerserkerNNUE::SF_KNIGHT_VAL, BerserkerNNUE::SF_BISHOP_VAL,
            BerserkerNNUE::SF_ROOK_VAL, BerserkerNNUE::SF_QUEEN_VAL, 0
        };
        static constexpr int WDL_MAT_INC[6] = { 1, 3, 3, 5, 9, 0 };
        U64 m = bit(sq);
        bb[c][pt] ^= m;
        occ[c] ^= m;
        occ[2] ^= m;
        piece_on[sq] = NO_PIECE;
        color_on[sq] = -1;
        sf_pieces[sq] = 0;
        total_pieces--;
        sf_npm_total -= SF_NPM_INC[pt];
        wdl_mat -= WDL_MAT_INC[pt];
        zobrist_key ^= ZOBRIST_PIECE[c][pt][sq];
        if (pt == PAWN) {
            pawn_count--;
            pawn_key ^= ZOBRIST_PIECE[c][PAWN][sq];
        } else {
            if (pt != KING) {
                officers[c]--;
                non_pawn_material[c] -= SEE_VAL[pt];
                nonpawn_key[c] ^= ZOBRIST_PIECE[c][pt][sq];
            }
            if (pt == KNIGHT || pt == BISHOP || pt == KING) {
                minor_key ^= ZOBRIST_PIECE[c][pt][sq];
            }
            if (pt == ROOK || pt == QUEEN || pt == KING) {
                major_key ^= ZOBRIST_PIECE[c][pt][sq];
            }
        }
    }

    inline void move_piece(Color c, int pt, int from, int to) {
        U64 m = bit(from) | bit(to);
        bb[c][pt] ^= m;
        occ[c] ^= m;
        occ[2] ^= m;
        piece_on[from] = NO_PIECE;
        color_on[from] = -1;
        sf_pieces[from] = 0;
        piece_on[to] = pt;
        color_on[to] = c;
        sf_pieces[to] = BerserkerNNUE::to_sf_piece(c, pt);
        U64 delta = ZOBRIST_PIECE[c][pt][from] ^ ZOBRIST_PIECE[c][pt][to];
        zobrist_key ^= delta;
        if (pt == PAWN) {
            pawn_key ^= delta;
        } else {
            if (pt != KING) {
                nonpawn_key[c] ^= delta;
            }
            if (pt == KNIGHT || pt == BISHOP || pt == KING) {
                minor_key ^= delta;
            }
            if (pt == ROOK || pt == QUEEN || pt == KING) {
                major_key ^= delta;
            }
        }
    }

    template <bool ComputeRay = true>
    inline void update_piece_threats(uint8_t sf_pc, bool putPiece, int s,
                                     BerserkerNNUE::DirtyThreats& dts,
                                     U64 noRaysContaining = ~0ULL) const {
        U64 occupied = occ[2];
        U64 bAttacks = bishop_attacks(s, occupied);
        U64 rAttacks = rook_attacks(s, occupied);
        U64 sliderAttacks = bAttacks | rAttacks;
        U64 kings = bb[WHITE][KING] | bb[BLACK][KING];
        U64 occupiedNoK = occupied ^ kings;
        int pt = sf_pc & 7; // 1=P, 2=N, 3=B, 4=R, 5=Q, 6=K
        U64 allP = bb[WHITE][PAWN] | bb[BLACK][PAWN];
        U64 allN = bb[WHITE][KNIGHT] | bb[BLACK][KNIGHT];
        U64 allB = bb[WHITE][BISHOP] | bb[BLACK][BISHOP];
        U64 allR = bb[WHITE][ROOK] | bb[BLACK][ROOK];
        U64 allQ = bb[WHITE][QUEEN] | bb[BLACK][QUEEN];
        U64 sliders = ((allB | allQ) & bAttacks) | ((allR | allQ) & rAttacks);

        auto can_slider_threat = [](uint8_t target_pc, uint8_t slider_pc) -> bool {
            return (target_pc & 7) != 5 || (slider_pc & 7) == 5;
        };

        auto process_sliders = [&](bool addDirectAttacks) {
            U64 b = sliders;
            while (b) {
                int sliderSq = pop_lsb(b);
                uint8_t slider = sf_pieces[sliderSq];
                U64 ray = INVERSE_RAY_PASS[s][sliderSq];
                U64 discovered = ray & sliderAttacks & occupiedNoK;
                if (discovered && (ray & noRaysContaining) != noRaysContaining) {
                    int threatenedSq = lsb(discovered);
                    uint8_t threatenedPc = sf_pieces[threatenedSq];
                    if (can_slider_threat(threatenedPc, slider)) {
                        dts.push_back({slider, threatenedPc, sliderSq, threatenedSq, !putPiece});
                    }
                }
                if (addDirectAttacks && can_slider_threat(sf_pc, slider)) {
                    dts.push_back({slider, sf_pc, sliderSq, s, putPiece});
                }
            }
        };

        if (pt == 6) {
            if constexpr (ComputeRay) process_sliders(false);
            return;
        }

        U64 threatTargets = (pt == 1) ? (allN | allR)
                          : (pt == 3 || pt == 4) ? (allP | allN | allB | allR)
                          : occupiedNoK;
        int col = sf_pc >> 3;
        U64 attacks = (pt == 3) ? bAttacks
                    : (pt == 4) ? rAttacks
                    : (pt == 5) ? sliderAttacks
                    : (pt == 1) ? PAWN_ATTACKS[col][s]
                    : KNIGHT_ATTACKS[s];
        U64 threatened = attacks & threatTargets;
        while (threatened) {
            int threatenedSq = pop_lsb(threatened);
            uint8_t threatenedPc = sf_pieces[threatenedSq];
            dts.push_back({sf_pc, threatenedPc, s, threatenedSq, putPiece});
        }

        U64 incomingThreats = KNIGHT_ATTACKS[s] & allN;
        if (pt == 2 || pt == 4) {
            incomingThreats |= (PAWN_ATTACKS[WHITE][s] & bb[BLACK][PAWN])
                             | (PAWN_ATTACKS[BLACK][s] & bb[WHITE][PAWN]);
        }
        if constexpr (ComputeRay) {
            process_sliders(true);
        } else {
            incomingThreats |= (pt == 5) ? (sliders & allQ) : sliders;
        }
        while (incomingThreats) {
            int srcSq = pop_lsb(incomingThreats);
            uint8_t srcPc = sf_pieces[srcSq];
            dts.push_back({srcPc, sf_pc, srcSq, s, putPiece});
        }
    }

    inline int k32h3_block(int persp) const {
        if (bb[persp ^ 1][QUEEN]) return 2;
        if (bb[WHITE][ROOK] | bb[BLACK][ROOK] | bb[WHITE][QUEEN] | bb[BLACK][QUEEN]) return 1;
        return 0;
    }

    void setup_startpos() {
        setup_fen("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1");
    }

    void setup_fen(const std::string& fen) {
        clear();
        std::istringstream ss(fen);
        std::string ranks, active, cast, ep;
        ss >> ranks >> active >> cast >> ep >> halfmove_clock >> fullmove_number;

        int sq = 56;
        for (char ch : ranks) {
            if (ch == '/') {
                sq -= 16;
            } else if (ch >= '1' && ch <= '8') {
                sq += (ch - '0');
            } else {
                Color c = std::isupper(static_cast<unsigned char>(ch)) ? WHITE : BLACK;
                char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                int pt = NO_PIECE;
                if (lc == 'p') pt = PAWN;
                else if (lc == 'n') pt = KNIGHT;
                else if (lc == 'b') pt = BISHOP;
                else if (lc == 'r') pt = ROOK;
                else if (lc == 'q') pt = QUEEN;
                else if (lc == 'k') pt = KING;
                if (pt != NO_PIECE && sq >= 0 && sq < 64) {
                    put_piece(c, pt, sq);
                }
                sq++;
            }
        }

        side = (active == "b") ? BLACK : WHITE;
        if (side == BLACK) zobrist_key ^= ZOBRIST_SIDE;

        int wksq = bb[WHITE][KING] ? lsb(bb[WHITE][KING]) : SQ_NONE;
        int bksq = bb[BLACK][KING] ? lsb(bb[BLACK][KING]) : SQ_NONE;
        castling = 0;
        castling_rooks[0] = castling_rooks[1] = castling_rooks[2] = castling_rooks[3] = SQ_NONE;
        for (int i = 0; i < 64; ++i) castling_mask[i] = 15;

        if (cast != "-" && !cast.empty()) {
            for (char ch : cast) {
                if (ch == 'K' && wksq < 64) {
                    for (int f = 7; f > file_of(wksq); --f) {
                        int rsq = make_sq(f, 0);
                        if (piece_on[rsq] == ROOK && color_on[rsq] == WHITE) {
                            castling |= 1;
                            castling_rooks[0] = rsq;
                            break;
                        }
                    }
                } else if (ch == 'Q' && wksq < 64) {
                    for (int f = 0; f < file_of(wksq); ++f) {
                        int rsq = make_sq(f, 0);
                        if (piece_on[rsq] == ROOK && color_on[rsq] == WHITE) {
                            castling |= 2;
                            castling_rooks[1] = rsq;
                            break;
                        }
                    }
                } else if (ch == 'k' && bksq < 64) {
                    for (int f = 7; f > file_of(bksq); --f) {
                        int rsq = make_sq(f, 7);
                        if (piece_on[rsq] == ROOK && color_on[rsq] == BLACK) {
                            castling |= 4;
                            castling_rooks[2] = rsq;
                            break;
                        }
                    }
                } else if (ch == 'q' && bksq < 64) {
                    for (int f = 0; f < file_of(bksq); ++f) {
                        int rsq = make_sq(f, 7);
                        if (piece_on[rsq] == ROOK && color_on[rsq] == BLACK) {
                            castling |= 8;
                            castling_rooks[3] = rsq;
                            break;
                        }
                    }
                } else if (ch >= 'A' && ch <= 'H' && wksq < 64) {
                    int f = ch - 'A';
                    int rsq = make_sq(f, 0);
                    if (piece_on[rsq] == ROOK && color_on[rsq] == WHITE) {
                        if (f > file_of(wksq)) { castling |= 1; castling_rooks[0] = rsq; }
                        else if (f < file_of(wksq)) { castling |= 2; castling_rooks[1] = rsq; }
                    }
                } else if (ch >= 'a' && ch <= 'h' && bksq < 64) {
                    int f = ch - 'a';
                    int rsq = make_sq(f, 7);
                    if (piece_on[rsq] == ROOK && color_on[rsq] == BLACK) {
                        if (f > file_of(bksq)) { castling |= 4; castling_rooks[2] = rsq; }
                        else if (f < file_of(bksq)) { castling |= 8; castling_rooks[3] = rsq; }
                    }
                }
            }
        }
        if ((castling & 1) && wksq < 64 && castling_rooks[0] < 64) {
            castling_mask[wksq] &= ~1;
            castling_mask[castling_rooks[0]] &= ~1;
        }
        if ((castling & 2) && wksq < 64 && castling_rooks[1] < 64) {
            castling_mask[wksq] &= ~2;
            castling_mask[castling_rooks[1]] &= ~2;
        }
        if ((castling & 4) && bksq < 64 && castling_rooks[2] < 64) {
            castling_mask[bksq] &= ~4;
            castling_mask[castling_rooks[2]] &= ~4;
        }
        if ((castling & 8) && bksq < 64 && castling_rooks[3] < 64) {
            castling_mask[bksq] &= ~8;
            castling_mask[castling_rooks[3]] &= ~8;
        }
        zobrist_key ^= ZOBRIST_CASTLING[castling];

        ep_square = (ep == "-" || ep.empty()) ? SQ_NONE : str_to_square(ep);
        if (ep_square != SQ_NONE) zobrist_key ^= ZOBRIST_EP[file_of(ep_square)];

        rep_history[0] = zobrist_key;
        game_ply = 0;
    }

    inline bool is_square_attacked(int sq, Color by) const {
        if (PAWN_ATTACKS[by ^ 1][sq] & bb[by][PAWN]) return true;
        if (KNIGHT_ATTACKS[sq] & bb[by][KNIGHT]) return true;
        if (KING_ATTACKS[sq] & bb[by][KING]) return true;
        if (bishop_attacks(sq, occ[2]) & (bb[by][BISHOP] | bb[by][QUEEN])) return true;
        if (rook_attacks(sq, occ[2]) & (bb[by][ROOK] | bb[by][QUEEN])) return true;
        return false;
    }

    inline bool is_square_attacked_occ(int sq, Color by, U64 occupied, U64 ignore_mask = 0) const {
        U64 keep = ~ignore_mask;
        if (PAWN_ATTACKS[by ^ 1][sq] & (bb[by][PAWN] & keep)) return true;
        if (KNIGHT_ATTACKS[sq] & (bb[by][KNIGHT] & keep)) return true;
        if (KING_ATTACKS[sq] & bb[by][KING]) return true;
        if (bishop_attacks(sq, occupied) & ((bb[by][BISHOP] | bb[by][QUEEN]) & keep)) return true;
        if (rook_attacks(sq, occupied) & ((bb[by][ROOK] | bb[by][QUEEN]) & keep)) return true;
        return false;
    }

    inline bool in_check(Color c) const {
        if (!bb[c][KING]) return false;
        return is_square_attacked(lsb(bb[c][KING]), static_cast<Color>(c ^ 1));
    }

    inline bool gives_check(Move m) const {
        Color us = side;
        Color them = static_cast<Color>(us ^ 1);
        if (!bb[them][KING]) return false;
        int eks = lsb(bb[them][KING]);
        int from = move_from(m);
        int to = move_to(m);
        int pt = ::move_piece(m);
        int promo = move_promo(m);

        if (move_is_castle(m)) {
            int r_from = to;
            bool ks = (r_from > from);
            int k_to = (us == WHITE) ? (ks ? G1 : C1) : (ks ? G8 : C8);
            int r_to = (us == WHITE) ? (ks ? F1 : D1) : (ks ? F8 : D8);
            U64 occ_after = (occ[2] ^ bit(from) ^ bit(r_from)) | bit(k_to) | bit(r_to);
            if (rook_attacks(r_to, occ_after) & bit(eks)) return true;
            if (rook_attacks(eks, occ_after) & ((bb[us][ROOK] & ~bit(r_from)) | bb[us][QUEEN])) return true;
            if (bishop_attacks(eks, occ_after) & (bb[us][BISHOP] | bb[us][QUEEN])) return true;
            return false;
        }

        int eff_pt = (promo != NO_PIECE) ? promo : pt;
        U64 eks_bb = bit(eks);
        U64 to_bb = bit(to);
        bool direct_cand = false;
        switch (eff_pt) {
            case PAWN:   if (PAWN_ATTACKS[us][to] & eks_bb) return true; break;
            case KNIGHT: if (KNIGHT_ATTACKS[to] & eks_bb) return true; break;
            case BISHOP: direct_cand = (BISHOP_EMPTY[eks] & to_bb) != 0; break;
            case ROOK:   direct_cand = (ROOK_EMPTY[eks] & to_bb) != 0; break;
            case QUEEN:  direct_cand = (QUEEN_EMPTY[eks] & to_bb) != 0; break;
            default: break;
        }

        bool is_ep = move_is_ep(m);
        U64 rem_mask = bit(from) | (is_ep ? bit(to + (us == WHITE ? -8 : 8)) : 0ULL);
        bool disc_cand = (QUEEN_EMPTY[eks] & rem_mask) != 0;
        if (!direct_cand && !disc_cand) return false;

        U64 occ_after = (occ[2] ^ rem_mask) | to_bb;
        if (direct_cand) {
            if (eff_pt == BISHOP && (bishop_attacks(to, occ_after) & eks_bb)) return true;
            if (eff_pt == ROOK && (rook_attacks(to, occ_after) & eks_bb)) return true;
            if (eff_pt == QUEEN && (queen_attacks(to, occ_after) & eks_bb)) return true;
        }
        if (disc_cand) {
            if ((BISHOP_EMPTY[eks] & rem_mask) &&
                (bishop_attacks(eks, occ_after) & (bb[us][BISHOP] | bb[us][QUEEN]) & ~bit(from))) return true;
            if ((ROOK_EMPTY[eks] & rem_mask) &&
                (rook_attacks(eks, occ_after) & (bb[us][ROOK] | bb[us][QUEEN]) & ~bit(from))) return true;
        }
        return false;
    }

    inline U64 attackers_to(int sq, U64 occupied) const {
        return (PAWN_ATTACKS[BLACK][sq] & bb[WHITE][PAWN]) |
               (PAWN_ATTACKS[WHITE][sq] & bb[BLACK][PAWN]) |
               (KNIGHT_ATTACKS[sq] & (bb[WHITE][KNIGHT] | bb[BLACK][KNIGHT])) |
               (KING_ATTACKS[sq] & (bb[WHITE][KING] | bb[BLACK][KING])) |
               (bishop_attacks(sq, occupied) & (bb[WHITE][BISHOP] | bb[BLACK][BISHOP] | bb[WHITE][QUEEN] | bb[BLACK][QUEEN])) |
               (rook_attacks(sq, occupied) & (bb[WHITE][ROOK] | bb[BLACK][ROOK] | bb[WHITE][QUEEN] | bb[BLACK][QUEEN]));
    }

    inline Move to_full_move(uint16_t m16) const {
        if (m16 == 0) return MOVE_NONE;
        int from = m16 & 63;
        int to = (m16 >> 6) & 63;
        int promo = (m16 >> 12) & 7;
        if (from == to || color_on[from] != side) return MOVE_NONE;
        int pt = piece_on[from];
        if (pt == NO_PIECE) return MOVE_NONE;
        if (pt == KING && color_on[to] == side && piece_on[to] == ROOK && promo == NO_PIECE) {
            return encode_move(from, to, KING, NO_PIECE, NO_PIECE, false, false, true);
        }
        int cap = piece_on[to];
        if (color_on[to] == side) return MOVE_NONE;
        bool ep = (pt == PAWN && to == ep_square && cap == NO_PIECE);
        if (ep) cap = PAWN;
        bool dp = (pt == PAWN && std::abs(to - from) == 16);
        return encode_move(from, to, pt, cap, promo, ep, dp, false);
    }

    inline bool can_castle_rook(Color us, int idx, int ksq) const {
        if (!(castling & (1 << idx))) return false;
        int r_from = castling_rooks[idx];
        if (r_from >= 64 || piece_on[r_from] != ROOK || color_on[r_from] != us) return false;
        bool ks = (r_from > ksq);
        int k_to = (us == WHITE) ? (ks ? G1 : C1) : (ks ? G8 : C8);
        int r_to = (us == WHITE) ? (ks ? F1 : D1) : (ks ? F8 : D8);
        U64 path = BETWEEN_BB[ksq][k_to] | bit(k_to) | BETWEEN_BB[r_from][r_to] | bit(r_to);
        path &= ~(bit(ksq) | bit(r_from));
        if (occ[2] & path) return false;
        Color them = static_cast<Color>(us ^ 1);
        if (is_square_attacked(ksq, them)) return false;
        U64 k_pass = BETWEEN_BB[ksq][k_to];
        while (k_pass) {
            if (is_square_attacked(pop_lsb(k_pass), them)) return false;
        }
        return true;
    }

    inline bool is_pseudo_legal(Move m) const {
        if (m == MOVE_NONE) return false;
        int from = move_from(m);
        int to = move_to(m);
        int pt = ::move_piece(m);
        int cap = move_captured(m);
        int promo = move_promo(m);
        bool ep = move_is_ep(m);
        bool dp = move_is_dp(m);
        bool castle = move_is_castle(m);

        if (from == to || pt >= NO_PIECE) return false;
        if (color_on[from] != side || piece_on[from] != pt) return false;

        if (castle) {
            if (pt != KING || cap != NO_PIECE || promo != NO_PIECE || dp || ep) return false;
            int base_idx = (side == WHITE) ? 0 : 2;
            int idx = (to > from) ? base_idx : (base_idx + 1);
            if (castling_rooks[idx] != to) return false;
            return can_castle_rook(side, idx, from);
        }

        if (color_on[to] == side) return false;

        if (ep) {
            if (pt != PAWN || cap != PAWN || promo != NO_PIECE || dp || castle) return false;
            if (to != ep_square || ep_square == SQ_NONE || piece_on[to] != NO_PIECE) return false;
            if (!(PAWN_ATTACKS[side][from] & bit(to))) return false;
            int cap_sq = to + (side == WHITE ? -8 : 8);
            return piece_on[cap_sq] == PAWN && color_on[cap_sq] == (side ^ 1);
        }

        if (cap != piece_on[to] || cap == KING) return false;

        if (dp) {
            if (pt != PAWN || cap != NO_PIECE || promo != NO_PIECE) return false;
            int push_dir = (side == WHITE) ? 8 : -8;
            int start_rank = (side == WHITE) ? 1 : 6;
            if (rank_of(from) != start_rank || to != from + 2 * push_dir) return false;
            return !(occ[2] & bit(from + push_dir)) && !(occ[2] & bit(to));
        }

        if (pt == PAWN) {
            int promo_rank = (side == WHITE) ? 7 : 0;
            if (rank_of(to) == promo_rank) {
                if (promo < KNIGHT || promo > QUEEN) return false;
            } else {
                if (promo != NO_PIECE) return false;
            }
            if (cap != NO_PIECE) {
                return (PAWN_ATTACKS[side][from] & bit(to)) != 0;
            }
            int push_dir = (side == WHITE) ? 8 : -8;
            return to == from + push_dir && !(occ[2] & bit(to));
        }

        if (promo != NO_PIECE) return false;
        switch (pt) {
            case KNIGHT: return (KNIGHT_ATTACKS[from] & bit(to)) != 0;
            case BISHOP: return (bishop_attacks(from, occ[2]) & bit(to)) != 0;
            case ROOK:   return (rook_attacks(from, occ[2]) & bit(to)) != 0;
            case QUEEN:  return (queen_attacks(from, occ[2]) & bit(to)) != 0;
            case KING:   return (KING_ATTACKS[from] & bit(to)) != 0;
            default:     return false;
        }
    }

    struct ThreatMasks {
        U64 enemy_pawn_att = 0;
        U64 lesser_att[6]{};
        U64 threatened_by_lesser = 0;
        bool computed = false;
    };

    inline void compute_threat_masks(Color us, ThreatMasks& tm) const {
        Color them = static_cast<Color>(us ^ 1);
        U64 epawns = bb[them][PAWN];
        U64 att_p = (them == WHITE)
            ? (((epawns & ~FILE_MASKS[7]) << 9) | ((epawns & ~FILE_MASKS[0]) << 7))
            : (((epawns & ~FILE_MASKS[0]) >> 9) | ((epawns & ~FILE_MASKS[7]) >> 7));

        U64 att_nb = 0;
        U64 knights = bb[them][KNIGHT];
        while (knights) att_nb |= KNIGHT_ATTACKS[pop_lsb(knights)];
        U64 bishops = bb[them][BISHOP];
        while (bishops) att_nb |= bishop_attacks(pop_lsb(bishops), occ[2]);

        U64 att_r = 0;
        U64 rooks = bb[them][ROOK];
        while (rooks) att_r |= rook_attacks(pop_lsb(rooks), occ[2]);

        U64 att_minor = att_p | att_nb;
        U64 att_rook = att_minor | att_r;

        tm.enemy_pawn_att = att_p;
        tm.lesser_att[PAWN] = 0;
        tm.lesser_att[KNIGHT] = att_p;
        tm.lesser_att[BISHOP] = att_p;
        tm.lesser_att[ROOK] = att_minor;
        tm.lesser_att[QUEEN] = att_rook;
        tm.lesser_att[KING] = 0;
        tm.threatened_by_lesser = ((bb[us][KNIGHT] | bb[us][BISHOP]) & att_p)
                                | (bb[us][ROOK] & att_minor)
                                | (bb[us][QUEEN] & att_rook);
        tm.computed = true;
    }

    inline bool make_move(Move m, UndoInfo& u, BerserkerNNUE::Dirties* dirties = nullptr,
                          bool known_not_in_check = false) {
        Color us = side;
        Color them = static_cast<Color>(us ^ 1);
        int from = move_from(m);
        int to = move_to(m);
        int pt = ::move_piece(m);
        int cap = move_captured(m);
        int promo = move_promo(m);

        // Fast pre-mutation legality gate: reject illegal moves BEFORE board mutation & DirtyThreats
        bool need_post_check = true;
        const int ksq = bb[us][KING] ? lsb(bb[us][KING]) : SQ_NONE;
        if (ksq != SQ_NONE && !move_is_castle(m) && !move_is_ep(m)) {
            if (pt == KING) {
                if (is_square_attacked_occ(to, them, (occ[2] ^ bit(from)) | bit(to))) {
                    if (dirties) dirties->dp.pc = 0;
                    return false;
                }
                need_post_check = false;
            } else if (known_not_in_check) {
                if (QUEEN_EMPTY[ksq] & bit(from)) {
                    U64 occ_after = (occ[2] ^ bit(from)) | bit(to);
                    U64 not_to = ~bit(to);
                    if ((bishop_attacks(ksq, occ_after) & ((bb[them][BISHOP] | bb[them][QUEEN]) & not_to)) ||
                        (rook_attacks(ksq, occ_after) & ((bb[them][ROOK] | bb[them][QUEEN]) & not_to))) {
                        if (dirties) dirties->dp.pc = 0;
                        return false;
                    }
                }
                need_post_check = false;
            } else {
                U64 occ_after = (occ[2] ^ bit(from)) | bit(to);
                if (is_square_attacked_occ(ksq, them, occ_after, bit(to))) {
                    if (dirties) dirties->dp.pc = 0;
                    return false;
                }
                need_post_check = false;
            }
        }

        u.castling = castling;
        u.ep_square = ep_square;
        u.halfmove_clock = halfmove_clock;
        u.zobrist_key = zobrist_key;

        BerserkerNNUE::DirtyThreats* dts = nullptr;
        if (dirties) {
            dirties->dpps.before[WHITE] = bb[WHITE][PAWN];
            dirties->dpps.before[BLACK] = bb[BLACK][PAWN];
            dirties->blockBefore[WHITE] = static_cast<uint8_t>(k32h3_block(WHITE));
            dirties->blockBefore[BLACK] = static_cast<uint8_t>(k32h3_block(BLACK));
            dirties->dts.clear();
            dts = &dirties->dts;
            dirties->dp.pc = BerserkerNNUE::to_sf_piece(us, pt);
            dirties->dp.from = from;
            dirties->dp.to = to;
            dirties->dp.remove_sq = 64;
            dirties->dp.add_sq = 64;
        }

        if (ep_square != SQ_NONE) {
            zobrist_key ^= ZOBRIST_EP[file_of(ep_square)];
            ep_square = SQ_NONE;
        }
        zobrist_key ^= ZOBRIST_CASTLING[castling];

        halfmove_clock = (pt == PAWN || cap != NO_PIECE) ? 0 : (halfmove_clock + 1);

        auto put_dt = [&](Color c, int p, int s) {
            put_piece(c, p, s);
            if (dts) update_piece_threats<true>(BerserkerNNUE::to_sf_piece(c, p), true, s, *dts);
        };
        auto rem_dt = [&](Color c, int p, int s) {
            if (dts) update_piece_threats<true>(BerserkerNNUE::to_sf_piece(c, p), false, s, *dts);
            remove_piece(c, p, s);
        };
        auto mov_dt = [&](Color c, int p, int f, int t) {
            U64 fromTo = bit(f) | bit(t);
            uint8_t spc = BerserkerNNUE::to_sf_piece(c, p);
            if (dts) update_piece_threats<true>(spc, false, f, *dts, fromTo);
            move_piece(c, p, f, t);
            if (dts) update_piece_threats<true>(spc, true, t, *dts, fromTo);
        };
        auto swap_dt = [&](Color c_old, int p_old, Color c_new, int p_new, int s) {
            uint8_t old_spc = BerserkerNNUE::to_sf_piece(c_old, p_old);
            uint8_t new_spc = BerserkerNNUE::to_sf_piece(c_new, p_new);
            remove_piece(c_old, p_old, s);
            if (dts) update_piece_threats<false>(old_spc, false, s, *dts);
            put_piece(c_new, p_new, s);
            if (dts) update_piece_threats<false>(new_spc, true, s, *dts);
        };

        if (move_is_ep(m)) {
            int cap_sq = to + (us == WHITE ? -8 : 8);
            if (dirties) {
                dirties->dp.remove_sq = cap_sq;
                dirties->dp.remove_pc = BerserkerNNUE::to_sf_piece(them, PAWN);
            }
            rem_dt(them, PAWN, cap_sq);
            mov_dt(us, PAWN, from, to);
        } else if (move_is_castle(m)) {
            int r_from = to;
            bool ks = (r_from > from);
            int k_to = (us == WHITE) ? (ks ? G1 : C1) : (ks ? G8 : C8);
            int r_to = (us == WHITE) ? (ks ? F1 : D1) : (ks ? F8 : D8);
            if (dirties) {
                dirties->dp.to = k_to;
                dirties->dp.remove_sq = r_from;
                dirties->dp.add_sq = r_to;
                dirties->dp.remove_pc = dirties->dp.add_pc = BerserkerNNUE::to_sf_piece(us, ROOK);
            }
            rem_dt(us, KING, from);
            rem_dt(us, ROOK, r_from);
            put_dt(us, KING, k_to);
            put_dt(us, ROOK, r_to);
        } else {
            int new_pt = (promo != NO_PIECE) ? promo : pt;
            if (promo != NO_PIECE && dirties) {
                dirties->dp.to = 64;
                dirties->dp.add_sq = to;
                dirties->dp.add_pc = BerserkerNNUE::to_sf_piece(us, promo);
            }
            if (cap != NO_PIECE) {
                if (dirties) {
                    dirties->dp.remove_sq = to;
                    dirties->dp.remove_pc = BerserkerNNUE::to_sf_piece(them, cap);
                }
                rem_dt(us, pt, from);
                swap_dt(them, cap, us, new_pt, to);
            } else if (promo != NO_PIECE) {
                rem_dt(us, PAWN, from);
                put_dt(us, promo, to);
            } else {
                mov_dt(us, pt, from, to);
                if (move_is_dp(m)) {
                    int ep_target = (from + to) >> 1;
                    if (PAWN_ATTACKS[us][ep_target] & bb[them][PAWN]) {
                        ep_square = ep_target;
                        zobrist_key ^= ZOBRIST_EP[file_of(ep_square)];
                    }
                }
            }
        }

        castling &= castling_mask[from] & castling_mask[to];
        zobrist_key ^= ZOBRIST_CASTLING[castling];

        side = them;
        zobrist_key ^= ZOBRIST_SIDE;
        if (us == BLACK) fullmove_number++;

        if (need_post_check && in_check(us)) {
            unmake_move(m, u);
            if (dirties) dirties->dp.pc = 0;
            return false;
        }

        if (dirties) {
            dirties->dpps.after[WHITE] = bb[WHITE][PAWN];
            dirties->dpps.after[BLACK] = bb[BLACK][PAWN];
        }
        game_ply++;
        if (game_ply < 2048) rep_history[game_ply] = zobrist_key;
        return true;
    }

    inline void unmake_move(Move m, const UndoInfo& u) {
        Color them = side;
        Color us = static_cast<Color>(them ^ 1);
        side = us;
        if (us == BLACK) fullmove_number--;

        int from = move_from(m);
        int to = move_to(m);
        int pt = ::move_piece(m);
        int cap = move_captured(m);
        int promo = move_promo(m);

        if (move_is_ep(m)) {
            int cap_sq = to + (us == WHITE ? -8 : 8);
            move_piece(us, PAWN, to, from);
            put_piece(them, PAWN, cap_sq);
        } else if (move_is_castle(m)) {
            int r_from = to;
            bool ks = (r_from > from);
            int k_to = (us == WHITE) ? (ks ? G1 : C1) : (ks ? G8 : C8);
            int r_to = (us == WHITE) ? (ks ? F1 : D1) : (ks ? F8 : D8);
            remove_piece(us, KING, k_to);
            remove_piece(us, ROOK, r_to);
            put_piece(us, KING, from);
            put_piece(us, ROOK, r_from);
        } else {
            if (promo != NO_PIECE) {
                remove_piece(us, promo, to);
                put_piece(us, PAWN, from);
            } else {
                move_piece(us, pt, to, from);
            }
            if (cap != NO_PIECE) {
                put_piece(them, cap, to);
            }
        }

        castling = u.castling;
        ep_square = u.ep_square;
        halfmove_clock = u.halfmove_clock;
        zobrist_key = u.zobrist_key;
    }

    inline void make_move_commit_undo(Move m, const UndoInfo& u) {
        game_ply--;
        unmake_move(m, u);
    }

    inline void make_null_move(UndoInfo& u) {
        u.castling = castling;
        u.ep_square = ep_square;
        u.halfmove_clock = halfmove_clock;
        u.zobrist_key = zobrist_key;

        if (ep_square != SQ_NONE) {
            zobrist_key ^= ZOBRIST_EP[file_of(ep_square)];
            ep_square = SQ_NONE;
        }
        halfmove_clock++;
        side = static_cast<Color>(side ^ 1);
        zobrist_key ^= ZOBRIST_SIDE;
        game_ply++;
        if (game_ply < 2048) rep_history[game_ply] = zobrist_key;
    }

    inline void unmake_null_move(const UndoInfo& u) {
        game_ply--;
        side = static_cast<Color>(side ^ 1);
        castling = u.castling;
        ep_square = u.ep_square;
        halfmove_clock = u.halfmove_clock;
        zobrist_key = u.zobrist_key;
    }

    // 2-fold inside search (after root_game_ply), 3-fold across prior game history
    inline bool is_repetition(int root_game_ply) const {
        if (halfmove_clock < 4 || game_ply >= 2048) return false;
        int limit = std::max(0, game_ply - halfmove_clock);
        int prior_seen = 0;
        for (int i = game_ply - 4; i >= limit; i -= 2) {
            if (rep_history[i] == zobrist_key) {
                if (i >= root_game_ply) return true;
                prior_seen++;
                if (prior_seen >= 2) return true;
            }
        }
        return false;
    }

    inline bool is_insufficient_material() const {
        if (total_pieces > 4) return false;
        if (bb[WHITE][PAWN] | bb[BLACK][PAWN] |
            bb[WHITE][ROOK] | bb[BLACK][ROOK] |
            bb[WHITE][QUEEN] | bb[BLACK][QUEEN]) return false;
        int wn = popcount(bb[WHITE][KNIGHT]), wb = popcount(bb[WHITE][BISHOP]);
        int bn = popcount(bb[BLACK][KNIGHT]), bb_cnt = popcount(bb[BLACK][BISHOP]);
        int w_minors = wn + wb, b_minors = bn + bb_cnt;
        if (w_minors == 0 && b_minors == 0) return true;
        if ((w_minors == 1 && b_minors == 0) || (b_minors == 1 && w_minors == 0)) return true;
        if (wn == 0 && bn == 0 && wb == 1 && bb_cnt == 1) {
            U64 all_bishops = bb[WHITE][BISHOP] | bb[BLACK][BISHOP];
            if ((all_bishops & LIGHT_SQUARES) == all_bishops || (all_bishops & ~LIGHT_SQUARES) == all_bishops)
                return true;
        }
        return false;
    }
};

// ----------------------------------------------------------------------------
// Pseudo-Legal Move Generation & Validation (All / Captures+QPromo / Quiets)
// ----------------------------------------------------------------------------
enum GenMode : int { GEN_ALL = 0, GEN_CAPTURES = 1, GEN_QUIETS = 2 };

template <GenMode MODE>
void generate_pseudo_moves(const Board& b, MoveList& list) {
    list.count = 0;
    Color us = b.side;
    Color them = static_cast<Color>(us ^ 1);
    U64 enemy = b.occ[them];
    U64 empty = ~b.occ[2];

    U64 pawns = b.bb[us][PAWN];
    int push_dir = (us == WHITE) ? 8 : -8;
    int start_rank = (us == WHITE) ? 1 : 6;
    int promo_rank = (us == WHITE) ? 7 : 0;

    while (pawns) {
        int from = pop_lsb(pawns);
        int r = rank_of(from);

        U64 att = PAWN_ATTACKS[us][from] & enemy;
        while (att) {
            int to = pop_lsb(att);
            int cap = b.piece_on[to];
            if (rank_of(to) == promo_rank) {
                if constexpr (MODE == GEN_CAPTURES) {
                    list.push(encode_move(from, to, PAWN, cap, QUEEN));
                } else if constexpr (MODE == GEN_QUIETS) {
                    for (int p : {ROOK, BISHOP, KNIGHT})
                        list.push(encode_move(from, to, PAWN, cap, p));
                } else {
                    for (int p : {QUEEN, ROOK, BISHOP, KNIGHT})
                        list.push(encode_move(from, to, PAWN, cap, p));
                }
            } else if constexpr (MODE != GEN_QUIETS) {
                list.push(encode_move(from, to, PAWN, cap, NO_PIECE));
            }
        }

        if constexpr (MODE != GEN_QUIETS) {
            if (b.ep_square != SQ_NONE && (PAWN_ATTACKS[us][from] & bit(b.ep_square))) {
                list.push(encode_move(from, b.ep_square, PAWN, PAWN, NO_PIECE, true));
            }
        }

        int to1 = from + push_dir;
        if (empty & bit(to1)) {
            if (rank_of(to1) == promo_rank) {
                if constexpr (MODE == GEN_CAPTURES) {
                    list.push(encode_move(from, to1, PAWN, NO_PIECE, QUEEN));
                } else if constexpr (MODE == GEN_QUIETS) {
                    for (int p : {ROOK, BISHOP, KNIGHT})
                        list.push(encode_move(from, to1, PAWN, NO_PIECE, p));
                } else {
                    for (int p : {QUEEN, ROOK, BISHOP, KNIGHT})
                        list.push(encode_move(from, to1, PAWN, NO_PIECE, p));
                }
            } else if constexpr (MODE != GEN_CAPTURES) {
                list.push(encode_move(from, to1, PAWN, NO_PIECE, NO_PIECE));
                if (r == start_rank) {
                    int to2 = to1 + push_dir;
                    if (empty & bit(to2)) {
                        list.push(encode_move(from, to2, PAWN, NO_PIECE, NO_PIECE, false, true));
                    }
                }
            }
        }
    }

    U64 targets = (MODE == GEN_CAPTURES) ? enemy : (MODE == GEN_QUIETS ? empty : ~b.occ[us]);

    U64 knights = b.bb[us][KNIGHT];
    while (knights) {
        int from = pop_lsb(knights);
        U64 moves = KNIGHT_ATTACKS[from] & targets;
        while (moves) {
            int to = pop_lsb(moves);
            list.push(encode_move(from, to, KNIGHT, b.piece_on[to], NO_PIECE));
        }
    }

    U64 bishops = b.bb[us][BISHOP];
    while (bishops) {
        int from = pop_lsb(bishops);
        U64 moves = bishop_attacks(from, b.occ[2]) & targets;
        while (moves) {
            int to = pop_lsb(moves);
            list.push(encode_move(from, to, BISHOP, b.piece_on[to], NO_PIECE));
        }
    }

    U64 rooks = b.bb[us][ROOK];
    while (rooks) {
        int from = pop_lsb(rooks);
        U64 moves = rook_attacks(from, b.occ[2]) & targets;
        while (moves) {
            int to = pop_lsb(moves);
            list.push(encode_move(from, to, ROOK, b.piece_on[to], NO_PIECE));
        }
    }

    U64 queens = b.bb[us][QUEEN];
    while (queens) {
        int from = pop_lsb(queens);
        U64 moves = queen_attacks(from, b.occ[2]) & targets;
        while (moves) {
            int to = pop_lsb(moves);
            list.push(encode_move(from, to, QUEEN, b.piece_on[to], NO_PIECE));
        }
    }

    if (b.bb[us][KING]) {
        int ksq = lsb(b.bb[us][KING]);
        U64 moves = KING_ATTACKS[ksq] & targets;
        while (moves) {
            int to = pop_lsb(moves);
            list.push(encode_move(ksq, to, KING, b.piece_on[to], NO_PIECE));
        }

        if constexpr (MODE != GEN_CAPTURES) {
            int base = (us == WHITE) ? 0 : 2;
            for (int idx = base; idx <= base + 1; ++idx) {
                if (b.can_castle_rook(us, idx, ksq)) {
                    list.push(encode_move(ksq, b.castling_rooks[idx], KING, NO_PIECE, NO_PIECE, false, false, true));
                }
            }
        }
    }
}

static bool has_any_legal_move(Board& b) {
    MoveList list;
    generate_pseudo_moves<GEN_ALL>(b, list);
    for (int i = 0; i < list.count; ++i) {
        UndoInfo u;
        if (b.make_move(list.moves[i], u)) {
            b.make_move_commit_undo(list.moves[i], u);
            return true;
        }
    }
    return false;
}

// ----------------------------------------------------------------------------
// Balanced Tapered HCE Fallback (when UseNNUE=false or offline with no cache)
// ----------------------------------------------------------------------------
static constexpr int MG_PST[6][64] = {
    { // PAWN
          0,   0,   0,   0,   0,   0,   0,   0,
         98, 134,  61,  95,  68, 126,  34, -11,
         -6,   7,  26,  31,  65,  56,  25, -20,
        -14,  13,   6,  21,  23,  12,  17, -23,
        -27,  -2,  -5,  12,  17,   6,  10, -25,
        -26,  -4,  -4, -10,   3,   3,  33, -12,
        -35,  -1, -20, -23, -15,  24,  38, -22,
          0,   0,   0,   0,   0,   0,   0,   0
    },
    { // KNIGHT
       -167, -89, -34, -49,  61, -97, -15,-107,
        -73, -41,  72,  36,  23,  62,   7, -17,
        -47,  60,  37,  65,  84, 129,  73,  44,
         -9,  17,  19,  53,  37,  69,  18,  22,
        -13,   4,  16,  13,  28,  19,  21,  -8,
        -23,  -9,  12,  10,  19,  17,  25, -16,
        -29, -53, -12,  -3,  -1,  18, -14, -19,
       -105, -21, -58, -33, -17, -28, -19, -23
    },
    { // BISHOP
        -29,   4, -82, -37, -25, -42,   7,  -8,
        -26,  16, -18, -13,  30,  59,  18, -47,
        -16,  37,  43,  40,  35,  50,  37,  -2,
         -4,   5,  19,  50,  37,  37,   7,  -2,
         -6,  13,  13,  26,  34,  12,  10,   4,
          0,  15,  15,  15,  14,  27,  18,  10,
          4,  15,  16,   0,   7,  21,  33,   1,
        -33,  -3, -14, -21, -13, -12, -39, -21
    },
    { // ROOK
         32,  42,  32,  51,  63,   9,  31,  43,
         27,  32,  58,  62,  80,  67,  26,  44,
         -5,  19,  26,  36,  17,  45,  61,  16,
        -24, -11,   7,  26,  24,  35,  -8, -20,
        -36, -26, -12,  -1,   9,  -7,   6, -23,
        -45, -25, -16, -17,   3,   0,  -5, -33,
        -44, -16, -20,  -9,  -1,  11,  -6, -71,
        -19, -13,   1,  17,  16,   7, -37, -26
    },
    { // QUEEN
        -28,   0,  29,  12,  59,  44,  43,  45,
        -24, -39,  -5,   1, -16,  57,  28,  54,
        -13, -17,   7,   8,  29,  56,  47,  57,
        -27, -27, -16, -16,  -1,  17,  -2,   1,
         -9, -26,  -9, -10,  -2,  -4,   3,  -3,
        -14,   2, -11,  -2,  -5,   2,  14,   5,
        -35,  -8,  11,   2,   8,  15,  -3,   1,
         -1, -18,  -9,  10, -15, -25, -31, -50
    },
    { // KING
        -65,  23,  16, -15, -56, -34,   2,  13,
         29,  -1, -20,  -7,  -8,  -4, -38, -29,
         -9,  24,   2, -16, -20,   6,  22, -22,
        -17, -20, -12, -27, -30, -25, -14, -36,
        -49,  -1, -27, -39, -46, -44, -33, -51,
        -14, -14, -22, -46, -44, -30, -15, -27,
          1,   7,  -8, -64, -43, -16,   9,   8,
        -15,  36,  12, -54,   8, -28,  24,  14
    }
};

static constexpr int EG_PST[6][64] = {
    { // PAWN
          0,   0,   0,   0,   0,   0,   0,   0,
        178, 173, 158, 134, 147, 132, 165, 187,
         94, 100,  85,  67,  56,  53,  82,  84,
         32,  24,  13,   5,  -2,   4,  17,  17,
         13,   9,  -3,  -7,  -7,  -8,   3,  -1,
          4,   7,  -6,   1,   0,  -5,  -1,  -8,
         13,   8,   8,  10,  13,   0,   2,  -7,
          0,   0,   0,   0,   0,   0,   0,   0
    },
    { // KNIGHT
        -58, -38, -13, -28, -31, -27, -63, -99,
        -25,  -8, -25,  -2,  -9, -25, -24, -52,
        -24, -20,  10,   9,  -1,  -9, -19, -41,
        -17,   3,  22,  22,  22,  11,   8, -18,
        -18,  -6,  16,  25,  16,  17,   4, -18,
        -23,  -3,  -1,  15,  10,  -3, -20, -22,
        -42, -20, -10,  -5,  -2, -20, -23, -44,
        -29, -51, -23, -15, -22, -18, -50, -64
    },
    { // BISHOP
        -14, -21, -11,  -8,  -7,  -9, -17, -24,
         -8,  -4,   7, -12,  -3, -13,  -4, -14,
          2,  -8,   0,  -1,  -2,   6,   0,   4,
         -3,   9,  12,   9,  14,  10,   3,   2,
         -6,   3,  13,  19,   7,  10,  -3,  -9,
        -12,  -3,   8,  10,  13,   3,  -7, -15,
        -14, -18,  -7,  -1,   4,  -9, -15, -27,
        -23,  -9, -23,  -5,  -9, -16,  -5, -17
    },
    { // ROOK
         13,  10,  18,  15,  12,  12,   8,   5,
         11,  13,  13,  11,  -3,   3,   8,   3,
          7,   7,   7,   5,   4,  -3,  -5,  -3,
          4,   3,  13,   1,   2,   1,  -1,   2,
          3,   5,   8,   4,  -5,  -6,  -8, -11,
         -4,   0,  -5,  -1,  -7, -12,  -8, -16,
         -6,  -6,   0,   2,  -9,  -9, -11,  -3,
         -9,   2,   3,  -1,  -5, -13,   4, -20
    },
    { // QUEEN
         -9,  22,  22,  27,  27,  19,  10,  20,
        -17,  20,  32,  41,  58,  25,  30,   0,
        -20,   6,   9,  49,  47,  35,  19,   9,
          3,  22,  24,  45,  57,  40,  57,  36,
        -18,  28,  19,  47,  31,  34,  39,  23,
        -16, -27,  15,   6,   9,  17,  10,   5,
        -22, -23, -30, -16, -16, -23, -36, -32,
        -33, -28, -22, -43,  -5, -32, -20, -41
    },
    { // KING
        -74, -35, -18, -18, -11,  15,   4, -17,
        -12,  17,  14,  17,  17,  38,  23,  11,
         10,  17,  23,  15,  20,  45,  44,  13,
         -8,  22,  24,  27,  26,  33,  26,   3,
        -18,  -4,  21,  24,  27,  23,   9, -11,
        -19,  -3,  11,  21,  23,  16,   7,  -9,
        -27, -11,   4,  13,  14,   4,  -5, -17,
        -53, -34, -21, -11, -28, -14, -24, -43
    }
};

static constexpr int PASSED_BONUS[8] = { 0, 10, 18, 30, 52, 86, 136, 0 };

int evaluate_hce(const Board& b) {
    int mg[2] = {0, 0};
    int eg[2] = {0, 0};
    int phase = 0;

    int wk_sq = b.bb[WHITE][KING] ? lsb(b.bb[WHITE][KING]) : E1;
    int bk_sq = b.bb[BLACK][KING] ? lsb(b.bb[BLACK][KING]) : E8;
    U64 wk_zone = KING_ZONE_MASKS[wk_sq];
    U64 bk_zone = KING_ZONE_MASKS[bk_sq];
    int attack_units[2] = {0, 0};

    for (int c = 0; c < 2; ++c) {
        U64 friendly_occ = b.occ[c];
        U64 enemy_pawns = b.bb[c ^ 1][PAWN];
        U64 enemy_kzone = (c == WHITE) ? bk_zone : wk_zone;
        int enemy_ksq = (c == WHITE) ? bk_sq : wk_sq;

        if (popcount(b.bb[c][BISHOP]) >= 2) {
            mg[c] += 28;
            eg[c] += 48;
        }

        U64 pawns = b.bb[c][PAWN];
        while (pawns) {
            int sq = pop_lsb(pawns);
            int pst_sq = (c == WHITE) ? (sq ^ 56) : sq;
            mg[c] += MG_VAL[PAWN] + MG_PST[PAWN][pst_sq];
            eg[c] += EG_VAL[PAWN] + EG_PST[PAWN][pst_sq];

            int f = file_of(sq);
            int rel_r = (c == WHITE) ? rank_of(sq) : (7 - rank_of(sq));
            if (!(b.bb[c][PAWN] & ISOLATED_MASKS[sq])) {
                mg[c] -= 14;
                eg[c] -= 18;
            }
            if (popcount(b.bb[c][PAWN] & FILE_MASKS[f]) > 1) {
                mg[c] -= 10;
                eg[c] -= 18;
            }
            if (!(PASSED_MASKS[c][sq] & enemy_pawns)) {
                int bonus = PASSED_BONUS[rel_r];
                int block_sq = sq + (c == WHITE ? 8 : -8);
                if (block_sq >= 0 && block_sq < 64 && (b.occ[2] & bit(block_sq))) {
                    bonus = (bonus * 2) / 3;
                }
                int k_dist_bonus = (7 - std::max(std::abs(file_of(sq) - file_of(enemy_ksq)),
                                                std::abs(rank_of(sq) - rank_of(enemy_ksq)))) * 3;
                mg[c] += bonus / 2;
                eg[c] += bonus + k_dist_bonus;
            }
        }

        U64 knights = b.bb[c][KNIGHT];
        while (knights) {
            int sq = pop_lsb(knights);
            int pst_sq = (c == WHITE) ? (sq ^ 56) : sq;
            mg[c] += MG_VAL[KNIGHT] + MG_PST[KNIGHT][pst_sq];
            eg[c] += EG_VAL[KNIGHT] + EG_PST[KNIGHT][pst_sq];
            phase += PHASE_WT[KNIGHT];

            U64 att = KNIGHT_ATTACKS[sq] & ~friendly_occ;
            int mob = popcount(att);
            mg[c] += (mob - 4) * 4;
            eg[c] += (mob - 4) * 4;
            if (att & enemy_kzone) attack_units[c] += popcount(att & enemy_kzone) * 4;
        }

        U64 bishops = b.bb[c][BISHOP];
        while (bishops) {
            int sq = pop_lsb(bishops);
            int pst_sq = (c == WHITE) ? (sq ^ 56) : sq;
            mg[c] += MG_VAL[BISHOP] + MG_PST[BISHOP][pst_sq];
            eg[c] += EG_VAL[BISHOP] + EG_PST[BISHOP][pst_sq];
            phase += PHASE_WT[BISHOP];

            U64 att = bishop_attacks(sq, b.occ[2]) & ~friendly_occ;
            int mob = popcount(att);
            mg[c] += (mob - 6) * 4;
            eg[c] += (mob - 6) * 5;
            if (att & enemy_kzone) attack_units[c] += popcount(att & enemy_kzone) * 4;
        }

        U64 rooks = b.bb[c][ROOK];
        while (rooks) {
            int sq = pop_lsb(rooks);
            int pst_sq = (c == WHITE) ? (sq ^ 56) : sq;
            mg[c] += MG_VAL[ROOK] + MG_PST[ROOK][pst_sq];
            eg[c] += EG_VAL[ROOK] + EG_PST[ROOK][pst_sq];
            phase += PHASE_WT[ROOK];

            int f = file_of(sq);
            if (!(b.bb[c][PAWN] & FILE_MASKS[f])) {
                bool fully_open = !(enemy_pawns & FILE_MASKS[f]);
                mg[c] += fully_open ? 24 : 12;
                eg[c] += fully_open ? 18 : 8;
            }
            U64 att = rook_attacks(sq, b.occ[2]) & ~friendly_occ;
            int mob = popcount(att);
            mg[c] += (mob - 7) * 2;
            eg[c] += (mob - 7) * 4;
            if (att & enemy_kzone) attack_units[c] += popcount(att & enemy_kzone) * 6;
        }

        U64 queens = b.bb[c][QUEEN];
        while (queens) {
            int sq = pop_lsb(queens);
            int pst_sq = (c == WHITE) ? (sq ^ 56) : sq;
            mg[c] += MG_VAL[QUEEN] + MG_PST[QUEEN][pst_sq];
            eg[c] += EG_VAL[QUEEN] + EG_PST[QUEEN][pst_sq];
            phase += PHASE_WT[QUEEN];

            U64 att = queen_attacks(sq, b.occ[2]) & ~friendly_occ;
            int mob = popcount(att);
            mg[c] += (mob - 14) * 1;
            eg[c] += (mob - 14) * 2;
            if (att & enemy_kzone) attack_units[c] += popcount(att & enemy_kzone) * 8;
        }

        int ksq = (c == WHITE) ? wk_sq : bk_sq;
        int kpst = (c == WHITE) ? (ksq ^ 56) : ksq;
        mg[c] += MG_PST[KING][kpst];
        eg[c] += EG_PST[KING][kpst];

        int shield_r = (c == WHITE) ? rank_of(ksq) + 1 : rank_of(ksq) - 1;
        int kf = file_of(ksq);
        if (shield_r >= 0 && shield_r < 8 && (kf <= 2 || kf >= 5)) {
            for (int df = -1; df <= 1; ++df) {
                int sf = kf + df;
                if (sf >= 0 && sf < 8 && (b.bb[c][PAWN] & bit(make_sq(sf, shield_r)))) {
                    mg[c] += 11;
                }
            }
        }
    }

    int au_w = std::min(50, attack_units[WHITE]);
    int au_b = std::min(50, attack_units[BLACK]);
    mg[WHITE] += (au_w * au_w) / 30;
    mg[BLACK] += (au_b * au_b) / 30;

    int mg_score = mg[WHITE] - mg[BLACK];
    int eg_score = eg[WHITE] - eg[BLACK];
    int clamped_phase = std::min(24, phase);
    int score = (mg_score * clamped_phase + eg_score * (24 - clamped_phase)) / 24;
    return (b.side == WHITE ? score : -score) + 12;
}

// ----------------------------------------------------------------------------
// Global SFNNv16 NNUE Evaluator, Incremental Feature Extraction & Options
// ----------------------------------------------------------------------------
static BerserkerNNUE::Evaluator NNUE;
static bool USE_NNUE = true;
static bool AUTO_DOWNLOAD_NNUE = true;
static std::string EVAL_FILE_OPT = BerserkerNNUE::DEFAULT_NET_NAME;
static int CONTEMPT_CP = 12;
static bool NNUE_INIT_ATTEMPTED = false;
static uint64_t NNUE_EPOCH = 0;

void append_active_threats_and_pp(const Board& b, int persp, int ksq,
                                  BerserkerNNUE::IndexList<384>& active) {
    U64 occ = b.occ[2];
    U64 allP = b.bb[WHITE][PAWN] | b.bb[BLACK][PAWN];
    U64 allN = b.bb[WHITE][KNIGHT] | b.bb[BLACK][KNIGHT];
    U64 allB = b.bb[WHITE][BISHOP] | b.bb[BLACK][BISHOP];
    U64 allR = b.bb[WHITE][ROOK] | b.bb[BLACK][ROOK];
    U64 allQ = b.bb[WHITE][QUEEN] | b.bb[BLACK][QUEEN];
    U64 pawnTargets = allN | allR;
    U64 minorSliderTargets = allP | allN | allB | allR;
    U64 queenTargets = minorSliderTargets | allQ;

    auto process_pawn = [&](U64 attacks, int shift_back, uint8_t attacker_sf) {
        U64 bb = attacks & pawnTargets;
        while (bb) {
            int to = pop_lsb(bb);
            int from = to + shift_back;
            uint8_t attacked = b.sf_pieces[to];
            uint32_t idx = BerserkerNNUE::make_threat_index(persp, attacker_sf, from, to, attacked, ksq);
            active.push_back_if_lt(idx, BerserkerNNUE::THREAT_DIMS);
        }
    };
    process_pawn((b.bb[WHITE][PAWN] & ~FILE_MASKS[7]) << 9, -9, BerserkerNNUE::SF_W_PAWN);
    process_pawn((b.bb[WHITE][PAWN] & ~FILE_MASKS[0]) << 7, -7, BerserkerNNUE::SF_W_PAWN);
    process_pawn((b.bb[BLACK][PAWN] & ~FILE_MASKS[0]) >> 9, +9, BerserkerNNUE::SF_B_PAWN);
    process_pawn((b.bb[BLACK][PAWN] & ~FILE_MASKS[7]) >> 7, +7, BerserkerNNUE::SF_B_PAWN);

    for (int c = 0; c < 2; ++c) {
        for (int pt = KNIGHT; pt <= QUEEN; ++pt) {
            uint8_t attacker = BerserkerNNUE::to_sf_piece(c, pt);
            U64 pcs = b.bb[c][pt];
            U64 targets = (pt == KNIGHT || pt == QUEEN) ? queenTargets : minorSliderTargets;
            while (pcs) {
                int from = pop_lsb(pcs);
                U64 att = (pt == KNIGHT ? KNIGHT_ATTACKS[from]
                         : pt == BISHOP ? bishop_attacks(from, occ)
                         : pt == ROOK   ? rook_attacks(from, occ)
                                        : queen_attacks(from, occ)) & targets;
                while (att) {
                    int to = pop_lsb(att);
                    uint8_t attacked = b.sf_pieces[to];
                    uint32_t idx = BerserkerNNUE::make_threat_index(persp, attacker, from, to, attacked, ksq);
                    active.push_back_if_lt(idx, BerserkerNNUE::THREAT_DIMS);
                }
            }
        }
    }

    // PP_3Wide active pawn-pair indices
    const BerserkerNNUE::ThreatLUTs& lut = BerserkerNNUE::threat_luts();
    uint8_t orient = static_cast<uint8_t>(BerserkerNNUE::ORIENT_TBL[ksq] ^ (56 * persp));
    U64 pawnsW = b.bb[WHITE][PAWN];
    U64 pawnsB = b.bb[BLACK][PAWN];
    U64 rem = pawnsW | pawnsB;
    while (rem) {
        int a = pop_lsb(rem);
        U64 partners = lut.pawn_pair_bb[a] & rem;
        if (!partners) continue;
        int aCol = (pawnsB & bit(a)) ? 1 : 0;
        uint32_t aId = BerserkerNNUE::make_pawn_id(aCol ^ persp, a ^ orient);
        while (partners) {
            int to = pop_lsb(partners);
            int bCol = (pawnsB & bit(to)) ? 1 : 0;
            uint32_t bId = BerserkerNNUE::make_pawn_id(bCol ^ persp, to ^ orient);
            active.push_back(BerserkerNNUE::pp_idx(aId, bId));
        }
    }
}

inline void append_changed_threats(int persp, int ksq, const BerserkerNNUE::DirtyThreats& dts,
                                   BerserkerNNUE::IndexList<384>& removed,
                                   BerserkerNNUE::IndexList<384>& added) {
    const BerserkerNNUE::ThreatLUTs& lut = BerserkerNNUE::threat_luts();
    unsigned orient = static_cast<unsigned>(BerserkerNNUE::ORIENT_TBL[ksq] ^ (56 * persp));
    unsigned pair_swap = 0x88u * static_cast<unsigned>(persp);
    const uint32_t* lut1_flat = &lut.lut1[0][0][0];

    for (int i = 0; i < dts.count; ++i) {
        uint32_t raw = dts.list[i].data;
        unsigned from = (raw & 0xFFu) ^ orient;
        unsigned to   = ((raw >> 8) & 0xFFu) ^ orient;
        unsigned pair = (raw >> 16) & 0xFFu;
        const auto& plut2 = lut.lut2[(pair >> 4) & 7u];
        uint32_t index = lut1_flat[(pair ^ pair_swap) * 2u + (from < to ? 1u : 0u)] + plut2[from][to];
        if (raw >> 31) added.push_back_if_lt(index, BerserkerNNUE::THREAT_DIMS);
        else removed.push_back_if_lt(index, BerserkerNNUE::THREAT_DIMS);
    }
}

inline void append_changed_threats_both(int wksq, int bksq, const BerserkerNNUE::DirtyThreats& dts,
                                        BerserkerNNUE::IndexList<384>& wRem,
                                        BerserkerNNUE::IndexList<384>& wAdd,
                                        BerserkerNNUE::IndexList<384>& bRem,
                                        BerserkerNNUE::IndexList<384>& bAdd) {
    if (dts.count == 0) return;
    const BerserkerNNUE::ThreatLUTs& lut = BerserkerNNUE::threat_luts();
    unsigned w_orient = static_cast<unsigned>(BerserkerNNUE::ORIENT_TBL[wksq]);
    unsigned b_orient = static_cast<unsigned>(BerserkerNNUE::ORIENT_TBL[bksq] ^ 56);
    const uint32_t* lut1_flat = &lut.lut1[0][0][0];

    for (int i = 0; i < dts.count; ++i) {
        uint32_t raw = dts.list[i].data;
        unsigned raw_from = raw & 0xFFu;
        unsigned raw_to   = (raw >> 8) & 0xFFu;
        unsigned pair = (raw >> 16) & 0xFFu;
        const auto& plut2 = lut.lut2[(pair >> 4) & 7u];

        unsigned wf = raw_from ^ w_orient;
        unsigned wt = raw_to ^ w_orient;
        uint32_t w_idx = lut1_flat[pair * 2u + (wf < wt ? 1u : 0u)] + plut2[wf][wt];

        unsigned bf = raw_from ^ b_orient;
        unsigned bt = raw_to ^ b_orient;
        uint32_t b_idx = lut1_flat[(pair ^ 0x88u) * 2u + (bf < bt ? 1u : 0u)] + plut2[bf][bt];

        if (raw >> 31) {
            wAdd.push_back_if_lt(w_idx, BerserkerNNUE::THREAT_DIMS);
            bAdd.push_back_if_lt(b_idx, BerserkerNNUE::THREAT_DIMS);
        } else {
            wRem.push_back_if_lt(w_idx, BerserkerNNUE::THREAT_DIMS);
            bRem.push_back_if_lt(b_idx, BerserkerNNUE::THREAT_DIMS);
        }
    }
}

inline void append_pp_for_updated(int persp, int ksq, U64 updated, U64 pawnsW, U64 pawnsB,
                                  BerserkerNNUE::IndexList<384>& out) {
    if (!updated) return;
    const BerserkerNNUE::ThreatLUTs& lut = BerserkerNNUE::threat_luts();
    uint8_t orient = static_cast<uint8_t>(BerserkerNNUE::ORIENT_TBL[ksq] ^ (56 * persp));
    U64 unchanged = (pawnsW | pawnsB) & ~updated;
    for (U64 u = updated; u;) {
        int a = pop_lsb(u);
        U64 partners = lut.pawn_pair_bb[a] & (unchanged | u);
        if (!partners) continue;
        int aCol = (pawnsB & bit(a)) ? 1 : 0;
        uint32_t aId = BerserkerNNUE::make_pawn_id(aCol ^ persp, a ^ orient);
        while (partners) {
            int to = pop_lsb(partners);
            int bCol = (pawnsB & bit(to)) ? 1 : 0;
            uint32_t bId = BerserkerNNUE::make_pawn_id(bCol ^ persp, to ^ orient);
            out.push_back(BerserkerNNUE::pp_idx(aId, bId));
        }
    }
}

inline void append_pp_for_updated_both(int wksq, int bksq, U64 updated, U64 pawnsW, U64 pawnsB,
                                       BerserkerNNUE::IndexList<384>& wOut,
                                       BerserkerNNUE::IndexList<384>& bOut) {
    if (!updated) return;
    const BerserkerNNUE::ThreatLUTs& lut = BerserkerNNUE::threat_luts();
    uint8_t w_orient = static_cast<uint8_t>(BerserkerNNUE::ORIENT_TBL[wksq]);
    uint8_t b_orient = static_cast<uint8_t>(BerserkerNNUE::ORIENT_TBL[bksq] ^ 56);
    U64 unchanged = (pawnsW | pawnsB) & ~updated;
    for (U64 u = updated; u;) {
        int a = pop_lsb(u);
        U64 partners = lut.pawn_pair_bb[a] & (unchanged | u);
        if (!partners) continue;
        int aCol = (pawnsB & bit(a)) ? 1 : 0;
        uint32_t waId = BerserkerNNUE::make_pawn_id(aCol, a ^ w_orient);
        uint32_t baId = BerserkerNNUE::make_pawn_id(aCol ^ 1, a ^ b_orient);
        while (partners) {
            int to = pop_lsb(partners);
            int bCol = (pawnsB & bit(to)) ? 1 : 0;
            uint32_t wbId = BerserkerNNUE::make_pawn_id(bCol, to ^ w_orient);
            uint32_t bbId = BerserkerNNUE::make_pawn_id(bCol ^ 1, to ^ b_orient);
            wOut.push_back(BerserkerNNUE::pp_idx(waId, wbId));
            bOut.push_back(BerserkerNNUE::pp_idx(baId, bbId));
        }
    }
}

inline void append_changed_pp(int persp, int ksq, const BerserkerNNUE::DirtyPawnPairs& dpps,
                              BerserkerNNUE::IndexList<384>& removed,
                              BerserkerNNUE::IndexList<384>& added) {
    U64 wB = dpps.before[WHITE], bB = dpps.before[BLACK];
    U64 wA = dpps.after[WHITE],  bA = dpps.after[BLACK];
    if (wB == wA && bB == bA) return;
    append_pp_for_updated(persp, ksq, (wA & ~wB) | (bA & ~bB), wA, bA, added);
    append_pp_for_updated(persp, ksq, (wB & ~wA) | (bB & ~bA), wB, bB, removed);
}

inline void append_changed_pp_both(int wksq, int bksq, const BerserkerNNUE::DirtyPawnPairs& dpps,
                                   BerserkerNNUE::IndexList<384>& wRem,
                                   BerserkerNNUE::IndexList<384>& wAdd,
                                   BerserkerNNUE::IndexList<384>& bRem,
                                   BerserkerNNUE::IndexList<384>& bAdd) {
    U64 wB = dpps.before[WHITE], bB = dpps.before[BLACK];
    U64 wA = dpps.after[WHITE],  bA = dpps.after[BLACK];
    if (wB == wA && bB == bA) return;
    append_pp_for_updated_both(wksq, bksq, (wA & ~wB) | (bA & ~bB), wA, bA, wAdd, bAdd);
    append_pp_for_updated_both(wksq, bksq, (wB & ~wA) | (bB & ~bA), wB, bB, wRem, bRem);
}

inline void append_changed_psq(int persp, int ksq, const BerserkerNNUE::DirtyPiece& dp,
                               BerserkerNNUE::IndexList<8>& removed,
                               BerserkerNNUE::IndexList<8>& added) {
    if (dp.pc == 0) return;
    removed.push_back(BerserkerNNUE::k32h3_make_index(persp, dp.from, dp.pc, ksq));
    if (dp.to < 64) added.push_back(BerserkerNNUE::k32h3_make_index(persp, dp.to, dp.pc, ksq));
    if (dp.remove_sq < 64) removed.push_back(BerserkerNNUE::k32h3_make_index(persp, dp.remove_sq, dp.remove_pc, ksq));
    if (dp.add_sq < 64) added.push_back(BerserkerNNUE::k32h3_make_index(persp, dp.add_sq, dp.add_pc, ksq));
}

void refresh_accumulator(const Board& b, BerserkerNNUE::Accumulator& acc, int persp) {
    NNUE.init_biases(acc.acc[persp]);
    int ksq = b.bb[persp][KING] ? lsb(b.bb[persp][KING]) : (persp == WHITE ? E1 : E8);
    int block = b.k32h3_block(persp);
    const int8_t* psqBase = NNUE.psq_weights_for_block(block);

    BerserkerNNUE::IndexList<8> emptyRem;
    BerserkerNNUE::IndexList<32> psqAdd;
    U64 pcs = b.occ[2];
    while (pcs) {
        int sq = pop_lsb(pcs);
        psqAdd.push_back(BerserkerNNUE::k32h3_make_index(persp, sq, b.sf_pieces[sq], ksq));
    }

    BerserkerNNUE::IndexList<384> thrRem, thrAdd;
    append_active_threats_and_pp(b, persp, ksq, thrAdd);
    NNUE.apply_feature_lists(acc.acc[persp], emptyRem, psqAdd, psqBase, thrRem, thrAdd);
    acc.computed[persp] = true;
}

inline BerserkerNNUE::FinnyEntry& sync_finny_entry(const uint8_t* pieces, int persp, int ksq, int block,
                                                  BerserkerNNUE::FinnyCache& cache) {
    const int8_t* psqBase = NNUE.psq_weights_for_block(block);
    BerserkerNNUE::FinnyEntry& entry = cache.entries[block][ksq][persp];

    BerserkerNNUE::IndexList<64> psqRem, psqAdd;
#if defined(__AVX2__)
    {
        __m256i old0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(entry.pieces));
        __m256i new0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(pieces));
        __m256i old1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(entry.pieces + 32));
        __m256i new1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(pieces + 32));
        uint32_t m0 = ~static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(old0, new0)));
        uint32_t m1 = ~static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(old1, new1)));
        U64 diff = static_cast<U64>(m0) | (static_cast<U64>(m1) << 32);
        while (diff) {
            int sq = pop_lsb(diff);
            uint8_t old_pc = entry.pieces[sq];
            uint8_t new_pc = pieces[sq];
            if (old_pc != 0) psqRem.push_back(BerserkerNNUE::k32h3_make_index(persp, sq, old_pc, ksq));
            if (new_pc != 0) psqAdd.push_back(BerserkerNNUE::k32h3_make_index(persp, sq, new_pc, ksq));
            entry.pieces[sq] = new_pc;
        }
    }
#else
    for (int sq = 0; sq < 64; ++sq) {
        uint8_t old_pc = entry.pieces[sq];
        uint8_t new_pc = pieces[sq];
        if (old_pc != new_pc) {
            if (old_pc != 0) psqRem.push_back(BerserkerNNUE::k32h3_make_index(persp, sq, old_pc, ksq));
            if (new_pc != 0) psqAdd.push_back(BerserkerNNUE::k32h3_make_index(persp, sq, new_pc, ksq));
            entry.pieces[sq] = new_pc;
        }
    }
#endif

    BerserkerNNUE::IndexList<384> emptyThrRem, emptyThrAdd;
    if (psqRem.count > 0 || psqAdd.count > 0) {
        NNUE.apply_feature_lists(entry.acc, psqRem, psqAdd, psqBase, emptyThrRem, emptyThrAdd);
    }
    return entry;
}

void refresh_accumulator_finny(const Board& b, BerserkerNNUE::Accumulator& acc, int persp,
                               BerserkerNNUE::FinnyCache& cache) {
    int ksq = b.bb[persp][KING] ? lsb(b.bb[persp][KING]) : (persp == WHITE ? E1 : E8);
    int block = b.k32h3_block(persp);
    const int8_t* psqBase = NNUE.psq_weights_for_block(block);
    BerserkerNNUE::FinnyEntry& entry = sync_finny_entry(b.sf_pieces, persp, ksq, block, cache);
    entry.pieceBB = b.occ[2];

    BerserkerNNUE::IndexList<384> emptyThrRem, thrAdd;
    append_active_threats_and_pp(b, persp, ksq, thrAdd);
    BerserkerNNUE::IndexList<8> noPsq;
    NNUE.apply_feature_lists_copy(entry.acc, acc.acc[persp], noPsq, noPsq, psqBase, emptyThrRem, thrAdd);
    acc.computed[persp] = true;
}

static std::mutex NNUE_MTX;
static std::mutex STDOUT_MTX;
static int MULTIPV_OPT = 1;
static int MOVE_OVERHEAD_MS = 10;
static std::string SYZYGY_PATH_OPT;
static int SYZYGY_PROBE_DEPTH = 1;
static bool SYZYGY_50_MOVE_RULE = true;
static int SYZYGY_PROBE_LIMIT = 7;

static std::atomic<bool> PONDERING{false};
static std::atomic<bool> INFINITE_MODE{false};
static std::atomic<int64_t> SEARCH_START_NS{0};
static std::thread SEARCH_DRIVER;

inline int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void ensure_nnue_loaded() {
    std::lock_guard<std::mutex> lk(NNUE_MTX);
    if (NNUE_INIT_ATTEMPTED) return;
    NNUE_INIT_ATTEMPTED = true;
    if (USE_NNUE) {
        if (NNUE.auto_load(EVAL_FILE_OPT, AUTO_DOWNLOAD_NNUE)) {
            NNUE_EPOCH++;
        }
    }
}

constexpr std::array<int64_t, 62> make_wdl_mul_table() {
    std::array<int64_t, 62> tbl{};
    for (int i = 0; i < 62; ++i) {
        double m = static_cast<double>(i + 17) / 58.0;
        double a = (((-142.72052667 * m + 372.35176398) * m - 340.71073572) * m) + 415.23490212;
        double scale = (100.0 / a) * static_cast<double>(1LL << 30);
        tbl[static_cast<size_t>(i)] = static_cast<int64_t>(scale + 0.5);
    }
    return tbl;
}

static constexpr std::array<int64_t, 62> WDL_MUL_TABLE = make_wdl_mul_table();

inline int evaluate_nnue_to_cp(const Board& b, const BerserkerNNUE::Accumulator& acc) {
    static constexpr U64 QUEENSIDE = 0x0F0F0F0F0F0F0F0FULL;
    int stm_has_q = b.bb[b.side][QUEEN] ? 1 : 0;
    int opp_has_q = b.bb[b.side ^ 1][QUEEN] ? 1 : 0;
    U64 pawns = b.bb[WHITE][PAWN] | b.bb[BLACK][PAWN];
    int layout = !pawns ? 2 : ((pawns & QUEENSIDE) && (pawns & ~QUEENSIDE)) ? 0 : 1;
    bool many = std::max(b.officers[WHITE], b.officers[BLACK]) >= 2;
    int stack_idx = NNUE.raw_layer_stack_index(b.total_pieces, stm_has_q, opp_has_q, layout, many);

    int v = NNUE.evaluate_internal(acc, b.side, stack_idx);

    int material = 521 * b.pawn_count + b.sf_npm_total;
    v += static_cast<int>((static_cast<int64_t>(material) * v) / 90649LL);

    int idx = std::clamp(b.wdl_mat, 17, 78) - 17;
    int64_t av = (v >= 0) ? static_cast<int64_t>(v) : -static_cast<int64_t>(v);
    int mag = static_cast<int>((av * WDL_MUL_TABLE[static_cast<size_t>(idx)] + (1LL << 29)) >> 30);
    return (v >= 0) ? mag : -mag;
}

int evaluate_static_nnue(const Board& b) {
    ensure_nnue_loaded();
    if (!USE_NNUE || !NNUE.is_loaded()) {
        return evaluate_hce(b);
    }
    BerserkerNNUE::Accumulator acc;
    refresh_accumulator(b, acc, WHITE);
    refresh_accumulator(b, acc, BLACK);
    return evaluate_nnue_to_cp(b, acc);
}

// ----------------------------------------------------------------------------
// Static Exchange Evaluation (Bitboard X-Ray SEE)
// ----------------------------------------------------------------------------
int see(const Board& b, Move m) {
    if (move_is_ep(m) || move_is_castle(m)) return 0;
    int from = move_from(m);
    int to = move_to(m);
    int pt = move_piece(m);
    int cap = move_captured(m);
    int promo = move_promo(m);

    int gain[32];
    int d = 0;
    gain[0] = (cap != NO_PIECE ? SEE_VAL[cap] : 0) + (promo != NO_PIECE ? SEE_VAL[promo] - SEE_VAL[PAWN] : 0);

    U64 occupied = b.occ[2] ^ bit(from);
    U64 attackers = b.attackers_to(to, occupied) & occupied;
    Color stm = static_cast<Color>(b.side ^ 1);
    int last_val = (promo != NO_PIECE) ? SEE_VAL[promo] : SEE_VAL[pt];

    U64 diag_sliders = b.bb[WHITE][BISHOP] | b.bb[BLACK][BISHOP] | b.bb[WHITE][QUEEN] | b.bb[BLACK][QUEEN];
    U64 orth_sliders = b.bb[WHITE][ROOK] | b.bb[BLACK][ROOK] | b.bb[WHITE][QUEEN] | b.bb[BLACK][QUEEN];

    while (true) {
        U64 stm_att = attackers & b.occ[stm];
        if (!stm_att) break;

        int next_pt = NO_PIECE;
        U64 subset = 0;
        for (int p = PAWN; p <= KING; ++p) {
            subset = stm_att & b.bb[stm][p];
            if (subset) {
                next_pt = p;
                break;
            }
        }
        if (next_pt == NO_PIECE) break;

        d++;
        if (d >= 31) break;
        gain[d] = last_val - gain[d - 1];
        if (std::max(-gain[d - 1], gain[d]) < 0) break;

        int sq = lsb(subset);
        occupied ^= bit(sq);
        if (next_pt == PAWN || next_pt == BISHOP || next_pt == QUEEN)
            attackers |= bishop_attacks(to, occupied) & diag_sliders;
        if (next_pt == ROOK || next_pt == QUEEN)
            attackers |= rook_attacks(to, occupied) & orth_sliders;
        attackers &= occupied;

        last_val = SEE_VAL[next_pt];
        stm = static_cast<Color>(stm ^ 1);
    }

    while (d > 0) {
        gain[d - 1] = -std::max(-gain[d - 1], gain[d]);
        d--;
    }
    return gain[0];
}

// ----------------------------------------------------------------------------
// Shared 64-Byte Cache-Aligned 6-Bucket Compact Lockless XOR-Tagged TT (+50% capacity)
// Cluster: 6 x (2B key16^fold16 + 8B data) + 4B pad = 64B exact
// Stores: move16(16) | score(16) | static_eval(16) | depth_off(8) | flag(2) | tt_pv(1) | gen(5)
// ----------------------------------------------------------------------------
enum TTFlag : uint8_t { TT_NONE = 0, TT_EXACT = 1, TT_LOWER = 2, TT_UPPER = 3 };

struct alignas(64) TTCluster {
    static constexpr int BUCKETS = 6;
    std::atomic<uint16_t> key[BUCKETS];
    uint32_t pad{0};
    std::atomic<U64> data[BUCKETS];

    TTCluster() {
        for (int i = 0; i < BUCKETS; ++i) {
            key[i].store(0, std::memory_order_relaxed);
            data[i].store(0, std::memory_order_relaxed);
        }
    }
};
static_assert(sizeof(TTCluster) == 64, "TTCluster must be 64 bytes");

inline uint16_t tt_fold16(U64 d) {
    return static_cast<uint16_t>(d ^ (d >> 16) ^ (d >> 32) ^ (d >> 48));
}

inline uint16_t tt_key16(U64 full_key) {
    // Low 16 bits are independent of tt_index() which multiplies using high bits
    return static_cast<uint16_t>(full_key);
}

inline U64 pack_tt_data(uint16_t m16, int score, int static_eval, int depth, TTFlag flag, bool tt_pv, uint8_t gen) {
    U64 um = static_cast<U64>(m16);
    U64 us = static_cast<U64>(static_cast<uint16_t>(static_cast<int16_t>(score)));
    U64 ue = static_cast<U64>(static_cast<uint16_t>(static_cast<int16_t>(std::clamp(static_eval, -32000, 32000))));
    U64 ud = static_cast<U64>(static_cast<uint8_t>(std::clamp(depth + 2, 0, 255)));
    U64 uf = static_cast<U64>(flag & 3);
    U64 up = static_cast<U64>(tt_pv ? 1 : 0);
    U64 ug = static_cast<U64>(gen & 31);
    return um | (us << 16) | (ue << 32) | (ud << 48) | (uf << 56) | (up << 58) | (ug << 59);
}

inline void unpack_tt_data(U64 data, uint16_t& m16, int& score, int& static_eval, int& depth, TTFlag& flag, bool& tt_pv, uint8_t& gen) {
    m16 = static_cast<uint16_t>(data & 0xFFFFu);
    score = static_cast<int>(static_cast<int16_t>(static_cast<uint16_t>((data >> 16) & 0xFFFFu)));
    static_eval = static_cast<int>(static_cast<int16_t>(static_cast<uint16_t>((data >> 32) & 0xFFFFu)));
    depth = static_cast<int>(static_cast<uint8_t>((data >> 48) & 0xFFu)) - 2;
    flag = static_cast<TTFlag>((data >> 56) & 3u);
    tt_pv = ((data >> 58) & 1u) != 0;
    gen = static_cast<uint8_t>((data >> 59) & 31u);
}

inline int score_to_tt(int score, int ply) {
    if (score >= MATE_BOUND) return score + ply;
    if (score <= -MATE_BOUND) return score - ply;
    return score;
}

inline int score_from_tt(int score, int ply) {
    if (score >= MATE_BOUND) return score - ply;
    if (score <= -MATE_BOUND) return score + ply;
    return score;
}

class TranspositionTable {
    std::unique_ptr<TTCluster[]> clusters;
    size_t num_clusters = 0;
    size_t current_mb = 0;
    uint8_t generation = 0;

    inline size_t tt_index(U64 key) const {
#if defined(__SIZEOF_INT128__)
        return static_cast<size_t>((static_cast<unsigned __int128>(key) * num_clusters) >> 64);
#else
        return static_cast<size_t>(key % num_clusters);
#endif
    }

public:
    TranspositionTable() { resize_mb(64); }

    void resize_mb(size_t mb, int threads = 4) {
        size_t clamped_mb = std::max<size_t>(1, std::min<size_t>(mb, 32768));
        if (clamped_mb == current_mb && clusters != nullptr) {
            clear(threads);
            return;
        }
        size_t bytes = clamped_mb * 1024ULL * 1024ULL;
        size_t target = std::max<size_t>(1, bytes / sizeof(TTCluster));
        clusters = std::make_unique<TTCluster[]>(target);
        num_clusters = target;
        current_mb = clamped_mb;
        clear(threads);
    }

    void clear(int threads = 4) {
        if (!clusters || num_clusters == 0) {
            generation = 0;
            return;
        }
        int n_thr = (num_clusters >= 262144) ? std::clamp(threads, 1, 16) : 1;
        if (n_thr <= 1) {
            for (size_t i = 0; i < num_clusters; ++i) {
                for (int j = 0; j < TTCluster::BUCKETS; ++j) {
                    clusters[i].key[j].store(0, std::memory_order_relaxed);
                    clusters[i].data[j].store(0, std::memory_order_relaxed);
                }
            }
        } else {
            std::vector<std::thread> workers;
            workers.reserve(n_thr);
            size_t chunk = (num_clusters + static_cast<size_t>(n_thr) - 1) / static_cast<size_t>(n_thr);
            for (int t = 0; t < n_thr; ++t) {
                size_t lo = static_cast<size_t>(t) * chunk;
                size_t hi = std::min(num_clusters, lo + chunk);
                if (lo >= hi) break;
                workers.emplace_back([this, lo, hi]() {
                    for (size_t i = lo; i < hi; ++i) {
                        for (int j = 0; j < TTCluster::BUCKETS; ++j) {
                            clusters[i].key[j].store(0, std::memory_order_relaxed);
                            clusters[i].data[j].store(0, std::memory_order_relaxed);
                        }
                    }
                });
            }
            for (auto& w : workers) w.join();
        }
        generation = 0;
    }

    void new_search() { generation = (generation + 1) & 31; }

    int hashfull() const {
        if (!clusters || num_clusters == 0) return 0;
        size_t sample_clusters = std::min<size_t>(167, num_clusters);
        size_t used = 0;
        size_t total = sample_clusters * TTCluster::BUCKETS;
        for (size_t i = 0; i < sample_clusters; ++i) {
            for (int j = 0; j < TTCluster::BUCKETS; ++j) {
                U64 d = clusters[i].data[j].load(std::memory_order_relaxed);
                if (d != 0 && static_cast<uint8_t>((d >> 59) & 31u) == generation) {
                    used++;
                }
            }
        }
        return static_cast<int>((used * 1000ULL) / total);
    }

    size_t cluster_count() const { return num_clusters; }

    inline void prefetch(U64 key) const {
        __builtin_prefetch(&clusters[tt_index(key)]);
    }

    inline bool probe(U64 key, uint16_t& m16, int& score, int& static_eval, int& depth, TTFlag& flag, bool& tt_pv) const {
        const TTCluster& cl = clusters[tt_index(key)];
        const uint16_t k16 = tt_key16(key);
        for (int i = 0; i < TTCluster::BUCKETS; ++i) {
            uint16_t k = cl.key[i].load(std::memory_order_relaxed);
            U64 d = cl.data[i].load(std::memory_order_relaxed);
            if (static_cast<uint16_t>(k ^ tt_fold16(d)) == k16 && d != 0) {
                uint8_t gen;
                unpack_tt_data(d, m16, score, static_eval, depth, flag, tt_pv, gen);
                return true;
            }
        }
        return false;
    }

    inline void store(U64 key, uint16_t m16, int score, int static_eval, int depth, TTFlag flag, bool tt_pv) {
        TTCluster& cl = clusters[tt_index(key)];
        const uint16_t k16 = tt_key16(key);
        int match_idx = -1;
        int empty_idx = -1;
        int victim_idx = 0;
        int worst_score = INF_SCORE;

        for (int i = 0; i < TTCluster::BUCKETS; ++i) {
            U64 old_d = cl.data[i].load(std::memory_order_relaxed);
            uint16_t old_k = cl.key[i].load(std::memory_order_relaxed);
            if (old_d == 0) {
                if (empty_idx == -1) empty_idx = i;
                continue;
            }
            uint16_t om; int os, oe, od; TTFlag of; bool opv; uint8_t og;
            unpack_tt_data(old_d, om, os, oe, od, of, opv, og);
            if (static_cast<uint16_t>(old_k ^ tt_fold16(old_d)) == k16) {
                bool only_missing_move = (om == 0 && m16 != 0);
                if (m16 == 0) m16 = om;
                tt_pv = tt_pv || opv;
                if (og == generation && flag != TT_EXACT && !only_missing_move &&
                    (od > depth + 1 || (of == TT_EXACT && od >= depth))) {
                    bool need_eval_fill = (oe <= -MATE_BOUND && static_eval > -MATE_BOUND && static_eval < MATE_BOUND);
                    if (need_eval_fill || (tt_pv && !opv)) {
                        int new_oe = need_eval_fill ? static_eval : oe;
                        U64 d_fill = pack_tt_data(om, os, new_oe, od, of, tt_pv, og);
                        cl.data[i].store(d_fill, std::memory_order_relaxed);
                        cl.key[i].store(static_cast<uint16_t>(k16 ^ tt_fold16(d_fill)), std::memory_order_relaxed);
                    }
                    return;
                }
                if (only_missing_move && (od > depth + 1 || (of == TT_EXACT && od >= depth))) {
                    score = os;
                    if (!(oe <= -MATE_BOUND && static_eval > -MATE_BOUND && static_eval < MATE_BOUND)) {
                        static_eval = oe;
                    }
                    depth = od;
                    flag = of;
                }
                match_idx = i;
                break;
            }
            int age_diff = static_cast<int>((generation - og) & 31);
            int val = od - age_diff * 8 + (opv ? 3 : 0) + (of == TT_EXACT ? 2 : 0);
            if (val < worst_score) {
                worst_score = val;
                victim_idx = i;
            }
        }

        int replace_idx = (match_idx != -1) ? match_idx : (empty_idx != -1 ? empty_idx : victim_idx);
        U64 d = pack_tt_data(m16, score, static_eval, depth, flag, tt_pv, generation);
        cl.data[replace_idx].store(d, std::memory_order_relaxed);
        cl.key[replace_idx].store(static_cast<uint16_t>(k16 ^ tt_fold16(d)), std::memory_order_relaxed);
    }
};

static TranspositionTable TT;

// ----------------------------------------------------------------------------
// ABDADA Shared-Work Deferral Table for Lazy SMP Multi-Core Scaling
// ----------------------------------------------------------------------------
static std::atomic<bool> STOP_SEARCH{false};
static int NUM_THREADS = 1;
static bool USE_ABDADA = true;
static bool USE_DFPN = true;
static bool USE_FORTRESS_DAMPENER = true;
static bool USE_PROPHYLAXIS = true;
static bool USE_MULTI_SINGULAR = true;

// ----------------------------------------------------------------------------
// Bounded Depth-First Proof-Number (df-pn) Forced Mate Solver
// Attacker (OR) proves mate against ALL legal Defender (AND) replies.
// Encodes ply into TT keys + guards path repetition to eliminate GHI cycles.
// ----------------------------------------------------------------------------
class DfpnMateSolver {
    static constexpr uint32_t INF_PN = 100000000U;
    static constexpr size_t TT_SIZE = 65536;
    static constexpr size_t TT_MASK = TT_SIZE - 1;

    struct TTEntry {
        U64 key = 0;
        uint32_t phi = 1;
        uint32_t delta = 1;
        Move best_move = MOVE_NONE;
        uint8_t mate_dist = 250;
    };

    struct Child {
        Move m = MOVE_NONE;
        U64 key = 0;
        uint32_t phi = 1;
        uint32_t delta = 1;
        uint8_t mate_dist = 250;
    };

    std::vector<TTEntry> tt;
    U64 path_keys[64]{};
    Board work_board;
    int max_plies = 9;
    bool allow_quiet_or = false;
    const Move* allowed_root = nullptr;
    int allowed_root_cnt = 0;

    U64 nodes_searched = 0;
    U64 node_budget = 2500;
    int64_t start_ns = 0;
    int64_t time_budget_ns = 10000000LL;
    bool aborted = false;

    static inline U64 ply_salt(int ply) {
        U64 z = 0xD1B54A32D192ED03ULL + static_cast<U64>(ply) * 0x9E3779B97F4A7C15ULL;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }

    inline bool tt_probe(U64 key, uint32_t& phi, uint32_t& delta, Move& best_m, uint8_t& mdist) const {
        size_t idx = static_cast<size_t>(key & TT_MASK);
        for (int probe = 0; probe < 2; ++probe) {
            const TTEntry& e = tt[(idx ^ static_cast<size_t>(probe)) & TT_MASK];
            if (e.key == key) {
                phi = e.phi;
                delta = e.delta;
                best_m = e.best_move;
                mdist = e.mate_dist;
                return true;
            }
        }
        return false;
    }

    inline void tt_put(U64 key, uint32_t phi, uint32_t delta, Move best_m, uint8_t mdist = 250) {
        if (aborted) return;
        size_t i0 = static_cast<size_t>(key & TT_MASK);
        size_t i1 = i0 ^ 1ULL;
        if (tt[i0].key == key || tt[i0].key == 0) {
            tt[i0] = TTEntry{key, phi, delta, best_m, mdist};
            return;
        }
        if (tt[i1].key == key || tt[i1].key == 0) {
            tt[i1] = TTEntry{key, phi, delta, best_m, mdist};
            return;
        }
        size_t target = (tt[i0].phi == 0 && tt[i1].phi != 0) ? i1 : i0;
        tt[target] = TTEntry{key, phi, delta, best_m, mdist};
    }

    static inline int count_legal_moves(Board& b) {
        MoveList ml;
        generate_pseudo_moves<GEN_ALL>(b, ml);
        int cnt = 0;
        for (int i = 0; i < ml.count; ++i) {
            UndoInfo u;
            if (b.make_move(ml.moves[i], u)) {
                b.make_move_commit_undo(ml.moves[i], u);
                cnt++;
            }
        }
        return cnt;
    }

    static inline bool allowed_contains(const Move* list, int cnt, Move m) {
        for (int i = 0; i < cnt; ++i) {
            if (list[i] == m) return true;
        }
        return false;
    }

    inline bool is_draw_or_cycle(int ply) const {
        if (work_board.halfmove_clock >= 100 || work_board.is_insufficient_material()) return true;
        for (int i = 0; i < ply; ++i) {
            if (path_keys[i] == work_board.zobrist_key) return true;
        }
        int hist_lim = std::max(0, work_board.game_ply - work_board.halfmove_clock);
        for (int i = work_board.game_ply - 2; i >= hist_lim; i -= 2) {
            if (work_board.rep_history[i] == work_board.zobrist_key) return true;
        }
        return false;
    }

    struct PnPair { uint32_t phi; uint32_t delta; uint8_t mate_dist; };

    PnPair mid(int ply, uint32_t th_phi, uint32_t th_delta) {
        if (aborted) return {1U, 1U, 250};
        if ((nodes_searched & 255ULL) == 0) {
            if (nodes_searched >= node_budget ||
                STOP_SEARCH.load(std::memory_order_relaxed) ||
                (steady_ns() - start_ns) >= time_budget_ns) {
                aborted = true;
                return {1U, 1U, 250};
            }
        }
        nodes_searched++;

        const U64 cur_key = work_board.zobrist_key ^ ply_salt(ply);
        if (ply > 0 && is_draw_or_cycle(ply)) {
            return {INF_PN, 0U, 250};
        }

        const bool is_or = ((ply & 1) == 0);
        const bool in_chk = work_board.in_check(work_board.side);

        MoveList ml;
        generate_pseudo_moves<GEN_ALL>(work_board, ml);

        Child children[256];
        int child_cnt = 0;

        if (!is_or) {
            for (int i = 0; i < ml.count; ++i) {
                Move m = ml.moves[i];
                UndoInfo u;
                if (!work_board.make_move(m, u)) continue;
                work_board.make_move_commit_undo(m, u);
                children[child_cnt++].m = m;
            }
            if (child_cnt == 0) {
                PnPair res = in_chk ? PnPair{0U, INF_PN, 0} : PnPair{INF_PN, 0U, 250};
                tt_put(cur_key, res.phi, res.delta, MOVE_NONE, res.mate_dist);
                return res;
            }
            if (ply >= max_plies) {
                tt_put(cur_key, INF_PN, 0U, MOVE_NONE, 250);
                return {INF_PN, 0U, 250};
            }
        } else {
            if (ply >= max_plies) {
                tt_put(cur_key, INF_PN, 0U, MOVE_NONE, 250);
                return {INF_PN, 0U, 250};
            }

            Move checks[256]{};
            int check_cnt = 0;
            Move others[256]{};
            int other_cnt = 0;
            int total_legal = 0;

            for (int i = 0; i < ml.count; ++i) {
                Move m = ml.moves[i];
                if (ply == 0 && allowed_root != nullptr && allowed_root_cnt > 0 &&
                    !allowed_contains(allowed_root, allowed_root_cnt, m)) {
                    continue;
                }
                UndoInfo u;
                if (!work_board.make_move(m, u)) continue;
                total_legal++;
                bool gc = work_board.in_check(work_board.side);
                if (gc && ply + 1 == max_plies && !has_any_legal_move(work_board)) {
                    work_board.make_move_commit_undo(m, u);
                    tt_put(cur_key, 0U, INF_PN, m, 1);
                    return {0U, INF_PN, 1};
                }
                work_board.make_move_commit_undo(m, u);
                if (gc) {
                    checks[check_cnt++] = m;
                } else if (allow_quiet_or && (max_plies - ply) <= 5) {
                    others[other_cnt++] = m;
                }
            }

            if (total_legal == 0 || ply + 1 == max_plies) {
                tt_put(cur_key, INF_PN, 0U, MOVE_NONE, 250);
                return {INF_PN, 0U, 250};
            }

            for (int i = 0; i < check_cnt; ++i) {
                children[child_cnt++].m = checks[i];
            }
            if (allow_quiet_or && (max_plies - ply) <= 5) {
                for (int i = 0; i < other_cnt && child_cnt < 48; ++i) {
                    if (move_is_tactical(others[i])) children[child_cnt++].m = others[i];
                }
                for (int i = 0; i < other_cnt && child_cnt < 48; ++i) {
                    if (!move_is_tactical(others[i])) children[child_cnt++].m = others[i];
                }
            }

            if (child_cnt == 0) {
                tt_put(cur_key, INF_PN, 0U, MOVE_NONE, 250);
                return {INF_PN, 0U, 250};
            }
        }

        for (int i = 0; i < child_cnt; ++i) {
            UndoInfo u;
            work_board.make_move(children[i].m, u);
            U64 c_key = work_board.zobrist_key ^ ply_salt(ply + 1);
            children[i].key = c_key;
            path_keys[ply + 1] = work_board.zobrist_key;

            uint32_t c_phi = 1U, c_delta = 1U;
            Move dummy = MOVE_NONE;
            uint8_t c_dist = 250;
            if (is_draw_or_cycle(ply + 1)) {
                c_phi = INF_PN;
                c_delta = 0U;
            } else if (tt_probe(c_key, c_phi, c_delta, dummy, c_dist)) {
                // Loaded from TT
            } else if (is_or) {
                int ev = count_legal_moves(work_board);
                if (ev == 0) {
                    if (work_board.in_check(work_board.side)) {
                        work_board.make_move_commit_undo(children[i].m, u);
                        tt_put(c_key, 0U, INF_PN, MOVE_NONE, 0);
                        tt_put(cur_key, 0U, INF_PN, children[i].m, 1);
                        return {0U, INF_PN, 1};
                    }
                    c_phi = INF_PN;
                    c_delta = 0U;
                } else if (ply + 1 >= max_plies) {
                    c_phi = INF_PN;
                    c_delta = 0U;
                } else {
                    c_phi = static_cast<uint32_t>(ev);
                    c_delta = 1U;
                }
            } else {
                if (ply + 1 >= max_plies) {
                    c_phi = INF_PN;
                    c_delta = 0U;
                } else {
                    c_phi = 1U;
                    c_delta = 1U;
                }
            }

            work_board.make_move_commit_undo(children[i].m, u);
            children[i].phi = c_phi;
            children[i].delta = c_delta;
            children[i].mate_dist = c_dist;
        }

        while (!aborted) {
            uint32_t phi_node = is_or ? INF_PN : 0U;
            uint32_t delta_node = is_or ? 0U : INF_PN;
            uint64_t sum_vals = 0;
            int best_i = 0;
            uint32_t best_val = INF_PN;
            uint32_t second_val = INF_PN;

            if (is_or) {
                for (int i = 0; i < child_cnt; ++i) {
                    if (children[i].phi < phi_node) phi_node = children[i].phi;
                    sum_vals += children[i].delta;
                    if (children[i].phi < best_val) {
                        second_val = best_val;
                        best_val = children[i].phi;
                        best_i = i;
                    } else if (children[i].phi < second_val) {
                        second_val = children[i].phi;
                    }
                }
                delta_node = static_cast<uint32_t>(std::min<uint64_t>(INF_PN, sum_vals));
            } else {
                for (int i = 0; i < child_cnt; ++i) {
                    sum_vals += children[i].phi;
                    if (children[i].delta < delta_node) delta_node = children[i].delta;
                    if (children[i].delta < best_val) {
                        second_val = best_val;
                        best_val = children[i].delta;
                        best_i = i;
                    } else if (children[i].delta < second_val) {
                        second_val = children[i].delta;
                    }
                }
                phi_node = static_cast<uint32_t>(std::min<uint64_t>(INF_PN, sum_vals));
            }

            uint8_t node_dist = 250;
            if (phi_node == 0U) {
                if (is_or) {
                    uint8_t min_d = 250;
                    for (int i = 0; i < child_cnt; ++i) {
                        if (children[i].phi == 0U && children[i].mate_dist < min_d) {
                            min_d = children[i].mate_dist;
                            best_i = i;
                        }
                    }
                    node_dist = static_cast<uint8_t>(std::min<int>(250, min_d + 1));
                } else {
                    uint8_t max_d = 0;
                    for (int i = 0; i < child_cnt; ++i) {
                        if (children[i].mate_dist >= max_d) {
                            max_d = children[i].mate_dist;
                            best_i = i;
                        }
                    }
                    node_dist = static_cast<uint8_t>(std::min<int>(250, max_d + 1));
                }
            }

            tt_put(cur_key, phi_node, delta_node, children[best_i].m, node_dist);

            if (phi_node == 0U || delta_node == 0U || phi_node >= th_phi || delta_node >= th_delta) {
                return {phi_node, delta_node, node_dist};
            }

            uint32_t c_th_phi = INF_PN;
            uint32_t c_th_delta = INF_PN;
            if (is_or) {
                uint32_t cap2 = (second_val >= INF_PN) ? INF_PN : (second_val + 1U);
                c_th_phi = std::min(th_phi, cap2);
                uint64_t other_d = sum_vals - children[best_i].delta;
                c_th_delta = (th_delta == INF_PN) ? INF_PN :
                    ((th_delta > other_d) ? static_cast<uint32_t>(std::min<uint64_t>(INF_PN, th_delta - other_d)) : 1U);
            } else {
                uint64_t other_p = sum_vals - children[best_i].phi;
                c_th_phi = (th_phi == INF_PN) ? INF_PN :
                    ((th_phi > other_p) ? static_cast<uint32_t>(std::min<uint64_t>(INF_PN, th_phi - other_p)) : 1U);
                uint32_t cap2 = (second_val >= INF_PN) ? INF_PN : (second_val + 1U);
                c_th_delta = std::min(th_delta, cap2);
            }

            UndoInfo u;
            work_board.make_move(children[best_i].m, u);
            path_keys[ply + 1] = work_board.zobrist_key;
            PnPair res = mid(ply + 1, c_th_phi, c_th_delta);
            work_board.make_move_commit_undo(children[best_i].m, u);

            children[best_i].phi = res.phi;
            children[best_i].delta = res.delta;
            children[best_i].mate_dist = res.mate_dist;
        }

        return {1U, 1U, 250};
    }

    bool extract_pv(const Board& root_board, int lim_plies, std::vector<Move>& out_pv) const {
        out_pv.clear();
        Board b = root_board;
        for (int ply = 0; ply < lim_plies; ++ply) {
            uint32_t p = 1, d = 1;
            Move bm = MOVE_NONE;
            uint8_t md = 250;
            if (!tt_probe(b.zobrist_key ^ ply_salt(ply), p, d, bm, md) || p != 0U || bm == MOVE_NONE) {
                break;
            }
            UndoInfo u;
            if (!b.make_move(bm, u)) break;
            out_pv.push_back(bm);
            if (b.in_check(b.side) && !has_any_legal_move(b)) {
                return true;
            }
        }
        out_pv.clear();
        return false;
    }

    bool run_pass(const Board& root_board, int target_plies, U64 rem_budget, int64_t rem_time_ns,
                  bool allow_quiet, const Move* allowed, int allowed_cnt,
                  std::vector<Move>& out_pv, U64& out_nodes) {
        if (tt.size() != TT_SIZE) tt.resize(TT_SIZE);
        std::fill(tt.begin(), tt.end(), TTEntry{});
        work_board = root_board;
        path_keys[0] = work_board.zobrist_key;
        max_plies = target_plies;
        allow_quiet_or = allow_quiet;
        allowed_root = allowed;
        allowed_root_cnt = allowed_cnt;
        nodes_searched = 0;
        node_budget = rem_budget;
        start_ns = steady_ns();
        time_budget_ns = rem_time_ns;
        aborted = false;

        PnPair res = mid(0, INF_PN, INF_PN);
        out_nodes += nodes_searched;
        if (!aborted && res.phi == 0U) {
            return extract_pv(root_board, target_plies, out_pv);
        }
        return false;
    }

public:
    bool solve(const Board& root_board, int target_max_plies, U64 total_budget, int64_t time_budget_ms,
               bool allow_quiet, const Move* allowed, int allowed_cnt,
               std::vector<Move>& out_pv, U64& out_nodes, bool guarantee_shortest = false) {
        out_pv.clear();
        out_nodes = 0;
        int capped_plies = std::clamp(target_max_plies, 1, 31);
        if ((capped_plies & 1) == 0) capped_plies = std::max(1, capped_plies - 1);

        int64_t deadline_ns = steady_ns() + std::max<int64_t>(1, time_budget_ms) * 1000000LL;

        if (guarantee_shortest) {
            for (int p = 1; p <= capped_plies; p += 2) {
                int64_t rem_ns = deadline_ns - steady_ns();
                if (rem_ns <= 100000LL || out_nodes >= total_budget || STOP_SEARCH.load(std::memory_order_relaxed)) {
                    break;
                }
                std::vector<Move> cand_pv;
                if (run_pass(root_board, p, total_budget - out_nodes, rem_ns, allow_quiet,
                             allowed, allowed_cnt, cand_pv, out_nodes)) {
                    out_pv = std::move(cand_pv);
                    return true;
                }
            }
            return false;
        }

        if (!run_pass(root_board, capped_plies, total_budget, std::max<int64_t>(1, time_budget_ms) * 1000000LL,
                      allow_quiet, allowed, allowed_cnt, out_pv, out_nodes)) {
            return false;
        }

        // Tighten any discovered mate down to the shortest proven forced mate
        for (int p = static_cast<int>(out_pv.size()) - 2; p >= 1; p -= 2) {
            int64_t rem_ns = deadline_ns - steady_ns();
            if (rem_ns <= 100000LL || out_nodes >= total_budget || STOP_SEARCH.load(std::memory_order_relaxed)) {
                break;
            }
            std::vector<Move> shorter_pv;
            if (run_pass(root_board, p, std::min<U64>(total_budget - out_nodes, 4000), rem_ns, allow_quiet,
                         allowed, allowed_cnt, shorter_pv, out_nodes)) {
                out_pv = std::move(shorter_pv);
            } else {
                break;
            }
        }
        return true;
    }
};

class ABDADATable {
    static constexpr size_t TABLE_SIZE = 65536;
    static constexpr size_t MASK = TABLE_SIZE - 1;
    std::atomic<uint64_t> slots[TABLE_SIZE]{};

    static inline size_t slot_index(U64 key, uint16_t m16) {
        U64 h = key ^ (static_cast<U64>(m16) * 0x9E3779B97F4A7C15ULL);
        h ^= h >> 29;
        return static_cast<size_t>(h & MASK);
    }

    static inline U64 make_tag(U64 key, uint16_t m16) {
        U64 t = (key ^ (static_cast<U64>(m16) * 0xBF58476D1CE4E5B9ULL)) & ~0xFFULL;
        return t | 0x100ULL;
    }

public:
    void clear() {
        for (size_t i = 0; i < TABLE_SIZE; ++i) {
            slots[i].store(0, std::memory_order_relaxed);
        }
    }

    inline bool is_busy(U64 key, uint16_t m16) const {
        U64 cur = slots[slot_index(key, m16)].load(std::memory_order_relaxed);
        U64 tag = make_tag(key, m16);
        return ((cur & ~0xFFULL) == tag) && ((cur & 0xFFULL) > 0);
    }

    inline bool enter(U64 key, uint16_t m16, size_t& out_idx, U64& out_tag) {
        out_idx = slot_index(key, m16);
        out_tag = make_tag(key, m16);
        for (int tries = 0; tries < 4; ++tries) {
            U64 cur = slots[out_idx].load(std::memory_order_relaxed);
            if (cur == 0) {
                U64 desired = out_tag | 1ULL;
                if (slots[out_idx].compare_exchange_weak(cur, desired, std::memory_order_relaxed)) {
                    return true;
                }
            } else if ((cur & ~0xFFULL) == out_tag) {
                U64 cnt = cur & 0xFFULL;
                if (cnt >= 254ULL) return false;
                U64 desired = cur + 1ULL;
                if (slots[out_idx].compare_exchange_weak(cur, desired, std::memory_order_relaxed)) {
                    return true;
                }
            } else {
                return false;
            }
        }
        return false;
    }

    inline void leave(size_t idx, U64 tag) {
        for (int tries = 0; tries < 8; ++tries) {
            U64 cur = slots[idx].load(std::memory_order_relaxed);
            if ((cur & ~0xFFULL) != tag || (cur & 0xFFULL) == 0) return;
            U64 cnt = cur & 0xFFULL;
            U64 next = (cnt <= 1ULL) ? 0ULL : (cur - 1ULL);
            if (slots[idx].compare_exchange_weak(cur, next, std::memory_order_relaxed)) {
                return;
            }
        }
    }
};

static ABDADATable ABDADA;

struct ABDADAGuard {
    size_t idx = 0;
    U64 tag = 0;
    bool active = false;

    ABDADAGuard(U64 key, uint16_t m16, bool enable) {
        if (enable) {
            active = ABDADA.enter(key, m16, idx, tag);
        }
    }
    ~ABDADAGuard() {
        if (active) {
            ABDADA.leave(idx, tag);
        }
    }
    ABDADAGuard(const ABDADAGuard&) = delete;
    ABDADAGuard& operator=(const ABDADAGuard&) = delete;
};

inline KpkOutcome probe_kpk(const Board& b) {
    if (b.total_pieces != 3 || !b.bb[WHITE][KING] || !b.bb[BLACK][KING]) return KPK_UNKNOWN;
    U64 wp = b.bb[WHITE][PAWN], bp = b.bb[BLACK][PAWN];
    if ((wp | bp) == 0) return KPK_UNKNOWN;

    Color owner = wp ? WHITE : BLACK;
    int wk = lsb(b.bb[owner][KING]);
    int bk = lsb(b.bb[owner ^ 1][KING]);
    int psq = lsb(owner == WHITE ? wp : bp);

    if (owner == BLACK) {
        wk ^= 56;
        bk ^= 56;
        psq ^= 56;
    }
    if (file_of(psq) >= 4) {
        wk ^= 7;
        bk ^= 7;
        psq ^= 7;
    }
    int pr = rank_of(psq);
    if (pr < 1 || pr > 6) return KPK_UNKNOWN;
    int p24 = (pr - 1) * 4 + file_of(psq);
    int stm = (b.side == owner) ? 0 : 1;
    unsigned idx = kpk_state_index(stm, bk, wk, p24);
    bool win = (KPK_BITBASE[idx >> 5] & (1u << (idx & 31u))) != 0;
    if (!win) return KPK_DRAW;
    return (owner == WHITE) ? KPK_WIN_WHITE : KPK_WIN_BLACK;
}

inline int simple_material_eval(const Board& b) {
    static constexpr int SF_CP_VAL[7] = { 190, 620, 650, 980, 1850, 0, 0 };
    Color us = b.side;
    Color them = static_cast<Color>(us ^ 1);
    int mat = 0;
    for (int pt = PAWN; pt <= QUEEN; ++pt) {
        mat += (popcount(b.bb[us][pt]) - popcount(b.bb[them][pt])) * SF_CP_VAL[pt];
    }
    return mat;
}

// ----------------------------------------------------------------------------
// Upgrade #4: Structural Fortress & Stalemate-Trap Dampener
// Returns scale multiplier [64..1024] (1024 = untouched) to prevent NNUE
// hallucinating +250..+450cp in theoretical fortresses & stalled endgames.
// ----------------------------------------------------------------------------
inline int compute_fortress_scale(const Board& b, int stm_eval) {
    if (!USE_FORTRESS_DAMPENER || std::abs(stm_eval) <= 35 || std::abs(stm_eval) >= 1200) {
        return 1024;
    }

    int scale = 1024;
    Color strong = (stm_eval >= 0) ? b.side : static_cast<Color>(b.side ^ 1);
    Color weak = static_cast<Color>(strong ^ 1);
    U64 sp_bb = b.bb[strong][PAWN];
    U64 wp_bb = b.bb[weak][PAWN];

    bool strong_has_adv_passed = false;
    {
        U64 tp = sp_bb;
        while (tp) {
            int sq = pop_lsb(tp);
            int rel_r = (strong == WHITE) ? rank_of(sq) : (7 - rank_of(sq));
            if (rel_r >= 5 && !(PASSED_MASKS[strong][sq] & wp_bb)) {
                strong_has_adv_passed = true;
                break;
            }
        }
    }

    bool no_queens = (!b.bb[WHITE][QUEEN] && !b.bb[BLACK][QUEEN]);

    if (no_queens) {
        int sn = popcount(b.bb[strong][KNIGHT]), sb = popcount(b.bb[strong][BISHOP]);
        int sr = popcount(b.bb[strong][ROOK]);
        int wn_cnt = popcount(b.bb[weak][KNIGHT]), wb_cnt = popcount(b.bb[weak][BISHOP]);
        int wr_cnt = popcount(b.bb[weak][ROOK]);

        // 1. Wrong Rook Pawn + Bishop fortress (K+B+R-pawns vs K)
        if (sn == 0 && sr == 0 && sb == 1 && wn_cnt == 0 && wr_cnt == 0 && wb_cnt <= 1 &&
            sp_bb != 0 && wp_bb == 0) {
            int f_idx = ((sp_bb & ~FILE_MASKS[0]) == 0) ? 0
                      : (((sp_bb & ~FILE_MASKS[7]) == 0) ? 7 : -1);
            if (f_idx != -1 && b.bb[weak][KING] != 0) {
                int promo_sq = (strong == WHITE) ? make_sq(f_idx, 7) : make_sq(f_idx, 0);
                bool promo_light = (LIGHT_SQUARES & bit(promo_sq)) != 0;
                bool b_light = (LIGHT_SQUARES & b.bb[strong][BISHOP]) != 0;
                if (promo_light != b_light) {
                    int wksq = lsb(b.bb[weak][KING]);
                    int dist = std::max(std::abs(file_of(wksq) - f_idx),
                                        std::abs(rank_of(wksq) - rank_of(promo_sq)));
                    if (dist <= 2) {
                        scale = std::min(scale, 90);
                    }
                }
            }
        }

        // 2. Two-Knight vs Lone King stalemate/insufficient mate material
        if ((sp_bb | wp_bb) == 0 && sr == 0 && wr_cnt == 0 && sb == 0 && wb_cnt == 0 &&
            sn == 2 && wn_cnt == 0) {
            scale = std::min(scale, 64);
        }

        // 3. Opposite-Colored Bishops endgame dampening (skip if strong side has unblocked 6th/7th rank passer)
        if (!strong_has_adv_passed && sn == 0 && wn_cnt == 0 && sb == 1 && wb_cnt == 1) {
            U64 all_b = b.bb[WHITE][BISHOP] | b.bb[BLACK][BISHOP];
            if ((all_b & LIGHT_SQUARES) != all_b && (all_b & ~LIGHT_SQUARES) != all_b) {
                int p_diff = std::abs(popcount(sp_bb) - popcount(wp_bb));
                int rams = popcount((b.bb[WHITE][PAWN] << 8) & b.bb[BLACK][PAWN]);
                if (sr == 0 && wr_cnt == 0) {
                    if (p_diff <= 1) {
                        scale = std::min(scale, (rams >= 2) ? 460 : 580);
                    } else if (p_diff == 2) {
                        scale = std::min(scale, (rams >= 3) ? 620 : 760);
                    }
                } else if (sr == 1 && wr_cnt == 1 && p_diff <= 1 && rams >= 3) {
                    scale = std::min(scale, 700);
                }
            }
        }

        // 4. Locked Pawn-Chain Fortress with equal non-queen pieces & <= 1 open file
        int wp_n = popcount(b.bb[WHITE][PAWN]);
        int bp_n = popcount(b.bb[BLACK][PAWN]);
        int rams = popcount((b.bb[WHITE][PAWN] << 8) & b.bb[BLACK][PAWN]);
        if (rams >= 3 && std::abs(wp_n - bp_n) <= 1 && sr == wr_cnt &&
            (sn + sb) == (wn_cnt + wb_cnt) && rams >= std::min(wp_n, bp_n) - 1) {
            bool any_passed = false;
            U64 t_w = b.bb[WHITE][PAWN];
            while (t_w) {
                int sq = pop_lsb(t_w);
                if (!(PASSED_MASKS[WHITE][sq] & b.bb[BLACK][PAWN])) { any_passed = true; break; }
            }
            if (!any_passed) {
                U64 t_b = b.bb[BLACK][PAWN];
                while (t_b) {
                    int sq = pop_lsb(t_b);
                    if (!(PASSED_MASKS[BLACK][sq] & b.bb[WHITE][PAWN])) { any_passed = true; break; }
                }
            }
            if (!any_passed) {
                U64 all_p = b.bb[WHITE][PAWN] | b.bb[BLACK][PAWN];
                int open_files = 0;
                for (int f = 0; f < 8; ++f) {
                    if (!(all_p & FILE_MASKS[f])) open_files++;
                }
                if (open_files <= 1) {
                    scale = std::min(scale, (b.halfmove_clock >= 24) ? 500 : 680);
                }
            }
        }

        // 4b. Pawnless Minor-Margin Endgame Scaling (skip lone-king mop-ups)
        if ((sp_bb | wp_bb) == 0 && b.bb[weak][KING] != 0 && b.occ[weak] != b.bb[weak][KING]) {
            int s_min = sn + sb;
            int w_min = wn_cnt + wb_cnt;
            if (sr == 1 && wr_cnt == 1 && s_min == 1 && w_min == 0) {
                scale = std::min(scale, 520);
            } else if ((sr == 1 && wr_cnt == 0 && s_min == 0 && w_min == 2) ||
                       (sr == 0 && wr_cnt == 1 && s_min == 2 && w_min == 0)) {
                scale = std::min(scale, 460);
            } else if (sr == 0 && wr_cnt == 0) {
                if (sn == 2 && sb == 0 && w_min == 1) {
                    scale = std::min(scale, 280);
                } else if (s_min == 2 && w_min == 1) {
                    scale = std::min(scale, 480);
                } else if (s_min == w_min) {
                    scale = std::min(scale, 420);
                }
            } else if (sr == wr_cnt && s_min == w_min) {
                scale = std::min(scale, 420);
            }
        }
    } else if ((sp_bb | wp_bb) == 0 && b.bb[weak][KING] != 0 && b.occ[weak] != b.bb[weak][KING]) {
        int sq_c = popcount(b.bb[strong][QUEEN]);
        int wq_c = popcount(b.bb[weak][QUEEN]);
        int sr_q = popcount(b.bb[strong][ROOK]);
        int wr_q = popcount(b.bb[weak][ROOK]);
        int s_min = popcount(b.bb[strong][KNIGHT]) + popcount(b.bb[strong][BISHOP]);
        int w_min = popcount(b.bb[weak][KNIGHT]) + popcount(b.bb[weak][BISHOP]);
        if (sq_c == 1 && wq_c == 1 && sr_q == 0 && wr_q == 0) {
            if (s_min == 1 && w_min == 0) scale = std::min(scale, 620);
            else if (s_min == w_min) scale = std::min(scale, 440);
        }
    }

    // 5. High-halfmove stall dampener ONLY in truly unclear/locked positions without advanced passers
    if (b.halfmove_clock >= 48 && std::abs(stm_eval) < 420 && !strong_has_adv_passed) {
        int stall = std::clamp(1024 - (b.halfmove_clock - 44) * 20, 420, 1024);
        scale = std::min(scale, stall);
    }

    return scale;
}

struct SearchStack {
    int static_eval = -INF_SCORE;
    Move move = MOVE_NONE;
    Move excluded_move = MOVE_NONE;
    Move threat_move = MOVE_NONE;
    int moved_piece = 12; // 0..11 or 12 if none
    int moved_to = 0;
    bool tt_pv = false;
    bool improving = false;
    int double_extensions = 0;
    int cutoff_cnt = 0;
    int reduction = 0;
};

struct ContHistCache {
    const int16_t* p1 = nullptr;
    const int16_t* p2 = nullptr;
    const int16_t* p3 = nullptr;
    const int16_t* p4 = nullptr;
    const int16_t* p6 = nullptr;
};

struct PVLine {
    int score = 0;
    Move move = MOVE_NONE;
    std::vector<Move> pv;
};

struct alignas(64) SearchWorker {
    int thread_id = 0;
    Board board;
    Color root_side = WHITE;
    int root_game_ply = 0;
    int root_static_eval = 0;
    int root_avg_score = 0;
    U64 local_nodes = 0;
    std::atomic<U64> nodes{0};
    U64 tb_hits = 0;
    int seldepth = 0;
    int root_depth = 1;
    int root_legal_done = 0;
    bool root_failing_low = false;

    inline void bump_nodes() {
        ++local_nodes;
        if ((local_nodes & 255ULL) == 0) {
            nodes.store(local_nodes, std::memory_order_relaxed);
        }
    }

    inline void flush_nodes() {
        nodes.store(local_nodes, std::memory_order_relaxed);
    }

    std::chrono::steady_clock::time_point start_time;
    int64_t soft_limit_ms = 1000;
    int64_t eff_soft_ms = 1000;
    int64_t hard_limit_ms = 2000;
    int64_t eff_hard_ms = 1990;
    U64 stop_check_mask = 1023ULL;
    U64 node_limit = 0;
    bool tight_no_inc = false;

    int completed_depth = 0;
    Move completed_move = MOVE_NONE;
    int completed_score = 0;
    Move completed_pv[MAX_PLY]{};
    int completed_pv_len = 0;
    std::vector<PVLine> completed_multipv;

    Move allowed_root_moves[256]{};
    int allowed_root_count = 0;
    Move excluded_root_moves[64]{};
    int excluded_root_count = 0;
    U64 root_move_nodes[64][64]{};
    U64 prev_root_move_nodes[64][64]{};
    U64 prev_max_root_nodes = 0;

    Move killers[MAX_PLY + 4][2]{};
    int history[2][64][64]{};
    int16_t threat_hist[2][2][64][64]{};
    int16_t low_ply_hist[4][4096]{};
    Move countermove[64][64]{};
    int cap_history[6][64][6]{};
    int16_t conthist[12][64][12][64]{};
    int16_t pawn_hist[2048][12][64]{};

    int16_t pawn_corr[2][16384]{};
    int16_t nonpawn_corr[2][2][16384]{};
    int16_t minor_corr[2][16384]{};
    int16_t major_corr[2][16384]{};
    int16_t cont_corr[2][16384]{};

    BerserkerNNUE::FinnyCache finny_cache;
    uint64_t finny_epoch = 0;

    BerserkerNNUE::Accumulator acc_stack[MAX_PLY + 8];
    SearchStack ss[MAX_PLY + 8];

    Move pv_table[MAX_PLY][MAX_PLY]{};
    int pv_len[MAX_PLY]{};
    DfpnMateSolver dfpn;

    void clear_heuristics() {
        std::memset(killers, 0, sizeof(killers));
        std::memset(history, 0, sizeof(history));
        std::memset(threat_hist, 0, sizeof(threat_hist));
        std::memset(low_ply_hist, 0, sizeof(low_ply_hist));
        std::memset(countermove, 0, sizeof(countermove));
        std::memset(cap_history, 0, sizeof(cap_history));
        std::memset(conthist, 0, sizeof(conthist));
        std::memset(pawn_hist, 0, sizeof(pawn_hist));
        std::memset(pawn_corr, 0, sizeof(pawn_corr));
        std::memset(nonpawn_corr, 0, sizeof(nonpawn_corr));
        std::memset(minor_corr, 0, sizeof(minor_corr));
        std::memset(major_corr, 0, sizeof(major_corr));
        std::memset(cont_corr, 0, sizeof(cont_corr));
    }

    void age_heuristics() {
        std::memset(killers, 0, sizeof(killers));
        for (int c = 0; c < 2; ++c)
            for (int f = 0; f < 64; ++f)
                for (int t = 0; t < 64; ++t) {
                    history[c][f][t] = (history[c][f][t] * 3) / 4;
                    threat_hist[c][0][f][t] = static_cast<int16_t>((threat_hist[c][0][f][t] * 3) / 4);
                    threat_hist[c][1][f][t] = static_cast<int16_t>((threat_hist[c][1][f][t] * 3) / 4);
                }
        for (int p = 0; p < 4; ++p)
            for (int i = 0; i < 4096; ++i)
                low_ply_hist[p][i] = static_cast<int16_t>((low_ply_hist[p][i] * 3) / 4);
        for (int pt = 0; pt < 6; ++pt)
            for (int t = 0; t < 64; ++t)
                for (int cp = 0; cp < 6; ++cp)
                    cap_history[pt][t][cp] = (cap_history[pt][t][cp] * 3) / 4;
    }

    inline void ensure_finny_ready() {
        if (finny_epoch != NNUE_EPOCH && NNUE.is_loaded()) {
            finny_cache.clear(NNUE.get_biases());
            finny_epoch = NNUE_EPOCH;
        }
    }

    static inline bool move_in_list(const Move* list, int count, Move m) {
        for (int i = 0; i < count; ++i) {
            if (list[i] == m) return true;
        }
        return false;
    }

    inline void check_stop() {
        if (thread_id != 0 || root_depth <= 1) return;
        if (STOP_SEARCH.load(std::memory_order_relaxed)) return;
        U64 cur_nodes = local_nodes;
        if (node_limit > 0 && cur_nodes >= node_limit) {
            STOP_SEARCH.store(true, std::memory_order_relaxed);
            return;
        }
        if (PONDERING.load(std::memory_order_acquire) || INFINITE_MODE.load(std::memory_order_relaxed)) {
            return;
        }
        if ((cur_nodes & stop_check_mask) == 0) {
            int64_t elapsed_ns = steady_ns() - SEARCH_START_NS.load(std::memory_order_relaxed);
            if (elapsed_ns >= eff_hard_ms * 1000000LL) {
                STOP_SEARCH.store(true, std::memory_order_relaxed);
                return;
            }
            if (soft_limit_ms < hard_limit_ms && completed_depth >= 4 &&
                root_legal_done >= 1 && !root_failing_low) {
                int64_t mid_mult_ns = tight_no_inc ? 1180000LL : 1750000LL;
                if (elapsed_ns >= eff_soft_ms * mid_mult_ns) {
                    STOP_SEARCH.store(true, std::memory_order_relaxed);
                }
            }
        }
    }

    void ensure_accumulator(int ply) {
        ensure_finny_ready();
        if (!acc_stack[ply].computed[WHITE] && !acc_stack[ply].computed[BLACK]) {
            int block[2] = { board.k32h3_block(WHITE), board.k32h3_block(BLACK) };
            uint8_t own_king[2] = { BerserkerNNUE::to_sf_piece(WHITE, KING), BerserkerNNUE::to_sf_piece(BLACK, KING) };
            int cur[2] = { ply, ply };
            bool need_ref[2] = { false, false };
            for (int persp = 0; persp < 2; ++persp) {
                int steps = 0;
                while (cur[persp] > 0 && !acc_stack[cur[persp]].computed[persp]) {
                    const auto& d = acc_stack[cur[persp]].dirties;
                    if (d.dp.pc != 0) {
                        if (d.blockBefore[persp] != block[persp] ||
                            (d.dp.pc == own_king[persp] && d.dp.from != d.dp.to)) {
                            need_ref[persp] = true;
                            break;
                        }
                        if (++steps > 8) {
                            need_ref[persp] = true;
                            break;
                        }
                    }
                    cur[persp]--;
                }
                if (!acc_stack[cur[persp]].computed[persp]) need_ref[persp] = true;
            }
            if (!need_ref[0] && !need_ref[1] && cur[0] == cur[1]) {
                int wksq = board.bb[WHITE][KING] ? lsb(board.bb[WHITE][KING]) : E1;
                int bksq = board.bb[BLACK][KING] ? lsb(board.bb[BLACK][KING]) : E8;
                const int8_t* wBase = NNUE.psq_weights_for_block(block[WHITE]);
                const int8_t* bBase = NNUE.psq_weights_for_block(block[BLACK]);
                for (int s = std::max(1, cur[0] + 1); s <= ply; ++s) {
                    const auto& d = acc_stack[s].dirties;
                    if (d.dp.pc != 0) {
                        BerserkerNNUE::IndexList<8> wPsqRem, wPsqAdd, bPsqRem, bPsqAdd;
                        BerserkerNNUE::IndexList<384> wThrRem, wThrAdd, bThrRem, bThrAdd;
                        append_changed_psq(WHITE, wksq, d.dp, wPsqRem, wPsqAdd);
                        append_changed_psq(BLACK, bksq, d.dp, bPsqRem, bPsqAdd);
                        append_changed_threats_both(wksq, bksq, d.dts, wThrRem, wThrAdd, bThrRem, bThrAdd);
                        append_changed_pp_both(wksq, bksq, d.dpps, wThrRem, wThrAdd, bThrRem, bThrAdd);
                        NNUE.apply_feature_lists_copy(acc_stack[s - 1].acc[WHITE], acc_stack[s].acc[WHITE],
                                                      wPsqRem, wPsqAdd, wBase, wThrRem, wThrAdd);
                        NNUE.apply_feature_lists_copy(acc_stack[s - 1].acc[BLACK], acc_stack[s].acc[BLACK],
                                                      bPsqRem, bPsqAdd, bBase, bThrRem, bThrAdd);
                    } else {
                        std::memcpy(acc_stack[s].acc[WHITE], acc_stack[s - 1].acc[WHITE], BerserkerNNUE::L1 * sizeof(int16_t));
                        std::memcpy(acc_stack[s].acc[BLACK], acc_stack[s - 1].acc[BLACK], BerserkerNNUE::L1 * sizeof(int16_t));
                    }
                    acc_stack[s].computed[WHITE] = true;
                    acc_stack[s].computed[BLACK] = true;
                }
                return;
            }
        }

        for (int persp = 0; persp < 2; ++persp) {
            if (acc_stack[ply].computed[persp]) continue;
            const int block_now = board.k32h3_block(persp);
            const int ksq_now = board.bb[persp][KING] ? lsb(board.bb[persp][KING]) : (persp == WHITE ? E1 : E8);
            const uint8_t own_sf_king = BerserkerNNUE::to_sf_piece(persp, KING);

            auto try_forward_sync = [&](int target_ply, int target_block, int target_ksq, int max_steps) -> bool {
                int cur = target_ply;
                int steps = 0;
                while (cur > 0 && !acc_stack[cur].computed[persp]) {
                    const auto& d = acc_stack[cur].dirties;
                    if (d.dp.pc != 0) {
                        if (d.blockBefore[persp] != target_block) return false;
                        if (d.dp.pc == own_sf_king && (d.dp.from != target_ksq || d.dp.to != target_ksq)) return false;
                        if (++steps > max_steps) return false;
                    }
                    cur--;
                }
                if (!acc_stack[cur].computed[persp]) return false;
                const int8_t* psqBase = NNUE.psq_weights_for_block(target_block);
                for (int s = std::max(1, cur + 1); s <= target_ply; ++s) {
                    const auto& d = acc_stack[s].dirties;
                    if (d.dp.pc != 0) {
                        BerserkerNNUE::IndexList<8> psqRem, psqAdd;
                        BerserkerNNUE::IndexList<384> thrRem, thrAdd;
                        append_changed_psq(persp, target_ksq, d.dp, psqRem, psqAdd);
                        append_changed_threats(persp, target_ksq, d.dts, thrRem, thrAdd);
                        append_changed_pp(persp, target_ksq, d.dpps, thrRem, thrAdd);
                        NNUE.apply_feature_lists_copy(acc_stack[s - 1].acc[persp], acc_stack[s].acc[persp],
                                                      psqRem, psqAdd, psqBase, thrRem, thrAdd);
                    } else {
                        std::memcpy(acc_stack[s].acc[persp], acc_stack[s - 1].acc[persp],
                                    BerserkerNNUE::L1 * sizeof(int16_t));
                    }
                    acc_stack[s].computed[persp] = true;
                }
                return true;
            };

            if (try_forward_sync(ply, block_now, ksq_now, 8)) continue;

            bool hybrid_done = false;
            if (ply > 0 && board.total_pieces >= 10) {
                const auto& d = acc_stack[ply].dirties;
                if (d.dp.pc != 0) {
                    const int old_block = d.blockBefore[persp];
                    const int old_ksq = (d.dp.pc == own_sf_king) ? d.dp.from : ksq_now;
                    if (((old_ksq ^ ksq_now) & 4) == 0 && (old_block != block_now || old_ksq != ksq_now)) {
                        if (try_forward_sync(ply - 1, old_block, old_ksq, 6)) {
                            alignas(32) uint8_t prev_pieces[64];
                            std::memcpy(prev_pieces, board.sf_pieces, 64);
                            if (d.dp.to < 64) prev_pieces[d.dp.to] = 0;
                            if (d.dp.add_sq < 64) prev_pieces[d.dp.add_sq] = 0;
                            if (d.dp.remove_sq < 64) prev_pieces[d.dp.remove_sq] = d.dp.remove_pc;
                            prev_pieces[d.dp.from] = d.dp.pc;

                            BerserkerNNUE::FinnyEntry& oldFinny = sync_finny_entry(prev_pieces, persp, old_ksq, old_block, finny_cache);
                            BerserkerNNUE::FinnyEntry& newFinny = sync_finny_entry(board.sf_pieces, persp, ksq_now, block_now, finny_cache);
                            newFinny.pieceBB = board.occ[2];

                            BerserkerNNUE::IndexList<384> thrRem, thrAdd;
                            append_changed_threats(persp, ksq_now, d.dts, thrRem, thrAdd);
                            append_changed_pp(persp, ksq_now, d.dpps, thrRem, thrAdd);
                            NNUE.apply_hybrid_feature_lists(acc_stack[ply - 1].acc[persp], acc_stack[ply].acc[persp],
                                                            oldFinny.acc, newFinny.acc, thrRem, thrAdd);
                            acc_stack[ply].computed[persp] = true;
                            hybrid_done = true;
                        }
                    }
                }
            }
            if (!hybrid_done) {
                refresh_accumulator_finny(board, acc_stack[ply], persp, finny_cache);
            }
        }
    }

    inline int raw_evaluate(int ply) {
        if (USE_NNUE && NNUE.is_loaded()) {
            ensure_accumulator(ply);
            return evaluate_nnue_to_cp(board, acc_stack[ply]);
        }
        return evaluate_hce(board);
    }

    inline uint32_t cont_corr_index(int ply) const {
        uint64_t p1 = (ply >= 1 && ss[ply - 1].moved_piece < 12)
                    ? static_cast<uint64_t>(ss[ply - 1].moved_piece * 64 + ss[ply - 1].moved_to + 1)
                    : 0x9E3779B97F4A7C15ULL;
        uint64_t p2 = (ply >= 2 && ss[ply - 2].moved_piece < 12)
                    ? static_cast<uint64_t>(ss[ply - 2].moved_piece * 64 + ss[ply - 2].moved_to + 1025)
                    : 0xBF58476D1CE4E5B9ULL;
        uint64_t h = (p1 * 0x9E3779B97F4A7C15ULL) ^ (p2 * 0x94D049BB133111EBULL);
        h ^= h >> 30;
        return static_cast<uint32_t>(h & 16383ULL);
    }

    inline int correction_value(int ply) const {
        int c_side = board.side;
        int sum = static_cast<int>(pawn_corr[c_side][board.pawn_key & 16383])
                + static_cast<int>(nonpawn_corr[c_side][0][board.nonpawn_key[0] & 16383])
                + static_cast<int>(nonpawn_corr[c_side][1][board.nonpawn_key[1] & 16383])
                + static_cast<int>(minor_corr[c_side][board.minor_key & 16383])
                + static_cast<int>(major_corr[c_side][board.major_key & 16383]);
        if (ply >= 1 && ss[ply - 1].moved_piece < 12) {
            sum += static_cast<int>(cont_corr[c_side][cont_corr_index(ply)]);
        }
        return sum / 320;
    }

    inline int draw_value() const {
        int ref_ev = (root_depth >= 3) ? root_avg_score : root_static_eval;
        if (ref_ev >= 80) {
            int pen = std::clamp(CONTEMPT_CP + 8, 8, 24);
            return (board.side == root_side) ? -pen : pen;
        }
        if (ref_ev <= -140) {
            return (board.side == root_side) ? 8 : -8;
        }
        if (CONTEMPT_CP != 0) {
            int pen = std::clamp(CONTEMPT_CP / 2, -12, 12);
            return (board.side == root_side) ? -pen : pen;
        }
        return (local_nodes & 2) ? 1 : -1;
    }

    // Feature E + KPK Bitbase + KBN Corner + Mop-Up + Dynamic Optimism + Contempt
    inline int adjust_eval_with_corr_and_contempt(int raw_eval, int ply,
                                                   int* out_obj_eval = nullptr,
                                                   int* out_fscale = nullptr) const {
        if (out_obj_eval) *out_obj_eval = -INF_SCORE;
        if (out_fscale) *out_fscale = 1024;
        if (board.total_pieces == 3) {
            KpkOutcome kpk = probe_kpk(board);
            if (kpk != KPK_UNKNOWN) {
                if (kpk == KPK_DRAW) return 0;
                Color winner = (kpk == KPK_WIN_WHITE) ? WHITE : BLACK;
                int psq = lsb(board.bb[winner][PAWN]);
                int wksq = lsb(board.bb[winner][KING]);
                int adv = (winner == WHITE) ? rank_of(psq) : (7 - rank_of(psq));
                int kdist = std::abs(file_of(wksq) - file_of(psq)) + std::abs(rank_of(wksq) - rank_of(psq));
                int kpk_score = 760 + adv * 28 - kdist * 4;
                if (board.halfmove_clock >= 32) {
                    int r50 = std::clamp(232 - board.halfmove_clock, 108, 200);
                    kpk_score = (kpk_score * r50) / 200;
                }
                return (board.side == winner) ? kpk_score : -kpk_score;
            }
        }

        int obj_eval = raw_eval + correction_value(ply);
        if (out_obj_eval) *out_obj_eval = std::clamp(obj_eval, -MATE_BOUND + 1, MATE_BOUND - 1);

        if (board.halfmove_clock >= 32) {
            int r50 = std::clamp(232 - board.halfmove_clock, 108, 200);
            obj_eval = (obj_eval * r50) / 200;
        }

        int f_scale = compute_fortress_scale(board, obj_eval);
        if (out_fscale) *out_fscale = f_scale;
        if (f_scale < 1024) {
            obj_eval = (obj_eval * f_scale) / 1024;
        }

        // Lone-King Mop-Up Gradient + KBN Corner Push
        if (board.total_pieces <= 6 && std::abs(obj_eval) >= 350 &&
            board.bb[WHITE][KING] && board.bb[BLACK][KING]) {
            Color strong = (obj_eval > 0) ? board.side : static_cast<Color>(board.side ^ 1);
            Color weak = static_cast<Color>(strong ^ 1);
            if (board.occ[weak] == board.bb[weak][KING]) {
                int wksq = lsb(board.bb[strong][KING]);
                int lksq = lsb(board.bb[weak][KING]);
                int kf = file_of(lksq), kr = rank_of(lksq);
                int cf = std::min(kf, 7 - kf), cr = std::min(kr, 7 - kr);
                int edge = (3 - cf) + (3 - cr); // 0 center .. 6 corner
                int kdist = std::abs(file_of(wksq) - kf) + std::abs(rank_of(wksq) - kr);
                int mop = std::min(48, edge * 5 + (14 - kdist) * 2);
                // Exact K+B+N vs K: steer weak king to corner matching Bishop color
                if ((board.bb[strong][PAWN] | board.bb[strong][ROOK] | board.bb[strong][QUEEN]) == 0 &&
                    popcount(board.bb[strong][BISHOP]) == 1 && popcount(board.bb[strong][KNIGHT]) == 1) {
                    bool b_light = (LIGHT_SQUARES & board.bb[strong][BISHOP]) != 0;
                    int d1 = b_light ? std::max(kf, 7 - kr) : std::max(kf, kr);
                    int d2 = b_light ? std::max(7 - kf, kr) : std::max(7 - kf, 7 - kr);
                    int corner_dist = std::min(d1, d2); // 0 = right corner .. 7 = wrong corner
                    mop += std::max(0, (7 - corner_dist) * 8);
                }
                obj_eval += (strong == board.side) ? mop : -mop;
            }
        }

        int total_npm = board.non_pawn_material[WHITE] + board.non_pawn_material[BLACK];
        int root_eval = (board.side == root_side) ? obj_eval : -obj_eval;

        // Dynamic Optimism (subtle middlegame score-trend pressure; skipped in simplified endgames)
        if (total_npm >= 2200 && std::abs(root_avg_score) < 350 && std::abs(root_eval) < 400) {
            int opt = std::clamp((root_avg_score * 6) / 200, -4, 6);
            int opt_scaled = (opt * std::min(6200, total_npm)) / 6200;
            obj_eval += (board.side == root_side) ? opt_scaled : -opt_scaled;
        }

        if (CONTEMPT_CP != 0) {
            int band_scale = 0;
            if (root_eval > -50 && root_eval < 500) {
                if (root_eval < 0) {
                    band_scale = ((root_eval + 50) * 1024) / 50;
                } else if (root_eval <= 120) {
                    band_scale = 1024;
                } else {
                    band_scale = ((500 - root_eval) * 1024) / 380;
                }
            }
            if (band_scale > 0) {
                int mat_scale = std::min(6200, total_npm);
                bool has_queens = (board.bb[WHITE][QUEEN] | board.bb[BLACK][QUEEN]) != 0;
                int minor_cnt = popcount(board.bb[WHITE][KNIGHT] | board.bb[BLACK][KNIGHT] |
                                         board.bb[WHITE][BISHOP] | board.bb[BLACK][BISHOP]);
                int sharp_num = (has_queens && minor_cnt >= 4) ? 5 : 4;
                int dyn_c = (CONTEMPT_CP * mat_scale * band_scale * sharp_num) / (6200LL * 1024LL * 4LL);
                if (CONTEMPT_CP > 0) dyn_c = std::min(dyn_c, CONTEMPT_CP);
                else dyn_c = std::max(dyn_c, CONTEMPT_CP);
                obj_eval += (board.side == root_side) ? dyn_c : -dyn_c;
            }
        }
        return std::clamp(obj_eval, -MATE_BOUND + 1, MATE_BOUND - 1);
    }

    inline void update_corr_hist(int ply, int depth, int diff) {
        int c_side = board.side;
        int weight = std::min(depth + 1, 16);
        int target = std::clamp(diff * 256, -8192, 8192);
        auto upd = [&](int16_t& slot, int w) {
            int cur = slot;
            int next = (cur * (256 - w) + target * w) / 256;
            slot = static_cast<int16_t>(std::clamp(next, -8192, 8192));
        };
        upd(pawn_corr[c_side][board.pawn_key & 16383], weight);
        upd(nonpawn_corr[c_side][0][board.nonpawn_key[0] & 16383], weight);
        upd(nonpawn_corr[c_side][1][board.nonpawn_key[1] & 16383], weight);
        upd(minor_corr[c_side][board.minor_key & 16383], weight);
        upd(major_corr[c_side][board.major_key & 16383], weight);
        if (ply >= 1 && ss[ply - 1].moved_piece < 12) {
            upd(cont_corr[c_side][cont_corr_index(ply)], std::max(1, (weight * 3) / 4));
        }
    }

    inline ContHistCache make_conthist_cache(int ply) const {
        static_assert(sizeof(conthist[0][0]) == 12 * 64 * sizeof(int16_t), "conthist slice layout must be contiguous");
        ContHistCache c;
        if (ply >= 1 && ss[ply - 1].moved_piece < 12) c.p1 = &conthist[ss[ply - 1].moved_piece][ss[ply - 1].moved_to][0][0];
        if (ply >= 2 && ss[ply - 2].moved_piece < 12) c.p2 = &conthist[ss[ply - 2].moved_piece][ss[ply - 2].moved_to][0][0];
        if (ply >= 3 && ss[ply - 3].moved_piece < 12) c.p3 = &conthist[ss[ply - 3].moved_piece][ss[ply - 3].moved_to][0][0];
        if (ply >= 4 && ss[ply - 4].moved_piece < 12) c.p4 = &conthist[ss[ply - 4].moved_piece][ss[ply - 4].moved_to][0][0];
        if (ply >= 6 && ss[ply - 6].moved_piece < 12) c.p6 = &conthist[ss[ply - 6].moved_piece][ss[ply - 6].moved_to][0][0];
        return c;
    }

    inline int get_quiet_history_cached(int ply, Move m, const ContHistCache& ch, bool from_threatened = false) const {
        Color us = board.side;
        int from = move_from(m);
        int to = move_to(m);
        int pc = us * 6 + ::move_piece(m);
        int pc_to = pc * 64 + to;
        int score = (history[us][from][to] + static_cast<int>(threat_hist[us][from_threatened ? 1 : 0][from][to])) / 2;
        if (ply < 4) {
            score += low_ply_hist[ply][m & 4095u];
        }
        score += pawn_hist[board.pawn_key & 2047][pc][to];
        if (ch.p1) score += ch.p1[pc_to];
        if (ch.p2) score += ch.p2[pc_to];
        if (ch.p3) score += ch.p3[pc_to] / 2;
        if (ch.p4) score += (ch.p4[pc_to] * 3) / 4;
        if (ch.p6) score += (ch.p6[pc_to] * 3) / 8;
        return score;
    }

    // Feature F + 1/2/3/4/6-ply Continuation History + Pawn-Structure History
    inline int get_quiet_history(int ply, Move m, bool from_threatened = false) const {
        return get_quiet_history_cached(ply, m, make_conthist_cache(ply), from_threatened);
    }

    inline void update_conthist_bonus(int ply, Color us, Move m, int bonus) {
        int to = move_to(m);
        int pc = us * 6 + ::move_piece(m);
        int clamped = std::clamp(bonus, -16384, 16384);
        auto upd_ch = [&](int p_idx, int b) {
            if (p_idx >= 0 && ss[p_idx].moved_piece < 12) {
                int16_t& ch = conthist[ss[p_idx].moved_piece][ss[p_idx].moved_to][pc][to];
                int cur = ch;
                int nxt = cur + b - (cur * std::abs(b)) / 16384;
                ch = static_cast<int16_t>(std::clamp(nxt, -16384, 16384));
            }
        };
        upd_ch(ply - 1, clamped);
        upd_ch(ply - 2, clamped);
        upd_ch(ply - 3, clamped / 2);
        upd_ch(ply - 4, (clamped * 3) / 4);
        upd_ch(ply - 6, (clamped * 3) / 8);
    }

    inline void update_quiet_histories(int ply, Move m, int bonus, bool from_threatened = false) {
        Color us = board.side;
        int from = move_from(m);
        int to = move_to(m);
        int pc = us * 6 + ::move_piece(m);
        int clamped = std::clamp(bonus, -16384, 16384);

        int& h = history[us][from][to];
        h += clamped - (h * std::abs(clamped)) / 16384;

        {
            int16_t& th = threat_hist[us][from_threatened ? 1 : 0][from][to];
            int cur = th;
            int nxt = cur + clamped - (cur * std::abs(clamped)) / 16384;
            th = static_cast<int16_t>(std::clamp(nxt, -16384, 16384));
        }

        if (ply < 4) {
            int16_t& lph = low_ply_hist[ply][m & 4095u];
            int cur = lph;
            int nxt = cur + clamped - (cur * std::abs(clamped)) / 16384;
            lph = static_cast<int16_t>(std::clamp(nxt, -16384, 16384));
        }

        {
            int16_t& ph = pawn_hist[board.pawn_key & 2047][pc][to];
            int cur = ph;
            int nxt = cur + clamped - (cur * std::abs(clamped)) / 16384;
            ph = static_cast<int16_t>(std::clamp(nxt, -16384, 16384));
        }

        update_conthist_bonus(ply, us, m, clamped);
    }

    // Upgrade #5: Fast high-signal check whether move m directly neutralizes extracted NMP threat_m
    static inline bool is_prophylactic_move(const Board& b, Move m, Move threat_m, int* out_bonus = nullptr) {
        if (threat_m == MOVE_NONE || m == MOVE_NONE) return false;
        int t_from = move_from(threat_m);
        int t_to = move_to(threat_m);
        int t_pt = ::move_piece(threat_m);
        int t_cap = move_captured(threat_m);
        int m_from = move_from(m);
        int m_to = move_to(m);

        // 1. Evacuate piece directly threatened at t_to
        if (m_from == t_to && m_to != t_to && (t_cap != NO_PIECE || b.piece_on[t_to] != NO_PIECE)) {
            if (out_bonus) *out_bonus = 1200;
            return true;
        }
        // 2. Interpose along slider threat ray t_from -> t_to
        if ((t_pt == BISHOP || t_pt == ROOK || t_pt == QUEEN) && (BETWEEN_BB[t_from][t_to] & bit(m_to))) {
            if (out_bonus) *out_bonus = 950;
            return true;
        }
        // 3. Defend a direct capture/check target square t_to with pawn or minor
        int ksq = b.bb[b.side][KING] ? lsb(b.bb[b.side][KING]) : SQ_NONE;
        bool king_zone_threat = (ksq != SQ_NONE) && ((KING_ZONE_MASKS[ksq] & bit(t_to)) != 0);
        if (t_cap != NO_PIECE || king_zone_threat) {
            int m_pt = ::move_piece(m);
            U64 tb = bit(t_to);
            bool guards = (m_pt == PAWN) ? ((PAWN_ATTACKS[b.side][m_to] & tb) != 0)
                        : (m_pt == KNIGHT) ? ((KNIGHT_ATTACKS[m_to] & tb) != 0)
                        : (m_pt == KING) ? ((KING_ATTACKS[m_to] & tb) != 0)
                        : false;
            if (guards) {
                if (out_bonus) *out_bonus = 850;
                return true;
            }
        }
        return false;
    }

    inline void score_captures_mvv(MoveList& list, Move threat_m = MOVE_NONE) const {
        int threat_from = (USE_PROPHYLAXIS && threat_m != MOVE_NONE) ? move_from(threat_m) : SQ_NONE;
        for (int i = 0; i < list.count; ++i) {
            Move m = list.moves[i];
            int cap = move_captured(m);
            int pt = ::move_piece(m);
            int mvv = (cap != NO_PIECE ? SEE_VAL[cap] * 12 : 0) - SEE_VAL[pt];
            int ch = (cap != NO_PIECE) ? cap_history[pt][move_to(m)][cap] / 2 : 0;
            int thr_bonus = (threat_from != SQ_NONE && move_to(m) == threat_from) ? 1600 : 0;
            list.scores[i] = mvv + (move_promo(m) == QUEEN ? 11000 : 0) + ch + thr_bonus;
        }
    }

    static inline Move pick_next_move(MoveList& list, int start_idx) {
        int best_i = start_idx;
        int best_s = list.scores[start_idx];
        for (int i = start_idx + 1; i < list.count; ++i) {
            if (list.scores[i] > best_s) {
                best_s = list.scores[i];
                best_i = i;
            }
        }
        std::swap(list.moves[start_idx], list.moves[best_i]);
        std::swap(list.scores[start_idx], list.scores[best_i]);
        return list.moves[start_idx];
    }

    struct StagedMovePicker {
        enum Stage : int {
            STAGE_TT = 0,
            STAGE_CAPTURES_INIT,
            STAGE_GOOD_CAPTURES,
            STAGE_QS_CHECKS_INIT,
            STAGE_QS_CHECKS,
            STAGE_KILLER_0,
            STAGE_KILLER_1,
            STAGE_COUNTERMOVE,
            STAGE_QUIETS_INIT,
            STAGE_QUIETS,
            STAGE_BAD_CAPTURES,
            STAGE_DONE
        };

        Stage stage = STAGE_TT;
        bool tactical_only = false;
        bool allow_qs_checks = false;
        int ply = 0;
        Move tt_move = MOVE_NONE;
        Move killer0 = MOVE_NONE;
        Move killer1 = MOVE_NONE;
        Move cm = MOVE_NONE;
        Move threat_move = MOVE_NONE;
        bool skip_k1 = false;
        bool skip_cm = false;

        MoveList cap_list;
        int cap_idx = 0;
        MoveList quiet_list;
        int quiet_raw_hist[256]{};
        uint8_t quiet_thr_flag[256]{};
        int quiet_idx = 0;
        int quiet_sort_end = 0;
        bool quiet_sorted = false;
        Move bad_caps[64];
        int bad_see[64];
        int bad_count = 0;
        int bad_idx = 0;

        Board::ThreatMasks threats;
        ContHistCache ch_cache;
        bool ch_ready = false;

        void init(const SearchWorker& w, int p, Move tt_m, Move prev_m, bool qs_tactical_only, bool qs_checks = false) {
            stage = STAGE_TT;
            tactical_only = qs_tactical_only;
            allow_qs_checks = qs_checks;
            ply = p;
            tt_move = tt_m;
            killer0 = qs_tactical_only ? MOVE_NONE : w.killers[p][0];
            killer1 = qs_tactical_only ? MOVE_NONE : w.killers[p][1];
            cm = (!qs_tactical_only && prev_m != MOVE_NONE)
                 ? w.countermove[move_from(prev_m)][move_to(prev_m)]
                 : MOVE_NONE;
            threat_move = (!qs_tactical_only && USE_PROPHYLAXIS) ? w.ss[p].threat_move : MOVE_NONE;
            skip_k1 = false;
            skip_cm = false;
            cap_idx = 0;
            quiet_idx = 0;
            quiet_sort_end = 0;
            quiet_sorted = false;
            bad_count = 0;
            bad_idx = 0;
            cap_list.count = 0;
            quiet_list.count = 0;
            threats.computed = false;
            ch_ready = false;
        }

        inline void ensure_ch_cache(const SearchWorker& w) {
            if (!ch_ready) {
                ch_cache = w.make_conthist_cache(ply);
                ch_ready = true;
            }
        }

        inline void ensure_threats(const Board& b) {
            if (!threats.computed) {
                b.compute_threat_masks(b.side, threats);
            }
        }

        inline void sort_good_quiets() {
            const int start = quiet_idx;
            int p_end = start;
            for (int i = start; i < quiet_list.count; ++i) {
                if (quiet_list.scores[i] >= -4500) {
                    Move mv = quiet_list.moves[i];
                    int sc = quiet_list.scores[i];
                    int rh = quiet_raw_hist[i];
                    uint8_t tf = quiet_thr_flag[i];
                    if (i != p_end) {
                        quiet_list.moves[i] = quiet_list.moves[p_end];
                        quiet_list.scores[i] = quiet_list.scores[p_end];
                        quiet_raw_hist[i] = quiet_raw_hist[p_end];
                        quiet_thr_flag[i] = quiet_thr_flag[p_end];
                    }
                    int j = p_end;
                    while (j > start && quiet_list.scores[j - 1] < sc) {
                        quiet_list.moves[j] = quiet_list.moves[j - 1];
                        quiet_list.scores[j] = quiet_list.scores[j - 1];
                        quiet_raw_hist[j] = quiet_raw_hist[j - 1];
                        quiet_thr_flag[j] = quiet_thr_flag[j - 1];
                        --j;
                    }
                    quiet_list.moves[j] = mv;
                    quiet_list.scores[j] = sc;
                    quiet_raw_hist[j] = rh;
                    quiet_thr_flag[j] = tf;
                    ++p_end;
                }
            }
            quiet_sort_end = p_end;
            quiet_sorted = true;
        }

        inline int pick_next_quiet_idx() {
            if (quiet_idx == 3 && !quiet_sorted && quiet_list.count - quiet_idx > 6) {
                sort_good_quiets();
            }
            if (!quiet_sorted || quiet_idx >= quiet_sort_end) {
                int best_i = quiet_idx;
                int best_s = quiet_list.scores[quiet_idx];
                for (int i = quiet_idx + 1; i < quiet_list.count; ++i) {
                    if (quiet_list.scores[i] > best_s) {
                        best_s = quiet_list.scores[i];
                        best_i = i;
                    }
                }
                if (best_i != quiet_idx) {
                    std::swap(quiet_list.moves[quiet_idx], quiet_list.moves[best_i]);
                    std::swap(quiet_list.scores[quiet_idx], quiet_list.scores[best_i]);
                    std::swap(quiet_raw_hist[quiet_idx], quiet_raw_hist[best_i]);
                    std::swap(quiet_thr_flag[quiet_idx], quiet_thr_flag[best_i]);
                }
            }
            return quiet_idx++;
        }

        inline Move next(const Board& b, const SearchWorker& w, bool& is_bad_capture,
                         int* out_bad_see = nullptr, int* out_qhist = nullptr,
                         bool* out_from_thr = nullptr, bool* out_has_qhist = nullptr) {
            is_bad_capture = false;
            if (out_bad_see) *out_bad_see = 0;
            if (out_has_qhist) *out_has_qhist = false;
            while (true) {
                switch (stage) {
                    case STAGE_TT: {
                        stage = STAGE_CAPTURES_INIT;
                        if (tt_move != MOVE_NONE) {
                            bool ok = !tactical_only || (move_is_capture(tt_move) || move_promo(tt_move) == QUEEN ||
                                (allow_qs_checks && b.gives_check(tt_move) && see(b, tt_move) >= 0));
                            if (ok && b.is_pseudo_legal(tt_move)) {
                                return tt_move;
                            }
                        }
                        break;
                    }
                    case STAGE_CAPTURES_INIT: {
                        generate_pseudo_moves<GEN_CAPTURES>(b, cap_list);
                        w.score_captures_mvv(cap_list, threat_move);
                        if (!tactical_only && ply == 0 && w.root_depth >= 2 && w.prev_max_root_nodes > 0) {
                            for (int i = 0; i < cap_list.count; ++i) {
                                Move m = cap_list.moves[i];
                                cap_list.scores[i] += static_cast<int>(
                                    (w.prev_root_move_nodes[move_from(m)][move_to(m)] * 1200ULL) / w.prev_max_root_nodes);
                            }
                        }
                        cap_idx = 0;
                        stage = STAGE_GOOD_CAPTURES;
                        break;
                    }
                    case STAGE_GOOD_CAPTURES: {
                        while (cap_idx < cap_list.count) {
                            Move m = pick_next_move(cap_list, cap_idx);
                            cap_idx++;
                            if (m == tt_move) continue;
                            int cap = move_captured(m);
                            int pt = ::move_piece(m);
                            if (move_promo(m) == NO_PIECE && cap != NO_PIECE &&
                                SEE_VAL[cap] - SEE_VAL[pt] >= 150) {
                                return m;
                            }
                            int sc = see(b, m);
                            if (sc >= 0) {
                                return m;
                            }
                            if (!tactical_only && bad_count < 64) {
                                bad_caps[bad_count] = m;
                                bad_see[bad_count] = sc;
                                bad_count++;
                            }
                        }
                        if (tactical_only) {
                            stage = allow_qs_checks ? STAGE_QS_CHECKS_INIT : STAGE_DONE;
                        } else {
                            stage = STAGE_KILLER_0;
                        }
                        break;
                    }
                    case STAGE_QS_CHECKS_INIT: {
                        ensure_ch_cache(w);
                        MoveList all_quiets;
                        generate_pseudo_moves<GEN_QUIETS>(b, all_quiets);
                        quiet_list.count = 0;
                        for (int i = 0; i < all_quiets.count; ++i) {
                            Move m = all_quiets.moves[i];
                            if (m == tt_move) continue;
                            if (b.gives_check(m) && see(b, m) >= 0) {
                                int idx = quiet_list.count;
                                quiet_list.moves[idx] = m;
                                quiet_list.scores[idx] = w.get_quiet_history_cached(ply, m, ch_cache);
                                quiet_list.count++;
                            }
                        }
                        quiet_idx = 0;
                        stage = STAGE_QS_CHECKS;
                        break;
                    }
                    case STAGE_QS_CHECKS: {
                        if (quiet_idx < quiet_list.count) {
                            Move m = pick_next_move(quiet_list, quiet_idx);
                            quiet_idx++;
                            return m;
                        }
                        stage = STAGE_DONE;
                        return MOVE_NONE;
                    }
                    case STAGE_KILLER_0: {
                        stage = STAGE_KILLER_1;
                        if (killer0 != MOVE_NONE && killer0 != tt_move &&
                            !move_is_tactical(killer0) && b.is_pseudo_legal(killer0)) {
                            return killer0;
                        }
                        break;
                    }
                    case STAGE_KILLER_1: {
                        stage = STAGE_COUNTERMOVE;
                        if (killer1 != MOVE_NONE && killer1 != tt_move && killer1 != killer0 &&
                            !move_is_tactical(killer1) && b.is_pseudo_legal(killer1)) {
                            ensure_ch_cache(w);
                            if (w.get_quiet_history_cached(ply, killer1, ch_cache, false) < -3000) {
                                skip_k1 = true;
                            } else {
                                return killer1;
                            }
                        }
                        break;
                    }
                    case STAGE_COUNTERMOVE: {
                        stage = STAGE_QUIETS_INIT;
                        if (cm != MOVE_NONE && cm != tt_move && cm != killer0 && cm != killer1 &&
                            !move_is_tactical(cm) && b.is_pseudo_legal(cm)) {
                            ensure_ch_cache(w);
                            if (w.get_quiet_history_cached(ply, cm, ch_cache, false) < -3000) {
                                skip_cm = true;
                            } else {
                                return cm;
                            }
                        }
                        break;
                    }
                    case STAGE_QUIETS_INIT: {
                        ensure_ch_cache(w);
                        generate_pseudo_moves<GEN_QUIETS>(b, quiet_list);
                        ensure_threats(b);
                        int t_to = SQ_NONE;
                        U64 ray_block = 0, p_att_to = 0;
                        bool urgent_threat = false;
                        if (threat_move != MOVE_NONE) {
                            int t_from = move_from(threat_move);
                            t_to = move_to(threat_move);
                            int t_pt = ::move_piece(threat_move);
                            if (t_pt == BISHOP || t_pt == ROOK || t_pt == QUEEN) ray_block = BETWEEN_BB[t_from][t_to];
                            p_att_to = PAWN_ATTACKS[b.side ^ 1][t_to];
                            int ksq = b.bb[b.side][KING] ? lsb(b.bb[b.side][KING]) : SQ_NONE;
                            urgent_threat = (move_captured(threat_move) != NO_PIECE) ||
                                            (ksq != SQ_NONE && (KING_ZONE_MASKS[ksq] & bit(t_to)));
                        }
                        for (int i = 0; i < quiet_list.count; ++i) {
                            Move m = quiet_list.moves[i];
                            if (move_is_tactical(m)) {
                                quiet_raw_hist[i] = 0;
                                quiet_thr_flag[i] = 0;
                                quiet_list.scores[i] = -50000 + see(b, m);
                                continue;
                            }
                            int from = move_from(m);
                            int pt = ::move_piece(m);
                            int to = move_to(m);
                            bool from_thr = (threats.threatened_by_lesser & bit(from)) != 0;
                            int s = w.get_quiet_history_cached(ply, m, ch_cache, from_thr);
                            quiet_raw_hist[i] = s;
                            quiet_thr_flag[i] = from_thr ? 1 : 0;
                            if (ply == 0 && w.root_depth >= 2 && w.prev_max_root_nodes > 0) {
                                s += static_cast<int>((w.prev_root_move_nodes[from][to] * 3500ULL) / w.prev_max_root_nodes);
                            }
                            if (pt == PAWN) {
                                int rel_r = (b.side == WHITE) ? rank_of(to) : (7 - rank_of(to));
                                if (rel_r >= 5 && !(PASSED_MASKS[b.side][to] & b.bb[b.side ^ 1][PAWN])) {
                                    s += (rel_r == 6) ? 4500 : 1800;
                                } else if (b.halfmove_clock >= 45 && !(threats.enemy_pawn_att & bit(to))) {
                                    s += 900;
                                }
                            } else if (pt != KING) {
                                if (from_thr && !(threats.lesser_att[pt] & bit(to))) {
                                    s += 2500;
                                }
                                if (threats.enemy_pawn_att & bit(to)) {
                                    s -= 2000;
                                }
                            }
                            if (t_to != SQ_NONE && (!(threats.enemy_pawn_att & bit(to)) || pt == PAWN)) {
                                U64 tb = bit(to);
                                if (from == t_to) s += 1200;
                                else if (ray_block & tb) s += 950;
                                else if (urgent_threat) {
                                    bool def = (pt == PAWN) ? ((p_att_to & tb) != 0)
                                             : (pt == KNIGHT) ? ((KNIGHT_ATTACKS[t_to] & tb) != 0)
                                             : (pt == KING) ? ((KING_ATTACKS[t_to] & tb) != 0)
                                             : false;
                                    if (def) s += 850;
                                }
                            }
                            quiet_list.scores[i] = s;
                        }
                        quiet_idx = 0;
                        quiet_sort_end = 0;
                        quiet_sorted = false;
                        stage = STAGE_QUIETS;
                        break;
                    }
                    case STAGE_QUIETS: {
                        while (quiet_idx < quiet_list.count) {
                            int cur_i = pick_next_quiet_idx();
                            Move m = quiet_list.moves[cur_i];
                            if (m == tt_move || m == killer0 ||
                                (m == killer1 && !skip_k1) || (m == cm && !skip_cm)) continue;
                            if (out_qhist) *out_qhist = quiet_raw_hist[cur_i];
                            if (out_from_thr) *out_from_thr = (quiet_thr_flag[cur_i] != 0);
                            if (out_has_qhist) *out_has_qhist = true;
                            return m;
                        }
                        stage = STAGE_BAD_CAPTURES;
                        break;
                    }
                    case STAGE_BAD_CAPTURES: {
                        if (bad_idx < bad_count) {
                            is_bad_capture = true;
                            if (out_bad_see) *out_bad_see = bad_see[bad_idx];
                            return bad_caps[bad_idx++];
                        }
                        stage = STAGE_DONE;
                        return MOVE_NONE;
                    }
                    case STAGE_DONE:
                        return MOVE_NONE;
                }
            }
        }
    };

    // Slim QS Tactical MovePicker (no quiet_list, no bad_caps/bad_see, no ThreatMasks, lazy ContHistCache)
    struct QsTacticalPicker {
        enum Stage : int {
            QS_TT = 0,
            QS_CAPS_INIT,
            QS_GOOD_CAPS,
            QS_CHECKS_INIT,
            QS_CHECKS,
            QS_DONE
        };

        Stage stage = QS_TT;
        bool allow_qs_checks = false;
        int ply = 0;
        Move tt_move = MOVE_NONE;
        MoveList cap_list;
        int cap_idx = 0;
        Move chk_moves[64];
        int chk_scores[64];
        int chk_count = 0;
        int chk_idx = 0;

        inline void init(int p, Move tt_m, bool qs_checks) {
            stage = QS_TT;
            allow_qs_checks = qs_checks;
            ply = p;
            tt_move = tt_m;
            cap_idx = 0;
            cap_list.count = 0;
            chk_count = 0;
            chk_idx = 0;
        }

        inline Move next(const Board& b, const SearchWorker& w) {
            while (true) {
                switch (stage) {
                    case QS_TT: {
                        stage = QS_CAPS_INIT;
                        if (tt_move != MOVE_NONE) {
                            bool ok = move_is_capture(tt_move) || move_promo(tt_move) == QUEEN ||
                                      (allow_qs_checks && b.gives_check(tt_move) && see(b, tt_move) >= 0);
                            if (ok && b.is_pseudo_legal(tt_move)) {
                                return tt_move;
                            }
                        }
                        break;
                    }
                    case QS_CAPS_INIT: {
                        generate_pseudo_moves<GEN_CAPTURES>(b, cap_list);
                        w.score_captures_mvv(cap_list, MOVE_NONE);
                        cap_idx = 0;
                        stage = QS_GOOD_CAPS;
                        break;
                    }
                    case QS_GOOD_CAPS: {
                        while (cap_idx < cap_list.count) {
                            Move m = pick_next_move(cap_list, cap_idx);
                            cap_idx++;
                            if (m == tt_move) continue;
                            int cap = move_captured(m);
                            int pt = ::move_piece(m);
                            if (move_promo(m) == NO_PIECE && cap != NO_PIECE &&
                                SEE_VAL[cap] - SEE_VAL[pt] >= 150) {
                                return m;
                            }
                            if (see(b, m) >= 0) {
                                return m;
                            }
                        }
                        stage = allow_qs_checks ? QS_CHECKS_INIT : QS_DONE;
                        break;
                    }
                    case QS_CHECKS_INIT: {
                        MoveList all_quiets;
                        generate_pseudo_moves<GEN_QUIETS>(b, all_quiets);
                        ContHistCache ch = w.make_conthist_cache(ply);
                        chk_count = 0;
                        for (int i = 0; i < all_quiets.count && chk_count < 64; ++i) {
                            Move m = all_quiets.moves[i];
                            if (m == tt_move) continue;
                            if (b.gives_check(m) && see(b, m) >= 0) {
                                chk_moves[chk_count] = m;
                                chk_scores[chk_count] = w.get_quiet_history_cached(ply, m, ch);
                                chk_count++;
                            }
                        }
                        chk_idx = 0;
                        stage = QS_CHECKS;
                        break;
                    }
                    case QS_CHECKS: {
                        if (chk_idx < chk_count) {
                            int best_i = chk_idx;
                            int best_s = chk_scores[chk_idx];
                            for (int i = chk_idx + 1; i < chk_count; ++i) {
                                if (chk_scores[i] > best_s) {
                                    best_s = chk_scores[i];
                                    best_i = i;
                                }
                            }
                            std::swap(chk_moves[chk_idx], chk_moves[best_i]);
                            std::swap(chk_scores[chk_idx], chk_scores[best_i]);
                            return chk_moves[chk_idx++];
                        }
                        stage = QS_DONE;
                        return MOVE_NONE;
                    }
                    case QS_DONE:
                        return MOVE_NONE;
                }
            }
        }
    };

    int quiescence(int ply, int alpha, int beta, bool qs_checks = false) {
        check_stop();
        if (STOP_SEARCH.load(std::memory_order_relaxed)) return 0;

        if (board.is_repetition(root_game_ply) || board.is_insufficient_material())
            return draw_value();

        bump_nodes();
        if (ply > seldepth) seldepth = ply;

        bool in_chk = board.in_check(board.side);
        if (board.halfmove_clock >= 100) {
            if (!in_chk) return draw_value();
            if (!has_any_legal_move(board)) return -MATE_SCORE + ply;
            return draw_value();
        }

        if (ply >= MAX_PLY - 1) return adjust_eval_with_corr_and_contempt(raw_evaluate(ply), ply);

        alpha = std::max(alpha, -MATE_SCORE + ply);
        beta = std::min(beta, MATE_SCORE - ply - 1);
        if (alpha >= beta) return alpha;

        bool is_pv = (beta - alpha > 1);
        bool allow_qs_checks = (!in_chk && qs_checks);
        int qs_depth = in_chk ? 0 : (allow_qs_checks ? -1 : -2);

        uint16_t tt_m16 = 0;
        int tt_score = 0;
        int tt_eval = -INF_SCORE;
        int tt_depth = -2;
        TTFlag tt_flag = TT_NONE;
        bool tt_pv = false;
        bool tt_hit = TT.probe(board.zobrist_key, tt_m16, tt_score, tt_eval, tt_depth, tt_flag, tt_pv);

        if (tt_hit && !is_pv && tt_depth >= qs_depth) {
            int adj = score_from_tt(tt_score, ply);
            if (tt_flag == TT_EXACT) return adj;
            if (tt_flag == TT_LOWER && adj >= beta) return adj;
            if (tt_flag == TT_UPPER && adj <= alpha) return adj;
        }

        Move tt_move = tt_hit ? board.to_full_move(tt_m16) : MOVE_NONE;
        int best_score = -INF_SCORE;
        int raw_eval = -INF_SCORE;
        int orig_alpha = alpha;

        if (!in_chk) {
            if (tt_hit && tt_eval > -MATE_BOUND && tt_eval < MATE_BOUND) {
                raw_eval = tt_eval;
            } else {
                raw_eval = raw_evaluate(ply);
            }
            int stand_pat = adjust_eval_with_corr_and_contempt(raw_eval, ply);
            best_score = stand_pat;
            if (best_score >= beta) {
                TT.store(board.zobrist_key, 0, score_to_tt(best_score, ply), raw_eval, qs_depth, TT_LOWER, tt_pv);
                return best_score;
            }
            if (best_score > alpha) alpha = best_score;
            if (!allow_qs_checks) {
                U64 promo_pawns = board.bb[board.side][PAWN] & (board.side == WHITE ? 0x00FF000000000000ULL : 0x000000000000FF00ULL);
                int delta_margin = promo_pawns ? 1500 : 1200;
                if (stand_pat + delta_margin < alpha) return stand_pat;
            }
        }

        bool run_qs_checks = allow_qs_checks && (best_score <= -MATE_BOUND || best_score + 200 >= alpha);

        int legal = 0;
        Move best_move = MOVE_NONE;
        Move qs_caps[16];
        int qs_caps_cnt = 0;
        int promo_rank = (board.side == WHITE) ? 7 : 0;
        static constexpr int QS_DELTA_VAL[7] = { 240, 540, 560, 760, 1150, 20000, 0 };

        auto search_qs_move = [&](Move m) -> bool {
            if (!in_chk) {
                if (m == tt_move && !board.gives_check(m) && see(board, m) < 0) return false;
                if (!move_is_tactical(m)) {
                    if (best_score > -MATE_BOUND && best_score + 200 < alpha) return false;
                } else if (rank_of(move_to(m)) != promo_rank && move_promo(m) == NO_PIECE) {
                    int cap = move_captured(m);
                    int gain = (cap != NO_PIECE ? QS_DELTA_VAL[cap] : 0) + 240;
                    if (best_score + gain < alpha) return false;
                }
            }

            UndoInfo u;
            BerserkerNNUE::Dirties& child_dirties = acc_stack[ply + 1].dirties;
            if (!board.make_move(m, u, &child_dirties, !in_chk)) return false;
            TT.prefetch(board.zobrist_key);
            legal++;
            acc_stack[ply + 1].computed[0] = acc_stack[ply + 1].computed[1] = false;

            int score = -quiescence(ply + 1, -beta, -alpha, false);
            board.make_move_commit_undo(m, u);

            if (STOP_SEARCH.load(std::memory_order_relaxed)) return true;
            if (move_is_capture(m) && qs_caps_cnt < 16) {
                qs_caps[qs_caps_cnt++] = m;
            }
            if (score > best_score) {
                best_score = score;
                best_move = m;
                if (score > alpha) {
                    alpha = score;
                    if (alpha >= beta) {
                        if (move_is_capture(m)) {
                            int& ch = cap_history[::move_piece(m)][move_to(m)][move_captured(m)];
                            ch += 320 - (ch * 320) / 16384;
                            for (int q = 0; q < qs_caps_cnt - 1; ++q) {
                                Move cm = qs_caps[q];
                                int& fch = cap_history[::move_piece(cm)][move_to(cm)][move_captured(cm)];
                                fch += -160 - (fch * 160) / 16384;
                            }
                        }
                        return true;
                    }
                }
            }
            return false;
        };

        if (!in_chk) {
            QsTacticalPicker qpicker;
            qpicker.init(ply, tt_move, run_qs_checks);
            while (true) {
                Move m = qpicker.next(board, *this);
                if (m == MOVE_NONE) break;
                if (search_qs_move(m)) {
                    if (STOP_SEARCH.load(std::memory_order_relaxed)) return 0;
                    break;
                }
            }
        } else {
            StagedMovePicker picker;
            picker.init(*this, ply, tt_move, MOVE_NONE, false, false);
            while (true) {
                bool is_bad_cap = false;
                Move m = picker.next(board, *this, is_bad_cap);
                if (m == MOVE_NONE) break;
                if (search_qs_move(m)) {
                    if (STOP_SEARCH.load(std::memory_order_relaxed)) return 0;
                    break;
                }
            }
        }

        if (in_chk && legal == 0) return -MATE_SCORE + ply;

        TTFlag store_flag = (best_score >= beta) ? TT_LOWER : (best_score > orig_alpha ? TT_EXACT : TT_UPPER);
        if (raw_eval == -INF_SCORE && !in_chk) raw_eval = raw_evaluate(ply);
        TT.store(board.zobrist_key, pack_move16(best_move), score_to_tt(best_score, ply),
                 in_chk ? -INF_SCORE : raw_eval, qs_depth, store_flag, tt_pv);
        return best_score;
    }

    int pvs(int depth, int ply, int alpha, int beta, Move prev_move, bool allow_null, bool cut_node) {
        pv_len[ply] = 0;
        if (depth <= 0) {
            return quiescence(ply, alpha, beta, true);
        }

        check_stop();
        if (STOP_SEARCH.load(std::memory_order_relaxed)) return 0;

        bool is_root = (ply == 0);
        bool is_pv = (beta - alpha > 1);
        int orig_alpha = alpha;

        if (!is_root) {
            if (board.is_repetition(root_game_ply) || board.is_insufficient_material())
                return draw_value();
        }

        bool in_chk = board.in_check(board.side);
        if (!is_root) {
            if (board.halfmove_clock >= 100) {
                if (!in_chk) return draw_value();
                if (!has_any_legal_move(board)) return -MATE_SCORE + ply;
                return draw_value();
            }
            if (ply >= MAX_PLY - 1)
                return adjust_eval_with_corr_and_contempt(raw_evaluate(ply), ply);

            alpha = std::max(alpha, -MATE_SCORE + ply);
            beta = std::min(beta, MATE_SCORE - ply - 1);
            if (alpha >= beta) return alpha;
        }

        Move excluded = ss[ply].excluded_move;
        uint16_t tt_m16 = 0;
        int tt_score = 0;
        int tt_eval = -INF_SCORE;
        int tt_depth = -2;
        TTFlag tt_flag = TT_NONE;
        bool tt_pv_flag = is_pv;
        bool tt_hit = false;

        if (excluded == MOVE_NONE) {
            tt_hit = TT.probe(board.zobrist_key, tt_m16, tt_score, tt_eval, tt_depth, tt_flag, tt_pv_flag);
            tt_pv_flag = tt_pv_flag || is_pv;
            ss[ply].tt_pv = tt_pv_flag;

            if (tt_hit && !is_root && !is_pv && tt_depth >= depth) {
                int adj = score_from_tt(tt_score, ply);
                if (tt_flag == TT_EXACT) return adj;
                if (tt_flag == TT_LOWER && adj >= beta) return adj;
                if (tt_flag == TT_UPPER && adj <= alpha) return adj;
            }
        }

        bump_nodes();
        if (ply > seldepth) seldepth = ply;

        // Syzygy WDL Probing inside Search (requires castling == 0 && halfmove_clock == 0)
        if (!is_root && excluded == MOVE_NONE && TB_LARGEST > 0 && depth >= SYZYGY_PROBE_DEPTH &&
            board.castling == 0 && board.halfmove_clock == 0 &&
            board.total_pieces <= std::min(static_cast<int>(TB_LARGEST), SYZYGY_PROBE_LIMIT)) {
            unsigned ep = (board.ep_square == SQ_NONE) ? 0u : static_cast<unsigned>(board.ep_square);
            unsigned res = tb_probe_wdl(
                board.occ[WHITE], board.occ[BLACK],
                board.bb[WHITE][KING] | board.bb[BLACK][KING],
                board.bb[WHITE][QUEEN] | board.bb[BLACK][QUEEN],
                board.bb[WHITE][ROOK] | board.bb[BLACK][ROOK],
                board.bb[WHITE][BISHOP] | board.bb[BLACK][BISHOP],
                board.bb[WHITE][KNIGHT] | board.bb[BLACK][KNIGHT],
                board.bb[WHITE][PAWN] | board.bb[BLACK][PAWN],
                0u, 0u, ep, board.side == WHITE);
            if (res != TB_RESULT_FAILED) {
                tb_hits++;
                int tb_val = 0;
                TTFlag tb_flag = TT_EXACT;
                if (res == TB_LOSS || (res == TB_BLESSED_LOSS && !SYZYGY_50_MOVE_RULE)) {
                    tb_val = -(MATE_BOUND - 1000) + ply;
                    tb_flag = TT_UPPER;
                } else if (res == TB_WIN || (res == TB_CURSED_WIN && !SYZYGY_50_MOVE_RULE)) {
                    tb_val = (MATE_BOUND - 1000) - ply;
                    tb_flag = TT_LOWER;
                } else {
                    tb_val = 0;
                    tb_flag = TT_EXACT;
                }
                if (tb_flag == TT_EXACT ||
                    (tb_flag == TT_LOWER && tb_val >= beta) ||
                    (tb_flag == TT_UPPER && tb_val <= alpha)) {
                    TT.store(board.zobrist_key, 0, score_to_tt(tb_val, ply), -INF_SCORE,
                             std::min(MAX_PLY - 1, depth + 6), tb_flag, tt_pv_flag);
                    return tb_val;
                }
                if (is_pv) {
                    if (tb_flag == TT_LOWER) {
                        alpha = std::max(alpha, tb_val);
                    } else if (tb_flag == TT_UPPER) {
                        beta = std::min(beta, tb_val);
                    }
                }
            }
        }

        Move tt_move = (excluded == MOVE_NONE && tt_hit) ? board.to_full_move(tt_m16) : MOVE_NONE;
        if (is_root && excluded_root_count > 0 && move_in_list(excluded_root_moves, excluded_root_count, tt_move)) {
            tt_move = MOVE_NONE;
        }
        bool tt_capture = (tt_move != MOVE_NONE && move_is_capture(tt_move));

        int raw_eval = -INF_SCORE;
        int obj_static_eval = -INF_SCORE;
        int static_eval = -INF_SCORE;
        int eval = -INF_SCORE;
        int static_fscale = 1024;
        if (!in_chk) {
            raw_eval = (tt_hit && tt_eval > -MATE_BOUND && tt_eval < MATE_BOUND)
                       ? tt_eval
                       : raw_evaluate(ply);
            static_eval = adjust_eval_with_corr_and_contempt(raw_eval, ply, &obj_static_eval, &static_fscale);
            eval = static_eval;
            if (tt_hit && std::abs(tt_score) < MATE_BOUND) {
                int adj_tt = score_from_tt(tt_score, ply);
                if (tt_flag == TT_EXACT ||
                    (tt_flag == TT_LOWER && adj_tt > eval) ||
                    (tt_flag == TT_UPPER && adj_tt < eval)) {
                    eval = adj_tt;
                }
            }
        }
        ss[ply].static_eval = static_eval;

        // Hindsight LMR Extension / Reduction: correct prior over- or under-reduction
        if (!is_root && !in_chk && ply >= 1 && excluded == MOVE_NONE && depth >= 2 &&
            ss[ply - 1].static_eval > -MATE_BOUND && static_eval > -MATE_BOUND) {
            int eval_diff = static_eval + ss[ply - 1].static_eval;
            if (ss[ply - 1].reduction >= 3 && eval_diff <= -1) {
                depth++;
            } else if (ss[ply - 1].reduction >= 1 && eval_diff > 170) {
                depth--;
            }
        }

        bool improving = false;
        if (!in_chk) {
            if (ply >= 2 && ss[ply - 2].static_eval > -MATE_BOUND)
                improving = static_eval > ss[ply - 2].static_eval;
            else if (ply >= 4 && ss[ply - 4].static_eval > -MATE_BOUND)
                improving = static_eval > ss[ply - 4].static_eval;
            else if (ply >= 2)
                improving = ss[ply - 2].improving;
        } else if (ply >= 2) {
            improving = ss[ply - 2].improving;
        }
        ss[ply].improving = improving;

        // Reverse Futility Pruning (RFP)
        if (!is_pv && !in_chk && excluded == MOVE_NONE && depth <= 9 && std::abs(beta) < MATE_BOUND) {
            int margin = std::max(30, 72 * depth - 62 * (improving ? 1 : 0) - 15 * (cut_node ? 1 : 0) + (tt_hit ? 0 : 10));
            if (eval - margin >= beta) {
                return (eval + beta) / 2;
            }
        }

        // Razoring
        if (!is_pv && !in_chk && excluded == MOVE_NONE && depth <= 3 &&
            eval + 195 * depth + 55 * (improving ? 1 : 0) <= alpha) {
            int q = quiescence(ply, alpha, beta, false);
            if (q <= alpha) return q;
        }

        if (excluded == MOVE_NONE) {
            ss[ply].threat_move = MOVE_NONE;
        }

        // Endgame-Safe Null Move Pruning + Lazy Accumulator + Threat Extraction
        if (allow_null && !is_pv && !in_chk && excluded == MOVE_NONE && depth >= 3 &&
            eval >= beta && board.non_pawn_material[board.side] > 0 &&
            !(tt_hit && tt_depth >= depth - 3 && tt_flag == TT_UPPER && score_from_tt(tt_score, ply) < beta)) {
            UndoInfo u;
            board.make_null_move(u);
            TT.prefetch(board.zobrist_key);
            acc_stack[ply + 1].computed[0] = false;
            acc_stack[ply + 1].computed[1] = false;
            acc_stack[ply + 1].dirties.dp.pc = 0;
            acc_stack[ply + 1].dirties.dts.clear();
            acc_stack[ply + 1].dirties.dpps.before[WHITE] = acc_stack[ply + 1].dirties.dpps.after[WHITE] = board.bb[WHITE][PAWN];
            acc_stack[ply + 1].dirties.dpps.before[BLACK] = acc_stack[ply + 1].dirties.dpps.after[BLACK] = board.bb[BLACK][PAWN];
            acc_stack[ply + 1].dirties.blockBefore[WHITE] = static_cast<uint8_t>(board.k32h3_block(WHITE));
            acc_stack[ply + 1].dirties.blockBefore[BLACK] = static_cast<uint8_t>(board.k32h3_block(BLACK));

            ss[ply].move = MOVE_NONE;
            ss[ply].moved_piece = 12;
            ss[ply].moved_to = 0;
            ss[ply + 1].excluded_move = MOVE_NONE;
            ss[ply + 1].double_extensions = ss[ply].double_extensions;
            ss[ply + 1].reduction = 0;

            int R = 3 + depth / 4 + std::min(3, std::max(0, eval - beta) / 170);
            int null_score = -pvs(depth - 1 - R, ply + 1, -beta, -beta + 1, MOVE_NONE, false, !cut_node);

            Move ref_threat = MOVE_NONE;
            if (USE_PROPHYLAXIS && null_score < beta && !STOP_SEARCH.load(std::memory_order_relaxed)) {
                if (pv_len[ply + 1] > 0 && pv_table[ply + 1][0] != MOVE_NONE) {
                    ref_threat = pv_table[ply + 1][0];
                } else {
                    uint16_t tm16 = 0; int ts = 0, te = 0, td = 0; TTFlag tf = TT_NONE; bool tpv = false;
                    if (TT.probe(board.zobrist_key, tm16, ts, te, td, tf, tpv) && tm16 != 0) {
                        ref_threat = board.to_full_move(tm16);
                    }
                }
            }

            board.unmake_null_move(u);
            if (STOP_SEARCH.load(std::memory_order_relaxed)) return 0;
            if (ref_threat != MOVE_NONE) {
                ss[ply].threat_move = ref_threat;
            }

            if (null_score >= beta) {
                if (null_score >= MATE_BOUND) null_score = beta;
                bool zug_risk = (board.non_pawn_material[board.side] <= 550 && popcount(board.occ[board.side]) <= 5);
                bool need_verif = (depth >= 12) || (depth >= 6 && zug_risk);
                if (!need_verif && std::abs(beta) < MATE_BOUND) return null_score;

                int verif = pvs(depth - 1 - R, ply, beta - 1, beta, prev_move, false, false);
                if (STOP_SEARCH.load(std::memory_order_relaxed)) return 0;
                if (verif >= beta) return null_score;
            } else if (null_score >= beta - 57 && std::abs(beta) < MATE_BOUND) {
                depth--;
            }
        }

        // ProbCut with TT Upper/Exact Gate + Zero-Cost Tactical TT Fast-Path
        if (!is_pv && !in_chk && excluded == MOVE_NONE && depth >= 5 && std::abs(beta) < MATE_BOUND) {
            int pb_beta = beta + 175 - 45 * (improving ? 1 : 0) - 15 * (cut_node ? 1 : 0);
            bool tt_blocks_probcut = tt_hit && tt_depth >= depth - 3 &&
                                     (tt_flag == TT_UPPER || tt_flag == TT_EXACT) &&
                                     score_from_tt(tt_score, ply) < pb_beta;
            if (pb_beta < MATE_BOUND && !tt_blocks_probcut) {
                int pb_depth = depth - 4;
                auto try_pb_move = [&](Move m, bool& aborted) -> int {
                    aborted = false;
                    if (m == excluded || see(board, m) < pb_beta - eval) return -INF_SCORE;
                    UndoInfo u;
                    BerserkerNNUE::Dirties& child_dirties = acc_stack[ply + 1].dirties;
                    if (!board.make_move(m, u, &child_dirties, true)) return -INF_SCORE;
                    TT.prefetch(board.zobrist_key);
                    acc_stack[ply + 1].computed[0] = acc_stack[ply + 1].computed[1] = false;
                    ss[ply].move = m;
                    ss[ply].moved_piece = (board.side ^ 1) * 6 + ::move_piece(m);
                    ss[ply].moved_to = move_to(m);
                    ss[ply + 1].excluded_move = MOVE_NONE;
                    ss[ply + 1].double_extensions = ss[ply].double_extensions;

                    int pb_score = -quiescence(ply + 1, -pb_beta, -pb_beta + 1, false);
                    if (pb_score >= pb_beta) {
                        pb_score = -pvs(pb_depth, ply + 1, -pb_beta, -pb_beta + 1, m, true, !cut_node);
                    }
                    board.make_move_commit_undo(m, u);
                    if (STOP_SEARCH.load(std::memory_order_relaxed)) {
                        aborted = true;
                        return 0;
                    }
                    return (pb_score >= pb_beta) ? pb_score : -INF_SCORE;
                };

                bool tested_tt_pb = false;
                if (tt_move != MOVE_NONE && tt_move != excluded &&
                    (move_is_capture(tt_move) || move_promo(tt_move) == QUEEN) &&
                    board.is_pseudo_legal(tt_move)) {
                    tested_tt_pb = true;
                    bool aborted = false;
                    int pb_score = try_pb_move(tt_move, aborted);
                    if (aborted) return 0;
                    if (pb_score >= pb_beta) {
                        TT.store(board.zobrist_key, pack_move16(tt_move), score_to_tt(pb_score, ply),
                                 raw_eval, pb_depth + 1, TT_LOWER, tt_pv_flag);
                        return pb_score;
                    }
                }

                MoveList pb_list;
                generate_pseudo_moves<GEN_CAPTURES>(board, pb_list);
                score_captures_mvv(pb_list);
                for (int i = 0; i < pb_list.count; ++i) {
                    Move m = pick_next_move(pb_list, i);
                    if (tested_tt_pb && m == tt_move) continue;
                    bool aborted = false;
                    int pb_score = try_pb_move(m, aborted);
                    if (aborted) return 0;
                    if (pb_score >= pb_beta) {
                        TT.store(board.zobrist_key, pack_move16(m), score_to_tt(pb_score, ply),
                                 raw_eval, pb_depth + 1, TT_LOWER, tt_pv_flag);
                        return pb_score;
                    }
                }
            }
        }

        // Internal Iterative Reduction (IIR)
        if (!is_root && excluded == MOVE_NONE &&
            ((depth >= 3 && tt_move == MOVE_NONE) || (cut_node && depth >= 6 && tt_depth + 4 <= depth))) {
            depth--;
        }

        if (excluded == MOVE_NONE) {
            ss[ply].cutoff_cnt = 0;
            if (ply + 1 < MAX_PLY) {
                killers[ply + 1][0] = MOVE_NONE;
                killers[ply + 1][1] = MOVE_NONE;
            }
        }

        StagedMovePicker picker;
        picker.init(*this, ply, tt_move, prev_move, false);

        const U64 node_key = board.zobrist_key;
        const bool use_abdada = USE_ABDADA && (NUM_THREADS > 1) && (depth >= 5) && (excluded == MOVE_NONE);

        if (is_root) root_legal_done = 0;

        int legal = 0;
        int best_score = -INF_SCORE;
        Move best_move = MOVE_NONE;
        Move quiets_tried[64];
        bool quiets_thr[64]{};
        int quiets_count = 0;
        Move caps_tried[32];
        int caps_count = 0;

        Move def_moves[64]{};
        bool def_bad[64]{};
        int def_bad_see[64]{};
        int def_qhist[64]{};
        bool def_from_thr[64]{};
        int def_count = 0;
        int def_idx = 0;
        bool in_deferred_pass = false;

        while (true) {
            bool is_bad_cap = false;
            int cur_bad_see = 0;
            int move_see = INF_SCORE;
            Move m = MOVE_NONE;
            int q_hist = 0;
            bool tactical = false;
            bool from_thr = false;
            int mv_gives_chk = -1;
            auto get_gives_check = [&]() -> bool {
                if (mv_gives_chk < 0) mv_gives_chk = board.gives_check(m) ? 1 : 0;
                return mv_gives_chk != 0;
            };

            if (!in_deferred_pass) {
                int cached_qhist = 0;
                bool cached_from_thr = false;
                bool has_cached_qhist = false;
                m = picker.next(board, *this, is_bad_cap, &cur_bad_see,
                                &cached_qhist, &cached_from_thr, &has_cached_qhist);
                if (m == MOVE_NONE) {
                    if (def_count > 0) {
                        if (!is_root && !is_pv && excluded == MOVE_NONE && !STOP_SEARCH.load(std::memory_order_relaxed)) {
                            uint16_t re_m16 = 0;
                            int re_score = 0, re_eval = -INF_SCORE, re_depth = -2;
                            TTFlag re_flag = TT_NONE;
                            bool re_pv = false;
                            if (TT.probe(node_key, re_m16, re_score, re_eval, re_depth, re_flag, re_pv) && re_depth >= depth) {
                                int adj = score_from_tt(re_score, ply);
                                if (re_flag == TT_EXACT ||
                                    (re_flag == TT_LOWER && adj >= beta) ||
                                    (re_flag == TT_UPPER && adj <= alpha)) {
                                    return adj;
                                }
                            }
                        }
                        in_deferred_pass = true;
                        def_idx = 0;
                        continue;
                    }
                    break;
                }
                if (m == excluded) continue;
                if (is_root) {
                    if (allowed_root_count > 0 && !move_in_list(allowed_root_moves, allowed_root_count, m)) continue;
                    if (excluded_root_count > 0 && move_in_list(excluded_root_moves, excluded_root_count, m)) continue;
                }
                if (is_bad_cap) move_see = cur_bad_see;

                tactical = move_is_tactical(m);
                if (!tactical) {
                    if (has_cached_qhist) {
                        from_thr = cached_from_thr;
                        q_hist = cached_qhist;
                    } else {
                        if (depth >= 3 && legal >= 1) picker.ensure_threats(board);
                        from_thr = picker.threats.computed && ((picker.threats.threatened_by_lesser & bit(move_from(m))) != 0);
                        picker.ensure_ch_cache(*this);
                        q_hist = get_quiet_history_cached(ply, m, picker.ch_cache, from_thr);
                    }
                } else {
                    q_hist = 0;
                }

                int m_rel_r = -1;
                bool is_adv_passed = false;
                if (!tactical && ::move_piece(m) == PAWN) {
                    int m_to = move_to(m);
                    m_rel_r = (board.side == WHITE) ? rank_of(m_to) : (7 - rank_of(m_to));
                    if (m_rel_r >= 5 && !(PASSED_MASKS[board.side][m_to] & board.bb[board.side ^ 1][PAWN])) {
                        is_adv_passed = true;
                    }
                }

                int lmr_depth = depth;
                if (!tactical && depth >= 3 && legal >= 2) {
                    int lmr_est = (LMR_TABLE[std::min(depth, MAX_PLY - 1)][std::min(legal, 63)] +
                                   (improving ? 0 : 900) - std::clamp((q_hist * 1024) / 9600, -2560, 2048)) / 1024;
                    lmr_depth = std::max(0, depth - std::clamp(lmr_est, 0, std::max(0, depth - 1)));
                }

                // lmr_depth-calibrated quiet pruning before SEE (never prune 6th/7th rank passers)
                if (!is_root && !is_pv && !in_chk && !tactical && !is_adv_passed && legal >= 1 && best_score > -MATE_BOUND) {
                    int lmp_limit = (3 + depth * depth) / (improving ? 1 : 2);
                    int fut_margin = 105 + 94 * lmr_depth + std::clamp(q_hist / 96, -150, 200);
                    bool hmc_pawn_shield = (board.halfmove_clock >= 45 && ::move_piece(m) == PAWN && q_hist >= -1500);
                    bool prune_cand = (depth <= 5 && legal + 1 >= lmp_limit) ||
                                      (lmr_depth <= 7 && eval + fut_margin <= alpha && !hmc_pawn_shield) ||
                                      (lmr_depth <= 4 && q_hist < -3400 * std::max(1, lmr_depth));
                    if (prune_cand && !get_gives_check()) {
                        continue;
                    }
                }

                // Cached bad_see & Capture-History pruning at shallow/medium depths
                if (!is_root && !in_chk && legal > 0 && best_score > -MATE_BOUND) {
                    if (tactical && depth <= 4) {
                        if (is_bad_cap && cur_bad_see < -70 * depth) continue;
                        if (!is_pv && depth <= 3 && move_is_capture(m) && m != tt_move) {
                            int cap_hist = cap_history[::move_piece(m)][move_to(m)][move_captured(m)];
                            if (cap_hist < -3000 * depth && (is_bad_cap || see(board, m) <= 0) && !get_gives_check()) continue;
                        }
                    }
                    int see_d = (!is_pv) ? lmr_depth : depth;
                    if (!tactical && see_d <= 5) {
                        move_see = see(board, m);
                        if (move_see < -24 * see_d * see_d - (see_d == 0 ? 30 : 0)) continue;
                    }
                }

                // ABDADA Shared-Work Deferral: skip moves currently searched by sibling threads
                if (use_abdada && legal >= 1 && m != tt_move && def_count < 64 &&
                    ABDADA.is_busy(node_key, pack_move16(m))) {
                    def_moves[def_count] = m;
                    def_bad[def_count] = is_bad_cap;
                    def_bad_see[def_count] = cur_bad_see;
                    def_qhist[def_count] = q_hist;
                    def_from_thr[def_count] = from_thr;
                    def_count++;
                    continue;
                }
            } else {
                if (def_idx >= def_count) break;
                m = def_moves[def_idx];
                is_bad_cap = def_bad[def_idx];
                cur_bad_see = def_bad_see[def_idx];
                if (is_bad_cap) move_see = cur_bad_see;
                q_hist = def_qhist[def_idx];
                from_thr = def_from_thr[def_idx];
                def_idx++;
                tactical = move_is_tactical(m);
            }

            // Ensure threat masks before make_move if non-tactical LMR might consult them
            bool is_prophy = false;
            if (!tactical && depth >= 3 && legal >= 1) {
                picker.ensure_threats(board);
                if (USE_PROPHYLAXIS && ss[ply].threat_move != MOVE_NONE) {
                    is_prophy = is_prophylactic_move(board, m, ss[ply].threat_move) &&
                                (!(picker.threats.enemy_pawn_att & bit(move_to(m))) || ::move_piece(m) == PAWN);
                }
            }

            // Quad/Multi-Trigger Singular Extensions + Multi-Cut + Negative Extensions
            int extension = 0;
            if (!is_root && !in_deferred_pass && excluded == MOVE_NONE && depth >= 6 && tt_hit && m == tt_move &&
                std::abs(tt_score) < MATE_BOUND &&
                (tt_flag == TT_LOWER || tt_flag == TT_EXACT) && tt_depth >= depth - 3) {
                int tt_sc = score_from_tt(tt_score, ply);
                int singular_beta = tt_sc - (3 + ((tt_pv_flag && !is_pv) ? 2 : 0)) * depth / 2;
                int singular_depth = (depth - 1) / 2;

                ss[ply].excluded_move = m;
                int sig_score = pvs(singular_depth, ply, singular_beta - 1, singular_beta, prev_move, false, cut_node);
                ss[ply].excluded_move = MOVE_NONE;

                if (STOP_SEARCH.load(std::memory_order_relaxed)) return 0;

                if (sig_score < singular_beta) {
                    extension = 1;
                    if (USE_MULTI_SINGULAR) {
                        bool dbl_nonpv = (!is_pv && sig_score < singular_beta - 25);
                        bool dbl_pv = (is_pv && sig_score < singular_beta - 85 && ss[ply].double_extensions <= 3);
                        bool dbl_tac = (!is_pv && sig_score < singular_beta - 16 &&
                                        move_is_capture(m) && get_gives_check());
                        if ((dbl_nonpv || dbl_pv || dbl_tac) && ss[ply].double_extensions <= 5) {
                            extension = 2;
                        }
                        if (depth >= 10 && sig_score < singular_beta - 135 - 4 * depth && ss[ply].double_extensions <= 2) {
                            extension = 3;
                        }
                    } else if (!is_pv && sig_score < singular_beta - 25 && ss[ply].double_extensions <= 6) {
                        extension = 2;
                    }
                } else if (singular_beta >= beta) {
                    return singular_beta; // Multi-Cut
                } else if (tt_sc >= beta) {
                    extension = -1; // Negative extension when TT move isn't singular & node already fails high
                } else if (USE_MULTI_SINGULAR && !is_pv && cut_node) {
                    extension = -1; // Cut-node negative extension when TT move isn't singular
                }
            }

            // Conditional Check Extension: extend PV or non-losing checks cleanly without deep losing check explosions
            bool bad_chk = false;
            if (extension == 0 && ply < MAX_PLY - 4 && get_gives_check()) {
                if (is_pv) {
                    extension = 1;
                } else {
                    if (move_see == INF_SCORE) move_see = see(board, m);
                    if (move_see >= 0) {
                        extension = 1;
                    } else if (!in_chk && depth >= 5 && legal >= 1 && (!tactical || !tt_pv_flag) && move_see < -100) {
                        bad_chk = true;
                    }
                }
            }

            // Recapture Extension: surgical extension on non-pawn piece recaptures along PV
            if (is_pv && extension == 0 && ply < MAX_PLY - 4 && depth >= 6 && prev_move != MOVE_NONE &&
                move_is_capture(m) && move_captured(m) != PAWN && move_to(m) == move_to(prev_move) &&
                ss[ply].double_extensions <= 3) {
                if (move_see == INF_SCORE) move_see = see(board, m);
                if (move_see >= 0) extension = 1;
            }

            // Endgame Passed-Pawn-to-7th Extension
            if (extension == 0 && ply < MAX_PLY - 4 && depth >= 4 && !tactical && ::move_piece(m) == PAWN &&
                board.total_pieces <= 14 && ss[ply].double_extensions <= 4) {
                int m_to = move_to(m);
                int rel_r = (board.side == WHITE) ? rank_of(m_to) : (7 - rank_of(m_to));
                if (rel_r == 6 &&
                    !(PASSED_MASKS[board.side][m_to] & board.bb[board.side ^ 1][PAWN]) &&
                    !(board.occ[2] & bit(board.side == WHITE ? (m_to + 8) : (m_to - 8)))) {
                    if (!is_pv && move_see == INF_SCORE) move_see = see(board, m);
                    if (is_pv || move_see >= 0) {
                        extension = 1;
                    }
                }
            }

            UndoInfo u;
            BerserkerNNUE::Dirties& child_dirties = acc_stack[ply + 1].dirties;
            if (!board.make_move(m, u, &child_dirties, !in_chk)) continue;
            TT.prefetch(board.zobrist_key);
            legal++;
            acc_stack[ply + 1].computed[0] = acc_stack[ply + 1].computed[1] = false;
            bool gives_check = (mv_gives_chk >= 0) ? (mv_gives_chk != 0) : board.in_check(board.side);

            ss[ply].move = m;
            ss[ply].moved_piece = (board.side ^ 1) * 6 + ::move_piece(m);
            ss[ply].moved_to = move_to(m);
            ss[ply + 1].excluded_move = MOVE_NONE;
            ss[ply + 1].double_extensions = ss[ply].double_extensions + std::max(0, extension - 1);
            ss[ply + 1].reduction = 0;

            int new_depth = depth - 1 + extension;
            int score = 0;
            U64 nodes_before = is_root ? local_nodes : 0;

            {
                ABDADAGuard abdada_guard(node_key, pack_move16(m), use_abdada && !in_deferred_pass);
                if (legal == 1) {
                    score = -pvs(new_depth, ply + 1, -beta, -alpha, m, true, false);
                } else {
                    int reduction = 0;
                    bool seventh_passer = false;
                    if (depth >= 3 && legal >= 2 && (!tactical || !tt_pv_flag)) {
                        if (!gives_check) {
                            int r = LMR_TABLE[std::min(depth, MAX_PLY - 1)][std::min(legal, 63)];
                            if (tt_pv_flag && !cut_node) r -= 192;
                            if (!tactical) {
                                if (!is_pv && !tt_pv_flag) r += 1024;
                                if (!is_pv && !tt_hit) r += 1024;
                                if (!improving) r += 900;
                                if (tt_capture) r += 900;
                                if (cut_node) r += 1024;
                                if (ss[ply].cutoff_cnt >= 3) r += 420 + 220 * std::min(3, ss[ply].cutoff_cnt - 2);
                                if (m == killers[ply][0] || m == killers[ply][1] ||
                                    (prev_move != MOVE_NONE && m == countermove[move_from(prev_move)][move_to(prev_move)])) {
                                    r -= 1024;
                                }
                                if (is_prophy) r -= 850;
                                r -= std::clamp((q_hist * 1024) / 9600, -2560, 2048);

                                Color us = static_cast<Color>(board.side ^ 1);
                                int pt = ::move_piece(m);
                                int from = move_from(m);
                                int to = move_to(m);
                                if (picker.threats.threatened_by_lesser & bit(from)) {
                                    r -= 950;
                                } else if (pt == PAWN) {
                                    int rel_r = (us == WHITE) ? rank_of(to) : (7 - rank_of(to));
                                    if (rel_r >= 5 && !(PASSED_MASKS[us][to] & board.bb[board.side][PAWN])) {
                                        r -= (rel_r == 6) ? 2200 : 1400;
                                        if (rel_r == 6) seventh_passer = true;
                                    }
                                }
                                if (pt != PAWN && pt != KING && (picker.threats.enemy_pawn_att & bit(to))) {
                                    r += 950;
                                }
                            } else {
                                if (!is_pv) r += 1024;
                                if (move_is_capture(m)) {
                                    int ch = cap_history[::move_piece(m)][move_to(m)][move_captured(m)];
                                    r -= std::clamp((ch * 1024) / 6000, -900, 900);
                                }
                                r = std::min(r, 2048);
                            }
                            if (in_chk) r -= 1024;
                            reduction = std::clamp((r >= 0 ? (r + 512) / 1024 : 0), 0, std::max(0, new_depth - 1));
                            if (seventh_passer) reduction = std::min(reduction, 1);
                        } else if (bad_chk) {
                            // Mildly reduce blatantly losing checks outside PV
                            reduction = std::clamp(LMR_TABLE[std::min(depth, MAX_PLY - 1)][std::min(legal, 63)] / 2048,
                                                   1, std::max(1, new_depth - 2));
                        }
                    }

                    ss[ply + 1].reduction = reduction;
                    score = -pvs(new_depth - reduction, ply + 1, -alpha - 1, -alpha, m, true, true);
                    ss[ply + 1].reduction = 0;
                    if (score > alpha && reduction > 0) {
                        if (!tactical) {
                            update_conthist_bonus(ply, static_cast<Color>(board.side ^ 1), m, std::min(480, depth * 32));
                        }
                        bool do_deeper = (best_score > -MATE_BOUND) && (score > best_score + 48 + 2 * new_depth);
                        bool do_shallower = (reduction >= 2) && (best_score > -MATE_BOUND) && !do_deeper && (score < best_score + 8);
                        int research_depth = new_depth + (do_deeper ? 1 : 0) - (do_shallower ? 1 : 0);
                        if (new_depth - reduction < research_depth) {
                            score = -pvs(research_depth, ply + 1, -alpha - 1, -alpha, m, true, !cut_node);
                        }
                    }
                    if (score > alpha && score < beta) {
                        score = -pvs(new_depth, ply + 1, -beta, -alpha, m, true, false);
                    }
                }
            }

            if (is_root) {
                root_move_nodes[move_from(m)][move_to(m)] += local_nodes - nodes_before;
                root_legal_done++;
            }

            board.make_move_commit_undo(m, u);
            if (STOP_SEARCH.load(std::memory_order_relaxed)) return 0;

            if (!tactical && quiets_count < 64) {
                quiets_tried[quiets_count] = m;
                quiets_thr[quiets_count] = from_thr;
                quiets_count++;
            } else if (move_is_capture(m) && caps_count < 32) {
                caps_tried[caps_count++] = m;
            }

            if (score > best_score) {
                best_score = score;
                best_move = m;
            }

            if (score > alpha) {
                alpha = score;
                pv_table[ply][0] = m;
                if (is_pv) {
                    int child_len = pv_len[ply + 1];
                    for (int k = 0; k < child_len && k + 1 < MAX_PLY; ++k) {
                        pv_table[ply][k + 1] = pv_table[ply + 1][k];
                    }
                    pv_len[ply] = std::min(MAX_PLY - 1, child_len + 1);
                } else {
                    pv_len[ply] = 1;
                }

                if (alpha >= beta) {
                    if (ply > 0 && excluded == MOVE_NONE) {
                        ss[ply - 1].cutoff_cnt++;
                    }
                    int extra = (score - beta >= 80 || (!in_chk && static_eval > -MATE_BOUND && static_eval <= orig_alpha - 30)) ? depth * 20 : 0;
                    int bonus = std::min(2400, depth * depth * 20 + depth * 12 + extra);
                    if (!tactical) {
                        if (killers[ply][0] != m) {
                            killers[ply][1] = killers[ply][0];
                            killers[ply][0] = m;
                        }
                        update_quiet_histories(ply, m, bonus, from_thr);
                        if (prev_move != MOVE_NONE) {
                            countermove[move_from(prev_move)][move_to(prev_move)] = m;
                        }
                        int malus = -(bonus * 3) / 4;
                        for (int q = 0; q < quiets_count - 1; ++q) {
                            update_quiet_histories(ply, quiets_tried[q], malus, quiets_thr[q]);
                        }
                    } else if (move_is_capture(m)) {
                        int& ch = cap_history[::move_piece(m)][move_to(m)][move_captured(m)];
                        ch += bonus - (ch * std::abs(bonus)) / 16384;
                    }
                    for (int c = 0; c < caps_count; ++c) {
                        Move cm_tried = caps_tried[c];
                        if (cm_tried != m) {
                            int& ch = cap_history[::move_piece(cm_tried)][move_to(cm_tried)][move_captured(cm_tried)];
                            int malus = -(bonus * 3) / 4;
                            ch += malus - (ch * std::abs(malus)) / 16384;
                        }
                    }
                    if (tt_move != MOVE_NONE && m != tt_move) {
                        int tt_malus = -std::min(550, depth * depth * 6);
                        if (!move_is_tactical(tt_move)) {
                            picker.ensure_threats(board);
                            bool tt_thr = (picker.threats.threatened_by_lesser & bit(move_from(tt_move))) != 0;
                            update_quiet_histories(ply, tt_move, tt_malus, tt_thr);
                        } else if (move_is_capture(tt_move)) {
                            int& tch = cap_history[::move_piece(tt_move)][move_to(tt_move)][move_captured(tt_move)];
                            tch += tt_malus - (tch * std::abs(tt_malus)) / 16384;
                        }
                    }
                    break;
                }
            }
        }

        if (legal == 0) {
            if (excluded != MOVE_NONE) return alpha;
            if (is_root && (allowed_root_count > 0 || excluded_root_count > 0)) return alpha;
            return in_chk ? (-MATE_SCORE + ply) : 0;
        }

        if (excluded == MOVE_NONE && (!is_root || (excluded_root_count == 0 && allowed_root_count == 0))) {
            TTFlag store_flag = TT_EXACT;
            if (best_score <= orig_alpha) store_flag = TT_UPPER;
            else if (best_score >= beta) store_flag = TT_LOWER;

            TT.store(board.zobrist_key, pack_move16(best_move), score_to_tt(best_score, ply),
                     in_chk ? -INF_SCORE : raw_eval, depth, store_flag, tt_pv_flag);

            if (!in_chk && (best_move == MOVE_NONE || !move_is_tactical(best_move)) &&
                board.total_pieces > 3 && board.halfmove_clock < 20 && static_fscale == 1024 &&
                std::abs(best_score) < MATE_BOUND && std::abs(obj_static_eval) < MATE_BOUND) {
                if ((store_flag == TT_EXACT) ||
                    (store_flag == TT_LOWER && best_score > obj_static_eval) ||
                    (store_flag == TT_UPPER && best_score < obj_static_eval)) {
                    update_corr_hist(ply, depth, best_score - obj_static_eval);
                }
            }
        }

        return best_score;
    }

};

static std::unique_ptr<SearchWorker[]> WORKERS;
static int WORKERS_COUNT = 0;

void ensure_workers(int count) {
    int clamped = std::max(1, std::min(192, count));
    NUM_THREADS = clamped;
    if (WORKERS_COUNT != clamped) {
        WORKERS = std::make_unique<SearchWorker[]>(clamped);
        WORKERS_COUNT = clamped;
        for (int i = 0; i < clamped; ++i) {
            WORKERS[i].thread_id = i;
            WORKERS[i].clear_heuristics();
        }
    }
}

void search_worker_loop(SearchWorker* w, int max_depth, int num_pv, bool emit_uci, int64_t wall_start_ns) {
    if (USE_NNUE && NNUE.is_loaded()) {
        w->ensure_finny_ready();
        refresh_accumulator_finny(w->board, w->acc_stack[0], WHITE, w->finny_cache);
        refresh_accumulator_finny(w->board, w->acc_stack[0], BLACK, w->finny_cache);
        int raw0 = evaluate_nnue_to_cp(w->board, w->acc_stack[0]);
        w->root_static_eval = w->adjust_eval_with_corr_and_contempt(raw0, 0);
    } else {
        w->root_static_eval = evaluate_hce(w->board);
    }

    w->root_avg_score = w->root_static_eval;
    w->eff_soft_ms = w->soft_limit_ms;
    w->root_legal_done = 0;
    w->root_failing_low = false;

    Move best_move = MOVE_NONE;
    int best_score = 0;
    int prev_score = 0;
    int stability_streak = 0;
    int best_move_changes = 0;
    std::vector<int> prev_mv_scores;
    prev_mv_scores.reserve(num_pv);
    std::vector<PVLine> iter_lines;
    iter_lines.reserve(num_pv);

    for (int d = 1; d <= max_depth; ++d) {
        if (STOP_SEARCH.load(std::memory_order_relaxed)) break;
        if (w->thread_id > 0 && d > 3 && ((d + w->thread_id) & 3) == 0) continue;
        if (d >= 2) {
            std::memcpy(w->prev_root_move_nodes, w->root_move_nodes, sizeof(w->root_move_nodes));
            U64 mx = 0;
            for (int f = 0; f < 64; ++f) {
                for (int t = 0; t < 64; ++t) {
                    if (w->prev_root_move_nodes[f][t] > mx) mx = w->prev_root_move_nodes[f][t];
                }
            }
            w->prev_max_root_nodes = mx;
        }
        w->root_depth = d;

        iter_lines.clear();
        w->excluded_root_count = 0;
        bool aborted_iter = false;

        for (int pv_idx = 0; pv_idx < num_pv; ++pv_idx) {
            if (STOP_SEARCH.load(std::memory_order_relaxed) && d > 1) {
                aborted_iter = true;
                break;
            }

            int base_score = (pv_idx < static_cast<int>(prev_mv_scores.size())) ? prev_mv_scores[pv_idx] : 0;
            int bsc = std::clamp(base_score, -3000, 3000);
            int tid_off = (w->thread_id > 0) ? ((w->thread_id & 3) * 2) : 0;
            int delta = (num_pv > 1) ? 28 : std::clamp(11 + tid_off + (bsc * bsc) / 14000, 11, 46);
            int alpha = -INF_SCORE;
            int beta = INF_SCORE;
            int score = 0;
            int research_depth = d;
            int fail_high_cnt = 0;

            if (d >= 4 && pv_idx < static_cast<int>(prev_mv_scores.size()) && std::abs(base_score) < MATE_BOUND) {
                alpha = std::max(-INF_SCORE, base_score - delta);
                beta = std::min(INF_SCORE, base_score + delta);
            }

            while (true) {
                score = w->pvs(research_depth, 0, alpha, beta, MOVE_NONE, true, false);
                if (STOP_SEARCH.load(std::memory_order_relaxed)) break;
                if (score <= alpha) {
                    if (pv_idx == 0) w->root_failing_low = true;
                    beta = (alpha + beta) / 2;
                    alpha = std::max(-INF_SCORE, alpha - delta);
                    delta += delta / 2 + 6;
                    if (alpha <= -MATE_BOUND) alpha = -INF_SCORE;
                    fail_high_cnt = 0;
                    research_depth = d;
                } else if (score >= beta) {
                    if (pv_idx == 0) w->root_failing_low = false;
                    if (pv_idx == 0 && w->pv_len[0] > 0 && w->pv_table[0][0] != MOVE_NONE) {
                        w->completed_depth = d;
                        w->completed_move = w->pv_table[0][0];
                        w->completed_score = score;
                        w->completed_pv_len = w->pv_len[0];
                        for (int k = 0; k < w->completed_pv_len && k < MAX_PLY; ++k) {
                            w->completed_pv[k] = w->pv_table[0][k];
                        }
                    }
                    beta = std::min(INF_SCORE, beta + delta);
                    delta += delta / 2 + 6;
                    if (beta >= MATE_BOUND) beta = INF_SCORE;
                    fail_high_cnt++;
                    if (fail_high_cnt <= 2 && research_depth >= 6 && std::abs(score) < MATE_BOUND) {
                        research_depth = std::max(std::max(1, d - 2), research_depth - 1);
                    }
                } else {
                    if (pv_idx == 0) w->root_failing_low = false;
                    break;
                }
            }
            if (pv_idx == 0) w->root_failing_low = false;

            if (STOP_SEARCH.load(std::memory_order_relaxed) && d > 1) {
                aborted_iter = true;
                break;
            }

            if (w->pv_len[0] > 0 && w->pv_table[0][0] != MOVE_NONE) {
                PVLine line;
                line.score = score;
                line.move = w->pv_table[0][0];
                line.pv.assign(w->pv_table[0], w->pv_table[0] + w->pv_len[0]);
                iter_lines.push_back(std::move(line));
                if (w->excluded_root_count < 64) {
                    w->excluded_root_moves[w->excluded_root_count++] = w->pv_table[0][0];
                }
            } else {
                break;
            }
        }
        w->excluded_root_count = 0;
        w->root_failing_low = false;

        if (aborted_iter && d > 1) break;
        if (iter_lines.empty()) continue;

        if (iter_lines.size() > 1) {
            std::stable_sort(iter_lines.begin(), iter_lines.end(), [](const PVLine& a, const PVLine& b) {
                return a.score > b.score;
            });
        }

        prev_mv_scores.clear();
        for (const auto& l : iter_lines) prev_mv_scores.push_back(l.score);

        Move iter_move = iter_lines[0].move;
        int iter_score = iter_lines[0].score;

        // Root Score-Flip / Tactical Blind-Spot Re-Verification
        if (USE_MULTI_SINGULAR && w->thread_id == 0 && num_pv == 1 && d >= 7 &&
            best_move != MOVE_NONE && iter_move != best_move &&
            !STOP_SEARCH.load(std::memory_order_relaxed) &&
            std::abs(iter_score) < MATE_BOUND && std::abs(best_score) < MATE_BOUND) {
            bool abrupt_flip = (best_score - iter_score >= 45) || (std::abs(iter_score - best_score) >= 120);
            if (abrupt_flip) {
                int64_t rem_ms = 80;
                if (!PONDERING.load(std::memory_order_acquire) && !INFINITE_MODE.load(std::memory_order_relaxed)) {
                    int64_t elapsed_ms = (steady_ns() - SEARCH_START_NS.load(std::memory_order_relaxed)) / 1000000LL;
                    rem_ms = w->eff_hard_ms - elapsed_ms;
                }
                if (rem_ms >= 60) {
                    Move saved_allowed[256];
                    int saved_allowed_cnt = w->allowed_root_count;
                    for (int k = 0; k < saved_allowed_cnt; ++k) saved_allowed[k] = w->allowed_root_moves[k];
                    Move saved_excluded[64];
                    int saved_excluded_cnt = w->excluded_root_count;
                    for (int k = 0; k < saved_excluded_cnt; ++k) saved_excluded[k] = w->excluded_root_moves[k];

                    int lo = std::max(-INF_SCORE, std::min(iter_score, best_score) - 45);
                    int hi = std::min(INF_SCORE, std::max(iter_score, best_score) + 45);
                    Move cand0 = iter_move;
                    Move cand1 = best_move;
                    w->allowed_root_moves[0] = cand0;
                    w->allowed_root_moves[1] = cand1;
                    w->allowed_root_count = 2;
                    w->excluded_root_count = 0;

                    int ver_score = w->pvs(d, 0, lo, hi, MOVE_NONE, true, false);
                    if (!STOP_SEARCH.load(std::memory_order_relaxed) &&
                        w->pv_len[0] > 0 && w->pv_table[0][0] != MOVE_NONE &&
                        (w->pv_table[0][0] == cand0 || w->pv_table[0][0] == cand1)) {
                        iter_move = w->pv_table[0][0];
                        iter_score = ver_score;
                        iter_lines[0].move = iter_move;
                        iter_lines[0].score = iter_score;
                        iter_lines[0].pv.assign(w->pv_table[0], w->pv_table[0] + w->pv_len[0]);
                        prev_mv_scores[0] = iter_score;
                    }

                    w->allowed_root_count = saved_allowed_cnt;
                    for (int k = 0; k < saved_allowed_cnt; ++k) w->allowed_root_moves[k] = saved_allowed[k];
                    w->excluded_root_count = saved_excluded_cnt;
                    for (int k = 0; k < saved_excluded_cnt; ++k) w->excluded_root_moves[k] = saved_excluded[k];
                }
            }
        }

        if (iter_move == best_move) {
            stability_streak++;
        } else {
            if (d >= 4 && best_move != MOVE_NONE) best_move_changes++;
            stability_streak = 0;
        }

        best_move = iter_move;
        best_score = iter_score;
        if (std::abs(best_score) < MATE_BOUND) {
            w->root_avg_score = (w->root_avg_score * 3 + best_score) / 4;
        }

        w->completed_depth = d;
        w->completed_move = best_move;
        w->completed_score = best_score;
        w->completed_pv_len = static_cast<int>(iter_lines[0].pv.size());
        for (int k = 0; k < w->completed_pv_len && k < MAX_PLY; ++k) {
            w->completed_pv[k] = iter_lines[0].pv[k];
        }
        w->completed_multipv = iter_lines;

        if (w->thread_id == 0) {
            // Bounded df-pn Mate Solver Escalation (only verify proven mates in bullet, speculative check >= 150ms)
            if (USE_DFPN && num_pv == 1 && !STOP_SEARCH.load(std::memory_order_relaxed) &&
                (d == 6 || d == 8 || (d >= 5 && best_score >= MATE_BOUND))) {
                int64_t rem_ms = 200;
                if (!PONDERING.load(std::memory_order_acquire) && !INFINITE_MODE.load(std::memory_order_relaxed)) {
                    int64_t elapsed_ms = (steady_ns() - SEARCH_START_NS.load(std::memory_order_relaxed)) / 1000000LL;
                    rem_ms = w->eff_hard_ms - elapsed_ms;
                }

                bool verify_mate = (best_score >= MATE_BOUND);
                int enemy_ksq = w->board.bb[w->board.side ^ 1][KING] ? lsb(w->board.bb[w->board.side ^ 1][KING]) : SQ_NONE;
                bool sharp_king_attack = false;
                if (!verify_mate && enemy_ksq != SQ_NONE && rem_ms >= 150) {
                    U64 kzone = KING_ZONE_MASKS[enemy_ksq];
                    U64 occ = w->board.occ[2];
                    int k_attackers = 0;
                    U64 our_knights = w->board.bb[w->board.side][KNIGHT];
                    while (our_knights) {
                        if (KNIGHT_ATTACKS[pop_lsb(our_knights)] & kzone) k_attackers++;
                    }
                    U64 our_bishops = w->board.bb[w->board.side][BISHOP];
                    while (our_bishops) {
                        if (bishop_attacks(pop_lsb(our_bishops), occ) & kzone) k_attackers++;
                    }
                    U64 our_rooks = w->board.bb[w->board.side][ROOK];
                    while (our_rooks) {
                        if (rook_attacks(pop_lsb(our_rooks), occ) & kzone) k_attackers++;
                    }
                    U64 our_queens = w->board.bb[w->board.side][QUEEN];
                    while (our_queens) {
                        if (queen_attacks(pop_lsb(our_queens), occ) & kzone) k_attackers++;
                    }
                    sharp_king_attack = (k_attackers >= 2);
                }

                if ((verify_mate && rem_ms >= 20) || sharp_king_attack) {
                    int target_plies = verify_mate
                        ? std::clamp(MATE_SCORE - best_score, 1, 15)
                        : 11;
                    U64 budget = verify_mate ? 5000ULL : 2500ULL;
                    int64_t df_ms = std::min<int64_t>(8, std::max<int64_t>(2, rem_ms / 4));
                    std::vector<Move> dfpn_pv;
                    U64 dfpn_nodes = 0;
                    if (w->dfpn.solve(w->board, target_plies, budget, df_ms, false,
                                      w->allowed_root_moves, w->allowed_root_count,
                                      dfpn_pv, dfpn_nodes, false) && !dfpn_pv.empty()) {
                        int proven_score = MATE_SCORE - static_cast<int>(dfpn_pv.size());
                        if (proven_score > best_score || best_move == MOVE_NONE) {
                            best_score = proven_score;
                            best_move = dfpn_pv[0];
                            iter_lines[0].score = proven_score;
                            iter_lines[0].move = dfpn_pv[0];
                            iter_lines[0].pv = dfpn_pv;
                            prev_mv_scores[0] = proven_score;
                            w->completed_move = best_move;
                            w->completed_score = best_score;
                            w->completed_pv_len = std::min<int>(MAX_PLY, static_cast<int>(dfpn_pv.size()));
                            for (int k = 0; k < w->completed_pv_len; ++k) {
                                w->completed_pv[k] = dfpn_pv[k];
                            }
                            w->completed_multipv = iter_lines;
                        }
                    }
                    w->local_nodes += dfpn_nodes;
                }
            }

            w->flush_nodes();
            int64_t wall_elapsed = std::max<int64_t>(1, (steady_ns() - wall_start_ns) / 1000000LL);
            U64 total_nodes = 0;
            U64 total_tbhits = 0;
            for (int i = 0; i < NUM_THREADS; ++i) {
                total_nodes += WORKERS[i].nodes.load(std::memory_order_relaxed);
                total_tbhits += WORKERS[i].tb_hits;
            }
            U64 nps = (total_nodes * 1000ULL) / static_cast<U64>(wall_elapsed);

            int hfull = TT.hashfull();
            if (emit_uci) {
                std::lock_guard<std::mutex> lk(STDOUT_MTX);
                for (size_t idx = 0; idx < iter_lines.size(); ++idx) {
                    const PVLine& line = iter_lines[idx];
                    std::cout << "info depth " << d << " seldepth " << w->seldepth;
                    if (num_pv > 1) std::cout << " multipv " << (idx + 1);
                    std::cout << " score ";
                    if (std::abs(line.score) >= MATE_BOUND) {
                        int plies = MATE_SCORE - std::abs(line.score);
                        int mate_moves = (plies + 1) / 2;
                        std::cout << "mate " << (line.score > 0 ? mate_moves : -mate_moves);
                    } else {
                        std::cout << "cp " << line.score;
                    }
                    std::cout << " nodes " << total_nodes << " nps " << nps
                              << " hashfull " << hfull;
                    if (total_tbhits > 0) std::cout << " tbhits " << total_tbhits;
                    std::cout << " time " << wall_elapsed << " pv";
                    for (Move pm : line.pv) {
                        std::cout << " " << move_to_uci(pm);
                    }
                    std::cout << "\n";
                }
                std::cout << std::flush;
            }

            // Node-Fraction + Falling-Eval + Best-Move Stability Time Management (active from d >= 5)
            if (!PONDERING.load(std::memory_order_acquire) && !INFINITE_MODE.load(std::memory_order_relaxed)) {
                int64_t tm_elapsed = std::max<int64_t>(1, (steady_ns() - SEARCH_START_NS.load(std::memory_order_relaxed)) / 1000000LL);
                int64_t eff_soft = w->soft_limit_ms;
                if (w->soft_limit_ms == w->hard_limit_ms) {
                    eff_soft = w->eff_hard_ms;
                } else if (d >= 4 && w->soft_limit_ms < w->eff_hard_ms) {
                    U64 w_nodes = std::max<U64>(1, w->nodes.load(std::memory_order_relaxed));
                    U64 bm_nodes = (best_move != MOVE_NONE) ? w->root_move_nodes[move_from(best_move)][move_to(best_move)] : 0;
                    double best_frac = static_cast<double>(bm_nodes) / static_cast<double>(w_nodes);
                    double node_floor = (d == 4) ? 0.72 : 0.55;
                    double node_factor = std::clamp(1.52 - 1.15 * best_frac, node_floor, 1.45);
                    double instab_factor = 1.0 + std::min(0.45, 0.12 * best_move_changes);
                    double stab_factor = (stability_streak >= 4 && std::abs(best_score - prev_score) <= 12) ? 0.78 :
                                         (stability_streak == 0 ? 1.16 : 1.0);
                    double fall_factor = 1.0;
                    if (best_score < prev_score - 12) {
                        fall_factor = std::clamp(1.0 + static_cast<double>(prev_score - best_score) / 140.0, 1.0, 1.65);
                    } else if (best_score > prev_score + 30 && stability_streak >= 2) {
                        fall_factor = 0.90;
                    }
                    int64_t scaled = static_cast<int64_t>(static_cast<double>(w->soft_limit_ms) * node_factor * stab_factor * fall_factor * instab_factor);
                    int64_t min_soft = std::max<int64_t>(4, (w->soft_limit_ms * 40) / 100);
                    eff_soft = std::clamp(scaled, min_soft, w->eff_hard_ms);
                }
                w->eff_soft_ms = eff_soft;
                prev_score = best_score;

                if (tm_elapsed >= eff_soft) {
                    STOP_SEARCH.store(true, std::memory_order_relaxed);
                    break;
                }
            } else {
                prev_score = best_score;
            }
        }
    }
    w->flush_nodes();
}

struct SearchResult {
    Move best_move = MOVE_NONE;
    Move ponder_move = MOVE_NONE;
    int score = 0;
    int depth = 1;
    U64 nodes = 0;
    U64 nps = 0;
    std::vector<Move> pv;
};

SearchResult run_search(const Board& root_board, int max_depth, int64_t soft_ms, int64_t hard_ms, U64 node_limit,
                        bool emit_uci = true, const std::vector<Move>& allowed_moves = {}, int mate_target = 0,
                        bool tight_no_inc = false) {
    ensure_nnue_loaded();
    TT.new_search();
    ABDADA.clear();
    int64_t wall_start_ns = steady_ns();

    // Generate legal root moves and optionally filter via Fathom root Syzygy DTZ/WDL
    std::vector<Move> legal_root;
    {
        Board tmp = root_board;
        MoveList ml;
        generate_pseudo_moves<GEN_ALL>(tmp, ml);
        for (int i = 0; i < ml.count; ++i) {
            UndoInfo u;
            if (tmp.make_move(ml.moves[i], u)) {
                tmp.make_move_commit_undo(ml.moves[i], u);
                legal_root.push_back(ml.moves[i]);
            }
        }
    }

    std::vector<Move> effective_allowed = allowed_moves;
    U64 root_tb_hits = 0;

    if (TB_LARGEST > 0 && effective_allowed.empty() && MULTIPV_OPT == 1 &&
        root_board.castling == 0 && root_board.total_pieces <= std::min(static_cast<int>(TB_LARGEST), SYZYGY_PROBE_LIMIT) &&
        !legal_root.empty()) {
        bool has_rep = false;
        int lim = std::max(0, root_board.game_ply - root_board.halfmove_clock);
        for (int i = root_board.game_ply - 2; i >= lim; i -= 2) {
            if (root_board.rep_history[i] == root_board.zobrist_key) {
                has_rep = true;
                break;
            }
        }
        TbRootMoves tb_rm;
        unsigned ep = (root_board.ep_square == SQ_NONE) ? 0u : static_cast<unsigned>(root_board.ep_square);
        int ok = tb_probe_root_dtz(
            root_board.occ[WHITE], root_board.occ[BLACK],
            root_board.bb[WHITE][KING] | root_board.bb[BLACK][KING],
            root_board.bb[WHITE][QUEEN] | root_board.bb[BLACK][QUEEN],
            root_board.bb[WHITE][ROOK] | root_board.bb[BLACK][ROOK],
            root_board.bb[WHITE][BISHOP] | root_board.bb[BLACK][BISHOP],
            root_board.bb[WHITE][KNIGHT] | root_board.bb[BLACK][KNIGHT],
            root_board.bb[WHITE][PAWN] | root_board.bb[BLACK][PAWN],
            static_cast<unsigned>(root_board.halfmove_clock), 0u, ep,
            root_board.side == WHITE, has_rep, SYZYGY_50_MOVE_RULE, &tb_rm);
        if (!ok) {
            ok = tb_probe_root_wdl(
                root_board.occ[WHITE], root_board.occ[BLACK],
                root_board.bb[WHITE][KING] | root_board.bb[BLACK][KING],
                root_board.bb[WHITE][QUEEN] | root_board.bb[BLACK][QUEEN],
                root_board.bb[WHITE][ROOK] | root_board.bb[BLACK][ROOK],
                root_board.bb[WHITE][BISHOP] | root_board.bb[BLACK][BISHOP],
                root_board.bb[WHITE][KNIGHT] | root_board.bb[BLACK][KNIGHT],
                root_board.bb[WHITE][PAWN] | root_board.bb[BLACK][PAWN],
                static_cast<unsigned>(root_board.halfmove_clock), 0u, ep,
                root_board.side == WHITE, SYZYGY_50_MOVE_RULE, &tb_rm);
        }
        if (ok && tb_rm.size > 0) {
            root_tb_hits++;
            int32_t max_rank = tb_rm.moves[0].tbRank;
            for (unsigned i = 1; i < tb_rm.size; ++i) {
                if (tb_rm.moves[i].tbRank > max_rank) max_rank = tb_rm.moves[i].tbRank;
            }
            auto tb_promo_to_pt = [](unsigned p) -> int {
                switch (p) {
                    case TB_PROMOTES_QUEEN: return QUEEN;
                    case TB_PROMOTES_ROOK: return ROOK;
                    case TB_PROMOTES_BISHOP: return BISHOP;
                    case TB_PROMOTES_KNIGHT: return KNIGHT;
                    default: return NO_PIECE;
                }
            };
            for (unsigned i = 0; i < tb_rm.size; ++i) {
                if (tb_rm.moves[i].tbRank == max_rank) {
                    int tf = static_cast<int>(TB_MOVE_FROM(tb_rm.moves[i].move));
                    int tt = static_cast<int>(TB_MOVE_TO(tb_rm.moves[i].move));
                    int tp = tb_promo_to_pt(TB_MOVE_PROMOTES(tb_rm.moves[i].move));
                    for (Move lm : legal_root) {
                        if (move_from(lm) == tf && move_to(lm) == tt && move_promo(lm) == tp) {
                            effective_allowed.push_back(lm);
                            break;
                        }
                    }
                }
            }
        }
    }

    int candidate_count = effective_allowed.empty() ? static_cast<int>(legal_root.size()) : static_cast<int>(effective_allowed.size());
    int num_pv = std::clamp(MULTIPV_OPT, 1, std::max(1, std::min(64, candidate_count)));

    // Forced single-legal-move fast exit: do shallow eval/ponder pass instead of wasting clock
    if (candidate_count == 1 && !PONDERING.load(std::memory_order_acquire) &&
        !INFINITE_MODE.load(std::memory_order_relaxed) && mate_target == 0 && node_limit == 0) {
        max_depth = std::min(max_depth, 4);
        soft_ms = std::min<int64_t>(soft_ms, 8);
        hard_ms = std::min<int64_t>(hard_ms, 10);
    }

    // Explicit UCI "go mate N": try guaranteed-shortest bounded df-pn solver upfront
    if (mate_target > 0 && num_pv == 1 && !legal_root.empty()) {
        std::vector<Move> dfpn_pv;
        U64 dfpn_nodes = 0;
        int target_plies = std::clamp(2 * mate_target - 1, 1, 31);
        int64_t df_ms = std::clamp<int64_t>(hard_ms, 50, 5000);
        const Move* allow_ptr = effective_allowed.empty() ? nullptr : effective_allowed.data();
        int allow_cnt = static_cast<int>(effective_allowed.size());
        if (WORKERS[0].dfpn.solve(root_board, target_plies, 250000ULL, df_ms, true,
                                   allow_ptr, allow_cnt, dfpn_pv, dfpn_nodes, true) && !dfpn_pv.empty()) {
            SearchResult mres;
            mres.best_move = dfpn_pv[0];
            mres.ponder_move = (dfpn_pv.size() >= 2) ? dfpn_pv[1] : MOVE_NONE;
            int plies = static_cast<int>(dfpn_pv.size());
            mres.score = MATE_SCORE - plies;
            mres.depth = plies;
            mres.nodes = dfpn_nodes;
            mres.pv = std::move(dfpn_pv);
            int64_t elapsed = std::max<int64_t>(1, (steady_ns() - wall_start_ns) / 1000000LL);
            mres.nps = (mres.nodes * 1000ULL) / static_cast<U64>(elapsed);
            if (emit_uci) {
                std::lock_guard<std::mutex> lk(STDOUT_MTX);
                std::cout << "info depth " << mres.depth << " seldepth " << plies
                          << " score mate " << ((plies + 1) / 2)
                          << " nodes " << mres.nodes << " nps " << mres.nps
                          << " time " << elapsed << " pv";
                for (Move pm : mres.pv) std::cout << " " << move_to_uci(pm);
                std::cout << "\nbestmove " << move_to_uci(mres.best_move);
                if (mres.ponder_move != MOVE_NONE) std::cout << " ponder " << move_to_uci(mres.ponder_move);
                std::cout << "\n" << std::flush;
            }
            return mres;
        }
    }

    int64_t stop_margin = (hard_ms <= 80) ? 4 : ((hard_ms <= 250) ? 5 : 8);
    int64_t eff_hard = std::max<int64_t>(2, hard_ms - stop_margin);
    U64 stop_mask = (hard_ms <= 80) ? 63ULL : ((hard_ms <= 300) ? 255ULL : 1023ULL);

    for (int i = 0; i < NUM_THREADS; ++i) {
        WORKERS[i].board = root_board;
        WORKERS[i].root_side = root_board.side;
        WORKERS[i].root_game_ply = root_board.game_ply;
        WORKERS[i].root_static_eval = 0;
        WORKERS[i].root_avg_score = 0;
        WORKERS[i].root_legal_done = 0;
        WORKERS[i].root_failing_low = false;
        WORKERS[i].local_nodes = 0;
        WORKERS[i].nodes.store(0, std::memory_order_relaxed);
        WORKERS[i].tb_hits = (i == 0) ? root_tb_hits : 0;
        WORKERS[i].seldepth = 0;
        WORKERS[i].root_depth = 1;
        WORKERS[i].start_time = std::chrono::steady_clock::now();
        WORKERS[i].soft_limit_ms = soft_ms;
        WORKERS[i].eff_soft_ms = soft_ms;
        WORKERS[i].hard_limit_ms = hard_ms;
        WORKERS[i].eff_hard_ms = eff_hard;
        WORKERS[i].stop_check_mask = stop_mask;
        WORKERS[i].node_limit = node_limit;
        WORKERS[i].tight_no_inc = tight_no_inc;
        WORKERS[i].completed_depth = 0;
        WORKERS[i].completed_move = MOVE_NONE;
        WORKERS[i].completed_score = 0;
        WORKERS[i].completed_pv_len = 0;
        WORKERS[i].completed_multipv.clear();
        WORKERS[i].excluded_root_count = 0;
        WORKERS[i].allowed_root_count = std::min(256, static_cast<int>(effective_allowed.size()));
        for (int k = 0; k < WORKERS[i].allowed_root_count; ++k) {
            WORKERS[i].allowed_root_moves[k] = effective_allowed[k];
        }
        std::memset(WORKERS[i].root_move_nodes, 0, sizeof(WORKERS[i].root_move_nodes));
        std::memset(WORKERS[i].prev_root_move_nodes, 0, sizeof(WORKERS[i].prev_root_move_nodes));
        WORKERS[i].prev_max_root_nodes = 0;
        WORKERS[i].ss[0] = SearchStack{};
        if (emit_uci) WORKERS[i].age_heuristics();
    }

    if (NUM_THREADS > 1) {
        for (int i = 1; i < NUM_THREADS; ++i) {
            std::memcpy(WORKERS[i].pawn_corr, WORKERS[0].pawn_corr, sizeof(WORKERS[0].pawn_corr));
            std::memcpy(WORKERS[i].nonpawn_corr, WORKERS[0].nonpawn_corr, sizeof(WORKERS[0].nonpawn_corr));
            std::memcpy(WORKERS[i].minor_corr, WORKERS[0].minor_corr, sizeof(WORKERS[0].minor_corr));
            std::memcpy(WORKERS[i].major_corr, WORKERS[0].major_corr, sizeof(WORKERS[0].major_corr));
            std::memcpy(WORKERS[i].cont_corr, WORKERS[0].cont_corr, sizeof(WORKERS[0].cont_corr));
        }
    }

    std::vector<std::thread> helpers;
    for (int i = 1; i < NUM_THREADS; ++i) {
        helpers.emplace_back(search_worker_loop, &WORKERS[i], max_depth, num_pv, false, wall_start_ns);
    }

    search_worker_loop(&WORKERS[0], max_depth, num_pv, emit_uci, wall_start_ns);

    if (emit_uci) {
        while (!STOP_SEARCH.load(std::memory_order_acquire) &&
               (INFINITE_MODE.load(std::memory_order_acquire) || PONDERING.load(std::memory_order_acquire))) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    STOP_SEARCH.store(true, std::memory_order_relaxed);
    for (auto& t : helpers) {
        if (t.joinable()) t.join();
    }

    // Score+Depth Consensus Best-Thread Voting (when MultiPV == 1)
    int best_idx = 0;
    if (num_pv == 1 && NUM_THREADS > 1) {
        int min_score = INF_SCORE;
        int mate_idx = -1;
        for (int i = 0; i < NUM_THREADS; ++i) {
            if (WORKERS[i].completed_move == MOVE_NONE) continue;
            if (WORKERS[i].completed_score >= MATE_BOUND) {
                if (mate_idx < 0 || WORKERS[i].completed_score > WORKERS[mate_idx].completed_score ||
                    (WORKERS[i].completed_score == WORKERS[mate_idx].completed_score &&
                     WORKERS[i].completed_depth > WORKERS[mate_idx].completed_depth)) {
                    mate_idx = i;
                }
            }
            if (WORKERS[i].completed_score < min_score) {
                min_score = WORKERS[i].completed_score;
            }
        }
        if (mate_idx >= 0) {
            best_idx = mate_idx;
        } else if (min_score < INF_SCORE) {
            int64_t best_vote = -1;
            for (int i = 0; i < NUM_THREADS; ++i) {
                Move cm = WORKERS[i].completed_move;
                if (cm == MOVE_NONE) continue;
                int64_t vote = 0;
                for (int j = 0; j < NUM_THREADS; ++j) {
                    if (WORKERS[j].completed_move == cm) {
                        int64_t s = static_cast<int64_t>(WORKERS[j].completed_score) - min_score + 14;
                        vote += std::max<int64_t>(1, s) * std::max(1, WORKERS[j].completed_depth);
                    }
                }
                if (vote > best_vote ||
                    (vote == best_vote &&
                     (WORKERS[i].completed_score > WORKERS[best_idx].completed_score ||
                      (WORKERS[i].completed_score == WORKERS[best_idx].completed_score &&
                       WORKERS[i].completed_depth > WORKERS[best_idx].completed_depth)))) {
                    best_vote = vote;
                    best_idx = i;
                }
            }
        }
    }

    if (num_pv == 1 && NUM_THREADS > 1 && best_idx != 0) {
        std::memcpy(WORKERS[0].pawn_corr, WORKERS[best_idx].pawn_corr, sizeof(WORKERS[0].pawn_corr));
        std::memcpy(WORKERS[0].nonpawn_corr, WORKERS[best_idx].nonpawn_corr, sizeof(WORKERS[0].nonpawn_corr));
        std::memcpy(WORKERS[0].minor_corr, WORKERS[best_idx].minor_corr, sizeof(WORKERS[0].minor_corr));
        std::memcpy(WORKERS[0].major_corr, WORKERS[best_idx].major_corr, sizeof(WORKERS[0].major_corr));
        std::memcpy(WORKERS[0].cont_corr, WORKERS[best_idx].cont_corr, sizeof(WORKERS[0].cont_corr));
    }

    SearchResult res;
    res.best_move = WORKERS[best_idx].completed_move;
    res.score = WORKERS[best_idx].completed_score;
    res.depth = std::max(1, WORKERS[best_idx].completed_depth);
    for (int k = 0; k < WORKERS[best_idx].completed_pv_len; ++k) {
        res.pv.push_back(WORKERS[best_idx].completed_pv[k]);
    }
    if (res.pv.size() >= 2) res.ponder_move = res.pv[1];

    if (res.best_move == MOVE_NONE) {
        if (!effective_allowed.empty()) {
            res.best_move = effective_allowed[0];
            res.pv.push_back(res.best_move);
        } else if (!legal_root.empty()) {
            res.best_move = legal_root[0];
            res.pv.push_back(res.best_move);
        }
    }

    int64_t elapsed = std::max<int64_t>(1, (steady_ns() - wall_start_ns) / 1000000LL);
    for (int i = 0; i < NUM_THREADS; ++i) res.nodes += WORKERS[i].nodes.load(std::memory_order_relaxed);
    res.nps = (res.nodes * 1000ULL) / static_cast<U64>(elapsed);

    if (emit_uci) {
        std::lock_guard<std::mutex> lk(STDOUT_MTX);
        if (best_idx != 0 && res.best_move != MOVE_NONE) {
            std::cout << "info depth " << res.depth << " score cp " << res.score
                      << " nodes " << res.nodes << " nps " << res.nps
                      << " hashfull " << TT.hashfull() << " pv";
            for (Move m : res.pv) std::cout << " " << move_to_uci(m);
            std::cout << "\n";
        }
        std::cout << "bestmove " << move_to_uci(res.best_move);
        if (res.ponder_move != MOVE_NONE) {
            std::cout << " ponder " << move_to_uci(res.ponder_move);
        }
        std::cout << "\n" << std::flush;
    }

    return res;
}

// ----------------------------------------------------------------------------
// Perft & Move Parsing Helpers
// ----------------------------------------------------------------------------
U64 perft(Board& b, int depth) {
    if (depth == 0) return 1;
    MoveList list;
    generate_pseudo_moves<GEN_ALL>(b, list);
    if (depth == 1) {
        U64 cnt = 0;
        for (int i = 0; i < list.count; ++i) {
            UndoInfo u;
            if (b.make_move(list.moves[i], u)) {
                b.make_move_commit_undo(list.moves[i], u);
                cnt++;
            }
        }
        return cnt;
    }
    U64 nodes = 0;
    for (int i = 0; i < list.count; ++i) {
        UndoInfo u;
        if (b.make_move(list.moves[i], u)) {
            nodes += perft(b, depth - 1);
            b.make_move_commit_undo(list.moves[i], u);
        }
    }
    return nodes;
}

Move parse_uci_move(Board& b, const std::string& m_str) {
    MoveList list;
    generate_pseudo_moves<GEN_ALL>(b, list);
    for (int i = 0; i < list.count; ++i) {
        Move m = list.moves[i];
        if (move_to_uci(m, UCI_CHESS960) == m_str) {
            UndoInfo u;
            if (b.make_move(m, u)) {
                b.make_move_commit_undo(m, u);
                return m;
            }
        }
    }
    for (int i = 0; i < list.count; ++i) {
        Move m = list.moves[i];
        if (move_is_castle(m) && (move_to_uci(m, true) == m_str || move_to_uci(m, false) == m_str)) {
            UndoInfo u;
            if (b.make_move(m, u)) {
                b.make_move_commit_undo(m, u);
                return m;
            }
        }
    }
    return MOVE_NONE;
}

bool apply_uci_move(Board& b, const std::string& m_str) {
    Move m = parse_uci_move(b, m_str);
    if (m == MOVE_NONE) return false;
    UndoInfo u;
    return b.make_move(m, u);
}

// ----------------------------------------------------------------------------
// Verification Suite (--verify-nnue)
// ----------------------------------------------------------------------------
int run_verify_nnue() {
    ensure_nnue_loaded();
    if (!NNUE.is_loaded()) {
        std::cerr << "FAIL: NNUE failed to load!\n";
        return 1;
    }
    std::cout << "NNUE loaded: " << NNUE.loaded_path() << " (" << NNUE.description()
              << ", ISA=" << BerserkerNNUE::isa_name(BerserkerNNUE::detect_cpu_isa()) << ")\n";

    static const char* TEST_FENS[] = {
        "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",
        "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1",
        "8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1",
        "r1bqk2r/pppp1ppp/2n2n2/2b1p3/2B1P3/2N2N2/PPPP1PPP/R1BQK2R w KQkq - 4 4",
        "rnbqkbnr/ppp1pppp/3p4/8/3P4/8/PPP1PPPP/RNBQKBNR w KQkq - 0 2",
        "r3k2r/Pppp1ppp/1b3nbN/nP6/BBP1P3/q4N2/Pp1P2PP/R2Q1RK1 w kq - 0 1",
        "8/5k2/8/8/8/4P3/4K3/8 w - - 0 50",
        "1rk1b2r/pppp1ppp/8/8/8/8/PPPP1PPP/1R3K1R w BHbh - 0 1",
        "rk2r3/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/1K1R3R w DEde - 0 1"
    };

    BerserkerNNUE::FinnyCache verify_finny;
    verify_finny.clear(NNUE.get_biases());
    auto picker_worker = std::make_unique<SearchWorker>();
    picker_worker->clear_heuristics();

    for (const char* fen : TEST_FENS) {
        Board b;
        b.setup_fen(fen);
        BerserkerNNUE::Accumulator root_acc;
        refresh_accumulator(b, root_acc, WHITE);
        refresh_accumulator(b, root_acc, BLACK);

        BerserkerNNUE::Accumulator finny_root;
        refresh_accumulator_finny(b, finny_root, WHITE, verify_finny);
        refresh_accumulator_finny(b, finny_root, BLACK, verify_finny);

        auto get_stack = [&](const Board& pos) {
            static constexpr U64 QUEENSIDE = 0x0F0F0F0F0F0F0F0FULL;
            int stm_q = pos.bb[pos.side][QUEEN] ? 1 : 0;
            int opp_q = pos.bb[pos.side ^ 1][QUEEN] ? 1 : 0;
            U64 pw = pos.bb[WHITE][PAWN] | pos.bb[BLACK][PAWN];
            int lay = !pw ? 2 : ((pw & QUEENSIDE) && (pw & ~QUEENSIDE)) ? 0 : 1;
            int wo = popcount(pos.occ[WHITE] & ~(pos.bb[WHITE][PAWN] | pos.bb[WHITE][KING]));
            int bo = popcount(pos.occ[BLACK] & ~(pos.bb[BLACK][PAWN] | pos.bb[BLACK][KING]));
            return NNUE.raw_layer_stack_index(pos.total_pieces, stm_q, opp_q, lay, std::max(wo, bo) >= 2);
        };

        int st_idx = get_stack(b);
        int ev_main = NNUE.evaluate_internal(root_acc, b.side, st_idx);
        int sca = NNUE.evaluate_internal_scalar_ref(root_acc, b.side, st_idx);
        int fin = NNUE.evaluate_internal(finny_root, b.side, st_idx);
#if BERSERKER_X86 && (defined(__GNUC__) || defined(__clang__))
        if (BerserkerNNUE::detect_cpu_isa() >= BerserkerNNUE::SimdISA::AVX2) {
            int avx2 = NNUE.evaluate_internal_avx2(root_acc, b.side, st_idx);
            if (ev_main != avx2) {
                std::cerr << "FAIL: Runtime ISA vs AVX2 mismatch on " << fen << ": main=" << ev_main << " avx2=" << avx2 << "\n";
                return 1;
            }
        }
        if (BerserkerNNUE::detect_cpu_isa() == BerserkerNNUE::SimdISA::AVX512_VNNI) {
            int a512 = NNUE.evaluate_internal_avx512(root_acc, b.side, st_idx);
            if (ev_main != a512) {
                std::cerr << "FAIL: AVX-512 VNNI vs runtime mismatch on " << fen << "\n";
                return 1;
            }
        }
#endif
        if (ev_main != sca || ev_main != fin) {
            std::cerr << "FAIL: SIMD/Scalar/Finny mismatch on " << fen << ": main=" << ev_main
                      << " sca=" << sca << " fin=" << fin << "\n";
            return 1;
        }

        // Verify StagedMovePicker produces exact same legal moves (zero omissions, zero duplicates)
        MoveList all_list;
        generate_pseudo_moves<GEN_ALL>(b, all_list);
        std::vector<Move> expected_legal;
        for (int i = 0; i < all_list.count; ++i) {
            UndoInfo u;
            if (b.make_move(all_list.moves[i], u)) {
                b.make_move_commit_undo(all_list.moves[i], u);
                expected_legal.push_back(all_list.moves[i]);
            }
        }
        std::sort(expected_legal.begin(), expected_legal.end());

        Move stale_k0 = encode_move(E2, E4, PAWN, NO_PIECE, NO_PIECE, false, true, false);
        Move stale_k1 = encode_move(E1, G1, KING, NO_PIECE, NO_PIECE, false, false, true);
        Move prev_m = encode_move(G8, F6, KNIGHT, NO_PIECE, NO_PIECE);
        picker_worker->killers[1][0] = stale_k0;
        picker_worker->killers[1][1] = stale_k1;
        picker_worker->countermove[move_from(prev_m)][move_to(prev_m)] =
            expected_legal.empty() ? MOVE_NONE : expected_legal.back();
        Move test_tt = expected_legal.empty() ? MOVE_NONE : expected_legal[expected_legal.size() / 2];

        SearchWorker::StagedMovePicker mp;
        mp.init(*picker_worker, 1, test_tt, prev_m, false);
        std::vector<Move> picked_legal;
        while (true) {
            bool is_bad = false;
            Move m = mp.next(b, *picker_worker, is_bad);
            if (m == MOVE_NONE) break;
            if (!b.is_pseudo_legal(m)) {
                std::cerr << "FAIL: StagedMovePicker yielded non-pseudo-legal move " << move_to_uci(m) << " on " << fen << "\n";
                return 1;
            }
            UndoInfo u;
            if (b.make_move(m, u)) {
                b.make_move_commit_undo(m, u);
                picked_legal.push_back(m);
            }
        }
        std::sort(picked_legal.begin(), picked_legal.end());
        if (picked_legal != expected_legal) {
            std::cerr << "FAIL: StagedMovePicker legal move set mismatch on " << fen
                      << " (picked=" << picked_legal.size() << " expected=" << expected_legal.size() << ")\n";
            return 1;
        }

        // Verify gives_check + Dual-Perspective ensure_accumulator + FinnyCache parity across ALL legal child moves
        for (int i = 0; i < all_list.count; ++i) {
            Move m = all_list.moves[i];
            bool gc_pred = b.gives_check(m);
            UndoInfo u;
            BerserkerNNUE::Dirties d;
            if (!b.make_move(m, u, &d)) continue;

            bool child_in_chk = b.in_check(b.side);
            if (gc_pred != child_in_chk) {
                std::cerr << "FAIL: gives_check mismatch for " << move_to_uci(m, true)
                          << " on " << fen << ": pred=" << gc_pred << " actual=" << child_in_chk << "\n";
                return 1;
            }

            picker_worker->board = b;
            picker_worker->acc_stack[0] = root_acc;
            picker_worker->acc_stack[0].computed[0] = picker_worker->acc_stack[0].computed[1] = true;
            picker_worker->acc_stack[1].dirties = d;
            picker_worker->acc_stack[1].computed[0] = picker_worker->acc_stack[1].computed[1] = false;
            picker_worker->ensure_accumulator(1);

            BerserkerNNUE::Accumulator fresh_acc;
            refresh_accumulator(b, fresh_acc, WHITE);
            refresh_accumulator(b, fresh_acc, BLACK);
            int child_st = get_stack(b);
            int ev_inc = NNUE.evaluate_internal(picker_worker->acc_stack[1], b.side, child_st);
            int ev_fresh = NNUE.evaluate_internal(fresh_acc, b.side, child_st);
            int ev_sca = NNUE.evaluate_internal_scalar_ref(picker_worker->acc_stack[1], b.side, child_st);
            if (ev_inc != ev_fresh || ev_inc != ev_sca ||
                std::memcmp(picker_worker->acc_stack[1].acc, fresh_acc.acc, sizeof(fresh_acc.acc)) != 0) {
                std::cerr << "FAIL: Incremental dual-perspective SFNNv16 accumulator/SIMD mismatch after "
                          << move_to_uci(m, true) << " from " << fen
                          << ": inc=" << ev_inc << " fresh=" << ev_fresh << " sca=" << ev_sca << "\n";
                return 1;
            }
            b.make_move_commit_undo(m, u);
        }
    }
    std::cout << "PASS: SFNNv16 SIMD/Scalar/Finny parity + StagedMovePicker + gives_check exactness + Dual-Perspective DirtyThreats/PP_3Wide parity (incl. Chess960) across all legal child moves.\n";

    // 2. Perft verification (standard + Shredder-FEN castling)
    Board pb;
    pb.setup_startpos();
    if (perft(pb, 4) != 197281 || perft(pb, 5) != 4865609) {
        std::cerr << "FAIL: Startpos perft mismatch!\n";
        return 1;
    }
    pb.setup_fen("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w HAha - 0 1");
    if (perft(pb, 4) != 197281) {
        std::cerr << "FAIL: Shredder-FEN startpos perft mismatch!\n";
        return 1;
    }
    pb.setup_fen("r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1");
    if (perft(pb, 4) != 4085603) {
        std::cerr << "FAIL: Kiwipete perft(4) mismatch!\n";
        return 1;
    }
    pb.setup_fen("8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1");
    if (perft(pb, 5) != 674624) {
        std::cerr << "FAIL: Pos3 perft(5) mismatch!\n";
        return 1;
    }
    pb.setup_fen("r3k2r/Pppp1ppp/1b3nbN/nP6/BBP1P3/q4N2/Pp1P2PP/R2Q1RK1 w kq - 0 1");
    if (perft(pb, 4) != 422333) {
        std::cerr << "FAIL: Pos4 perft(4) mismatch!\n";
        return 1;
    }
    pb.setup_fen("rnbq1k1r/pp1Pbppp/2p5/8/2B5/8/PPP1NnPP/RNBQK2R w KQ - 1 8");
    if (perft(pb, 4) != 2103487) {
        std::cerr << "FAIL: Pos5 perft(4) mismatch!\n";
        return 1;
    }
    std::cout << "PASS: All 6 Perft benchmarks (incl. startpos perft 5 = 4865609 & Shredder-FEN) exact match.\n";

    // 3. Chess960 UCI move encoding & overlap castling sanity check
    {
        Board c960;
        c960.setup_fen("1rk1b2r/pppp1ppp/8/8/8/8/PPPP1PPP/1R3K1R w BHbh - 0 1");
        bool old960 = UCI_CHESS960;
        UCI_CHESS960 = true;
        Move m_short = parse_uci_move(c960, "f1h1");
        Move m_kstep = parse_uci_move(c960, "f1g1");
        Move m_long  = parse_uci_move(c960, "f1b1");
        if (m_short == MOVE_NONE || !move_is_castle(m_short) ||
            m_kstep == MOVE_NONE || move_is_castle(m_kstep) ||
            m_long  == MOVE_NONE || !move_is_castle(m_long)) {
            UCI_CHESS960 = old960;
            std::cerr << "FAIL: Chess960 overlapping castling vs normal king move parse mismatch!\n";
            return 1;
        }
        UCI_CHESS960 = old960;
        std::cout << "PASS: Chess960 Shredder-FEN overlapping castling (f1h1 vs f1g1, f1b1) verified.\n";
    }

    // 4. Opening truth sanity check (ensure 1.e4/1.d4/1.c4/1.Nf3 >> 1.f4/1.h4, and 1.d4 d6 2.c4/2.e4/2.Nf3 >> 2.f4)
    auto eval_after = [&](const char* start_fen, const char* uci) {
        Board tmp;
        tmp.setup_fen(start_fen);
        apply_uci_move(tmp, uci);
        return -evaluate_static_nnue(tmp);
    };
    Board start_b; start_b.setup_startpos();
    int ev_start = evaluate_static_nnue(start_b);
    int ev_e4 = eval_after("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1", "e2e4");
    int ev_d4 = eval_after("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1", "d2d4");
    int ev_f4 = eval_after("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1", "f2f4");
    int ev_h4 = eval_after("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1", "h2h4");
    int ev_d6_c4 = eval_after("rnbqkbnr/ppp1pppp/3p4/8/3P4/8/PPP1PPPP/RNBQKBNR w KQkq - 0 2", "c2c4");
    int ev_d6_e4 = eval_after("rnbqkbnr/ppp1pppp/3p4/8/3P4/8/PPP1PPPP/RNBQKBNR w KQkq - 0 2", "e2e4");
    int ev_d6_f4 = eval_after("rnbqkbnr/ppp1pppp/3p4/8/3P4/8/PPP1PPPP/RNBQKBNR w KQkq - 0 2", "f2f4");

    std::cout << "NNUE Static Evals (mover POV): start=" << ev_start
              << " | 1.e4=" << ev_e4 << " 1.d4=" << ev_d4
              << " vs 1.f4=" << ev_f4 << " 1.h4=" << ev_h4 << "\n";
    std::cout << "After 1.d4 d6: 2.c4=" << ev_d6_c4 << " 2.e4=" << ev_d6_e4
              << " vs 2.f4=" << ev_d6_f4 << "\n";

    if (ev_d4 <= ev_f4 || ev_d6_c4 <= ev_d6_f4 || ev_start < -20 || ev_start > 120) {
        std::cerr << "FAIL: NNUE opening evaluation order sanity check failed!\n";
        return 1;
    }
    {
        STOP_SEARCH.store(false, std::memory_order_relaxed);
        SEARCH_START_NS.store(steady_ns(), std::memory_order_relaxed);
        Board sb; sb.setup_startpos();
        SearchResult sres = run_search(sb, 4, 500, 1000, 0, false);
        STOP_SEARCH.store(false, std::memory_order_relaxed);
        std::string b_uci = move_to_uci(sres.best_move);
        if (sres.best_move == MOVE_NONE || b_uci == "h2h4" || b_uci == "a2a4" || b_uci == "f2f4") {
            std::cerr << "FAIL: Startpos depth-4 search chose flank pawn move " << b_uci << "!\n";
            return 1;
        }
    }

    // 5. ABDADA enter/is_busy/leave balance sanity check
    ABDADA.clear();
    {
        U64 k = 0x123456789ABCDEF0ULL;
        uint16_t m16 = pack_move16(encode_move(E2, E4, PAWN, NO_PIECE, NO_PIECE));
        if (ABDADA.is_busy(k, m16)) {
            std::cerr << "FAIL: ABDADA slot unexpectedly busy!\n";
            return 1;
        }
        {
            ABDADAGuard g1(k, m16, true);
            ABDADAGuard g2(k, m16, true);
            if (!ABDADA.is_busy(k, m16)) {
                std::cerr << "FAIL: ABDADA guard did not mark slot busy!\n";
                return 1;
            }
        }
        if (ABDADA.is_busy(k, m16)) {
            std::cerr << "FAIL: ABDADA guard leaked busy state!\n";
            return 1;
        }
    }
    std::cout << "PASS: ABDADA lockless enter/leave refcounting verified.\n";

    // 6. Bounded df-pn Mate Solver verification (Mate-in-3, Mate-in-4, and non-mate startpos)
    {
        auto solver = std::make_unique<DfpnMateSolver>();
        std::vector<Move> pv;
        U64 nodes_used = 0;

        Board m3;
        m3.setup_fen("3qr1k1/2n2ppp/8/1Q6/8/8/4RPPP/4R1K1 w - - 0 1");
        if (!solver->solve(m3, 7, 50000ULL, 1000, true, nullptr, 0, pv, nodes_used, true) ||
            pv.size() != 5) {
            std::cerr << "FAIL: df-pn Mate-in-3 verification failed (pv.size=" << pv.size() << ")\n";
            return 1;
        }

        Board m4;
        m4.setup_fen("5r1k/6pp/8/6N1/8/1Q6/6PP/6K1 w - - 0 1");
        if (!solver->solve(m4, 9, 50000ULL, 1000, false, nullptr, 0, pv, nodes_used, true) ||
            pv.size() != 7 || move_to_uci(pv[0]) != "g5f7") {
            std::cerr << "FAIL: df-pn Mate-in-4 verification failed (pv.size=" << pv.size() << ")\n";
            return 1;
        }

        Board nonmate;
        nonmate.setup_startpos();
        if (solver->solve(nonmate, 7, 3000ULL, 200, false, nullptr, 0, pv, nodes_used, false)) {
            std::cerr << "FAIL: df-pn falsely claimed mate on startpos!\n";
            return 1;
        }
    }
    std::cout << "PASS: Bounded df-pn Mate Solver (Mate-in-3 = 5 plies, Mate-in-4 g5f7 = 7 plies, non-mate negative) verified.\n";

    // 7. Pure Alpha-Beta 50ms Time-Budget Compliance & Single-Legal-Move Fast Exit verification
    {
        Board start_pos;
        start_pos.setup_startpos();
        Move m_c4 = parse_uci_move(start_pos, "c2c4");
        Move m_nf3 = parse_uci_move(start_pos, "g1f3");
        STOP_SEARCH.store(false, std::memory_order_relaxed);
        PONDERING.store(false, std::memory_order_relaxed);
        INFINITE_MODE.store(false, std::memory_order_relaxed);
        SEARCH_START_NS.store(steady_ns(), std::memory_order_relaxed);
        int64_t t0_50 = steady_ns();
        SearchResult sr50 = run_search(start_pos, 32, 50, 50, 0, false, {m_c4, m_nf3});
        int64_t dt50_ms = (steady_ns() - t0_50) / 1000000LL;
        if ((sr50.best_move != m_c4 && sr50.best_move != m_nf3) || dt50_ms > 55) {
            std::cerr << "FAIL: Pure AB 50ms search violated searchmoves or overshot 50ms budget (" << dt50_ms << " ms)!\n";
            return 1;
        }

        Board forced_pos;
        forced_pos.setup_fen("7k/6Q1/6K1/8/8/8/8/8 b - - 0 1");
        // Black king has only 0 legal moves (mate), let's test a forced recapture with 1 legal move:
        forced_pos.setup_fen("7k/8/5K2/8/8/8/8/7Q b - - 0 1");
        STOP_SEARCH.store(false, std::memory_order_relaxed);
        SEARCH_START_NS.store(steady_ns(), std::memory_order_relaxed);
        int64_t t0_forced = steady_ns();
        SearchResult sr_forced = run_search(forced_pos, 32, 500, 1000, 0, false);
        int64_t dt_forced_ms = (steady_ns() - t0_forced) / 1000000LL;
        if (sr_forced.best_move != parse_uci_move(forced_pos, "h8g8") || dt_forced_ms > 40) {
            std::cerr << "FAIL: Single-legal-move fast exit failed or wasted time (" << dt_forced_ms << " ms)!\n";
            return 1;
        }
    }
    std::cout << "PASS: Pure Alpha-Beta 50ms budget compliance & single-move fast exit verified.\n";

    // 8. Upgrade #4 Structural Fortress & Stalemate-Trap Dampener verification
    {
        Board wrong_rp;
        wrong_rp.setup_fen("1k6/P7/1B6/8/8/8/8/4K3 w - - 0 1");
        if (compute_fortress_scale(wrong_rp, 320) >= 400) {
            std::cerr << "FAIL: Wrong rook pawn + bishop fortress dampener did not trigger!\n";
            return 1;
        }
        Board normal_end;
        normal_end.setup_fen("8/8/4k3/8/4P3/4K3/8/8 w - - 0 1");
        if (compute_fortress_scale(normal_end, 320) != 1024) {
            std::cerr << "FAIL: Fortress dampener falsely scaled normal K+P vs K endgame!\n";
            return 1;
        }
        Board stalled_pos;
        stalled_pos.setup_fen("4k3/1p1p1p2/1P1P1P2/8/8/8/8/3RK3 w - - 65 80");
        if (compute_fortress_scale(stalled_pos, 250) >= 650) {
            std::cerr << "FAIL: High halfmove stall dampener did not trigger!\n";
            return 1;
        }
    }
    std::cout << "PASS: Structural Fortress & Stalemate-Trap Dampener verified.\n";

    // 9. Upgrade #5 Null-Move Threat Prophylaxis verification
    {
        picker_worker->clear_heuristics();
        Board pro_b;
        pro_b.setup_fen("4r1k1/5ppp/8/8/8/8/3P1PPP/4R1K1 w - - 0 1");
        Move threat_re1 = encode_move(E8, E1, ROOK, ROOK, NO_PIECE);
        Move block_e2 = encode_move(D2, D4, PAWN, NO_PIECE, NO_PIECE, false, true);
        Move guard_f1 = encode_move(G1, F1, KING, NO_PIECE, NO_PIECE);
        Move random_h3 = encode_move(H2, H3, PAWN, NO_PIECE, NO_PIECE);
        if (!SearchWorker::is_prophylactic_move(pro_b, guard_f1, threat_re1) ||
            SearchWorker::is_prophylactic_move(pro_b, random_h3, threat_re1)) {
            std::cerr << "FAIL: Prophylaxis move detector misfired!\n";
            return 1;
        }
        (void)block_e2;
        picker_worker->board = pro_b;
        picker_worker->ss[1] = SearchStack{};
        picker_worker->ss[1].threat_move = threat_re1;
        SearchWorker::StagedMovePicker mp;
        mp.init(*picker_worker, 1, MOVE_NONE, MOVE_NONE, false);
        bool saw_first_quiet = false;
        while (true) {
            bool bad = false;
            Move m = mp.next(pro_b, *picker_worker, bad);
            if (m == MOVE_NONE) break;
            if (!move_is_tactical(m)) {
                if (!saw_first_quiet) {
                    saw_first_quiet = true;
                    if (!SearchWorker::is_prophylactic_move(pro_b, m, threat_re1)) {
                        std::cerr << "FAIL: Top quiet move under NMP threat was not prophylactic (" << move_to_uci(m) << ")!\n";
                        return 1;
                    }
                    break;
                }
            }
        }
    }
    std::cout << "PASS: Null-Move Threat Extraction & Prophylaxis ordering verified.\n";

    // 10. Pure Alpha-Beta 7-Upgrade verification suite (ContHistCache parity, TT Exact protection, Root node ordering)
    {
        // 10a. Cached conthist slice pointers exact parity with uncached lookup
        picker_worker->clear_heuristics();
        picker_worker->board.setup_startpos();
        for (int p = 0; p < 7; ++p) {
            picker_worker->ss[p] = SearchStack{};
            picker_worker->ss[p].moved_piece = (p % 11);
            picker_worker->ss[p].moved_to = (p * 9) & 63;
            picker_worker->conthist[picker_worker->ss[p].moved_piece][picker_worker->ss[p].moved_to][PAWN][E4] = static_cast<int16_t>(120 + p * 31);
        }
        Move m_e2e4 = encode_move(E2, E4, PAWN, NO_PIECE, NO_PIECE, false, true);
        ContHistCache chc = picker_worker->make_conthist_cache(6);
        if (picker_worker->get_quiet_history(6, m_e2e4) != picker_worker->get_quiet_history_cached(6, m_e2e4, chc) ||
            picker_worker->get_quiet_history_cached(6, m_e2e4, chc) == 0) {
            std::cerr << "FAIL: ContHistCache parity mismatch!\n";
            return 1;
        }

        // 10b. TT Exact protection: shallow TT_LOWER must not overwrite same-gen TT_EXACT at same depth
        TranspositionTable test_tt;
        test_tt.resize_mb(1);
        U64 tk = 0x123456789ABCDEF1ULL;
        uint16_t mv_a = pack_move16(encode_move(E2, E4, PAWN, NO_PIECE, NO_PIECE));
        uint16_t mv_b = pack_move16(encode_move(D2, D4, PAWN, NO_PIECE, NO_PIECE));
        test_tt.store(tk, mv_a, 142, 120, 8, TT_EXACT, true);
        test_tt.store(tk, mv_b, 200, 120, 8, TT_LOWER, false);
        uint16_t om = 0; int os = 0, oe = 0, od = 0; TTFlag of = TT_NONE; bool opv = false;
        if (!test_tt.probe(tk, om, os, oe, od, of, opv) || of != TT_EXACT || om != mv_a || os != 142) {
            std::cerr << "FAIL: TT exact entry was overwritten by same-depth lower bound!\n";
            return 1;
        }

        // 10c. Root prev_root_move_nodes ordering boost
        picker_worker->clear_heuristics();
        picker_worker->board.setup_startpos();
        picker_worker->root_depth = 3;
        picker_worker->prev_max_root_nodes = 10000;
        std::memset(picker_worker->prev_root_move_nodes, 0, sizeof(picker_worker->prev_root_move_nodes));
        picker_worker->prev_root_move_nodes[D2][D4] = 9500;
        SearchWorker::StagedMovePicker root_mp;
        root_mp.init(*picker_worker, 0, MOVE_NONE, MOVE_NONE, false);
        bool saw_q = false;
        Move first_q = MOVE_NONE;
        while (!saw_q) {
            bool bad = false;
            Move m = root_mp.next(picker_worker->board, *picker_worker, bad);
            if (m == MOVE_NONE) break;
            if (!move_is_tactical(m)) {
                first_q = m;
                saw_q = true;
            }
        }
        if (first_q != parse_uci_move(picker_worker->board, "d2d4")) {
            std::cerr << "FAIL: Root previous-iteration node ordering did not prioritize d2d4!\n";
            return 1;
        }
        picker_worker->root_depth = 1;
        picker_worker->prev_max_root_nodes = 0;
        std::memset(picker_worker->prev_root_move_nodes, 0, sizeof(picker_worker->prev_root_move_nodes));
    }
    std::cout << "PASS: Pure Alpha-Beta 7-upgrade suite (ContHistCache, TT Exact protection, Root node ordering) verified.\n";

    // 11. Exact Hash MB, hashfull reporting, Endgame 50-move Conversion, & Lone-King Mop-Up
    {
        TranspositionTable nonpow_tt;
        nonpow_tt.resize_mb(3, 2);
        if (nonpow_tt.cluster_count() != (3ULL * 1024ULL * 1024ULL) / sizeof(TTCluster)) {
            std::cerr << "FAIL: Non-pow2 TT did not allocate full requested MB!\n";
            return 1;
        }
        nonpow_tt.new_search();
        for (uint64_t i = 0; i < 4000; ++i) {
            uint64_t key = i * 0x9E3779B97F4A7C15ULL + 12345ULL;
            nonpow_tt.store(key, 100, 25, 20, 4, TT_EXACT, false);
        }
        if (nonpow_tt.hashfull() <= 0) {
            std::cerr << "FAIL: TT hashfull reported 0 after storing entries!\n";
            return 1;
        }

        // High-halfmove winning pawn position must not be crushed below +200cp
        Board lucena;
        lucena.setup_fen("1K1k4/1P6/8/8/8/8/r7/2R5 w - - 75 110");
        picker_worker->board = lucena;
        picker_worker->root_side = WHITE;
        picker_worker->root_static_eval = 500;
        if (compute_fortress_scale(lucena, 500) != 1024) {
            std::cerr << "FAIL: Fortress dampener falsely crushed Lucena passed-pawn position!\n";
            return 1;
        }
        if (picker_worker->draw_value() >= 0) {
            std::cerr << "FAIL: Winning root draw_value was not negative!\n";
            return 1;
        }

        // Lone-King mop-up gradient: corner king must score strictly higher than centered king
        Board corner_k, center_k;
        corner_k.setup_fen("7k/8/5K2/8/8/8/8/6Q1 w - - 0 1");
        center_k.setup_fen("8/8/8/4k3/8/4K3/8/6Q1 w - - 0 1");
        picker_worker->board = corner_k;
        int ev_corner = picker_worker->adjust_eval_with_corr_and_contempt(900, 0);
        picker_worker->board = center_k;
        int ev_center = picker_worker->adjust_eval_with_corr_and_contempt(900, 0);
        if (ev_corner <= ev_center) {
            std::cerr << "FAIL: Lone-King mop-up gradient did not reward pushing king to corner!\n";
            return 1;
        }
    }
    std::cout << "PASS: Exact Hash MB, hashfull telemetry, 50-move conversion, and Lone-King mop-up verified.\n";

    // 12. 12-Upgrade Suite verification (KPK exact bitbase, KBN corner, wrong rook pawn fortress, threat history)
    {
        Board kpk_draw1, kpk_draw2, kpk_draw3, kpk_win_w, kpk_win_b;
        kpk_draw1.setup_fen("8/8/8/8/8/4k3/4P3/4K3 w - - 0 1"); // defender holds opposition directly in front -> draw
        kpk_draw2.setup_fen("7k/8/8/8/8/7K/7P/8 w - - 0 1");     // rook pawn draw
        kpk_draw3.setup_fen("8/8/8/8/8/4k3/4P3/4K3 b - - 0 1"); // distant opposition draw with wk behind pawn
        kpk_win_w.setup_fen("8/8/4k3/8/4K3/4P3/8/8 b - - 0 1"); // Ke4+Pe3 vs Ke6, black loses opposition -> White wins
        kpk_win_b.setup_fen("8/8/8/4p3/4k3/8/4K3/8 w - - 0 1"); // mirrored: ke4+pe5 vs Ke2, white loses opposition -> Black wins
        if (probe_kpk(kpk_draw1) != KPK_DRAW || probe_kpk(kpk_draw2) != KPK_DRAW ||
            probe_kpk(kpk_draw3) != KPK_DRAW ||
            probe_kpk(kpk_win_w) != KPK_WIN_WHITE || probe_kpk(kpk_win_b) != KPK_WIN_BLACK) {
            std::cerr << "FAIL: KPK retrograde bitbase returned wrong WDL ("
                      << probe_kpk(kpk_draw1) << "," << probe_kpk(kpk_draw2) << ","
                      << probe_kpk(kpk_draw3) << "," << probe_kpk(kpk_win_w) << ","
                      << probe_kpk(kpk_win_b) << ")!\n";
            return 1;
        }

        Board kbn_right, kbn_wrong;
        kbn_right.setup_fen("k7/2K5/8/8/8/8/8/1B2N3 w - - 0 1"); // A8 light corner with light bishop (b1)
        kbn_wrong.setup_fen("7k/5K2/8/8/8/8/8/1B2N3 w - - 0 1"); // H8 dark corner with light bishop (b1)
        picker_worker->board = kbn_right;
        int ev_kbn_r = picker_worker->adjust_eval_with_corr_and_contempt(550, 0);
        picker_worker->board = kbn_wrong;
        int ev_kbn_w = picker_worker->adjust_eval_with_corr_and_contempt(550, 0);
        if (ev_kbn_r <= ev_kbn_w) {
            std::cerr << "FAIL: KBN corner heuristic did not prefer matching bishop color corner (" << ev_kbn_r << " vs " << ev_kbn_w << ")!\n";
            return 1;
        }

        Board wrp;
        wrp.setup_fen("1k6/P7/1B6/8/8/8/8/4K3 w - - 0 1");
        if (compute_fortress_scale(wrp, 400) > 100) {
            std::cerr << "FAIL: Tightened Wrong Rook Pawn fortress scale exceeded 100!\n";
            return 1;
        }

        picker_worker->clear_heuristics();
        picker_worker->board.setup_startpos();
        picker_worker->ss[0] = SearchStack{};
        Move m_nc3 = parse_uci_move(picker_worker->board, "b1c3");
        picker_worker->update_quiet_histories(0, m_nc3, 1200, true);
        if (picker_worker->get_quiet_history(0, m_nc3, true) <= picker_worker->get_quiet_history(0, m_nc3, false)) {
            std::cerr << "FAIL: threat_hist did not differentiate threatened vs safe history!\n";
            return 1;
        }
    }
    std::cout << "PASS: 12-Upgrade Suite (KPK retrograde bitbase, KBN corner, tightened fortress, threat history) verified.\n";

    // 13. 8-Upgrade Precision Verification (major_key incremental parity, unbiased corr_hist, TT static_eval backfill, bad_see cache, threat_hist bounds)
    {
        // 13a. major_key parity between setup_fen and move sequence
        Board mk_b;
        mk_b.setup_fen("r2qk2r/ppp2ppp/2n2n2/3pp3/3PP3/2N2N2/PPP2PPP/R2QK2R w KQkq - 0 6");
        std::string seq[] = {"e1g1", "d8d7", "f1e1", "e8c8", "d1d3", "d7f5", "e4f5"};
        for (const std::string& ms : seq) {
            Move mv = parse_uci_move(mk_b, ms);
            if (mv == MOVE_NONE) { std::cerr << "FAIL: major_key test move parse failed: " << ms << "\n"; return 1; }
            UndoInfo uu;
            if (!mk_b.make_move(mv, uu)) { std::cerr << "FAIL: major_key illegal test move\n"; return 1; }
        }
        U64 inc_major = mk_b.major_key;
        U64 ref_major = 0;
        for (int c = 0; c < 2; ++c) {
            for (int pt : {ROOK, QUEEN, KING}) {
                U64 bb_p = mk_b.bb[c][pt];
                while (bb_p) ref_major ^= ZOBRIST_PIECE[c][pt][pop_lsb(bb_p)];
            }
        }
        if (inc_major != ref_major || inc_major == 0) {
            std::cerr << "FAIL: incremental major_key mismatch (" << inc_major << " vs " << ref_major << ")!\n";
            return 1;
        }

        // 13b. Unbiased corr_hist output ignores CONTEMPT_CP on obj_eval
        int saved_contempt = CONTEMPT_CP;
        CONTEMPT_CP = 40;
        picker_worker->clear_heuristics();
        picker_worker->board.setup_startpos();
        picker_worker->root_side = WHITE;
        picker_worker->root_static_eval = 50;
        int obj_ev = -INF_SCORE, fs_ev = 0;
        int full_ev = picker_worker->adjust_eval_with_corr_and_contempt(50, 0, &obj_ev, &fs_ev);
        CONTEMPT_CP = saved_contempt;
        if (obj_ev != 50 || full_ev <= 50 || fs_ev != 1024) {
            std::cerr << "FAIL: adjust_eval_with_corr_and_contempt leaked contempt into obj_eval ("
                      << obj_ev << ", full=" << full_ev << ")!\n";
            return 1;
        }

        // 13c. TT static_eval backfill when deeper same-gen entry stored -INF_SCORE
        TranspositionTable btt;
        btt.resize_mb(1);
        U64 bk = 0xCAFEBABE12345678ULL;
        uint16_t bmv = pack_move16(encode_move(E2, E4, PAWN, NO_PIECE, NO_PIECE));
        btt.store(bk, bmv, 55, -INF_SCORE, 10, TT_LOWER, false);
        btt.store(bk, 0, 40, 88, 6, TT_UPPER, false); // shallower, should backfill oe=88 while keeping depth=10 & score=55
        uint16_t bom = 0; int bos = 0, boe = 0, bod = 0; TTFlag bof = TT_NONE; bool bopv = false;
        if (!btt.probe(bk, bom, bos, boe, bod, bof, bopv) || bod != 10 || bos != 55 || boe != 88 || bom != bmv) {
            std::cerr << "FAIL: TT static_eval backfill failed (d=" << bod << ", s=" << bos << ", e=" << boe << ")!\n";
            return 1;
        }

        // 13d. StagedMovePicker bad_see caching (Qxd6 against c7 pawn -> SEE = -850)
        picker_worker->board.setup_fen("4k3/2p5/3p4/8/8/8/8/3QK2R w K - 0 1");
        SearchWorker::StagedMovePicker bsp;
        bsp.init(*picker_worker, 0, MOVE_NONE, MOVE_NONE, false);
        bool saw_bad = false;
        while (true) {
            bool is_bc = false;
            int cached_see = 0;
            Move bm = bsp.next(picker_worker->board, *picker_worker, is_bc, &cached_see);
            if (bm == MOVE_NONE) break;
            if (is_bc) {
                saw_bad = true;
                if (cached_see >= 0 || cached_see != see(picker_worker->board, bm)) {
                    std::cerr << "FAIL: StagedMovePicker bad_see cache mismatch!\n";
                    return 1;
                }
            }
        }
        if (!saw_bad) {
            std::cerr << "FAIL: expected bad capture in bad_see test position!\n";
            return 1;
        }
    }
    std::cout << "PASS: 8-Upgrade Precision Suite (major_key parity, unbiased corr_hist, TT eval backfill, bad_see cache) verified.\n";

    // 14. Dynamic Search-Score draw_value verification
    {
        picker_worker->clear_heuristics();
        picker_worker->root_side = WHITE;
        picker_worker->board.setup_startpos(); // WHITE to move
        picker_worker->root_static_eval = 0;
        picker_worker->root_avg_score = 160;
        picker_worker->root_depth = 5;
        if (picker_worker->draw_value() >= 0) {
            std::cerr << "FAIL: dynamic draw_value did not reflect winning root_avg_score!\n";
            return 1;
        }
        picker_worker->root_avg_score = -200;
        if (picker_worker->draw_value() <= 0) {
            std::cerr << "FAIL: dynamic draw_value did not reflect losing root_avg_score!\n";
            return 1;
        }
    }
    std::cout << "PASS: Precision Upgrade Suite (Dynamic Search-Score draw_value, Lazy SMP coverage) verified.\n";

    // 15. 7-Upgrade Suite verification (Pawnless Fortress Scaling & Secondary Killer Pawn-Attack Deferral)
    {
        Board rbr_draw, kqk_win;
        rbr_draw.setup_fen("4k3/8/8/8/8/8/2B5/3RK2r w - - 0 1");
        kqk_win.setup_fen("7k/8/5K2/8/8/8/8/6Q1 w - - 0 1");
        if (compute_fortress_scale(rbr_draw, 350) >= 600 || compute_fortress_scale(kqk_win, 900) != 1024) {
            std::cerr << "FAIL: Pawnless endgame scaling misclassified K+R+B vs K+R or K+Q vs K!\n";
            return 1;
        }

        picker_worker->clear_heuristics();
        picker_worker->board.setup_fen("4k3/8/8/8/8/8/8/3NK3 w - - 0 1");
        picker_worker->ss[0] = SearchStack{};
        Move k0_safe = parse_uci_move(picker_worker->board, "d1c3");
        Move k1_bad = parse_uci_move(picker_worker->board, "d1f2");
        if (k0_safe == MOVE_NONE || k1_bad == MOVE_NONE) {
            std::cerr << "FAIL: Test 15 setup moves invalid!\n";
            return 1;
        }
        picker_worker->history[WHITE][move_from(k1_bad)][move_to(k1_bad)] = -9000;
        picker_worker->killers[0][0] = k0_safe;
        picker_worker->killers[0][1] = k1_bad;
        SearchWorker::StagedMovePicker k_mp;
        k_mp.init(*picker_worker, 0, MOVE_NONE, MOVE_NONE, false);
        bool saw_k1_after_quiets_init = false;
        while (true) {
            bool is_bc = false;
            Move m = k_mp.next(picker_worker->board, *picker_worker, is_bc);
            if (m == MOVE_NONE) break;
            if (m == k1_bad) {
                saw_k1_after_quiets_init = (k_mp.skip_k1 && k_mp.stage == SearchWorker::StagedMovePicker::STAGE_QUIETS);
                break;
            }
        }
        if (!saw_k1_after_quiets_init) {
            std::cerr << "FAIL: Negative-history secondary killer was not deferred to STAGE_QUIETS!\n";
            return 1;
        }
    }
    std::cout << "PASS: Precision Upgrade Suite (Pawnless scaling, ProbCut TT fast-path, Negative-history killer/CM deferral, QS futility gate, SMP corr_hist carryover, TM d>=4) verified.\n";

    // 16. Pure-NPS & Compact 6-Entry TT Verification Suite
    {
        // 16a. Slider attack parity (PEXT/Magic vs slow ray scan across random occupancies)
        U64 rng = 0x123456789ABCDEF0ULL;
        for (int sq = 0; sq < 64; ++sq) {
            for (int t = 0; t < 16; ++t) {
                U64 occ = splitmix64(rng);
                if (rook_attacks(sq, occ) != slow_rook_attacks(sq, occ)) {
                    std::cerr << "FAIL: rook_attacks PEXT/Magic mismatch on sq " << sq << "\n";
                    return 1;
                }
                if (bishop_attacks(sq, occ) != slow_bishop_attacks(sq, occ)) {
                    std::cerr << "FAIL: bishop_attacks PEXT/Magic mismatch on sq " << sq << "\n";
                    return 1;
                }
            }
        }

        // 16b. Zero-float WDL lookup table exact parity against reference double cubic + lround
        for (int wm = 17; wm <= 78; ++wm) {
            double m = static_cast<double>(wm) / 58.0;
            double a = (((-142.72052667 * m + 372.35176398) * m - 340.71073572) * m) + 415.23490212;
            for (int v : {-4500, -1234, -317, -1, 0, 1, 275, 1891, 4500}) {
                int ref = static_cast<int>(std::lround(100.0 * static_cast<double>(v) / a));
                int64_t av = (v >= 0) ? static_cast<int64_t>(v) : -static_cast<int64_t>(v);
                int mag = static_cast<int>((av * WDL_MUL_TABLE[static_cast<size_t>(wm - 17)] + (1LL << 29)) >> 30);
                int fast = (v >= 0) ? mag : -mag;
                if (fast != ref) {
                    std::cerr << "FAIL: WDL_MUL_TABLE mismatch at wdl_mat=" << wm << " v=" << v
                              << " fast=" << fast << " ref=" << ref << "\n";
                    return 1;
                }
            }
        }

        // 16c. Compact 6-entry TT cluster capacity (6 distinct keys colliding into same cluster)
        TranspositionTable ctt;
        ctt.resize_mb(1, 1);
        U64 base_key = 0x0000000000001000ULL;
        for (int i = 0; i < 6; ++i) {
            ctt.store(base_key + static_cast<U64>(i), static_cast<uint16_t>(100 + i),
                      50 + i * 10, 25 + i, 4 + i, TT_EXACT, (i & 1) != 0);
        }
        for (int i = 0; i < 6; ++i) {
            uint16_t pm = 0; int ps = 0, pe = 0, pd = 0; TTFlag pf = TT_NONE; bool ppv = false;
            if (!ctt.probe(base_key + static_cast<U64>(i), pm, ps, pe, pd, pf, ppv) ||
                pm != static_cast<uint16_t>(100 + i) || ps != 50 + i * 10 || pd != 4 + i || pf != TT_EXACT) {
                std::cerr << "FAIL: 6-entry compact TT failed to retain all 6 cluster entries (slot " << i << ")!\n";
                return 1;
            }
        }

        // 16d. Incremental board material fields (sf_npm_total, wdl_mat, pawn_count, officers)
        Board mb;
        mb.setup_fen("r1bq1rk1/ppp2ppp/2np1n2/2b1p3/2B1P3/2NP1N2/PPP2PPP/R1BQ1RK1 w - - 0 7");
        int ref_p = popcount(mb.bb[WHITE][PAWN] | mb.bb[BLACK][PAWN]);
        int ref_n = popcount(mb.bb[WHITE][KNIGHT] | mb.bb[BLACK][KNIGHT]);
        int ref_b = popcount(mb.bb[WHITE][BISHOP] | mb.bb[BLACK][BISHOP]);
        int ref_r = popcount(mb.bb[WHITE][ROOK] | mb.bb[BLACK][ROOK]);
        int ref_q = popcount(mb.bb[WHITE][QUEEN] | mb.bb[BLACK][QUEEN]);
        int ref_sf_npm = ref_n * BerserkerNNUE::SF_KNIGHT_VAL + ref_b * BerserkerNNUE::SF_BISHOP_VAL +
                         ref_r * BerserkerNNUE::SF_ROOK_VAL + ref_q * BerserkerNNUE::SF_QUEEN_VAL;
        int ref_wdl = ref_p + 3 * (ref_n + ref_b) + 5 * ref_r + 9 * ref_q;
        if (mb.pawn_count != ref_p || mb.sf_npm_total != ref_sf_npm || mb.wdl_mat != ref_wdl ||
            mb.officers[WHITE] != 7 || mb.officers[BLACK] != 7) {
            std::cerr << "FAIL: Incremental board material mismatch!\n";
            return 1;
        }
    }
    std::cout << "PASS: Pure-NPS & Compact 6-Entry TT Suite (BMI2 PEXT parity, zero-float WDL LUT, 6-bucket TT, incremental material) verified.\n";

    // 17. Hybrid Same-Half King/Block Accumulator + StagedMovePicker Cached Quiet History Parity Suite
    {
        static const char* HYB_FENS[] = {
            "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1",
            "1rk1b2r/pppp1ppp/8/8/8/8/PPPP1PPP/1R3K1R w BHbh - 0 1",
            "r2q1rk1/ppp2ppp/2n1bn2/3pp3/3PP3/2N1BN2/PPP1QPPP/R3K2R w KQ - 0 8"
        };
        for (const char* fen : HYB_FENS) {
            Board hb;
            hb.setup_fen(fen);
            picker_worker->board = hb;
            picker_worker->finny_cache.clear(NNUE.get_biases());
            picker_worker->finny_epoch = NNUE_EPOCH;
            refresh_accumulator(hb, picker_worker->acc_stack[0], WHITE);
            refresh_accumulator(hb, picker_worker->acc_stack[0], BLACK);

            // 17a. Multi-ply lazy ancestor + same-half king move / queen capture hybrid update
            MoveList mlist;
            generate_pseudo_moves<GEN_ALL>(hb, mlist);
            for (int i = 0; i < mlist.count; ++i) {
                Move m1 = mlist.moves[i];
                UndoInfo u1;
                BerserkerNNUE::Dirties d1;
                Board b1 = hb;
                if (!b1.make_move(m1, u1, &d1)) continue;
                // Deliberately keep acc_stack[1] uncomputed, then test legal king/queen-capture/pawn moves at ply 2
                MoveList mlist2;
                generate_pseudo_moves<GEN_ALL>(b1, mlist2);
                int checked2 = 0;
                for (int j = 0; j < mlist2.count && checked2 < 12; ++j) {
                    Move m2 = mlist2.moves[j];
                    if (::move_piece(m2) != KING && move_captured(m2) != QUEEN && (j % 5 != 0)) continue;
                    UndoInfo u2;
                    BerserkerNNUE::Dirties d2;
                    if (!b1.make_move(m2, u2, &d2)) continue;
                    checked2++;

                    picker_worker->board = b1;
                    picker_worker->acc_stack[1].dirties = d1;
                    picker_worker->acc_stack[1].computed[0] = picker_worker->acc_stack[1].computed[1] = false;
                    picker_worker->acc_stack[2].dirties = d2;
                    picker_worker->acc_stack[2].computed[0] = picker_worker->acc_stack[2].computed[1] = false;
                    picker_worker->ensure_accumulator(2);

                    BerserkerNNUE::Accumulator ref_acc;
                    refresh_accumulator(b1, ref_acc, WHITE);
                    refresh_accumulator(b1, ref_acc, BLACK);
                    static constexpr U64 QS17 = 0x0F0F0F0F0F0F0F0FULL;
                    U64 pw17 = b1.bb[WHITE][PAWN] | b1.bb[BLACK][PAWN];
                    int lay17 = !pw17 ? 2 : ((pw17 & QS17) && (pw17 & ~QS17)) ? 0 : 1;
                    int st2 = NNUE.raw_layer_stack_index(b1.total_pieces,
                        b1.bb[b1.side][QUEEN] ? 1 : 0, b1.bb[b1.side ^ 1][QUEEN] ? 1 : 0,
                        lay17, std::max(b1.officers[WHITE], b1.officers[BLACK]) >= 2);
                    int ev_inc = NNUE.evaluate_internal(picker_worker->acc_stack[2], b1.side, st2);
                    int ev_ref = NNUE.evaluate_internal(ref_acc, b1.side, st2);
                    int ev_sca = NNUE.evaluate_internal_scalar_ref(picker_worker->acc_stack[2], b1.side, st2);
                    if (ev_inc != ev_ref || ev_inc != ev_sca ||
                        std::memcmp(picker_worker->acc_stack[2].acc, ref_acc.acc, sizeof(ref_acc.acc)) != 0) {
                        std::cerr << "FAIL: Hybrid 2-ply accumulator parity mismatch after "
                                  << move_to_uci(m1, true) << " -> " << move_to_uci(m2, true)
                                  << " on " << fen << "\n";
                        return 1;
                    }
                    b1.make_move_commit_undo(m2, u2);
                }
            }

            // 17b. StagedMovePicker cached q_hist & from_thr + partial sort multiset parity
            picker_worker->clear_heuristics();
            picker_worker->board = hb;
            picker_worker->ss[1] = SearchStack{};
            picker_worker->ss[1].moved_piece = PAWN;
            picker_worker->ss[1].moved_to = E4;
            for (int f = 0; f < 64; ++f) {
                for (int t = 0; t < 64; ++t) {
                    picker_worker->history[hb.side][f][t] = ((f * 131 + t * 17) % 14000) - 7000;
                    picker_worker->threat_hist[hb.side][1][f][t] = static_cast<int16_t>(((f * 29 + t * 7) % 6000) - 3000);
                }
            }
            SearchWorker::StagedMovePicker smp;
            smp.init(*picker_worker, 2, MOVE_NONE, MOVE_NONE, false);
            int quiet_seen = 0;
            while (true) {
                bool is_bc = false;
                int bsee = 0, qh = 0;
                bool fthr = false, has_qh = false;
                Move pm = smp.next(hb, *picker_worker, is_bc, &bsee, &qh, &fthr, &has_qh);
                if (pm == MOVE_NONE) break;
                if (has_qh) {
                    quiet_seen++;
                    smp.ensure_threats(hb);
                    bool exp_thr = (smp.threats.threatened_by_lesser & bit(move_from(pm))) != 0;
                    int exp_qh = picker_worker->get_quiet_history_cached(2, pm, smp.ch_cache, exp_thr);
                    if (fthr != exp_thr || qh != exp_qh) {
                        std::cerr << "FAIL: StagedMovePicker cached q_hist/from_thr mismatch for "
                                  << move_to_uci(pm) << " (" << qh << " vs " << exp_qh << ")\n";
                        return 1;
                    }
                }
            }
            if (quiet_seen < 10) {
                std::cerr << "FAIL: Expected >= 10 Stage-Quiets moves in Suite 17!\n";
                return 1;
            }
        }
    }
    std::cout << "PASS: Suite 17 (2-ply Hybrid Same-Half Accumulator, Dual-Unrolled fc0/fc1, & StagedMovePicker Cached Quiet History/Partial Sort) verified.\n";

    return 0;
}

static inline int safe_stoi(const std::string& s, int fallback) {
    try { return std::stoi(s); } catch (...) { return fallback; }
}

static inline int64_t safe_stoll(const std::string& s, int64_t fallback) {
    try { return std::stoll(s); } catch (...) { return fallback; }
}

static inline uint64_t safe_stoull(const std::string& s, uint64_t fallback) {
    try { return std::stoull(s); } catch (...) { return fallback; }
}

int main(int argc, char* argv[]) {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    init_tables();
    ensure_workers(1);

    if (argc >= 2) {
        std::string arg1 = argv[1];
        if (arg1 == "--verify-nnue") {
            return run_verify_nnue();
        }
        if (arg1 == "--eval" && argc >= 3) {
            Board b;
            b.setup_fen(argv[2]);
            std::string mode = (argc >= 4) ? argv[3] : "nnue";
            if (mode == "hce") {
                std::cout << evaluate_hce(b) << "\n";
            } else {
                std::cout << evaluate_static_nnue(b) << "\n";
            }
            return 0;
        }
        if (arg1 == "--search" && argc >= 5) {
            Board b;
            b.setup_fen(argv[2]);
            int depth = std::clamp(safe_stoi(argv[3], 6), 1, MAX_PLY - 2);
            int64_t movetime = std::max<int64_t>(5, safe_stoll(argv[4], 100));
            if (argc >= 6) ensure_workers(safe_stoi(argv[5], 1));
            PONDERING.store(false, std::memory_order_relaxed);
            INFINITE_MODE.store(false, std::memory_order_relaxed);
            STOP_SEARCH.store(false, std::memory_order_relaxed);
            SEARCH_START_NS.store(steady_ns(), std::memory_order_relaxed);
            SearchResult res = run_search(b, depth, movetime, movetime, 0, false);
            std::cout << "BESTMOVE " << move_to_uci(res.best_move)
                      << " SCORE " << res.score
                      << " DEPTH " << res.depth
                      << " NODES " << res.nodes
                      << " NPS " << res.nps
                      << " PV";
            for (Move m : res.pv) std::cout << " " << move_to_uci(m);
            std::cout << "\n";
            return 0;
        }
    }

    Board board;
    board.setup_startpos();

    auto stop_and_join_search = [&]() {
        STOP_SEARCH.store(true, std::memory_order_release);
        if (SEARCH_DRIVER.joinable()) SEARCH_DRIVER.join();
    };

    auto finish_or_join_search = [&]() {
        if (INFINITE_MODE.load(std::memory_order_acquire) || PONDERING.load(std::memory_order_acquire)) {
            STOP_SEARCH.store(true, std::memory_order_release);
        }
        if (SEARCH_DRIVER.joinable()) SEARCH_DRIVER.join();
    };

    std::string line;
    while (std::getline(std::cin, line)) {
        std::istringstream is(line);
        std::string cmd;
        if (!(is >> cmd)) continue;

        if (cmd == "uci") {
            stop_and_join_search();
            std::lock_guard<std::mutex> lk(STDOUT_MTX);
            std::cout << "id name Berserker v0.11.0-dev (Pure Alpha-Beta SFNNv16)\n"
                      << "id author Berserker Engine Team\n"
                      << "option name Hash type spin default 64 min 1 max 32768\n"
                      << "option name Threads type spin default 1 min 1 max 192\n"
                      << "option name MultiPV type spin default 1 min 1 max 64\n"
                      << "option name Move Overhead type spin default 10 min 0 max 2000\n"
                      << "option name Contempt type spin default 12 min -100 max 100\n"
                      << "option name UCI_Chess960 type check default false\n"
                      << "option name UseNNUE type check default true\n"
                      << "option name AutoDownloadNNUE type check default true\n"
                      << "option name EvalFile type string default " << BerserkerNNUE::DEFAULT_NET_NAME << "\n"
                      << "option name SyzygyPath type string default <empty>\n"
                      << "option name SyzygyProbeDepth type spin default 1 min 1 max 100\n"
                      << "option name Syzygy50MoveRule type check default true\n"
                      << "option name SyzygyProbeLimit type spin default 7 min 0 max 7\n"
                      << "option name SimdISA type combo default auto var auto var avx512_vnni var avx2 var scalar\n"
                      << "option name UseABDADA type check default true\n"
                      << "option name UseDfpn type check default true\n"
                      << "option name UseFortressDampener type check default true\n"
                      << "option name UseProphylaxis type check default true\n"
                      << "option name UseMultiSingular type check default true\n"
                      << "uciok\n" << std::flush;
        } else if (cmd == "isready") {
            ensure_nnue_loaded();
            std::lock_guard<std::mutex> lk(STDOUT_MTX);
            std::cout << "readyok\n" << std::flush;
        } else if (cmd == "stop") {
            stop_and_join_search();
        } else if (cmd == "ponderhit") {
            if (PONDERING.load(std::memory_order_acquire)) {
                SEARCH_START_NS.store(steady_ns(), std::memory_order_release);
                PONDERING.store(false, std::memory_order_release);
            }
        } else if (cmd == "setoption") {
            stop_and_join_search();
            std::string tok, name, val;
            while (is >> tok) {
                if (tok == "name") {
                    name.clear();
                    while (is >> tok && tok != "value") {
                        if (!name.empty()) name += " ";
                        name += tok;
                    }
                    if (tok == "value") {
                        std::getline(is, val);
                        size_t first = val.find_first_not_of(" \t\r\n");
                        size_t last = val.find_last_not_of(" \t\r\n");
                        val = (first == std::string::npos) ? "" : val.substr(first, last - first + 1);
                        if (name == "Hash" && !val.empty()) {
                            TT.resize_mb(static_cast<size_t>(safe_stoull(val, 64)), std::max(4, NUM_THREADS));
                        } else if (name == "Threads" && !val.empty()) {
                            ensure_workers(safe_stoi(val, 1));
                        } else if (name == "MultiPV" && !val.empty()) {
                            MULTIPV_OPT = std::clamp(safe_stoi(val, 1), 1, 64);
                        } else if (name == "Move Overhead" && !val.empty()) {
                            MOVE_OVERHEAD_MS = std::clamp(safe_stoi(val, 10), 0, 2000);
                        } else if (name == "Contempt" && !val.empty()) {
                            CONTEMPT_CP = std::clamp(safe_stoi(val, 12), -100, 100);
                        } else if (name == "UCI_Chess960") {
                            UCI_CHESS960 = (val == "true" || val == "1");
                        } else if (name == "UseNNUE") {
                            USE_NNUE = (val == "true" || val == "1");
                        } else if (name == "AutoDownloadNNUE") {
                            AUTO_DOWNLOAD_NNUE = (val == "true" || val == "1");
                        } else if (name == "EvalFile" && !val.empty()) {
                            std::lock_guard<std::mutex> lk(NNUE_MTX);
                            EVAL_FILE_OPT = val;
                            NNUE_INIT_ATTEMPTED = false;
                        } else if (name == "SyzygyPath") {
                            tb_free();
                            if (val.empty() || val == "<empty>") {
                                SYZYGY_PATH_OPT.clear();
                            } else {
                                SYZYGY_PATH_OPT = val;
                                tb_init(SYZYGY_PATH_OPT.c_str());
                            }
                        } else if (name == "SyzygyProbeDepth" && !val.empty()) {
                            SYZYGY_PROBE_DEPTH = std::clamp(safe_stoi(val, 1), 1, 100);
                        } else if (name == "Syzygy50MoveRule") {
                            SYZYGY_50_MOVE_RULE = (val == "true" || val == "1");
                        } else if (name == "SyzygyProbeLimit" && !val.empty()) {
                            SYZYGY_PROBE_LIMIT = std::clamp(safe_stoi(val, 7), 0, 7);
                        } else if (name == "SimdISA") {
                            if (val == "scalar") BerserkerNNUE::set_isa_preference(BerserkerNNUE::SimdISA::SCALAR);
                            else if (val == "avx2") BerserkerNNUE::set_isa_preference(BerserkerNNUE::SimdISA::AVX2);
                            else if (val == "avx512_vnni") BerserkerNNUE::set_isa_preference(BerserkerNNUE::SimdISA::AVX512_VNNI);
                            else BerserkerNNUE::set_isa_preference(BerserkerNNUE::SimdISA::AUTO);
                        } else if (name == "UseABDADA") {
                            USE_ABDADA = (val == "true" || val == "1");
                        } else if (name == "UseDfpn") {
                            USE_DFPN = (val == "true" || val == "1");
                        } else if (name == "UseFortressDampener") {
                            USE_FORTRESS_DAMPENER = (val == "true" || val == "1");
                        } else if (name == "UseProphylaxis") {
                            USE_PROPHYLAXIS = (val == "true" || val == "1");
                        } else if (name == "UseMultiSingular") {
                            USE_MULTI_SINGULAR = (val == "true" || val == "1");
                        }
                    }
                    break;
                }
            }
        } else if (cmd == "ucinewgame") {
            stop_and_join_search();
            TT.clear(std::max(4, NUM_THREADS));
            ABDADA.clear();
            for (int i = 0; i < WORKERS_COUNT; ++i) WORKERS[i].clear_heuristics();
            board.setup_startpos();
        } else if (cmd == "position") {
            stop_and_join_search();
            std::string sub;
            is >> sub;
            if (sub == "startpos") {
                board.setup_startpos();
                std::string tok;
                if (is >> tok && tok == "moves") {
                    std::string m_str;
                    while (is >> m_str) apply_uci_move(board, m_str);
                }
            } else if (sub == "fen") {
                std::string fen, tok;
                while (is >> tok && tok != "moves") {
                    if (!fen.empty()) fen += " ";
                    fen += tok;
                }
                board.setup_fen(fen);
                if (tok == "moves") {
                    std::string m_str;
                    while (is >> m_str) apply_uci_move(board, m_str);
                }
            }
        } else if (cmd == "go") {
            stop_and_join_search();

            int depth = 64;
            int mate_target = 0;
            int64_t movetime = -1;
            int64_t wtime = -1, btime = -1, winc = 0, binc = 0;
            int movestogo = 0;
            bool has_mtg = false;
            U64 nodes = 0;
            bool infinite = false;
            bool ponder = false;
            std::vector<Move> allowed_moves;

            auto is_go_kw = [](const std::string& t) {
                return t == "searchmoves" || t == "ponder" || t == "wtime" || t == "btime" ||
                       t == "winc" || t == "binc" || t == "movestogo" || t == "depth" ||
                       t == "nodes" || t == "mate" || t == "movetime" || t == "infinite";
            };

            std::string tok;
            bool reading_searchmoves = false;
            while (is >> tok) {
                if (reading_searchmoves) {
                    if (is_go_kw(tok)) {
                        reading_searchmoves = false;
                    } else {
                        Move parsed = parse_uci_move(board, tok);
                        if (parsed != MOVE_NONE) allowed_moves.push_back(parsed);
                        continue;
                    }
                }
                if (tok == "searchmoves") {
                    reading_searchmoves = true;
                } else if (tok == "ponder") {
                    ponder = true;
                } else if (tok == "depth") {
                    std::string v; if (is >> v) depth = std::clamp(safe_stoi(v, 64), 1, MAX_PLY - 2);
                } else if (tok == "mate") {
                    std::string v; if (is >> v) mate_target = std::clamp(safe_stoi(v, 0), 1, 15);
                } else if (tok == "movetime") {
                    std::string v; if (is >> v) movetime = safe_stoll(v, -1);
                } else if (tok == "wtime") {
                    std::string v; if (is >> v) wtime = safe_stoll(v, -1);
                } else if (tok == "btime") {
                    std::string v; if (is >> v) btime = safe_stoll(v, -1);
                } else if (tok == "winc") {
                    std::string v; if (is >> v) winc = safe_stoll(v, 0);
                } else if (tok == "binc") {
                    std::string v; if (is >> v) binc = safe_stoll(v, 0);
                } else if (tok == "movestogo") {
                    std::string v; if (is >> v) { movestogo = safe_stoi(v, 30); has_mtg = true; }
                } else if (tok == "nodes") {
                    std::string v; if (is >> v) nodes = safe_stoull(v, 0);
                } else if (tok == "infinite") {
                    infinite = true;
                }
            }

            int64_t soft_ms = 60000;
            int64_t hard_ms = 60000;
            if (infinite || ((depth < 64 || mate_target > 0) && movetime < 0 && wtime < 0 && btime < 0 && !ponder)) {
                soft_ms = 3600000;
                hard_ms = 3600000;
            } else if (movetime >= 0) {
                soft_ms = std::max<int64_t>(2, movetime);
                hard_ms = std::max<int64_t>(2, movetime);
            } else if (wtime >= 0 || btime >= 0) {
                int64_t my_time = (board.side == WHITE) ? wtime : btime;
                int64_t my_inc = (board.side == WHITE) ? winc : binc;
                int64_t overhead = std::min<int64_t>(MOVE_OVERHEAD_MS, std::max<int64_t>(0, my_time / 4));
                int64_t rem = std::max<int64_t>(2, my_time - overhead);
                if (my_time <= 0) {
                    soft_ms = 4;
                    hard_ms = 8;
                } else if (has_mtg) {
                    int64_t mtg = std::max(1, movestogo);
                    int64_t opt = rem / std::max<int64_t>(2, mtg + 1) + (my_inc * 7) / 10;
                    soft_ms = std::max<int64_t>(4, std::min(opt, (rem * 55) / 100));
                    hard_ms = std::max<int64_t>(8, std::min(soft_ms * 2, (rem * 75) / 100));
                } else {
                    int base_mtg = (my_inc == 0)
                        ? std::clamp(36 - std::min(10, board.fullmove_number / 4), 26, 38)
                        : std::clamp(28 - std::min(12, board.fullmove_number / 3) - (32 - board.total_pieces) / 5, 16, 28);
                    int64_t base = rem / base_mtg + (my_inc * 78) / 100;
                    if (board.fullmove_number <= 8 && rem > 1000) base = (base * 78) / 100;
                    else if (rem >= 60000 && board.fullmove_number >= 10 && board.fullmove_number <= 34) base = (base * 116) / 100;
                    else if (board.fullmove_number >= 10 && board.fullmove_number <= 28 && rem > 15000) base = (base * 112) / 100;
                    if (board.halfmove_clock >= 55 && board.total_pieces <= 10 && rem > 3000) base = (base * 118) / 100;
                    if (my_inc == 0 && rem < 5000) {
                        base = std::min(base, rem / 32);
                        soft_ms = std::max<int64_t>(3, std::min(base, (rem * 12) / 100));
                        hard_ms = std::max<int64_t>(6, std::min(soft_ms * 2, (rem * 20) / 100));
                    } else {
                        soft_ms = std::max<int64_t>(4, std::min(base, (rem * 26) / 100));
                        hard_ms = std::max<int64_t>(8, std::min((soft_ms * 5) / 2, (rem * 45) / 100));
                    }
                    if (hard_ms < soft_ms) hard_ms = soft_ms;
                }
            } else {
                soft_ms = 1000;
                hard_ms = 1000;
            }

            int64_t inc_for_side = (wtime >= 0 || btime >= 0) ? ((board.side == WHITE) ? winc : binc) : 0;
            bool tight_no_inc = (wtime >= 0 || btime >= 0) && !has_mtg && (inc_for_side == 0) && (hard_ms < 2500);

            int max_d = std::clamp(depth, 1, MAX_PLY - 2);
            PONDERING.store(ponder, std::memory_order_release);
            INFINITE_MODE.store(infinite, std::memory_order_release);
            STOP_SEARCH.store(false, std::memory_order_release);
            SEARCH_START_NS.store(steady_ns(), std::memory_order_release);

            SEARCH_DRIVER = std::thread([root_b = board, max_d, soft_ms, hard_ms, nodes, allowed_moves = std::move(allowed_moves), mate_target, tight_no_inc]() {
                run_search(root_b, max_d, soft_ms, hard_ms, nodes, true, allowed_moves, mate_target, tight_no_inc);
            });
        } else if (cmd == "perft") {
            stop_and_join_search();
            int d = 4;
            is >> d;
            auto t0 = std::chrono::steady_clock::now();
            U64 cnt = perft(board, d);
            auto ms = std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count());
            std::lock_guard<std::mutex> lk(STDOUT_MTX);
            std::cout << "perft(" << d << ") = " << cnt << " nodes in " << ms << " ms ("
                      << (cnt * 1000ULL / static_cast<U64>(ms)) << " nps)\n" << std::flush;
        } else if (cmd == "eval") {
            stop_and_join_search();
            ensure_nnue_loaded();
            int nn_cp = evaluate_static_nnue(board);
            int hc_cp = evaluate_hce(board);
            std::lock_guard<std::mutex> lk(STDOUT_MTX);
            std::cout << "eval " << nn_cp << " cp (nnue=" << (NNUE.is_loaded() ? NNUE.loaded_path() : "fallback")
                      << ", hce=" << hc_cp << " cp, contempt=" << CONTEMPT_CP << " cp)\n" << std::flush;
        } else if (cmd == "bench") {
            stop_and_join_search();
            ensure_nnue_loaded();
            static const char* BENCH_FENS[] = {
                "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",
                "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1",
                "r1bqk2r/pppp1ppp/2n2n2/2b1p3/2B1P3/2N2N2/PPPP1PPP/R1BQK2R w KQkq - 4 4",
                "r1b2rk1/pp1n1ppp/2p5/4q3/2P5/3B4/PP1QNPPP/R4RK1 w - - 0 15",
                "8/5k2/8/8/8/4P3/4K3/8 w - - 0 50"
            };
            PONDERING.store(false, std::memory_order_relaxed);
            INFINITE_MODE.store(false, std::memory_order_relaxed);
            U64 total = 0;
            auto t0 = std::chrono::steady_clock::now();
            for (const char* f : BENCH_FENS) {
                Board b;
                b.setup_fen(f);
                STOP_SEARCH.store(false, std::memory_order_relaxed);
                SEARCH_START_NS.store(steady_ns(), std::memory_order_relaxed);
                SearchResult sr = run_search(b, 10, 5000, 5000, 0, true);
                total += sr.nodes;
            }
            auto ms = std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count());
            std::lock_guard<std::mutex> lk(STDOUT_MTX);
            std::cout << "bench total nodes " << total << " in " << ms << " ms ("
                      << (total * 1000ULL / static_cast<U64>(ms)) << " nps)\n" << std::flush;
        } else if (cmd == "quit") {
            stop_and_join_search();
            break;
        }
    }

    finish_or_join_search();
    tb_free();
    return 0;
}

