/**
 * ============================================================================
 * BERSERKER v0.6.1: STANDALONE BITBOARD C++17 UCI CHESS ENGINE
 * ============================================================================
 * Architecture:
 * - Clean-Room C++17 Bitboard UCI Chess Engine (Zero external dependencies)
 * - Board: 64-bit Bitboards + Mailbox, incremental make/unmake, 64-bit Zobrist
 * - Search: Iterative Deepening PVS + Aspiration Windows + Lazy SMP Threads
 * - Selectivity: Check Extensions, RFP, Null-Move Pruning, IIR, Futility,
 *                LMP, LMR, SEE Capture Pruning, Delta-Pruned Quiescence Search
 * - Move Ordering: TT Move -> Good Captures (MVV-LVA + SEE) -> Killer 1/2 ->
 *                  Countermove -> History Gravity -> Losing Captures
 * - Eval: Tapered MG/EG (PST, Mobility, Bishop Pair, Pawn Structure,
 *         Passed Pawns, Rook Open Files, King Shield & Attack Zone)
 * ============================================================================
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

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

inline std::string move_to_uci(Move m) {
    if (m == MOVE_NONE) return "0000";
    std::string s = square_to_str(move_from(m)) + square_to_str(move_to(m));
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
// Precomputed Attack & Bitboard Tables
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

static U64 ZOBRIST_PIECE[2][6][64];
static U64 ZOBRIST_CASTLING[16];
static U64 ZOBRIST_EP[8];
static U64 ZOBRIST_SIDE;

static int LMR_TABLE[MAX_PLY][64];

static constexpr int CASTLING_MASK[64] = {
    13, 15, 15, 15, 12, 15, 15, 14,
    15, 15, 15, 15, 15, 15, 15, 15,
    15, 15, 15, 15, 15, 15, 15, 15,
    15, 15, 15, 15, 15, 15, 15, 15,
    15, 15, 15, 15, 15, 15, 15, 15,
    15, 15, 15, 15, 15, 15, 15, 15,
    15, 15, 15, 15, 15, 15, 15, 15,
     7, 15, 15, 15,  3, 15, 15, 11
};

inline U64 splitmix64(U64& state) {
    U64 z = (state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

void init_tables() {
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

        // Pawns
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

        // Knights
        KNIGHT_ATTACKS[sq] = 0;
        for (int i = 0; i < 8; ++i) {
            int nf = f + df_k[i], nr = r + dr_k[i];
            if (nf >= 0 && nf < 8 && nr >= 0 && nr < 8)
                KNIGHT_ATTACKS[sq] |= bit(make_sq(nf, nr));
        }

        // Kings & King Zones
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

        // Rays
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

        // Pawn structure masks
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
            else LMR_TABLE[d][m] = static_cast<int>(0.75 + std::log(d) * std::log(m) / 2.25);
        }
    }
}

inline U64 rook_attacks(int sq, U64 occ) {
    U64 attacks = 0;
    U64 n = RAYS[NORTH][sq];
    U64 b = n & occ;
    if (b) n ^= RAYS[NORTH][lsb(b)];
    attacks |= n;

    U64 e = RAYS[EAST][sq];
    b = e & occ;
    if (b) e ^= RAYS[EAST][lsb(b)];
    attacks |= e;

    U64 s = RAYS[SOUTH][sq];
    b = s & occ;
    if (b) s ^= RAYS[SOUTH][msb(b)];
    attacks |= s;

    U64 w = RAYS[WEST][sq];
    b = w & occ;
    if (b) w ^= RAYS[WEST][msb(b)];
    attacks |= w;
    return attacks;
}

inline U64 bishop_attacks(int sq, U64 occ) {
    U64 attacks = 0;
    U64 ne = RAYS[NE][sq];
    U64 b = ne & occ;
    if (b) ne ^= RAYS[NE][lsb(b)];
    attacks |= ne;

    U64 nw = RAYS[NW][sq];
    b = nw & occ;
    if (b) nw ^= RAYS[NW][lsb(b)];
    attacks |= nw;

    U64 se = RAYS[SE][sq];
    b = se & occ;
    if (b) se ^= RAYS[SE][msb(b)];
    attacks |= se;

    U64 sw = RAYS[SW][sq];
    b = sw & occ;
    if (b) sw ^= RAYS[SW][msb(b)];
    attacks |= sw;
    return attacks;
}

inline U64 queen_attacks(int sq, U64 occ) {
    return rook_attacks(sq, occ) | bishop_attacks(sq, occ);
}

// ----------------------------------------------------------------------------
// Board State + Incremental Make/Unmake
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
    Color side = WHITE;
    int castling = 0;
    int ep_square = SQ_NONE;
    int halfmove_clock = 0;
    int fullmove_number = 1;
    U64 zobrist_key = 0;
    U64 rep_history[2048]{};
    int game_ply = 0;

    Board() { setup_startpos(); }

    void clear() {
        std::memset(bb, 0, sizeof(bb));
        std::memset(occ, 0, sizeof(occ));
        for (int i = 0; i < 64; ++i) {
            piece_on[i] = NO_PIECE;
            color_on[i] = -1;
        }
        side = WHITE;
        castling = 0;
        ep_square = SQ_NONE;
        halfmove_clock = 0;
        fullmove_number = 1;
        zobrist_key = 0;
        game_ply = 0;
    }

    inline void put_piece(Color c, int pt, int sq) {
        U64 m = bit(sq);
        bb[c][pt] |= m;
        occ[c] |= m;
        occ[2] |= m;
        piece_on[sq] = pt;
        color_on[sq] = c;
        zobrist_key ^= ZOBRIST_PIECE[c][pt][sq];
    }

    inline void remove_piece(Color c, int pt, int sq) {
        U64 m = bit(sq);
        bb[c][pt] ^= m;
        occ[c] ^= m;
        occ[2] ^= m;
        piece_on[sq] = NO_PIECE;
        color_on[sq] = -1;
        zobrist_key ^= ZOBRIST_PIECE[c][pt][sq];
    }

    inline void move_piece(Color c, int pt, int from, int to) {
        U64 m = bit(from) | bit(to);
        bb[c][pt] ^= m;
        occ[c] ^= m;
        occ[2] ^= m;
        piece_on[from] = NO_PIECE;
        color_on[from] = -1;
        piece_on[to] = pt;
        color_on[to] = c;
        zobrist_key ^= ZOBRIST_PIECE[c][pt][from] ^ ZOBRIST_PIECE[c][pt][to];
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

        if (cast.find('K') != std::string::npos) castling |= 1;
        if (cast.find('Q') != std::string::npos) castling |= 2;
        if (cast.find('k') != std::string::npos) castling |= 4;
        if (cast.find('q') != std::string::npos) castling |= 8;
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

    inline bool in_check(Color c) const {
        if (!bb[c][KING]) return false;
        return is_square_attacked(lsb(bb[c][KING]), static_cast<Color>(c ^ 1));
    }

    inline U64 attackers_to(int sq, U64 occupied) const {
        return (PAWN_ATTACKS[BLACK][sq] & bb[WHITE][PAWN]) |
               (PAWN_ATTACKS[WHITE][sq] & bb[BLACK][PAWN]) |
               (KNIGHT_ATTACKS[sq] & (bb[WHITE][KNIGHT] | bb[BLACK][KNIGHT])) |
               (KING_ATTACKS[sq] & (bb[WHITE][KING] | bb[BLACK][KING])) |
               (bishop_attacks(sq, occupied) & (bb[WHITE][BISHOP] | bb[BLACK][BISHOP] | bb[WHITE][QUEEN] | bb[BLACK][QUEEN])) |
               (rook_attacks(sq, occupied) & (bb[WHITE][ROOK] | bb[BLACK][ROOK] | bb[WHITE][QUEEN] | bb[BLACK][QUEEN]));
    }

    inline bool make_move(Move m, UndoInfo& u) {
        u.castling = castling;
        u.ep_square = ep_square;
        u.halfmove_clock = halfmove_clock;
        u.zobrist_key = zobrist_key;

        Color us = side;
        Color them = static_cast<Color>(us ^ 1);
        int from = move_from(m);
        int to = move_to(m);
        int pt = ::move_piece(m);
        int cap = move_captured(m);
        int promo = move_promo(m);

        if (ep_square != SQ_NONE) {
            zobrist_key ^= ZOBRIST_EP[file_of(ep_square)];
            ep_square = SQ_NONE;
        }
        zobrist_key ^= ZOBRIST_CASTLING[castling];

        halfmove_clock = (pt == PAWN || cap != NO_PIECE) ? 0 : (halfmove_clock + 1);

        if (move_is_ep(m)) {
            int cap_sq = to + (us == WHITE ? -8 : 8);
            remove_piece(them, PAWN, cap_sq);
            move_piece(us, PAWN, from, to);
        } else {
            if (cap != NO_PIECE) {
                remove_piece(them, cap, to);
            }
            if (promo != NO_PIECE) {
                remove_piece(us, PAWN, from);
                put_piece(us, promo, to);
            } else {
                move_piece(us, pt, from, to);
            }

            if (move_is_castle(m)) {
                if (to == G1) move_piece(WHITE, ROOK, H1, F1);
                else if (to == C1) move_piece(WHITE, ROOK, A1, D1);
                else if (to == G8) move_piece(BLACK, ROOK, H8, F8);
                else if (to == C8) move_piece(BLACK, ROOK, A8, D8);
            } else if (move_is_dp(m)) {
                int ep_target = (from + to) >> 1;
                if (PAWN_ATTACKS[us][ep_target] & bb[them][PAWN]) {
                    ep_square = ep_target;
                    zobrist_key ^= ZOBRIST_EP[file_of(ep_square)];
                }
            }
        }

        castling &= CASTLING_MASK[from] & CASTLING_MASK[to];
        zobrist_key ^= ZOBRIST_CASTLING[castling];

        side = them;
        zobrist_key ^= ZOBRIST_SIDE;
        if (us == BLACK) fullmove_number++;

        // Legality check: cannot leave our own king in check
        if (in_check(us)) {
            unmake_move(m, u);
            return false;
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
        } else {
            if (move_is_castle(m)) {
                if (to == G1) move_piece(WHITE, ROOK, F1, H1);
                else if (to == C1) move_piece(WHITE, ROOK, D1, A1);
                else if (to == G8) move_piece(BLACK, ROOK, F8, H8);
                else if (to == C8) move_piece(BLACK, ROOK, D8, A8);
            }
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

    inline bool is_repetition() const {
        if (halfmove_clock < 4 || game_ply >= 2048) return false;
        int limit = std::max(0, game_ply - halfmove_clock);
        for (int i = game_ply - 2; i >= limit; i -= 2) {
            if (rep_history[i] == zobrist_key) return true;
        }
        return false;
    }

    inline bool is_insufficient_material() const {
        if (bb[WHITE][PAWN] | bb[BLACK][PAWN] |
            bb[WHITE][ROOK] | bb[BLACK][ROOK] |
            bb[WHITE][QUEEN] | bb[BLACK][QUEEN]) return false;
        int wn = popcount(bb[WHITE][KNIGHT]), wb = popcount(bb[WHITE][BISHOP]);
        int bn = popcount(bb[BLACK][KNIGHT]), bb_cnt = popcount(bb[BLACK][BISHOP]);
        int w_minors = wn + wb, b_minors = bn + bb_cnt;
        if (w_minors == 0 && b_minors == 0) return true;
        if ((w_minors == 1 && b_minors == 0) || (b_minors == 1 && w_minors == 0)) return true;
        return false;
    }
};

// ----------------------------------------------------------------------------
// Pseudo-Legal Move Generation (All Moves or Captures/Queen Promos Only)
// ----------------------------------------------------------------------------
template <bool CAPTURES_ONLY>
void generate_pseudo_moves(const Board& b, MoveList& list) {
    list.count = 0;
    Color us = b.side;
    Color them = static_cast<Color>(us ^ 1);
    U64 enemy = b.occ[them];
    U64 empty = ~b.occ[2];

    // Pawns
    U64 pawns = b.bb[us][PAWN];
    int push_dir = (us == WHITE) ? 8 : -8;
    int start_rank = (us == WHITE) ? 1 : 6;
    int promo_rank = (us == WHITE) ? 7 : 0;

    while (pawns) {
        int from = pop_lsb(pawns);
        int r = rank_of(from);

        // Captures
        U64 att = PAWN_ATTACKS[us][from] & enemy;
        while (att) {
            int to = pop_lsb(att);
            int cap = b.piece_on[to];
            if (rank_of(to) == promo_rank) {
                if constexpr (CAPTURES_ONLY) {
                    list.push(encode_move(from, to, PAWN, cap, QUEEN));
                } else {
                    for (int p : {QUEEN, ROOK, BISHOP, KNIGHT})
                        list.push(encode_move(from, to, PAWN, cap, p));
                }
            } else {
                list.push(encode_move(from, to, PAWN, cap, NO_PIECE));
            }
        }

        // En passant
        if (b.ep_square != SQ_NONE && (PAWN_ATTACKS[us][from] & bit(b.ep_square))) {
            list.push(encode_move(from, b.ep_square, PAWN, PAWN, NO_PIECE, true));
        }

        // Pushes
        int to1 = from + push_dir;
        if (empty & bit(to1)) {
            if (rank_of(to1) == promo_rank) {
                if constexpr (CAPTURES_ONLY) {
                    list.push(encode_move(from, to1, PAWN, NO_PIECE, QUEEN));
                } else {
                    for (int p : {QUEEN, ROOK, BISHOP, KNIGHT})
                        list.push(encode_move(from, to1, PAWN, NO_PIECE, p));
                }
            } else if constexpr (!CAPTURES_ONLY) {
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

    U64 targets = CAPTURES_ONLY ? enemy : ~b.occ[us];

    // Knights
    U64 knights = b.bb[us][KNIGHT];
    while (knights) {
        int from = pop_lsb(knights);
        U64 moves = KNIGHT_ATTACKS[from] & targets;
        while (moves) {
            int to = pop_lsb(moves);
            list.push(encode_move(from, to, KNIGHT, b.piece_on[to], NO_PIECE));
        }
    }

    // Bishops
    U64 bishops = b.bb[us][BISHOP];
    while (bishops) {
        int from = pop_lsb(bishops);
        U64 moves = bishop_attacks(from, b.occ[2]) & targets;
        while (moves) {
            int to = pop_lsb(moves);
            list.push(encode_move(from, to, BISHOP, b.piece_on[to], NO_PIECE));
        }
    }

    // Rooks
    U64 rooks = b.bb[us][ROOK];
    while (rooks) {
        int from = pop_lsb(rooks);
        U64 moves = rook_attacks(from, b.occ[2]) & targets;
        while (moves) {
            int to = pop_lsb(moves);
            list.push(encode_move(from, to, ROOK, b.piece_on[to], NO_PIECE));
        }
    }

    // Queens
    U64 queens = b.bb[us][QUEEN];
    while (queens) {
        int from = pop_lsb(queens);
        U64 moves = queen_attacks(from, b.occ[2]) & targets;
        while (moves) {
            int to = pop_lsb(moves);
            list.push(encode_move(from, to, QUEEN, b.piece_on[to], NO_PIECE));
        }
    }

    // King
    if (b.bb[us][KING]) {
        int ksq = lsb(b.bb[us][KING]);
        U64 moves = KING_ATTACKS[ksq] & targets;
        while (moves) {
            int to = pop_lsb(moves);
            list.push(encode_move(ksq, to, KING, b.piece_on[to], NO_PIECE));
        }

        if constexpr (!CAPTURES_ONLY) {
            if (us == WHITE && ksq == E1) {
                if ((b.castling & 1) && !(b.occ[2] & (bit(F1) | bit(G1)))) {
                    if (!b.is_square_attacked(E1, BLACK) && !b.is_square_attacked(F1, BLACK))
                        list.push(encode_move(E1, G1, KING, NO_PIECE, NO_PIECE, false, false, true));
                }
                if ((b.castling & 2) && !(b.occ[2] & (bit(D1) | bit(C1) | bit(B1)))) {
                    if (!b.is_square_attacked(E1, BLACK) && !b.is_square_attacked(D1, BLACK))
                        list.push(encode_move(E1, C1, KING, NO_PIECE, NO_PIECE, false, false, true));
                }
            } else if (us == BLACK && ksq == E8) {
                if ((b.castling & 4) && !(b.occ[2] & (bit(F8) | bit(G8)))) {
                    if (!b.is_square_attacked(E8, WHITE) && !b.is_square_attacked(F8, WHITE))
                        list.push(encode_move(E8, G8, KING, NO_PIECE, NO_PIECE, false, false, true));
                }
                if ((b.castling & 8) && !(b.occ[2] & (bit(D8) | bit(C8) | bit(B8)))) {
                    if (!b.is_square_attacked(E8, WHITE) && !b.is_square_attacked(D8, WHITE))
                        list.push(encode_move(E8, C8, KING, NO_PIECE, NO_PIECE, false, false, true));
                }
            }
        }
    }
}

// ----------------------------------------------------------------------------
// Evaluation: Tapered MG/EG + PST + Mobility + Pawn Structure + King Safety
// ----------------------------------------------------------------------------
static constexpr int MG_VAL[7] = { 82, 337, 365, 477, 1025, 0, 0 };
static constexpr int EG_VAL[7] = { 94, 281, 297, 512,  936, 0, 0 };
static constexpr int SEE_VAL[7] = { 100, 320, 330, 500, 950, 20000, 0 };
static constexpr int PHASE_WT[6] = { 0, 1, 1, 2, 4, 0 };

// PeSTO-style Tapered Piece-Square Tables (row 0 = rank 8, row 7 = rank 1)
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

int evaluate(const Board& b) {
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

        // Bishop pair
        if (popcount(b.bb[c][BISHOP]) >= 2) {
            mg[c] += 28;
            eg[c] += 48;
        }

        // Pawns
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

        // Knights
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
            if (att & enemy_kzone) attack_units[c] += popcount(att & enemy_kzone) * 6;
        }

        // Bishops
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
            if (att & enemy_kzone) attack_units[c] += popcount(att & enemy_kzone) * 6;
        }

        // Rooks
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
            if (att & enemy_kzone) attack_units[c] += popcount(att & enemy_kzone) * 8;
        }

        // Queens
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
            if (att & enemy_kzone) attack_units[c] += popcount(att & enemy_kzone) * 12;
        }

        // King PST + Pawn Shield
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

    int au_w = std::min(65, attack_units[WHITE]);
    int au_b = std::min(65, attack_units[BLACK]);
    mg[WHITE] += (au_w * au_w) / 18;
    mg[BLACK] += (au_b * au_b) / 18;

    int mg_score = mg[WHITE] - mg[BLACK];
    int eg_score = eg[WHITE] - eg[BLACK];
    int clamped_phase = std::min(24, phase);
    int score = (mg_score * clamped_phase + eg_score * (24 - clamped_phase)) / 24;

    // Slight tempo bonus for side to move
    return (b.side == WHITE ? score : -score) + 10;
}

// ----------------------------------------------------------------------------
// Static Exchange Evaluation (Bitboard X-Ray SEE)
// ----------------------------------------------------------------------------
int see(const Board& b, Move m) {
    if (move_is_ep(m)) return 0;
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
// Shared Lockless XOR-Tagged Transposition Table
// ----------------------------------------------------------------------------
enum TTFlag : uint8_t { TT_NONE = 0, TT_EXACT = 1, TT_LOWER = 2, TT_UPPER = 3 };

struct TTEntry {
    std::atomic<U64> key{0};
    std::atomic<U64> data{0}; // packed: move(24) | score(16) | depth(8) | flag(2) | gen(6)
};

inline U64 pack_tt_data(Move m, int score, int depth, TTFlag flag, uint8_t gen) {
    U64 um = static_cast<U64>(m & 0xFFFFFFu);
    U64 us = static_cast<U64>(static_cast<uint16_t>(static_cast<int16_t>(score)));
    U64 ud = static_cast<U64>(static_cast<uint8_t>(depth));
    U64 uf = static_cast<U64>(flag & 3);
    U64 ug = static_cast<U64>(gen & 63);
    return um | (us << 24) | (ud << 40) | (uf << 48) | (ug << 50);
}

inline void unpack_tt_data(U64 data, Move& m, int& score, int& depth, TTFlag& flag, uint8_t& gen) {
    m = static_cast<Move>(data & 0xFFFFFFu);
    score = static_cast<int>(static_cast<int16_t>(static_cast<uint16_t>((data >> 24) & 0xFFFFu)));
    depth = static_cast<int>(static_cast<uint8_t>((data >> 40) & 0xFFu));
    flag = static_cast<TTFlag>((data >> 48) & 3u);
    gen = static_cast<uint8_t>((data >> 50) & 63u);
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
    std::unique_ptr<TTEntry[]> entries;
    size_t num_entries = 0;
    size_t mask = 0;
    uint8_t generation = 0;

public:
    TranspositionTable() { resize_mb(64); }

    void resize_mb(size_t mb) {
        size_t clamped_mb = std::max<size_t>(1, std::min<size_t>(mb, 32768));
        size_t bytes = clamped_mb * 1024ULL * 1024ULL;
        size_t target = bytes / sizeof(TTEntry);
        size_t pow2 = 1;
        while ((pow2 << 1) <= target) pow2 <<= 1;
        entries = std::make_unique<TTEntry[]>(pow2);
        num_entries = pow2;
        mask = pow2 - 1;
    }

    void clear() {
        for (size_t i = 0; i < num_entries; ++i) {
            entries[i].key.store(0, std::memory_order_relaxed);
            entries[i].data.store(0, std::memory_order_relaxed);
        }
        generation = 0;
    }

    void new_search() { generation = (generation + 1) & 63; }

    inline bool probe(U64 key, Move& m, int& score, int& depth, TTFlag& flag) const {
        const TTEntry& e = entries[key & mask];
        U64 k = e.key.load(std::memory_order_relaxed);
        U64 d = e.data.load(std::memory_order_relaxed);
        if ((k ^ d) == key && d != 0) {
            uint8_t gen;
            unpack_tt_data(d, m, score, depth, flag, gen);
            return true;
        }
        return false;
    }

    inline void store(U64 key, Move m, int score, int depth, TTFlag flag) {
        TTEntry& e = entries[key & mask];
        U64 old_d = e.data.load(std::memory_order_relaxed);
        U64 old_k = e.key.load(std::memory_order_relaxed);
        if (old_d != 0 && (old_k ^ old_d) == key) {
            Move om; int os, od; TTFlag of; uint8_t og;
            unpack_tt_data(old_d, om, os, od, of, og);
            if (m == MOVE_NONE) m = om;
            if (og == generation && od > depth && flag != TT_EXACT) {
                return;
            }
        }
        U64 d = pack_tt_data(m, score, depth, flag, generation);
        e.data.store(d, std::memory_order_relaxed);
        e.key.store(key ^ d, std::memory_order_relaxed);
    }
};

static TranspositionTable TT;

// ----------------------------------------------------------------------------
// Global Search Synchronization & Worker State
// ----------------------------------------------------------------------------
static std::atomic<bool> STOP_SEARCH{false};
static int NUM_THREADS = 1;

struct SearchWorker {
    int thread_id = 0;
    Board board;
    std::atomic<U64> nodes{0};
    int seldepth = 0;
    int root_depth = 1;

    std::chrono::steady_clock::time_point start_time;
    int64_t soft_limit_ms = 1000;
    int64_t hard_limit_ms = 2000;
    U64 node_limit = 0;

    Move killers[MAX_PLY][2]{};
    int history[2][64][64]{};
    Move countermove[64][64]{};
    int cap_history[6][64][6]{};

    Move pv_table[MAX_PLY][MAX_PLY]{};
    int pv_len[MAX_PLY]{};

    void clear_heuristics() {
        std::memset(killers, 0, sizeof(killers));
        std::memset(history, 0, sizeof(history));
        std::memset(countermove, 0, sizeof(countermove));
        std::memset(cap_history, 0, sizeof(cap_history));
    }

    inline void check_stop() {
        if (thread_id != 0 || root_depth <= 1) return;
        U64 cur_nodes = nodes.load(std::memory_order_relaxed);
        if (node_limit > 0 && cur_nodes >= node_limit) {
            STOP_SEARCH.store(true, std::memory_order_relaxed);
            return;
        }
        if ((cur_nodes & 2047ULL) == 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start_time).count();
            if (elapsed >= hard_limit_ms) {
                STOP_SEARCH.store(true, std::memory_order_relaxed);
            }
        }
    }

    inline void update_history(Color c, int from, int to, int bonus) {
        int& h = history[c][from][to];
        int clamped = std::max(-16384, std::min(16384, bonus));
        h += clamped - (h * std::abs(clamped)) / 16384;
    }

    void score_moves(MoveList& list, Move tt_move, int ply, Move prev_move) const {
        Color us = board.side;
        Move cm = (prev_move != MOVE_NONE) ? countermove[move_from(prev_move)][move_to(prev_move)] : MOVE_NONE;
        for (int i = 0; i < list.count; ++i) {
            Move m = list.moves[i];
            if (m == tt_move) {
                list.scores[i] = 2000000;
            } else if (move_is_capture(m) || move_promo(m) == QUEEN) {
                int s = see(board, m);
                int cap = move_captured(m);
                int pt = move_piece(m);
                int mvv = (cap != NO_PIECE ? SEE_VAL[cap] * 10 : 0) - SEE_VAL[pt];
                int ch = (cap != NO_PIECE) ? cap_history[pt][move_to(m)][cap] : 0;
                if (s >= 0) {
                    list.scores[i] = 1000000 + mvv + (move_promo(m) == QUEEN ? 9000 : 0) + ch;
                } else {
                    list.scores[i] = -100000 + mvv + ch;
                }
            } else if (m == killers[ply][0]) {
                list.scores[i] = 900000;
            } else if (m == killers[ply][1]) {
                list.scores[i] = 800000;
            } else if (m == cm) {
                list.scores[i] = 700000;
            } else {
                list.scores[i] = history[us][move_from(m)][move_to(m)];
            }
        }
    }

    inline Move pick_next_move(MoveList& list, int start_idx) const {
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

    int quiescence(int ply, int alpha, int beta) {
        check_stop();
        if (STOP_SEARCH.load(std::memory_order_relaxed)) return 0;

        nodes.fetch_add(1, std::memory_order_relaxed);
        if (ply > seldepth) seldepth = ply;
        if (ply >= MAX_PLY - 1) return evaluate(board);

        if (board.is_repetition() || board.halfmove_clock >= 100 || board.is_insufficient_material())
            return 0;

        bool in_chk = board.in_check(board.side);
        int stand_pat = -INF_SCORE;
        if (!in_chk) {
            stand_pat = evaluate(board);
            if (stand_pat >= beta) return beta;
            if (stand_pat < alpha - 1100) return alpha; // Delta pruning
            if (stand_pat > alpha) alpha = stand_pat;
        }

        MoveList list;
        if (in_chk) {
            generate_pseudo_moves<false>(board, list);
        } else {
            generate_pseudo_moves<true>(board, list);
        }
        score_moves(list, MOVE_NONE, ply, MOVE_NONE);

        int legal = 0;
        for (int i = 0; i < list.count; ++i) {
            Move m = pick_next_move(list, i);
            if (!in_chk && list.scores[i] < 0) continue; // SEE pruning in QSearch

            UndoInfo u;
            if (!board.make_move(m, u)) continue;
            legal++;

            int score = -quiescence(ply + 1, -beta, -alpha);
            board.make_move_commit_undo(m, u);

            if (STOP_SEARCH.load(std::memory_order_relaxed)) return 0;
            if (score >= beta) return beta;
            if (score > alpha) alpha = score;
        }

        if (in_chk && legal == 0) return -MATE_SCORE + ply;
        return alpha;
    }

    int pvs(int depth, int ply, int alpha, int beta, Move prev_move, bool allow_null = true) {
        pv_len[ply] = 0;
        check_stop();
        if (STOP_SEARCH.load(std::memory_order_relaxed)) return 0;

        bool is_root = (ply == 0);
        bool is_pv = (beta - alpha > 1);
        int orig_alpha = alpha;

        if (!is_root) {
            if (board.is_repetition() || board.halfmove_clock >= 100 || board.is_insufficient_material())
                return 0;
            if (ply >= MAX_PLY - 1)
                return evaluate(board);
            // Mate distance pruning
            alpha = std::max(alpha, -MATE_SCORE + ply);
            beta = std::min(beta, MATE_SCORE - ply - 1);
            if (alpha >= beta) return alpha;
        }

        bool in_chk = board.in_check(board.side);

        // Probe TT before check extension
        Move tt_move = MOVE_NONE;
        int tt_score = 0;
        int tt_depth = -1;
        TTFlag tt_flag = TT_NONE;
        bool tt_hit = TT.probe(board.zobrist_key, tt_move, tt_score, tt_depth, tt_flag);

        if (tt_hit && !is_root && !is_pv && tt_depth >= depth) {
            int adj = score_from_tt(tt_score, ply);
            if (tt_flag == TT_EXACT) return adj;
            if (tt_flag == TT_LOWER && adj >= beta) return adj;
            if (tt_flag == TT_UPPER && adj <= alpha) return adj;
        }

        if (in_chk) depth++;

        if (depth <= 0) {
            return quiescence(ply, alpha, beta);
        }

        nodes.fetch_add(1, std::memory_order_relaxed);
        if (ply > seldepth) seldepth = ply;

        int static_eval = in_chk ? -INF_SCORE : evaluate(board);

        // Reverse Futility Pruning (RFP)
        if (!is_pv && !in_chk && depth <= 7 && std::abs(beta) < MATE_BOUND) {
            int margin = 80 * depth;
            if (static_eval - margin >= beta) return static_eval;
        }

        // Razoring
        if (!is_pv && !in_chk && depth <= 2 && static_eval + 200 * depth <= alpha) {
            int q = quiescence(ply, alpha, beta);
            if (q <= alpha) return q;
        }

        // Null Move Pruning
        if (allow_null && !is_pv && !in_chk && depth >= 3 && static_eval >= beta) {
            U64 non_pawns = board.occ[board.side] ^ board.bb[board.side][PAWN] ^ board.bb[board.side][KING];
            if (non_pawns != 0) {
                UndoInfo u;
                board.make_null_move(u);
                int R = 3 + depth / 6;
                int null_score = -pvs(depth - 1 - R, ply + 1, -beta, -beta + 1, MOVE_NONE, false);
                board.unmake_null_move(u);
                if (STOP_SEARCH.load(std::memory_order_relaxed)) return 0;
                if (null_score >= beta) {
                    return (null_score >= MATE_BOUND) ? beta : null_score;
                }
            }
        }

        // Internal Iterative Reduction (IIR)
        if (depth >= 4 && tt_move == MOVE_NONE) {
            depth--;
        }

        MoveList list;
        generate_pseudo_moves<false>(board, list);
        score_moves(list, tt_move, ply, prev_move);

        int legal = 0;
        int best_score = -INF_SCORE;
        Move best_move = MOVE_NONE;
        Move quiets_tried[64];
        int quiets_count = 0;

        for (int i = 0; i < list.count; ++i) {
            Move m = pick_next_move(list, i);
            bool tactical = move_is_tactical(m);

            // SEE pruning for bad tactical moves at shallow depth
            if (!is_root && !in_chk && depth <= 3 && legal > 0 && best_score > -MATE_BOUND) {
                if (tactical && list.scores[i] < 0 && see(board, m) < -60 * depth) continue;
            }

            UndoInfo u;
            if (!board.make_move(m, u)) continue;
            legal++;
            bool gives_check = board.in_check(board.side);

            // Quiet move pruning at shallow depths (never prune checking moves)
            if (!is_root && !is_pv && !in_chk && !tactical && !gives_check && legal > 1 && best_score > -MATE_BOUND) {
                if ((depth <= 4 && legal >= (3 + depth * depth)) ||
                    (depth <= 2 && static_eval + 110 * depth + 60 <= alpha)) {
                    board.make_move_commit_undo(m, u);
                    continue;
                }
            }

            int score = 0;
            if (legal == 1) {
                score = -pvs(depth - 1, ply + 1, -beta, -alpha, m, true);
            } else {
                int reduction = 0;
                if (depth >= 3 && legal >= 3 && !tactical && !in_chk && !gives_check) {
                    reduction = LMR_TABLE[std::min(depth, MAX_PLY - 1)][std::min(legal, 63)];
                    if (is_pv) reduction--;
                    if (history[board.side ^ 1][move_from(m)][move_to(m)] > 4000) reduction--;
                    reduction = std::max(0, std::min(depth - 2, reduction));
                }

                score = -pvs(depth - 1 - reduction, ply + 1, -alpha - 1, -alpha, m, true);
                if (score > alpha && reduction > 0) {
                    score = -pvs(depth - 1, ply + 1, -alpha - 1, -alpha, m, true);
                }
                if (score > alpha && score < beta) {
                    score = -pvs(depth - 1, ply + 1, -beta, -alpha, m, true);
                }
            }

            board.make_move_commit_undo(m, u);
            if (STOP_SEARCH.load(std::memory_order_relaxed)) return 0;

            if (!tactical && quiets_count < 64) {
                quiets_tried[quiets_count++] = m;
            }

            if (score > best_score) {
                best_score = score;
                best_move = m;
            }

            if (score > alpha) {
                alpha = score;
                pv_table[ply][0] = m;
                int child_len = pv_len[ply + 1];
                for (int k = 0; k < child_len && k + 1 < MAX_PLY; ++k) {
                    pv_table[ply][k + 1] = pv_table[ply + 1][k];
                }
                pv_len[ply] = std::min(MAX_PLY - 1, child_len + 1);

                if (alpha >= beta) {
                    int bonus = std::min(1600, depth * depth * 16);
                    if (!tactical) {
                        if (killers[ply][0] != m) {
                            killers[ply][1] = killers[ply][0];
                            killers[ply][0] = m;
                        }
                        update_history(board.side, move_from(m), move_to(m), bonus);
                        if (prev_move != MOVE_NONE) {
                            countermove[move_from(prev_move)][move_to(prev_move)] = m;
                        }
                        for (int q = 0; q < quiets_count - 1; ++q) {
                            update_history(board.side, move_from(quiets_tried[q]), move_to(quiets_tried[q]), -bonus / 2);
                        }
                    } else if (move_is_capture(m)) {
                        int& ch = cap_history[move_piece(m)][move_to(m)][move_captured(m)];
                        ch += bonus - (ch * bonus) / 16384;
                    }
                    break;
                }
            }
        }

        if (legal == 0) {
            return in_chk ? (-MATE_SCORE + ply) : 0;
        }

        TTFlag store_flag = TT_EXACT;
        if (best_score <= orig_alpha) store_flag = TT_UPPER;
        else if (best_score >= beta) store_flag = TT_LOWER;

        TT.store(board.zobrist_key, best_move, score_to_tt(best_score, ply), depth, store_flag);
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

void search_worker_loop(SearchWorker* w, int max_depth) {
    Move best_move = MOVE_NONE;
    int best_score = 0;

    for (int d = 1; d <= max_depth; ++d) {
        if (STOP_SEARCH.load(std::memory_order_relaxed)) break;
        if (w->thread_id > 0 && d > 1 && ((d + w->thread_id) & 1) == 0) continue;
        w->root_depth = d;

        int delta = 20;
        int alpha = -INF_SCORE;
        int beta = INF_SCORE;
        int score = 0;

        if (d >= 4 && std::abs(best_score) < MATE_BOUND) {
            alpha = std::max(-INF_SCORE, best_score - delta);
            beta = std::min(INF_SCORE, best_score + delta);
        }

        while (true) {
            score = w->pvs(d, 0, alpha, beta, MOVE_NONE, true);
            if (STOP_SEARCH.load(std::memory_order_relaxed)) break;
            if (score <= alpha) {
                alpha = std::max(-INF_SCORE, alpha - delta);
                delta += delta / 2 + 10;
                if (alpha <= -MATE_BOUND) alpha = -INF_SCORE;
            } else if (score >= beta) {
                beta = std::min(INF_SCORE, beta + delta);
                delta += delta / 2 + 10;
                if (beta >= MATE_BOUND) beta = INF_SCORE;
            } else {
                break;
            }
        }

        if (STOP_SEARCH.load(std::memory_order_relaxed) && d > 1) break;

        if (w->pv_len[0] > 0) {
            best_move = w->pv_table[0][0];
            best_score = score;
        }

        if (w->thread_id == 0) {
            auto elapsed = std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - w->start_time).count());
            U64 total_nodes = 0;
            for (int i = 0; i < NUM_THREADS; ++i) total_nodes += WORKERS[i].nodes.load(std::memory_order_relaxed);
            U64 nps = (total_nodes * 1000ULL) / static_cast<U64>(elapsed);

            std::cout << "info depth " << d << " seldepth " << w->seldepth << " score ";
            if (std::abs(best_score) >= MATE_BOUND) {
                int plies = MATE_SCORE - std::abs(best_score);
                int mate_moves = (plies + 1) / 2;
                std::cout << "mate " << (best_score > 0 ? mate_moves : -mate_moves);
            } else {
                std::cout << "cp " << best_score;
            }
            std::cout << " nodes " << total_nodes << " nps " << nps << " time " << elapsed << " pv";
            for (int k = 0; k < w->pv_len[0]; ++k) {
                std::cout << " " << move_to_uci(w->pv_table[0][k]);
            }
            std::cout << "\n" << std::flush;

            if (elapsed >= w->soft_limit_ms) {
                STOP_SEARCH.store(true, std::memory_order_relaxed);
                break;
            }
        }
    }

    if (w->thread_id == 0) {
        if (best_move == MOVE_NONE) {
            MoveList list;
            generate_pseudo_moves<false>(w->board, list);
            for (int i = 0; i < list.count; ++i) {
                UndoInfo u;
                if (w->board.make_move(list.moves[i], u)) {
                    w->board.make_move_commit_undo(list.moves[i], u);
                    best_move = list.moves[i];
                    break;
                }
            }
        }
        STOP_SEARCH.store(true, std::memory_order_relaxed);
        std::cout << "bestmove " << move_to_uci(best_move) << "\n" << std::flush;
    }
}

void run_search(const Board& root_board, int max_depth, int64_t soft_ms, int64_t hard_ms, U64 node_limit) {
    STOP_SEARCH.store(false, std::memory_order_relaxed);
    TT.new_search();
    auto now = std::chrono::steady_clock::now();

    for (int i = 0; i < NUM_THREADS; ++i) {
        WORKERS[i].board = root_board;
        WORKERS[i].nodes.store(0, std::memory_order_relaxed);
        WORKERS[i].seldepth = 0;
        WORKERS[i].root_depth = 1;
        WORKERS[i].start_time = now;
        WORKERS[i].soft_limit_ms = soft_ms;
        WORKERS[i].hard_limit_ms = hard_ms;
        WORKERS[i].node_limit = node_limit;
    }

    std::vector<std::thread> helpers;
    for (int i = 1; i < NUM_THREADS; ++i) {
        helpers.emplace_back(search_worker_loop, &WORKERS[i], max_depth);
    }

    search_worker_loop(&WORKERS[0], max_depth);

    STOP_SEARCH.store(true, std::memory_order_relaxed);
    for (auto& t : helpers) {
        if (t.joinable()) t.join();
    }
}

// ----------------------------------------------------------------------------
// Perft Verification
// ----------------------------------------------------------------------------
U64 perft(Board& b, int depth) {
    if (depth == 0) return 1;
    MoveList list;
    generate_pseudo_moves<false>(b, list);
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

// ----------------------------------------------------------------------------
// UCI Protocol Loop
// ----------------------------------------------------------------------------
bool apply_uci_move(Board& b, const std::string& m_str) {
    MoveList list;
    generate_pseudo_moves<false>(b, list);
    for (int i = 0; i < list.count; ++i) {
        if (move_to_uci(list.moves[i]) == m_str) {
            UndoInfo u;
            if (b.make_move(list.moves[i], u)) return true;
        }
    }
    return false;
}

int main() {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    init_tables();
    ensure_workers(1);

    Board board;
    board.setup_startpos();

    std::string line;
    while (std::getline(std::cin, line)) {
        std::istringstream is(line);
        std::string cmd;
        if (!(is >> cmd)) continue;

        if (cmd == "uci") {
            std::cout << "id name Berserker v0.6.1 (Bitboard C++17)\n"
                      << "id author Berserker Engine Team\n"
                      << "option name Hash type spin default 64 min 1 max 32768\n"
                      << "option name Threads type spin default 1 min 1 max 192\n"
                      << "uciok\n" << std::flush;
        } else if (cmd == "isready") {
            std::cout << "readyok\n" << std::flush;
        } else if (cmd == "setoption") {
            std::string tok, name, val;
            while (is >> tok) {
                if (tok == "name") {
                    name.clear();
                    while (is >> tok && tok != "value") {
                        if (!name.empty()) name += " ";
                        name += tok;
                    }
                    if (tok == "value" && (is >> val)) {
                        if (name == "Hash") TT.resize_mb(std::stoull(val));
                        else if (name == "Threads") ensure_workers(std::stoi(val));
                    }
                    break;
                }
            }
        } else if (cmd == "ucinewgame") {
            TT.clear();
            for (int i = 0; i < WORKERS_COUNT; ++i) WORKERS[i].clear_heuristics();
            board.setup_startpos();
        } else if (cmd == "position") {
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
            int depth = 64;
            int64_t movetime = -1;
            int64_t wtime = -1, btime = -1, winc = 0, binc = 0;
            int movestogo = 30;
            U64 nodes = 0;
            bool infinite = false;

            std::string tok;
            while (is >> tok) {
                if (tok == "depth") is >> depth;
                else if (tok == "movetime") is >> movetime;
                else if (tok == "wtime") is >> wtime;
                else if (tok == "btime") is >> btime;
                else if (tok == "winc") is >> winc;
                else if (tok == "binc") is >> binc;
                else if (tok == "movestogo") is >> movestogo;
                else if (tok == "nodes") is >> nodes;
                else if (tok == "infinite") infinite = true;
            }

            int64_t soft_ms = 60000;
            int64_t hard_ms = 60000;
            if (infinite || (depth < 64 && movetime < 0 && wtime < 0 && btime < 0)) {
                soft_ms = 3600000;
                hard_ms = 3600000;
            } else if (movetime >= 0) {
                soft_ms = movetime;
                hard_ms = movetime;
            } else {
                int64_t my_time = (board.side == WHITE) ? wtime : btime;
                int64_t my_inc = (board.side == WHITE) ? winc : binc;
                if (my_time > 0) {
                    int64_t base = my_time / std::max(10, movestogo) + (my_inc * 3) / 4;
                    soft_ms = std::max<int64_t>(10, std::min(base, my_time / 3));
                    hard_ms = std::max<int64_t>(15, std::min(base * 2, my_time / 2));
                } else {
                    soft_ms = 1000;
                    hard_ms = 1000;
                }
            }

            run_search(board, std::min(MAX_PLY - 2, depth), soft_ms, hard_ms, nodes);
        } else if (cmd == "perft") {
            int d = 4;
            is >> d;
            auto t0 = std::chrono::steady_clock::now();
            U64 cnt = perft(board, d);
            auto ms = std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count());
            std::cout << "perft(" << d << ") = " << cnt << " nodes in " << ms << " ms ("
                      << (cnt * 1000ULL / static_cast<U64>(ms)) << " nps)\n" << std::flush;
        } else if (cmd == "eval") {
            std::cout << "eval " << evaluate(board) << " cp\n" << std::flush;
        } else if (cmd == "bench") {
            static const char* BENCH_FENS[] = {
                "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",
                "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1",
                "r1bqk2r/pppp1ppp/2n2n2/2b1p3/2B1P3/2N2N2/PPPP1PPP/R1BQK2R w KQkq - 4 4",
                "r1b2rk1/pp1n1ppp/2p5/4q3/2P5/3B4/PP1QNPPP/R4RK1 w - - 0 15",
                "8/5k2/8/8/8/4P3/4K3/8 w - - 0 50"
            };
            U64 total = 0;
            auto t0 = std::chrono::steady_clock::now();
            for (const char* f : BENCH_FENS) {
                Board b;
                b.setup_fen(f);
                run_search(b, 8, 5000, 5000, 0);
                for (int i = 0; i < NUM_THREADS; ++i) total += WORKERS[i].nodes.load(std::memory_order_relaxed);
            }
            auto ms = std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count());
            std::cout << "bench total nodes " << total << " in " << ms << " ms ("
                      << (total * 1000ULL / static_cast<U64>(ms)) << " nps)\n" << std::flush;
        } else if (cmd == "quit") {
            break;
        }
    }

    return 0;
}
