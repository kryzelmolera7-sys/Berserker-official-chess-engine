#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <atomic>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
#include <immintrin.h>
#define BERSERKER_X86 1
#else
#define BERSERKER_X86 0
#endif

namespace BerserkerNNUE {

enum class SimdISA : int {
    AUTO = 0,
    SCALAR = 1,
    AVX2 = 2,
    AVX512_VNNI = 3
};

inline SimdISA detect_cpu_isa() {
#if BERSERKER_X86 && (defined(__GNUC__) || defined(__clang__))
    static bool cpu_inited = false;
    if (!cpu_inited) {
        __builtin_cpu_init();
        cpu_inited = true;
    }
    if (__builtin_cpu_supports("avx512bw") &&
        __builtin_cpu_supports("avx512vl") &&
        __builtin_cpu_supports("avx512vnni")) {
        return SimdISA::AVX512_VNNI;
    }
    if (__builtin_cpu_supports("avx2")) {
        return SimdISA::AVX2;
    }
#endif
    return SimdISA::SCALAR;
}

inline const char* isa_name(SimdISA isa) {
    switch (isa) {
        case SimdISA::AVX512_VNNI: return "avx512_vnni";
        case SimdISA::AVX2:        return "avx2";
        case SimdISA::SCALAR:      return "scalar";
        default:                   return "auto";
    }
}

inline SimdISA resolve_isa(SimdISA pref, SimdISA hw) {
    if (pref == SimdISA::SCALAR) return SimdISA::SCALAR;
    if (pref == SimdISA::AVX2 && hw >= SimdISA::AVX2) return SimdISA::AVX2;
    if (pref == SimdISA::AVX512_VNNI && hw == SimdISA::AVX512_VNNI) return SimdISA::AVX512_VNNI;
    return hw;
}

inline std::atomic<int>& cached_isa_storage() {
    static std::atomic<int> eff{static_cast<int>(detect_cpu_isa())};
    return eff;
}

inline SimdISA active_isa() {
    return static_cast<SimdISA>(cached_isa_storage().load(std::memory_order_relaxed));
}

inline void set_isa_preference(SimdISA pref) {
    static const SimdISA hw = detect_cpu_isa();
    cached_isa_storage().store(static_cast<int>(resolve_isa(pref, hw)), std::memory_order_relaxed);
}

// ============================================================================
// Stockfish 19+ SFNNv16 Architecture Constants (nn-f12a5c2e781c.nnue)
// FullThreats (59808) + PP_3Wide (4560) + K32H3 (3 * 22528 = 67584)
// L1 = 1024, L2 = 32, L3 = 32, RawLayerStacks = 192 (up to 192 stored)
// ============================================================================
static constexpr uint32_t NNUE_VERSION       = 0x6A448AFAu;
static constexpr uint32_t NNUE_HASH          = 0x9A4FCB66u;
static constexpr uint32_t LAYER_STACK_HASH   = 0x5A7AB1E5u;
static constexpr uint32_t FT_HASH            = 0xA3060B95u;
static constexpr uint32_t ARCH_HASH          = 0x63337116u;

static constexpr int THREAT_DIMS      = 59808;
static constexpr int PAIR_PAWN_IDS    = 96; // 2 * 48 (A2..H7)
static constexpr int PAIR_DIMS        = PAIR_PAWN_IDS * (PAIR_PAWN_IDS - 1) / 2; // 4560
static constexpr int THREAT_PP_DIMS   = THREAT_DIMS + PAIR_DIMS; // 64368
static constexpr int PS_NB            = 11 * 64; // 704
static constexpr int K32H3_NUM_BLOCKS = 3;
static constexpr int K32H3_BLOCK_DIMS = 32 * PS_NB; // 22528
static constexpr int K32H3_DIMS       = K32H3_NUM_BLOCKS * K32H3_BLOCK_DIMS; // 67584

static constexpr int L1               = 1024;
static constexpr int L2               = 32;
static constexpr int L3               = 32;
static constexpr int FC0_IN           = L1;
static constexpr int FC0_OUT          = L2;
static constexpr int FC1_IN           = L2 * 2; // 64 (sqr + linear)
static constexpr int FC1_OUT          = L3;
static constexpr int FC2_IN           = L2 * 2 + L3 * 2; // 128

static constexpr int RAW_LAYER_STACKS = 192;
static constexpr int FT_MAX_VAL       = 255;
static constexpr int HIDDEN_ONE_VAL   = 128;
static constexpr int WEIGHT_SCALE_BITS= 6;
static constexpr int OUTPUT_SCALE     = 16;

// Stockfish Piece Values used in simple_eval & scale_evaluation
static constexpr int SF_PAWN_VAL      = 208;
static constexpr int SF_KNIGHT_VAL    = 781;
static constexpr int SF_BISHOP_VAL    = 825;
static constexpr int SF_ROOK_VAL      = 1276;
static constexpr int SF_QUEEN_VAL     = 2538;

static constexpr const char* DEFAULT_NET_NAME = "nn-f12a5c2e781c.nnue";
static constexpr const char* DEFAULT_NET_URL  = "https://data.stockfishchess.org/nn/nn-f12a5c2e781c.nnue";

// Stockfish Piece enum layout (0=NO_PIECE, 1..6=W, 9..14=B)
enum SFPiece : uint8_t {
    SF_NO_PIECE = 0,
    SF_W_PAWN = 1, SF_W_KNIGHT = 2, SF_W_BISHOP = 3, SF_W_ROOK = 4, SF_W_QUEEN = 5, SF_W_KING = 6,
    SF_B_PAWN = 9, SF_B_KNIGHT = 10, SF_B_BISHOP = 11, SF_B_ROOK = 12, SF_B_QUEEN = 13, SF_B_KING = 14
};

inline constexpr uint8_t to_sf_piece(int color, int berserker_pt) {
    return (berserker_pt >= 6 || color < 0)
         ? 0
         : static_cast<uint8_t>((color << 3) + (berserker_pt + 1));
}

// Reflect kings on files a..d so king always lands on files e..h (7 = flip file)
static constexpr uint8_t ORIENT_TBL[64] = {
    7, 7, 7, 7, 0, 0, 0, 0,
    7, 7, 7, 7, 0, 0, 0, 0,
    7, 7, 7, 7, 0, 0, 0, 0,
    7, 7, 7, 7, 0, 0, 0, 0,
    7, 7, 7, 7, 0, 0, 0, 0,
    7, 7, 7, 7, 0, 0, 0, 0,
    7, 7, 7, 7, 0, 0, 0, 0,
    7, 7, 7, 7, 0, 0, 0, 0
};

#define KB(v) (static_cast<uint16_t>((v) * PS_NB))
static constexpr uint16_t K32H3_KING_BUCKETS[64] = {
    KB(28), KB(29), KB(30), KB(31), KB(31), KB(30), KB(29), KB(28),
    KB(24), KB(25), KB(26), KB(27), KB(27), KB(26), KB(25), KB(24),
    KB(20), KB(21), KB(22), KB(23), KB(23), KB(22), KB(21), KB(20),
    KB(16), KB(17), KB(18), KB(19), KB(19), KB(18), KB(17), KB(16),
    KB(12), KB(13), KB(14), KB(15), KB(15), KB(14), KB(13), KB(12),
    KB( 8), KB( 9), KB(10), KB(11), KB(11), KB(10), KB( 9), KB( 8),
    KB( 4), KB( 5), KB( 6), KB( 7), KB( 7), KB( 6), KB( 5), KB( 4),
    KB( 0), KB( 1), KB( 2), KB( 3), KB( 3), KB( 2), KB( 1), KB( 0)
};
#undef KB

static constexpr uint16_t K32H3_PIECE_SQ_IDX[2][16] = {
    {0, 0*64, 2*64, 4*64, 6*64, 8*64, 10*64, 0, 0, 1*64, 3*64, 5*64, 7*64, 9*64, 10*64, 0},
    {0, 1*64, 3*64, 5*64, 7*64, 9*64, 10*64, 0, 0, 0*64, 2*64, 4*64, 6*64, 8*64, 10*64, 0}
};

// Precomputed K32H3 offsets [perspective][ksq][sf_piece]
struct K32H3LUT {
    uint16_t offsets[2][64][16]{};
};

inline K32H3LUT make_k32h3_lut() {
    K32H3LUT t{};
    for (int c = 0; c < 2; ++c) {
        for (int sq = 0; sq < 64; ++sq) {
            uint16_t flip = static_cast<uint16_t>(56 * c);
            uint16_t orient = static_cast<uint16_t>(ORIENT_TBL[sq] ^ flip);
            uint16_t kbucket = K32H3_KING_BUCKETS[sq ^ flip];
            for (int pc = 0; pc < 16; ++pc) {
                t.offsets[c][sq][pc] = static_cast<uint16_t>(K32H3_PIECE_SQ_IDX[c][pc] + kbucket + orient);
            }
        }
    }
    return t;
}

inline const K32H3LUT& k32h3_lut() {
    static const K32H3LUT lut = make_k32h3_lut();
    return lut;
}

inline uint32_t k32h3_make_index(int persp, int sq, uint8_t sf_pc, int ksq) {
    return static_cast<uint32_t>(sq) ^ k32h3_lut().offsets[persp][ksq][sf_pc];
}

// ============================================================================
// FullThreats Lookup Tables
// ============================================================================
struct alignas(64) ThreatLUTs {
    uint32_t lut1[16][16][2]{};
    uint16_t lut2[8][64][64]{};
    uint64_t pseudo_attacks[8][64]{}; // [1..6] -> P_W(unused), N, B, R, Q, K
    uint64_t pawn_attacks[2][64]{};   // [WHITE/BLACK][sq]
    uint64_t pawn_pair_bb[64]{};
};

inline uint64_t constexpr_empty_slider(int pt, int sq) {
    uint64_t bb = 0;
    int f = sq & 7, r = sq >> 3;
    if (pt == 3 || pt == 5) { // B or Q
        const int df[4] = {1, 1, -1, -1};
        const int dr[4] = {1, -1, 1, -1};
        for (int d = 0; d < 4; ++d) {
            int nf = f + df[d], nr = r + dr[d];
            while (nf >= 0 && nf < 8 && nr >= 0 && nr < 8) {
                bb |= 1ULL << (nr * 8 + nf);
                nf += df[d];
                nr += dr[d];
            }
        }
    }
    if (pt == 4 || pt == 5) { // R or Q
        const int df[4] = {1, -1, 0, 0};
        const int dr[4] = {0, 0, 1, -1};
        for (int d = 0; d < 4; ++d) {
            int nf = f + df[d], nr = r + dr[d];
            while (nf >= 0 && nf < 8 && nr >= 0 && nr < 8) {
                bb |= 1ULL << (nr * 8 + nf);
                nf += df[d];
                nr += dr[d];
            }
        }
    }
    return bb;
}

inline ThreatLUTs make_threat_luts() {
    ThreatLUTs t{};
    for (int sq = 0; sq < 64; ++sq) {
        int f = sq & 7, r = sq >> 3;
        if (r < 7) {
            if (f > 0) t.pawn_attacks[0][sq] |= 1ULL << ((r + 1) * 8 + f - 1);
            if (f < 7) t.pawn_attacks[0][sq] |= 1ULL << ((r + 1) * 8 + f + 1);
        }
        if (r > 0) {
            if (f > 0) t.pawn_attacks[1][sq] |= 1ULL << ((r - 1) * 8 + f - 1);
            if (f < 7) t.pawn_attacks[1][sq] |= 1ULL << ((r - 1) * 8 + f + 1);
        }
        const int kdf[8] = {1, 2, 2, 1, -1, -2, -2, -1};
        const int kdr[8] = {2, 1, -1, -2, -2, -1, 1, 2};
        for (int i = 0; i < 8; ++i) {
            int nf = f + kdf[i], nr = r + kdr[i];
            if (nf >= 0 && nf < 8 && nr >= 0 && nr < 8) t.pseudo_attacks[2][sq] |= 1ULL << (nr * 8 + nf);
        }
        t.pseudo_attacks[3][sq] = constexpr_empty_slider(3, sq);
        t.pseudo_attacks[4][sq] = constexpr_empty_slider(4, sq);
        t.pseudo_attacks[5][sq] = t.pseudo_attacks[3][sq] | t.pseudo_attacks[4][sq];
        for (int df = -1; df <= 1; ++df) {
            for (int dr = -1; dr <= 1; ++dr) {
                if (!df && !dr) continue;
                int nf = f + df, nr = r + dr;
                if (nf >= 0 && nf < 8 && nr >= 0 && nr < 8) t.pseudo_attacks[6][sq] |= 1ULL << (nr * 8 + nf);
            }
        }
        uint64_t pp = 0;
        for (int rr = 1; rr <= 6; ++rr) {
            for (int ff = std::max(0, f - 1); ff <= std::min(7, f + 1); ++ff) {
                int s2 = rr * 8 + ff;
                if (s2 != sq) pp |= (1ULL << s2);
            }
        }
        t.pawn_pair_bb[sq] = pp;
    }

    uint16_t offsets[8]{};
    for (int pt : {1, 2, 3, 4, 5, 6}) {
        uint16_t offset = 0;
        for (int from = 0; from < 64; ++from) {
            for (int to = 0; to < 64; ++to) {
                uint64_t attacks = (pt != 1) ? t.pseudo_attacks[pt][from]
                                 : (to < from) ? t.pawn_attacks[1][from]
                                               : t.pawn_attacks[0][from];
                uint64_t below = ((1ULL << to) - 1ULL) & attacks;
                t.lut2[pt][from][to] = static_cast<uint16_t>(offset + __builtin_popcountll(below));
            }
            if (pt != 1) {
                offset = static_cast<uint16_t>(offset + __builtin_popcountll(t.pseudo_attacks[pt][from]));
            } else if (from >= 8 && from <= 55) {
                offset = static_cast<uint16_t>(offset + __builtin_popcountll(t.pawn_attacks[0][from]));
            }
        }
        offsets[pt] = offset;
    }

    static constexpr int numValidTargets[16] = {
        0, 4, 10, 8, 8, 10, 0, 0,
        0, 4, 10, 8, 8, 10, 0, 0
    };
    static constexpr int map[6][6] = {
        {-1,  0, -1,  1, -1, -1},
        { 0,  1,  2,  3,  4, -1},
        { 0,  1,  2,  3, -1, -1},
        { 0,  1,  2,  3, -1, -1},
        { 0,  1,  2,  3,  4, -1},
        {-1, -1, -1, -1, -1, -1}
    };
    static constexpr uint8_t ALL_PIECES[12] = {1,2,3,4,5,6, 9,10,11,12,13,14};

    uint32_t cumulativeOffset = 0;
    for (uint8_t attacker : ALL_PIECES) {
        int attackerType = attacker & 7;
        uint32_t cumulativePieceOffset = offsets[attackerType];
        uint32_t validTargets = static_cast<uint32_t>(numValidTargets[attacker]);
        for (uint8_t attacked : ALL_PIECES) {
            bool enemy = (attacker ^ attacked) == 8;
            int attackedType = attacked & 7;
            int m = map[attackerType - 1][attackedType - 1];
            bool semi_excluded = (attackerType == attackedType) && (enemy || attackerType != 1);
            uint32_t feature = cumulativeOffset +
                static_cast<uint32_t>((attacked >> 3) * (static_cast<int>(validTargets) / 2) + m) * cumulativePieceOffset;
            bool excluded = m < 0;
            t.lut1[attacker][attacked][0] = excluded ? static_cast<uint32_t>(THREAT_DIMS) : feature;
            t.lut1[attacker][attacked][1] = (excluded || semi_excluded) ? static_cast<uint32_t>(THREAT_DIMS) : feature;
        }
        cumulativeOffset += validTargets * cumulativePieceOffset;
    }
    return t;
}

inline const ThreatLUTs& threat_luts() {
    static const ThreatLUTs luts = make_threat_luts();
    return luts;
}

inline uint32_t make_threat_index(int persp, uint8_t attacker, int from, int to, uint8_t attacked, int ksq) {
    const ThreatLUTs& lut = threat_luts();
    uint8_t orient = static_cast<uint8_t>(ORIENT_TBL[ksq] ^ (56 * persp));
    unsigned from_o = static_cast<unsigned>(from) ^ orient;
    unsigned to_o   = static_cast<unsigned>(to) ^ orient;
    uint8_t swap    = static_cast<uint8_t>(8 * persp);
    uint8_t atk_o   = attacker ^ swap;
    uint8_t def_o   = attacked ^ swap;
    return lut.lut1[atk_o][def_o][from_o < to_o] + lut.lut2[attacker & 7][from_o][to_o];
}

inline uint32_t make_pawn_id(int color_o, int sq_o) {
    return static_cast<uint32_t>(48 * color_o + sq_o - 8);
}

inline uint32_t pp_idx(uint32_t idA, uint32_t idB) {
    uint32_t hi = std::max(idA, idB);
    uint32_t lo = std::min(idA, idB);
    return hi * (hi - 1) / 2 + lo + static_cast<uint32_t>(THREAT_DIMS);
}

// ============================================================================
// Dirty Tracking & Accumulator Structures
// ============================================================================
struct DirtyPiece {
    uint8_t pc = 0; // SF piece
    uint8_t remove_pc = 0;
    uint8_t add_pc = 0;
    int from = 64;
    int to = 64;
    int remove_sq = 64;
    int add_sq = 64;
};

struct DirtyThreat {
    uint32_t data = 0;
    DirtyThreat() = default;
    explicit DirtyThreat(uint32_t raw) : data(raw) {}
    DirtyThreat(uint8_t pc, uint8_t threatened_pc, int pc_sq, int threatened_sq, bool add)
        : data((static_cast<uint32_t>(add) << 31) |
               (static_cast<uint32_t>(pc) << 20) |
               (static_cast<uint32_t>(threatened_pc) << 16) |
               (static_cast<uint32_t>(threatened_sq) << 8) |
               static_cast<uint32_t>(pc_sq)) {}
};

struct DirtyThreats {
    std::array<DirtyThreat, 128> list{};
    int count = 0;
    inline void clear() { count = 0; }
    inline void push_back(const DirtyThreat& dt) {
        if (count < 128) list[count++] = dt;
    }
};

struct DirtyPawnPairs {
    uint64_t before[2]{0, 0};
    uint64_t after[2]{0, 0};
};

struct Dirties {
    DirtyPiece dp;
    DirtyThreats dts;
    DirtyPawnPairs dpps;
    uint8_t blockBefore[2]{0, 0};
};

template <int Cap>
struct IndexList {
    uint16_t items[Cap];
    int count = 0;
    inline void push_back(uint32_t v) {
        if (count < Cap) items[count++] = static_cast<uint16_t>(v);
    }
    inline void push_back_if_lt(uint32_t v, uint32_t limit) {
        if (v < limit && count < Cap) items[count++] = static_cast<uint16_t>(v);
    }
};

struct alignas(64) Accumulator {
    alignas(64) int16_t acc[2][L1];
    bool computed[2]{false, false};
    Dirties dirties;
};

// Finny Table Cache for King/Block Refreshes
struct alignas(64) FinnyEntry {
    alignas(64) int16_t acc[L1];
    uint8_t pieces[64]{};
    uint64_t pieceBB = 0;
};

struct FinnyCache {
    std::array<std::array<std::array<FinnyEntry, 2>, 64>, K32H3_NUM_BLOCKS> entries{};
    void clear(const int16_t* biases) {
        for (int b = 0; b < K32H3_NUM_BLOCKS; ++b) {
            for (int k = 0; k < 64; ++k) {
                for (int c = 0; c < 2; ++c) {
                    FinnyEntry& e = entries[b][k][c];
                    std::memcpy(e.acc, biases, L1 * sizeof(int16_t));
                    std::memset(e.pieces, 0, sizeof(e.pieces));
                    e.pieceBB = 0;
                }
            }
        }
    }
};

// ============================================================================
// Layer Stacks & Network Storage
// ============================================================================
struct LayerStack {
    alignas(64) int32_t fc0_biases[FC0_OUT];
    alignas(64) int8_t  fc0_weights_raw[FC0_OUT * FC0_IN];
    alignas(64) int8_t  fc0_weights_simd[(FC0_IN / 4) * FC0_OUT * 4];

    alignas(64) int32_t fc1_biases[FC1_OUT];
    alignas(64) int8_t  fc1_weights_raw[FC1_OUT * FC1_IN];
    alignas(64) int8_t  fc1_weights_simd[(FC1_IN / 4) * FC1_OUT * 4];

    alignas(64) int32_t fc2_biases[1];
    alignas(64) int8_t  fc2_weights[FC2_IN];
};

struct alignas(64) NetworkData {
    alignas(64) int16_t ft_biases[L1];
    alignas(64) std::array<int8_t, static_cast<size_t>(THREAT_PP_DIMS) * L1> threat_pp_weights;
    alignas(64) std::array<int8_t, static_cast<size_t>(K32H3_DIMS) * L1> psq_weights;
    uint16_t layer_stack_fallback[RAW_LAYER_STACKS]{};
    uint16_t layer_stack_index[RAW_LAYER_STACKS]{};
    uint32_t stored_layer_stacks = 0;
    std::vector<LayerStack> stacks;
    std::string description;
    std::string loaded_path;
    bool loaded = false;
};

template <typename IntType>
inline bool read_le(std::istream& is, IntType* out, size_t count) {
    is.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(sizeof(IntType) * count));
    return !is.fail();
}

template <typename IntType>
inline bool read_le_val(std::istream& is, IntType& out) {
    return read_le(is, &out, 1);
}

// ============================================================================
// SFNNv16 Evaluator Class
// ============================================================================
class Evaluator {
    std::unique_ptr<NetworkData> net;

public:
    bool is_loaded() const { return net && net->loaded; }
    const std::string& loaded_path() const {
        static const std::string empty;
        return net ? net->loaded_path : empty;
    }
    const std::string& description() const {
        static const std::string empty;
        return net ? net->description : empty;
    }
    const int16_t* get_biases() const {
        return (net && net->loaded) ? net->ft_biases : nullptr;
    }

    bool load_file(const std::string& path) {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs.is_open()) return false;

        uint32_t ver = 0, hash = 0, dlen = 0;
        if (!read_le_val(ifs, ver) || !read_le_val(ifs, hash) || !read_le_val(ifs, dlen)) return false;
        if (ver != NNUE_VERSION || hash != NNUE_HASH || dlen > 8192) return false;

        std::string desc(dlen, '\0');
        if (dlen > 0) {
            ifs.read(&desc[0], static_cast<std::streamsize>(dlen));
            if (ifs.fail()) return false;
        }

        uint32_t lst_hash = 0, raw_stacks = 0, stored_stacks = 0;
        if (!read_le_val(ifs, lst_hash) || !read_le_val(ifs, raw_stacks) || !read_le_val(ifs, stored_stacks))
            return false;
        if (lst_hash != LAYER_STACK_HASH || raw_stacks != RAW_LAYER_STACKS ||
            stored_stacks == 0 || stored_stacks > RAW_LAYER_STACKS)
            return false;

        auto data = std::make_unique<NetworkData>();
        data->description = std::move(desc);
        data->loaded_path = path;
        data->stored_layer_stacks = stored_stacks;

        if (!read_le(ifs, data->layer_stack_fallback, RAW_LAYER_STACKS)) return false;

        uint32_t stored = 0;
        for (uint32_t s = 0; s < RAW_LAYER_STACKS; ++s) {
            if (data->layer_stack_fallback[s] >= RAW_LAYER_STACKS) return false;
            if (data->layer_stack_fallback[s] == s) {
                data->layer_stack_index[s] = static_cast<uint16_t>(stored++);
            }
        }
        if (stored != stored_stacks) return false;
        for (uint32_t s = 0; s < RAW_LAYER_STACKS; ++s) {
            uint16_t f = data->layer_stack_fallback[s];
            if (data->layer_stack_fallback[f] != f) return false;
            data->layer_stack_index[s] = data->layer_stack_index[f];
        }

        uint32_t ft_hash = 0;
        if (!read_le_val(ifs, ft_hash) || ft_hash != FT_HASH) return false;

        if (!read_le(ifs, data->ft_biases, L1)) return false;
        if (!read_le(ifs, data->threat_pp_weights.data(), data->threat_pp_weights.size())) return false;
        if (!read_le(ifs, data->psq_weights.data(), data->psq_weights.size())) return false;

        data->stacks.resize(stored_stacks);
        for (uint32_t s = 0; s < stored_stacks; ++s) {
            uint32_t sh = 0;
            if (!read_le_val(ifs, sh) || sh != ARCH_HASH) return false;

            LayerStack& st = data->stacks[s];
            if (!read_le(ifs, st.fc0_biases, FC0_OUT)) return false;
            if (!read_le(ifs, st.fc0_weights_raw, FC0_OUT * FC0_IN)) return false;
            for (int o = 0; o < FC0_OUT; ++o) {
                for (int k = 0; k < FC0_IN; ++k) {
                    int chunk = k >> 2;
                    int rem = k & 3;
                    st.fc0_weights_simd[chunk * FC0_OUT * 4 + o * 4 + rem] =
                        st.fc0_weights_raw[o * FC0_IN + k];
                }
            }

            if (!read_le(ifs, st.fc1_biases, FC1_OUT)) return false;
            if (!read_le(ifs, st.fc1_weights_raw, FC1_OUT * FC1_IN)) return false;
            for (int o = 0; o < FC1_OUT; ++o) {
                for (int k = 0; k < FC1_IN; ++k) {
                    int chunk = k >> 2;
                    int rem = k & 3;
                    st.fc1_weights_simd[chunk * FC1_OUT * 4 + o * 4 + rem] =
                        st.fc1_weights_raw[o * FC1_IN + k];
                }
            }

            if (!read_le(ifs, st.fc2_biases, 1)) return false;
            if (!read_le(ifs, st.fc2_weights, FC2_IN)) return false;
        }

        if (ifs.peek() != std::char_traits<char>::eof()) return false;

        data->loaded = true;
        net = std::move(data);
        return true;
    }

    static bool file_valid_header(const std::string& path) {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs.is_open()) return false;
        uint32_t ver = 0, hash = 0;
        if (!read_le_val(ifs, ver) || !read_le_val(ifs, hash)) return false;
        ifs.seekg(0, std::ios::end);
        auto sz = ifs.tellg();
        return ver == NNUE_VERSION && hash == NNUE_HASH && sz > 130000000;
    }

    bool auto_load(const std::string& preferred_path, bool allow_download) {
        namespace fs = std::filesystem;
        std::vector<std::string> candidates;
        if (!preferred_path.empty() && preferred_path != DEFAULT_NET_NAME) {
            candidates.push_back(preferred_path);
        }
        candidates.push_back(DEFAULT_NET_NAME);
        candidates.push_back(std::string("public/nnue/") + DEFAULT_NET_NAME);
        candidates.push_back(std::string("berserker_standalone/") + DEFAULT_NET_NAME);
        candidates.push_back(std::string("storage/nn-cache/") + DEFAULT_NET_NAME);
        candidates.push_back(std::string("../public/nnue/") + DEFAULT_NET_NAME);

        for (const auto& p : candidates) {
            if (fs::exists(p) && load_file(p)) {
                return true;
            }
        }

        if (!allow_download) return false;

        std::string target_dir = fs::exists("public") ? "public/nnue"
                               : (fs::exists("../public") ? "../public/nnue" : "storage/nn-cache");
        std::error_code ec;
        fs::create_directories(target_dir, ec);
        std::string target = target_dir + "/" + DEFAULT_NET_NAME;
        std::string tmp = target + ".downloading";

        std::string cmd =
            "curl -fsSL --retry 2 --max-time 90 \"" + std::string(DEFAULT_NET_URL) + "\" -o \"" + tmp + "\" 2>/dev/null "
            "|| wget -q --tries=2 --timeout=90 -O \"" + tmp + "\" \"" + std::string(DEFAULT_NET_URL) + "\" 2>/dev/null";
        int rc = std::system(cmd.c_str());
        if (rc == 0 && file_valid_header(tmp)) {
            fs::rename(tmp, target, ec);
            if (!ec && load_file(target)) {
                return true;
            }
        }
        fs::remove(tmp, ec);
        return false;
    }

    // Weight base pointers
    inline const int8_t* psq_weights_for_block(int block) const {
        return &net->psq_weights[static_cast<size_t>(block) * K32H3_BLOCK_DIMS * L1];
    }
    inline const int8_t* threat_pp_weights_base() const {
        return net->threat_pp_weights.data();
    }

    inline void init_biases(int16_t* dst) const {
        std::memcpy(dst, net->ft_biases, L1 * sizeof(int16_t));
    }

    inline void add_weight_row_scalar(int16_t* dst, const int8_t* w) const {
        for (int j = 0; j < L1; ++j) dst[j] += static_cast<int16_t>(w[j]);
    }

    inline void sub_weight_row_scalar(int16_t* dst, const int8_t* w) const {
        for (int j = 0; j < L1; ++j) dst[j] -= static_cast<int16_t>(w[j]);
    }

#if BERSERKER_X86 && (defined(__GNUC__) || defined(__clang__))
    __attribute__((noinline, target("avx512bw,avx512vl,avx512vnni")))
    void apply_feature_lists_avx512(const int16_t* src, int16_t* dst,
                                    const uint16_t* psqRem, int psqRemCnt,
                                    const uint16_t* psqAdd, int psqAddCnt,
                                    const int8_t* psqBase,
                                    const uint16_t* thrRem, int thrRemCnt,
                                    const uint16_t* thrAdd, int thrAddCnt) const {
        const int8_t* thrBase = threat_pp_weights_base();
        for (int j = 0; j < L1; j += 512) {
            __m512i a0  = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 0));
            __m512i a1  = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 32));
            __m512i a2  = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 64));
            __m512i a3  = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 96));
            __m512i a4  = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 128));
            __m512i a5  = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 160));
            __m512i a6  = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 192));
            __m512i a7  = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 224));
            __m512i a8  = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 256));
            __m512i a9  = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 288));
            __m512i a10 = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 320));
            __m512i a11 = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 352));
            __m512i a12 = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 384));
            __m512i a13 = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 416));
            __m512i a14 = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 448));
            __m512i a15 = _mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 480));

            for (int i = 0; i < psqRemCnt; ++i) {
                const int8_t* w = psqBase + static_cast<size_t>(psqRem[i]) * L1 + j;
                a0  = _mm512_sub_epi16(a0,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 0))));
                a1  = _mm512_sub_epi16(a1,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 32))));
                a2  = _mm512_sub_epi16(a2,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 64))));
                a3  = _mm512_sub_epi16(a3,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 96))));
                a4  = _mm512_sub_epi16(a4,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 128))));
                a5  = _mm512_sub_epi16(a5,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 160))));
                a6  = _mm512_sub_epi16(a6,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 192))));
                a7  = _mm512_sub_epi16(a7,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 224))));
                a8  = _mm512_sub_epi16(a8,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 256))));
                a9  = _mm512_sub_epi16(a9,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 288))));
                a10 = _mm512_sub_epi16(a10, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 320))));
                a11 = _mm512_sub_epi16(a11, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 352))));
                a12 = _mm512_sub_epi16(a12, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 384))));
                a13 = _mm512_sub_epi16(a13, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 416))));
                a14 = _mm512_sub_epi16(a14, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 448))));
                a15 = _mm512_sub_epi16(a15, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 480))));
            }
            for (int i = 0; i < psqAddCnt; ++i) {
                const int8_t* w = psqBase + static_cast<size_t>(psqAdd[i]) * L1 + j;
                a0  = _mm512_add_epi16(a0,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 0))));
                a1  = _mm512_add_epi16(a1,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 32))));
                a2  = _mm512_add_epi16(a2,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 64))));
                a3  = _mm512_add_epi16(a3,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 96))));
                a4  = _mm512_add_epi16(a4,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 128))));
                a5  = _mm512_add_epi16(a5,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 160))));
                a6  = _mm512_add_epi16(a6,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 192))));
                a7  = _mm512_add_epi16(a7,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 224))));
                a8  = _mm512_add_epi16(a8,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 256))));
                a9  = _mm512_add_epi16(a9,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 288))));
                a10 = _mm512_add_epi16(a10, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 320))));
                a11 = _mm512_add_epi16(a11, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 352))));
                a12 = _mm512_add_epi16(a12, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 384))));
                a13 = _mm512_add_epi16(a13, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 416))));
                a14 = _mm512_add_epi16(a14, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 448))));
                a15 = _mm512_add_epi16(a15, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 480))));
            }
            for (int i = 0; i < thrRemCnt; ++i) {
                const int8_t* w = thrBase + static_cast<size_t>(thrRem[i]) * L1 + j;
                a0  = _mm512_sub_epi16(a0,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 0))));
                a1  = _mm512_sub_epi16(a1,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 32))));
                a2  = _mm512_sub_epi16(a2,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 64))));
                a3  = _mm512_sub_epi16(a3,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 96))));
                a4  = _mm512_sub_epi16(a4,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 128))));
                a5  = _mm512_sub_epi16(a5,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 160))));
                a6  = _mm512_sub_epi16(a6,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 192))));
                a7  = _mm512_sub_epi16(a7,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 224))));
                a8  = _mm512_sub_epi16(a8,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 256))));
                a9  = _mm512_sub_epi16(a9,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 288))));
                a10 = _mm512_sub_epi16(a10, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 320))));
                a11 = _mm512_sub_epi16(a11, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 352))));
                a12 = _mm512_sub_epi16(a12, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 384))));
                a13 = _mm512_sub_epi16(a13, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 416))));
                a14 = _mm512_sub_epi16(a14, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 448))));
                a15 = _mm512_sub_epi16(a15, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 480))));
            }
            for (int i = 0; i < thrAddCnt; ++i) {
                const int8_t* w = thrBase + static_cast<size_t>(thrAdd[i]) * L1 + j;
                a0  = _mm512_add_epi16(a0,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 0))));
                a1  = _mm512_add_epi16(a1,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 32))));
                a2  = _mm512_add_epi16(a2,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 64))));
                a3  = _mm512_add_epi16(a3,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 96))));
                a4  = _mm512_add_epi16(a4,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 128))));
                a5  = _mm512_add_epi16(a5,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 160))));
                a6  = _mm512_add_epi16(a6,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 192))));
                a7  = _mm512_add_epi16(a7,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 224))));
                a8  = _mm512_add_epi16(a8,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 256))));
                a9  = _mm512_add_epi16(a9,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 288))));
                a10 = _mm512_add_epi16(a10, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 320))));
                a11 = _mm512_add_epi16(a11, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 352))));
                a12 = _mm512_add_epi16(a12, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 384))));
                a13 = _mm512_add_epi16(a13, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 416))));
                a14 = _mm512_add_epi16(a14, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 448))));
                a15 = _mm512_add_epi16(a15, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 480))));
            }

            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 0),   a0);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 32),  a1);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 64),  a2);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 96),  a3);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 128), a4);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 160), a5);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 192), a6);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 224), a7);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 256), a8);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 288), a9);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 320), a10);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 352), a11);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 384), a12);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 416), a13);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 448), a14);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 480), a15);
        }
    }

    __attribute__((noinline, target("avx2")))
    void apply_feature_lists_avx2(const int16_t* src, int16_t* dst,
                                  const uint16_t* psqRem, int psqRemCnt,
                                  const uint16_t* psqAdd, int psqAddCnt,
                                  const int8_t* psqBase,
                                  const uint16_t* thrRem, int thrRemCnt,
                                  const uint16_t* thrAdd, int thrAddCnt) const {
        const int8_t* thrBase = threat_pp_weights_base();
        for (int j = 0; j < L1; j += 128) {
            __m256i a0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 0));
            __m256i a1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 16));
            __m256i a2 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 32));
            __m256i a3 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 48));
            __m256i a4 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 64));
            __m256i a5 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 80));
            __m256i a6 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 96));
            __m256i a7 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 112));

            for (int i = 0; i < psqRemCnt; ++i) {
                const int8_t* w = psqBase + static_cast<size_t>(psqRem[i]) * L1 + j;
                a0 = _mm256_sub_epi16(a0, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 0))));
                a1 = _mm256_sub_epi16(a1, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 16))));
                a2 = _mm256_sub_epi16(a2, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 32))));
                a3 = _mm256_sub_epi16(a3, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 48))));
                a4 = _mm256_sub_epi16(a4, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 64))));
                a5 = _mm256_sub_epi16(a5, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 80))));
                a6 = _mm256_sub_epi16(a6, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 96))));
                a7 = _mm256_sub_epi16(a7, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 112))));
            }
            for (int i = 0; i < psqAddCnt; ++i) {
                const int8_t* w = psqBase + static_cast<size_t>(psqAdd[i]) * L1 + j;
                a0 = _mm256_add_epi16(a0, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 0))));
                a1 = _mm256_add_epi16(a1, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 16))));
                a2 = _mm256_add_epi16(a2, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 32))));
                a3 = _mm256_add_epi16(a3, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 48))));
                a4 = _mm256_add_epi16(a4, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 64))));
                a5 = _mm256_add_epi16(a5, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 80))));
                a6 = _mm256_add_epi16(a6, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 96))));
                a7 = _mm256_add_epi16(a7, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 112))));
            }
            for (int i = 0; i < thrRemCnt; ++i) {
                const int8_t* w = thrBase + static_cast<size_t>(thrRem[i]) * L1 + j;
                a0 = _mm256_sub_epi16(a0, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 0))));
                a1 = _mm256_sub_epi16(a1, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 16))));
                a2 = _mm256_sub_epi16(a2, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 32))));
                a3 = _mm256_sub_epi16(a3, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 48))));
                a4 = _mm256_sub_epi16(a4, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 64))));
                a5 = _mm256_sub_epi16(a5, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 80))));
                a6 = _mm256_sub_epi16(a6, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 96))));
                a7 = _mm256_sub_epi16(a7, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 112))));
            }
            for (int i = 0; i < thrAddCnt; ++i) {
                const int8_t* w = thrBase + static_cast<size_t>(thrAdd[i]) * L1 + j;
                a0 = _mm256_add_epi16(a0, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 0))));
                a1 = _mm256_add_epi16(a1, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 16))));
                a2 = _mm256_add_epi16(a2, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 32))));
                a3 = _mm256_add_epi16(a3, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 48))));
                a4 = _mm256_add_epi16(a4, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 64))));
                a5 = _mm256_add_epi16(a5, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 80))));
                a6 = _mm256_add_epi16(a6, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 96))));
                a7 = _mm256_add_epi16(a7, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 112))));
            }

            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 0), a0);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 16), a1);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 32), a2);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 48), a3);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 64), a4);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 80), a5);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 96), a6);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 112), a7);
        }
    }
#endif

    __attribute__((noinline))
    void apply_feature_lists_scalar(const int16_t* src, int16_t* dst,
                                    const uint16_t* psqRem, int psqRemCnt,
                                    const uint16_t* psqAdd, int psqAddCnt,
                                    const int8_t* psqBase,
                                    const uint16_t* thrRem, int thrRemCnt,
                                    const uint16_t* thrAdd, int thrAddCnt) const {
        if (src != dst) {
            std::memcpy(dst, src, L1 * sizeof(int16_t));
        }
        const int8_t* thrBase = threat_pp_weights_base();
        for (int i = 0; i < psqRemCnt; ++i) sub_weight_row_scalar(dst, psqBase + static_cast<size_t>(psqRem[i]) * L1);
        for (int i = 0; i < psqAddCnt; ++i) add_weight_row_scalar(dst, psqBase + static_cast<size_t>(psqAdd[i]) * L1);
        for (int i = 0; i < thrRemCnt; ++i) sub_weight_row_scalar(dst, thrBase + static_cast<size_t>(thrRem[i]) * L1);
        for (int i = 0; i < thrAddCnt; ++i) add_weight_row_scalar(dst, thrBase + static_cast<size_t>(thrAdd[i]) * L1);
    }

    template <int RemCap, int AddCap, int ThrCap>
    inline void apply_feature_lists_copy(const int16_t* src, int16_t* dst,
                                         const IndexList<RemCap>& psqRem,
                                         const IndexList<AddCap>& psqAdd,
                                         const int8_t* psqBase,
                                         const IndexList<ThrCap>& thrRem,
                                         const IndexList<ThrCap>& thrAdd) const {
        if ((psqRem.count | psqAdd.count | thrRem.count | thrAdd.count) == 0) {
            if (src != dst) {
                std::memcpy(dst, src, L1 * sizeof(int16_t));
            }
            return;
        }
#if BERSERKER_X86 && (defined(__GNUC__) || defined(__clang__))
        switch (active_isa()) {
            case SimdISA::AVX512_VNNI:
                apply_feature_lists_avx512(src, dst, psqRem.items, psqRem.count, psqAdd.items, psqAdd.count,
                                           psqBase, thrRem.items, thrRem.count, thrAdd.items, thrAdd.count);
                return;
            case SimdISA::AVX2:
                apply_feature_lists_avx2(src, dst, psqRem.items, psqRem.count, psqAdd.items, psqAdd.count,
                                         psqBase, thrRem.items, thrRem.count, thrAdd.items, thrAdd.count);
                return;
            default:
                break;
        }
#endif
        apply_feature_lists_scalar(src, dst, psqRem.items, psqRem.count, psqAdd.items, psqAdd.count,
                                   psqBase, thrRem.items, thrRem.count, thrAdd.items, thrAdd.count);
    }

    template <int RemCap, int AddCap, int ThrCap>
    inline void apply_feature_lists(int16_t* dst,
                                    const IndexList<RemCap>& psqRem,
                                    const IndexList<AddCap>& psqAdd,
                                    const int8_t* psqBase,
                                    const IndexList<ThrCap>& thrRem,
                                    const IndexList<ThrCap>& thrAdd) const {
        apply_feature_lists_copy(dst, dst, psqRem, psqAdd, psqBase, thrRem, thrAdd);
    }

#if BERSERKER_X86 && (defined(__GNUC__) || defined(__clang__))
    __attribute__((noinline, target("avx512bw,avx512vl,avx512vnni")))
    void apply_hybrid_avx512(const int16_t* src, int16_t* dst,
                             const int16_t* oldPsq, const int16_t* newPsq,
                             const uint16_t* thrRem, int thrRemCnt,
                             const uint16_t* thrAdd, int thrAddCnt) const {
        const int8_t* thrBase = threat_pp_weights_base();
        for (int j = 0; j < L1; j += 512) {
            __m512i a0  = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 0)),   _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 0))),   _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 0)));
            __m512i a1  = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 32)),  _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 32))),  _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 32)));
            __m512i a2  = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 64)),  _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 64))),  _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 64)));
            __m512i a3  = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 96)),  _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 96))),  _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 96)));
            __m512i a4  = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 128)), _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 128))), _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 128)));
            __m512i a5  = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 160)), _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 160))), _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 160)));
            __m512i a6  = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 192)), _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 192))), _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 192)));
            __m512i a7  = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 224)), _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 224))), _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 224)));
            __m512i a8  = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 256)), _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 256))), _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 256)));
            __m512i a9  = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 288)), _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 288))), _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 288)));
            __m512i a10 = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 320)), _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 320))), _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 320)));
            __m512i a11 = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 352)), _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 352))), _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 352)));
            __m512i a12 = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 384)), _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 384))), _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 384)));
            __m512i a13 = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 416)), _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 416))), _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 416)));
            __m512i a14 = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 448)), _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 448))), _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 448)));
            __m512i a15 = _mm512_add_epi16(_mm512_sub_epi16(_mm512_load_si512(reinterpret_cast<const __m512i*>(src + j + 480)), _mm512_load_si512(reinterpret_cast<const __m512i*>(oldPsq + j + 480))), _mm512_load_si512(reinterpret_cast<const __m512i*>(newPsq + j + 480)));

            for (int i = 0; i < thrRemCnt; ++i) {
                const int8_t* w = thrBase + static_cast<size_t>(thrRem[i]) * L1 + j;
                a0  = _mm512_sub_epi16(a0,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 0))));
                a1  = _mm512_sub_epi16(a1,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 32))));
                a2  = _mm512_sub_epi16(a2,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 64))));
                a3  = _mm512_sub_epi16(a3,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 96))));
                a4  = _mm512_sub_epi16(a4,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 128))));
                a5  = _mm512_sub_epi16(a5,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 160))));
                a6  = _mm512_sub_epi16(a6,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 192))));
                a7  = _mm512_sub_epi16(a7,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 224))));
                a8  = _mm512_sub_epi16(a8,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 256))));
                a9  = _mm512_sub_epi16(a9,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 288))));
                a10 = _mm512_sub_epi16(a10, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 320))));
                a11 = _mm512_sub_epi16(a11, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 352))));
                a12 = _mm512_sub_epi16(a12, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 384))));
                a13 = _mm512_sub_epi16(a13, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 416))));
                a14 = _mm512_sub_epi16(a14, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 448))));
                a15 = _mm512_sub_epi16(a15, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 480))));
            }
            for (int i = 0; i < thrAddCnt; ++i) {
                const int8_t* w = thrBase + static_cast<size_t>(thrAdd[i]) * L1 + j;
                a0  = _mm512_add_epi16(a0,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 0))));
                a1  = _mm512_add_epi16(a1,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 32))));
                a2  = _mm512_add_epi16(a2,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 64))));
                a3  = _mm512_add_epi16(a3,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 96))));
                a4  = _mm512_add_epi16(a4,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 128))));
                a5  = _mm512_add_epi16(a5,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 160))));
                a6  = _mm512_add_epi16(a6,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 192))));
                a7  = _mm512_add_epi16(a7,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 224))));
                a8  = _mm512_add_epi16(a8,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 256))));
                a9  = _mm512_add_epi16(a9,  _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 288))));
                a10 = _mm512_add_epi16(a10, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 320))));
                a11 = _mm512_add_epi16(a11, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 352))));
                a12 = _mm512_add_epi16(a12, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 384))));
                a13 = _mm512_add_epi16(a13, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 416))));
                a14 = _mm512_add_epi16(a14, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 448))));
                a15 = _mm512_add_epi16(a15, _mm512_cvtepi8_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + 480))));
            }

            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 0),   a0);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 32),  a1);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 64),  a2);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 96),  a3);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 128), a4);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 160), a5);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 192), a6);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 224), a7);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 256), a8);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 288), a9);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 320), a10);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 352), a11);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 384), a12);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 416), a13);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 448), a14);
            _mm512_store_si512(reinterpret_cast<__m512i*>(dst + j + 480), a15);
        }
    }

    __attribute__((noinline, target("avx2")))
    void apply_hybrid_avx2(const int16_t* src, int16_t* dst,
                           const int16_t* oldPsq, const int16_t* newPsq,
                           const uint16_t* thrRem, int thrRemCnt,
                           const uint16_t* thrAdd, int thrAddCnt) const {
        const int8_t* thrBase = threat_pp_weights_base();
        for (int j = 0; j < L1; j += 128) {
            __m256i a0 = _mm256_add_epi16(_mm256_sub_epi16(_mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 0)),   _mm256_load_si256(reinterpret_cast<const __m256i*>(oldPsq + j + 0))),   _mm256_load_si256(reinterpret_cast<const __m256i*>(newPsq + j + 0)));
            __m256i a1 = _mm256_add_epi16(_mm256_sub_epi16(_mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 16)),  _mm256_load_si256(reinterpret_cast<const __m256i*>(oldPsq + j + 16))),  _mm256_load_si256(reinterpret_cast<const __m256i*>(newPsq + j + 16)));
            __m256i a2 = _mm256_add_epi16(_mm256_sub_epi16(_mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 32)),  _mm256_load_si256(reinterpret_cast<const __m256i*>(oldPsq + j + 32))),  _mm256_load_si256(reinterpret_cast<const __m256i*>(newPsq + j + 32)));
            __m256i a3 = _mm256_add_epi16(_mm256_sub_epi16(_mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 48)),  _mm256_load_si256(reinterpret_cast<const __m256i*>(oldPsq + j + 48))),  _mm256_load_si256(reinterpret_cast<const __m256i*>(newPsq + j + 48)));
            __m256i a4 = _mm256_add_epi16(_mm256_sub_epi16(_mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 64)),  _mm256_load_si256(reinterpret_cast<const __m256i*>(oldPsq + j + 64))),  _mm256_load_si256(reinterpret_cast<const __m256i*>(newPsq + j + 64)));
            __m256i a5 = _mm256_add_epi16(_mm256_sub_epi16(_mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 80)),  _mm256_load_si256(reinterpret_cast<const __m256i*>(oldPsq + j + 80))),  _mm256_load_si256(reinterpret_cast<const __m256i*>(newPsq + j + 80)));
            __m256i a6 = _mm256_add_epi16(_mm256_sub_epi16(_mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 96)),  _mm256_load_si256(reinterpret_cast<const __m256i*>(oldPsq + j + 96))),  _mm256_load_si256(reinterpret_cast<const __m256i*>(newPsq + j + 96)));
            __m256i a7 = _mm256_add_epi16(_mm256_sub_epi16(_mm256_load_si256(reinterpret_cast<const __m256i*>(src + j + 112)), _mm256_load_si256(reinterpret_cast<const __m256i*>(oldPsq + j + 112))), _mm256_load_si256(reinterpret_cast<const __m256i*>(newPsq + j + 112)));

            for (int i = 0; i < thrRemCnt; ++i) {
                const int8_t* w = thrBase + static_cast<size_t>(thrRem[i]) * L1 + j;
                a0 = _mm256_sub_epi16(a0, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 0))));
                a1 = _mm256_sub_epi16(a1, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 16))));
                a2 = _mm256_sub_epi16(a2, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 32))));
                a3 = _mm256_sub_epi16(a3, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 48))));
                a4 = _mm256_sub_epi16(a4, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 64))));
                a5 = _mm256_sub_epi16(a5, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 80))));
                a6 = _mm256_sub_epi16(a6, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 96))));
                a7 = _mm256_sub_epi16(a7, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 112))));
            }
            for (int i = 0; i < thrAddCnt; ++i) {
                const int8_t* w = thrBase + static_cast<size_t>(thrAdd[i]) * L1 + j;
                a0 = _mm256_add_epi16(a0, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 0))));
                a1 = _mm256_add_epi16(a1, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 16))));
                a2 = _mm256_add_epi16(a2, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 32))));
                a3 = _mm256_add_epi16(a3, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 48))));
                a4 = _mm256_add_epi16(a4, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 64))));
                a5 = _mm256_add_epi16(a5, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 80))));
                a6 = _mm256_add_epi16(a6, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 96))));
                a7 = _mm256_add_epi16(a7, _mm256_cvtepi8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(w + 112))));
            }

            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 0), a0);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 16), a1);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 32), a2);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 48), a3);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 64), a4);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 80), a5);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 96), a6);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j + 112), a7);
        }
    }
#endif

    __attribute__((noinline))
    void apply_hybrid_scalar(const int16_t* src, int16_t* dst,
                             const int16_t* oldPsq, const int16_t* newPsq,
                             const uint16_t* thrRem, int thrRemCnt,
                             const uint16_t* thrAdd, int thrAddCnt) const {
        for (int j = 0; j < L1; ++j) {
            uint16_t v = static_cast<uint16_t>(src[j])
                       - static_cast<uint16_t>(oldPsq[j])
                       + static_cast<uint16_t>(newPsq[j]);
            dst[j] = static_cast<int16_t>(v);
        }
        const int8_t* thrBase = threat_pp_weights_base();
        for (int i = 0; i < thrRemCnt; ++i) sub_weight_row_scalar(dst, thrBase + static_cast<size_t>(thrRem[i]) * L1);
        for (int i = 0; i < thrAddCnt; ++i) add_weight_row_scalar(dst, thrBase + static_cast<size_t>(thrAdd[i]) * L1);
    }

    template <int ThrCap>
    inline void apply_hybrid_feature_lists(const int16_t* src, int16_t* dst,
                                           const int16_t* oldPsq, const int16_t* newPsq,
                                           const IndexList<ThrCap>& thrRem,
                                           const IndexList<ThrCap>& thrAdd) const {
#if BERSERKER_X86 && (defined(__GNUC__) || defined(__clang__))
        switch (active_isa()) {
            case SimdISA::AVX512_VNNI:
                apply_hybrid_avx512(src, dst, oldPsq, newPsq, thrRem.items, thrRem.count, thrAdd.items, thrAdd.count);
                return;
            case SimdISA::AVX2:
                apply_hybrid_avx2(src, dst, oldPsq, newPsq, thrRem.items, thrRem.count, thrAdd.items, thrAdd.count);
                return;
            default:
                break;
        }
#endif
        apply_hybrid_scalar(src, dst, oldPsq, newPsq, thrRem.items, thrRem.count, thrAdd.items, thrAdd.count);
    }

    inline int raw_layer_stack_index(int total_pieces, int stm_has_queen, int opp_has_queen,
                                     int pawn_layout, bool many_officers) const {
        int band = std::clamp((total_pieces - 1) / 4, 0, 7);
        int queens = 2 * stm_has_queen + opp_has_queen;
        int raw_idx = ((band * 4 + queens) * 3 + pawn_layout) * 2 + (many_officers ? 1 : 0);
        return static_cast<int>(net->layer_stack_index[raw_idx]);
    }

#if BERSERKER_X86 && (defined(__GNUC__) || defined(__clang__))
    __attribute__((noinline, target("avx512bw,avx512vl,avx512vnni")))
    int evaluate_internal_avx512(const Accumulator& acc, int stm, int stack_idx) const {
        const int persp[2] = { stm, stm ^ 1 };
        alignas(64) uint8_t ft_out[L1];
        alignas(64) uint16_t nnz_masks[16]{};

        const __m512i zero = _mm512_setzero_si512();
        const __m512i ft_max = _mm512_set1_epi16(FT_MAX_VAL);
        const __m512i perm64 = _mm512_setr_epi64(0, 2, 4, 6, 1, 3, 5, 7);

        for (int p = 0; p < 2; ++p) {
            int offset = (L1 / 2) * p;
            const __m512i* in0 = reinterpret_cast<const __m512i*>(&acc.acc[persp[p]][0]);
            const __m512i* in1 = reinterpret_cast<const __m512i*>(&acc.acc[persp[p]][L1 / 2]);
            __m512i* out = reinterpret_cast<__m512i*>(ft_out + offset);
            for (int j = 0; j < (L1 / 2) / 64; ++j) {
                __m512i s0a = _mm512_slli_epi16(_mm512_max_epi16(_mm512_min_epi16(in0[j * 2 + 0], ft_max), zero), 7);
                __m512i s0b = _mm512_slli_epi16(_mm512_max_epi16(_mm512_min_epi16(in0[j * 2 + 1], ft_max), zero), 7);
                __m512i s1a = _mm512_min_epi16(in1[j * 2 + 0], ft_max);
                __m512i s1b = _mm512_min_epi16(in1[j * 2 + 1], ft_max);
                __m512i pa = _mm512_mulhi_epi16(s0a, s1a);
                __m512i pb = _mm512_mulhi_epi16(s0b, s1b);
                __m512i packed = _mm512_maskz_permutexvar_epi64(0xFF, perm64, _mm512_packus_epi16(pa, pb));
                nnz_masks[p * 8 + j] = static_cast<uint16_t>(_mm512_cmpneq_epi32_mask(packed, zero));
                out[j] = packed;
            }
        }

        const LayerStack& st = net->stacks[stack_idx];
        alignas(64) int32_t fc0_out[FC0_OUT];

        __m512i a0 = _mm512_load_si512(reinterpret_cast<const __m512i*>(&st.fc0_biases[0]));
        __m512i a1 = _mm512_load_si512(reinterpret_cast<const __m512i*>(&st.fc0_biases[16]));
        __m512i b0 = _mm512_setzero_si512();
        __m512i b1 = _mm512_setzero_si512();
        const uint32_t* in32 = reinterpret_cast<const uint32_t*>(ft_out);
        for (int m = 0; m < 4; ++m) {
            uint64_t mask = 0;
            std::memcpy(&mask, &nnz_masks[m * 4], sizeof(mask));
            int base_c = m << 6;
            while ((mask & (mask - 1ULL)) != 0ULL) {
                int b_i = __builtin_ctzll(mask);
                mask &= mask - 1ULL;
                int b_j = __builtin_ctzll(mask);
                mask &= mask - 1ULL;
                int c0 = base_c + b_i;
                int c1 = base_c + b_j;
                __m512i inv0 = _mm512_set1_epi32(static_cast<int32_t>(in32[c0]));
                __m512i inv1 = _mm512_set1_epi32(static_cast<int32_t>(in32[c1]));
                const __m512i* wptr0 = reinterpret_cast<const __m512i*>(&st.fc0_weights_simd[c0 * FC0_OUT * 4]);
                const __m512i* wptr1 = reinterpret_cast<const __m512i*>(&st.fc0_weights_simd[c1 * FC0_OUT * 4]);
                a0 = _mm512_dpbusd_epi32(a0, inv0, wptr0[0]);
                a1 = _mm512_dpbusd_epi32(a1, inv0, wptr0[1]);
                b0 = _mm512_dpbusd_epi32(b0, inv1, wptr1[0]);
                b1 = _mm512_dpbusd_epi32(b1, inv1, wptr1[1]);
            }
            if (mask) {
                int c0 = base_c + __builtin_ctzll(mask);
                __m512i inv0 = _mm512_set1_epi32(static_cast<int32_t>(in32[c0]));
                const __m512i* wptr0 = reinterpret_cast<const __m512i*>(&st.fc0_weights_simd[c0 * FC0_OUT * 4]);
                a0 = _mm512_dpbusd_epi32(a0, inv0, wptr0[0]);
                a1 = _mm512_dpbusd_epi32(a1, inv0, wptr0[1]);
            }
        }
        a0 = _mm512_add_epi32(a0, b0);
        a1 = _mm512_add_epi32(a1, b1);
        _mm512_store_si512(reinterpret_cast<__m512i*>(&fc0_out[0]), a0);
        _mm512_store_si512(reinterpret_cast<__m512i*>(&fc0_out[16]), a1);

        __m512i w0 = _mm512_maskz_permutexvar_epi64(0xFF, perm64, _mm512_packs_epi32(a0, a1));
        __m512i sq0 = _mm512_srli_epi16(_mm512_mulhi_epi16(w0, w0), 5);
        __m512i cl0 = _mm512_srli_epi16(_mm512_max_epi16(w0, zero), 7);
        __m512i c0_63 = _mm512_maskz_permutexvar_epi64(0xFF, perm64, _mm512_packs_epi16(sq0, cl0));
        alignas(64) uint32_t in1_32[16];
        _mm512_store_si512(reinterpret_cast<__m512i*>(in1_32), c0_63);

        __m512i r0 = _mm512_load_si512(reinterpret_cast<const __m512i*>(&st.fc1_biases[0]));
        __m512i r1 = _mm512_load_si512(reinterpret_cast<const __m512i*>(&st.fc1_biases[16]));
        __m512i q0 = _mm512_setzero_si512();
        __m512i q1 = _mm512_setzero_si512();
        uint32_t nz1 = static_cast<uint32_t>(_mm512_cmpneq_epi32_mask(c0_63, zero));
        while ((nz1 & (nz1 - 1u)) != 0u) {
            int c0 = __builtin_ctz(nz1);
            nz1 &= nz1 - 1u;
            int c1 = __builtin_ctz(nz1);
            nz1 &= nz1 - 1u;
            __m512i inv0 = _mm512_set1_epi32(static_cast<int32_t>(in1_32[c0]));
            __m512i inv1 = _mm512_set1_epi32(static_cast<int32_t>(in1_32[c1]));
            const __m512i* wptr0 = reinterpret_cast<const __m512i*>(&st.fc1_weights_simd[c0 * FC1_OUT * 4]);
            const __m512i* wptr1 = reinterpret_cast<const __m512i*>(&st.fc1_weights_simd[c1 * FC1_OUT * 4]);
            r0 = _mm512_dpbusd_epi32(r0, inv0, wptr0[0]);
            r1 = _mm512_dpbusd_epi32(r1, inv0, wptr0[1]);
            q0 = _mm512_dpbusd_epi32(q0, inv1, wptr1[0]);
            q1 = _mm512_dpbusd_epi32(q1, inv1, wptr1[1]);
        }
        if (nz1) {
            int c0 = __builtin_ctz(nz1);
            __m512i inv0 = _mm512_set1_epi32(static_cast<int32_t>(in1_32[c0]));
            const __m512i* wptr0 = reinterpret_cast<const __m512i*>(&st.fc1_weights_simd[c0 * FC1_OUT * 4]);
            r0 = _mm512_dpbusd_epi32(r0, inv0, wptr0[0]);
            r1 = _mm512_dpbusd_epi32(r1, inv0, wptr0[1]);
        }
        r0 = _mm512_add_epi32(r0, q0);
        r1 = _mm512_add_epi32(r1, q1);

        __m512i w1 = _mm512_maskz_permutexvar_epi64(0xFF, perm64, _mm512_packs_epi32(r0, r1));
        __m512i sq1 = _mm512_srli_epi16(_mm512_mulhi_epi16(w1, w1), 3);
        __m512i cl1 = _mm512_srli_epi16(_mm512_max_epi16(w1, zero), 6);
        __m512i c64_127 = _mm512_maskz_permutexvar_epi64(0xFF, perm64, _mm512_packs_epi16(sq1, cl1));

        __m512i sum2 = _mm512_dpbusd_epi32(
            _mm512_setzero_si512(), c0_63,
            _mm512_load_si512(reinterpret_cast<const __m512i*>(&st.fc2_weights[0])));
        sum2 = _mm512_dpbusd_epi32(
            sum2, c64_127,
            _mm512_load_si512(reinterpret_cast<const __m512i*>(&st.fc2_weights[64])));
        __m256i lo256 = _mm512_maskz_extracti64x4_epi64(0xF, sum2, 0);
        __m256i hi256 = _mm512_maskz_extracti64x4_epi64(0xF, sum2, 1);
        __m256i s256 = _mm256_add_epi32(lo256, hi256);
        __m128i lo128 = _mm256_castsi256_si128(s256);
        __m128i hi128 = _mm256_extracti128_si256(s256, 1);
        __m128i s128 = _mm_add_epi32(lo128, hi128);
        s128 = _mm_add_epi32(s128, _mm_shuffle_epi32(s128, _MM_SHUFFLE(1, 0, 3, 2)));
        s128 = _mm_add_epi32(s128, _mm_shuffle_epi32(s128, _MM_SHUFFLE(2, 3, 0, 1)));
        int32_t fc2_out = st.fc2_biases[0] + _mm_cvtsi128_si32(s128);

        int32_t fwd_out = fc2_out + (fc0_out[FC0_OUT - 2] - fc0_out[FC0_OUT - 1]);
        constexpr int64_t mult = 600LL * OUTPUT_SCALE;
        constexpr int64_t denom = static_cast<int64_t>(HIDDEN_ONE_VAL) * (1LL << WEIGHT_SCALE_BITS) * 2LL;
        int32_t val = static_cast<int32_t>((static_cast<int64_t>(fwd_out) * mult) / denom);
        return val / OUTPUT_SCALE;
    }

    __attribute__((noinline, target("avx2")))
    int evaluate_internal_avx2(const Accumulator& acc, int stm, int stack_idx) const {
        const int persp[2] = { stm, stm ^ 1 };

        alignas(64) uint8_t ft_out[L1];
        alignas(64) uint8_t nnz_masks[32]{};
        {
            const __m256i zero = _mm256_setzero_si256();
            const __m256i ft_max = _mm256_set1_epi16(FT_MAX_VAL);
            for (int p = 0; p < 2; ++p) {
                int offset = (L1 / 2) * p;
                const __m256i* in0 = reinterpret_cast<const __m256i*>(&acc.acc[persp[p]][0]);
                const __m256i* in1 = reinterpret_cast<const __m256i*>(&acc.acc[persp[p]][L1 / 2]);
                __m256i* out = reinterpret_cast<__m256i*>(ft_out + offset);
                for (int j = 0; j < (L1 / 2) / 32; ++j) {
                    __m256i s0a = _mm256_slli_epi16(_mm256_max_epi16(_mm256_min_epi16(in0[j * 2 + 0], ft_max), zero), 7);
                    __m256i s0b = _mm256_slli_epi16(_mm256_max_epi16(_mm256_min_epi16(in0[j * 2 + 1], ft_max), zero), 7);
                    __m256i s1a = _mm256_min_epi16(in1[j * 2 + 0], ft_max);
                    __m256i s1b = _mm256_min_epi16(in1[j * 2 + 1], ft_max);
                    __m256i pa = _mm256_mulhi_epi16(s0a, s1a);
                    __m256i pb = _mm256_mulhi_epi16(s0b, s1b);
                    __m256i packed = _mm256_permute4x64_epi64(_mm256_packus_epi16(pa, pb), 0b11011000);
                    nnz_masks[p * 16 + j] = static_cast<uint8_t>(
                        ~_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(packed, zero))) & 0xFFu);
                    out[j] = packed;
                }
            }
        }

        const LayerStack& st = net->stacks[stack_idx];
        alignas(64) int32_t fc0_out[FC0_OUT];

        const __m256i ones16 = _mm256_set1_epi16(1);
        __m256i a0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc0_biases[0]));
        __m256i a1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc0_biases[8]));
        __m256i a2 = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc0_biases[16]));
        __m256i a3 = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc0_biases[24]));
        {
            __m256i b0 = _mm256_setzero_si256();
            __m256i b1 = _mm256_setzero_si256();
            __m256i b2 = _mm256_setzero_si256();
            __m256i b3 = _mm256_setzero_si256();
            const uint32_t* in32 = reinterpret_cast<const uint32_t*>(ft_out);
            for (int m = 0; m < 4; ++m) {
                uint64_t mask = 0;
                std::memcpy(&mask, &nnz_masks[m * 8], sizeof(mask));
                int base_c = m << 6;
                while ((mask & (mask - 1ULL)) != 0ULL) {
                    int bi = __builtin_ctzll(mask);
                    mask &= mask - 1ULL;
                    int bj = __builtin_ctzll(mask);
                    mask &= mask - 1ULL;
                    int c0 = base_c + bi;
                    int c1 = base_c + bj;
                    {
                        __m256i inv0 = _mm256_set1_epi32(static_cast<int32_t>(in32[c0]));
                        const __m256i* wptr0 = reinterpret_cast<const __m256i*>(&st.fc0_weights_simd[c0 * FC0_OUT * 4]);
                        a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[0]), ones16));
                        a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[1]), ones16));
                        a2 = _mm256_add_epi32(a2, _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[2]), ones16));
                        a3 = _mm256_add_epi32(a3, _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[3]), ones16));
                    }
                    {
                        __m256i inv1 = _mm256_set1_epi32(static_cast<int32_t>(in32[c1]));
                        const __m256i* wptr1 = reinterpret_cast<const __m256i*>(&st.fc0_weights_simd[c1 * FC0_OUT * 4]);
                        b0 = _mm256_add_epi32(b0, _mm256_madd_epi16(_mm256_maddubs_epi16(inv1, wptr1[0]), ones16));
                        b1 = _mm256_add_epi32(b1, _mm256_madd_epi16(_mm256_maddubs_epi16(inv1, wptr1[1]), ones16));
                        b2 = _mm256_add_epi32(b2, _mm256_madd_epi16(_mm256_maddubs_epi16(inv1, wptr1[2]), ones16));
                        b3 = _mm256_add_epi32(b3, _mm256_madd_epi16(_mm256_maddubs_epi16(inv1, wptr1[3]), ones16));
                    }
                }
                if (mask) {
                    int c0 = base_c + __builtin_ctzll(mask);
                    __m256i inv0 = _mm256_set1_epi32(static_cast<int32_t>(in32[c0]));
                    const __m256i* wptr0 = reinterpret_cast<const __m256i*>(&st.fc0_weights_simd[c0 * FC0_OUT * 4]);
                    a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[0]), ones16));
                    a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[1]), ones16));
                    a2 = _mm256_add_epi32(a2, _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[2]), ones16));
                    a3 = _mm256_add_epi32(a3, _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[3]), ones16));
                }
            }
            a0 = _mm256_add_epi32(a0, b0);
            a1 = _mm256_add_epi32(a1, b1);
            a2 = _mm256_add_epi32(a2, b2);
            a3 = _mm256_add_epi32(a3, b3);
            _mm256_store_si256(reinterpret_cast<__m256i*>(&fc0_out[0]), a0);
            _mm256_store_si256(reinterpret_cast<__m256i*>(&fc0_out[8]), a1);
            _mm256_store_si256(reinterpret_cast<__m256i*>(&fc0_out[16]), a2);
            _mm256_store_si256(reinterpret_cast<__m256i*>(&fc0_out[24]), a3);
        }

        alignas(64) uint8_t concat[FC2_IN];
        uint32_t nz1 = 0;
        {
            const __m256i zero = _mm256_setzero_si256();
            const __m256i perm = _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7);
            __m256i w0 = _mm256_packs_epi32(a0, a1);
            __m256i w1 = _mm256_packs_epi32(a2, a3);
            __m256i sq0 = _mm256_srli_epi16(_mm256_mulhi_epi16(w0, w0), 5);
            __m256i sq1 = _mm256_srli_epi16(_mm256_mulhi_epi16(w1, w1), 5);
            __m256i cl0 = _mm256_srli_epi16(_mm256_max_epi16(w0, zero), 7);
            __m256i cl1 = _mm256_srli_epi16(_mm256_max_epi16(w1, zero), 7);
            __m256i c0 = _mm256_permutevar8x32_epi32(_mm256_packs_epi16(sq0, sq1), perm);
            __m256i c1 = _mm256_permutevar8x32_epi32(_mm256_packs_epi16(cl0, cl1), perm);
            _mm256_store_si256(reinterpret_cast<__m256i*>(&concat[0]), c0);
            _mm256_store_si256(reinterpret_cast<__m256i*>(&concat[32]), c1);
            uint32_t m0 = static_cast<uint32_t>(~_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(c0, zero)))) & 0xFFu;
            uint32_t m1 = static_cast<uint32_t>(~_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(c1, zero)))) & 0xFFu;
            nz1 = m0 | (m1 << 8);
        }

        __m256i r0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc1_biases[0]));
        __m256i r1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc1_biases[8]));
        __m256i r2 = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc1_biases[16]));
        __m256i r3 = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc1_biases[24]));
        {
            const uint32_t* in1_32 = reinterpret_cast<const uint32_t*>(concat);
            while ((nz1 & (nz1 - 1u)) != 0u) {
                int c0 = __builtin_ctz(nz1);
                nz1 &= nz1 - 1u;
                int c1 = __builtin_ctz(nz1);
                nz1 &= nz1 - 1u;
                __m256i inv0 = _mm256_set1_epi32(static_cast<int32_t>(in1_32[c0]));
                __m256i inv1 = _mm256_set1_epi32(static_cast<int32_t>(in1_32[c1]));
                const __m256i* wptr0 = reinterpret_cast<const __m256i*>(&st.fc1_weights_simd[c0 * FC1_OUT * 4]);
                const __m256i* wptr1 = reinterpret_cast<const __m256i*>(&st.fc1_weights_simd[c1 * FC1_OUT * 4]);
                __m256i t0 = _mm256_add_epi32(
                    _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[0]), ones16),
                    _mm256_madd_epi16(_mm256_maddubs_epi16(inv1, wptr1[0]), ones16));
                __m256i t1 = _mm256_add_epi32(
                    _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[1]), ones16),
                    _mm256_madd_epi16(_mm256_maddubs_epi16(inv1, wptr1[1]), ones16));
                __m256i t2 = _mm256_add_epi32(
                    _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[2]), ones16),
                    _mm256_madd_epi16(_mm256_maddubs_epi16(inv1, wptr1[2]), ones16));
                __m256i t3 = _mm256_add_epi32(
                    _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[3]), ones16),
                    _mm256_madd_epi16(_mm256_maddubs_epi16(inv1, wptr1[3]), ones16));
                r0 = _mm256_add_epi32(r0, t0);
                r1 = _mm256_add_epi32(r1, t1);
                r2 = _mm256_add_epi32(r2, t2);
                r3 = _mm256_add_epi32(r3, t3);
            }
            if (nz1) {
                int c0 = __builtin_ctz(nz1);
                __m256i inv0 = _mm256_set1_epi32(static_cast<int32_t>(in1_32[c0]));
                const __m256i* wptr0 = reinterpret_cast<const __m256i*>(&st.fc1_weights_simd[c0 * FC1_OUT * 4]);
                r0 = _mm256_add_epi32(r0, _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[0]), ones16));
                r1 = _mm256_add_epi32(r1, _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[1]), ones16));
                r2 = _mm256_add_epi32(r2, _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[2]), ones16));
                r3 = _mm256_add_epi32(r3, _mm256_madd_epi16(_mm256_maddubs_epi16(inv0, wptr0[3]), ones16));
            }
        }

        {
            const __m256i zero = _mm256_setzero_si256();
            const __m256i perm = _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7);
            __m256i w0 = _mm256_packs_epi32(r0, r1);
            __m256i w1 = _mm256_packs_epi32(r2, r3);
            __m256i sq0 = _mm256_srli_epi16(_mm256_mulhi_epi16(w0, w0), 3);
            __m256i sq1 = _mm256_srli_epi16(_mm256_mulhi_epi16(w1, w1), 3);
            __m256i cl0 = _mm256_srli_epi16(_mm256_max_epi16(w0, zero), 6);
            __m256i cl1 = _mm256_srli_epi16(_mm256_max_epi16(w1, zero), 6);
            _mm256_store_si256(reinterpret_cast<__m256i*>(&concat[64]),
                               _mm256_permutevar8x32_epi32(_mm256_packs_epi16(sq0, sq1), perm));
            _mm256_store_si256(reinterpret_cast<__m256i*>(&concat[96]),
                               _mm256_permutevar8x32_epi32(_mm256_packs_epi16(cl0, cl1), perm));
        }

        __m256i sum2 = _mm256_setzero_si256();
        for (int c = 0; c < FC2_IN; c += 32) {
            __m256i inv = _mm256_load_si256(reinterpret_cast<const __m256i*>(&concat[c]));
            __m256i wv  = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc2_weights[c]));
            sum2 = _mm256_add_epi32(sum2, _mm256_madd_epi16(_mm256_maddubs_epi16(inv, wv), ones16));
        }
        __m128i lo = _mm256_castsi256_si128(sum2);
        __m128i hi = _mm256_extracti128_si256(sum2, 1);
        __m128i s128 = _mm_add_epi32(lo, hi);
        s128 = _mm_add_epi32(s128, _mm_shuffle_epi32(s128, _MM_SHUFFLE(1, 0, 3, 2)));
        s128 = _mm_add_epi32(s128, _mm_shuffle_epi32(s128, _MM_SHUFFLE(2, 3, 0, 1)));
        int32_t fc2_out = st.fc2_biases[0] + _mm_cvtsi128_si32(s128);
        int32_t fwd_out = fc2_out + (fc0_out[FC0_OUT - 2] - fc0_out[FC0_OUT - 1]);
        constexpr int64_t mult = 600LL * OUTPUT_SCALE;
        constexpr int64_t denom = static_cast<int64_t>(HIDDEN_ONE_VAL) * (1LL << WEIGHT_SCALE_BITS) * 2LL;
        int32_t val = static_cast<int32_t>((static_cast<int64_t>(fwd_out) * mult) / denom);
        return val / OUTPUT_SCALE;
    }
#endif

    // Evaluates already-updated accumulator pair via runtime-dispatched ISA
    inline int evaluate_internal(const Accumulator& acc, int stm, int stack_idx) const {
#if BERSERKER_X86 && (defined(__GNUC__) || defined(__clang__))
        switch (active_isa()) {
            case SimdISA::AVX512_VNNI:
                return evaluate_internal_avx512(acc, stm, stack_idx);
            case SimdISA::AVX2:
                return evaluate_internal_avx2(acc, stm, stack_idx);
            default:
                break;
        }
#endif
        return evaluate_internal_scalar_ref(acc, stm, stack_idx);
    }

    int evaluate_internal_scalar_ref(const Accumulator& acc, int stm, int stack_idx) const {
        const int persp[2] = { stm, stm ^ 1 };

        uint8_t ft_out[L1];
        for (int p = 0; p < 2; ++p) {
            int offset = (L1 / 2) * p;
            for (int j = 0; j < L1 / 2; ++j) {
                int s0 = std::clamp<int>(acc.acc[persp[p]][j], 0, FT_MAX_VAL);
                int s1 = std::clamp<int>(acc.acc[persp[p]][j + L1 / 2], 0, FT_MAX_VAL);
                ft_out[offset + j] = static_cast<uint8_t>(static_cast<unsigned>(s0 * s1) / 512U);
            }
        }

        const LayerStack& st = net->stacks[stack_idx];
        int32_t fc0_out[FC0_OUT];
        for (int o = 0; o < FC0_OUT; ++o) {
            int32_t s = st.fc0_biases[o];
            for (int k = 0; k < FC0_IN; ++k) {
                s += static_cast<int32_t>(st.fc0_weights_raw[o * FC0_IN + k]) * ft_out[k];
            }
            fc0_out[o] = s;
        }

        uint8_t concat[FC2_IN];
        for (int i = 0; i < FC0_OUT; ++i) {
            int64_t x = fc0_out[i];
            int64_t sq = (x * x) >> (2 * (WEIGHT_SCALE_BITS + 1) + 7); // >> 21
            concat[i] = static_cast<uint8_t>(std::min<int64_t>(127LL, sq));
            concat[FC0_OUT + i] = static_cast<uint8_t>(std::clamp<int>(fc0_out[i] >> (WEIGHT_SCALE_BITS + 1), 0, 127));
        }

        int32_t fc1_out[FC1_OUT];
        for (int o = 0; o < FC1_OUT; ++o) {
            int32_t s = st.fc1_biases[o];
            for (int k = 0; k < FC1_IN; ++k) {
                s += static_cast<int32_t>(st.fc1_weights_raw[o * FC1_IN + k]) * concat[k];
            }
            fc1_out[o] = s;
        }

        for (int i = 0; i < FC1_OUT; ++i) {
            int64_t x = fc1_out[i];
            int64_t sq = (x * x) >> (2 * WEIGHT_SCALE_BITS + 7); // >> 19
            concat[64 + i] = static_cast<uint8_t>(std::min<int64_t>(127LL, sq));
            concat[96 + i] = static_cast<uint8_t>(std::clamp<int>(fc1_out[i] >> WEIGHT_SCALE_BITS, 0, 127));
        }

        int32_t fc2_sum = st.fc2_biases[0];
        for (int k = 0; k < FC2_IN; ++k) {
            fc2_sum += static_cast<int32_t>(st.fc2_weights[k]) * concat[k];
        }

        int32_t fwd_out = fc2_sum + (fc0_out[FC0_OUT - 2] - fc0_out[FC0_OUT - 1]);
        constexpr int64_t mult = 600LL * OUTPUT_SCALE;
        constexpr int64_t denom = static_cast<int64_t>(HIDDEN_ONE_VAL) * (1LL << WEIGHT_SCALE_BITS) * 2LL;
        int32_t val = static_cast<int32_t>((static_cast<int64_t>(fwd_out) * mult) / denom);
        return val / OUTPUT_SCALE;
    }
};

} // namespace BerserkerNNUE
