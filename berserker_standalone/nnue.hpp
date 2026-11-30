#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

namespace BerserkerNNUE {

static constexpr uint32_t NNUE_VERSION = 0x7AF32F20u;
static constexpr uint32_t NNUE_HASH    = 0x1C102B72u;
static constexpr uint32_t FT_HASH      = 0x7F2340B8u; // 0x7F234CB8u ^ (1536 * 2)
static constexpr uint32_t STACK_HASH   = 0x63336BCAu;

static constexpr int FT_HALF      = 1536;
static constexpr int FT_PS_NB     = 11 * 64; // 704
static constexpr int FT_IN        = 64 * FT_PS_NB / 2; // 22528
static constexpr int PSQT_BUCKETS = 8;
static constexpr int LAYER_STACKS = 8;

static constexpr int FC0_OUT      = 15;
static constexpr int FC0_TOTAL    = 16; // 15 + 1 psqt-skip
static constexpr int FC1_IN       = 30; // 15 * 2 (sqr + linear)
static constexpr int FC1_PAD      = 32;
static constexpr int FC1_OUT      = 32;
static constexpr int FC2_IN       = 32;
static constexpr int FC2_PAD      = 32;

static constexpr int OUTPUT_SCALE = 16;
static constexpr int WEIGHT_SHIFT = 6;
static constexpr int NORM_PAWN_CP = 328;

static constexpr const char* DEFAULT_NET_NAME = "nn-5af11540bbfe.nnue";
static constexpr const char* DEFAULT_NET_URL  = "https://data.stockfishchess.org/nn/nn-5af11540bbfe.nnue";

// OrientTBL[persp][ksq] (SQ_A1=0..SQ_H8=63)
static constexpr int ORIENT_TBL[2][64] = {
    {
        7, 7, 7, 7, 0, 0, 0, 0,
        7, 7, 7, 7, 0, 0, 0, 0,
        7, 7, 7, 7, 0, 0, 0, 0,
        7, 7, 7, 7, 0, 0, 0, 0,
        7, 7, 7, 7, 0, 0, 0, 0,
        7, 7, 7, 7, 0, 0, 0, 0,
        7, 7, 7, 7, 0, 0, 0, 0,
        7, 7, 7, 7, 0, 0, 0, 0
    },
    {
        63, 63, 63, 63, 56, 56, 56, 56,
        63, 63, 63, 63, 56, 56, 56, 56,
        63, 63, 63, 63, 56, 56, 56, 56,
        63, 63, 63, 63, 56, 56, 56, 56,
        63, 63, 63, 63, 56, 56, 56, 56,
        63, 63, 63, 63, 56, 56, 56, 56,
        63, 63, 63, 63, 56, 56, 56, 56,
        63, 63, 63, 63, 56, 56, 56, 56
    }
};

#define KB(v) ((v) * FT_PS_NB)
static constexpr int KING_BUCKETS[2][64] = {
    {
        KB(28), KB(29), KB(30), KB(31), KB(31), KB(30), KB(29), KB(28),
        KB(24), KB(25), KB(26), KB(27), KB(27), KB(26), KB(25), KB(24),
        KB(20), KB(21), KB(22), KB(23), KB(23), KB(22), KB(21), KB(20),
        KB(16), KB(17), KB(18), KB(19), KB(19), KB(18), KB(17), KB(16),
        KB(12), KB(13), KB(14), KB(15), KB(15), KB(14), KB(13), KB(12),
        KB( 8), KB( 9), KB(10), KB(11), KB(11), KB(10), KB( 9), KB( 8),
        KB( 4), KB( 5), KB( 6), KB( 7), KB( 7), KB( 6), KB( 5), KB( 4),
        KB( 0), KB( 1), KB( 2), KB( 3), KB( 3), KB( 2), KB( 1), KB( 0)
    },
    {
        KB( 0), KB( 1), KB( 2), KB( 3), KB( 3), KB( 2), KB( 1), KB( 0),
        KB( 4), KB( 5), KB( 6), KB( 7), KB( 7), KB( 6), KB( 5), KB( 4),
        KB( 8), KB( 9), KB(10), KB(11), KB(11), KB(10), KB( 9), KB( 8),
        KB(12), KB(13), KB(14), KB(15), KB(15), KB(14), KB(13), KB(12),
        KB(16), KB(17), KB(18), KB(19), KB(19), KB(18), KB(17), KB(16),
        KB(20), KB(21), KB(22), KB(23), KB(23), KB(22), KB(21), KB(20),
        KB(24), KB(25), KB(26), KB(27), KB(27), KB(26), KB(25), KB(24),
        KB(28), KB(29), KB(30), KB(31), KB(31), KB(30), KB(29), KB(28)
    }
};
#undef KB

// piece_offset(persp, color, piece_type):
// pt: 0=P, 1=N, 2=B, 3=R, 4=Q, 5=K
inline int make_feature_index(int persp, int sq, int c, int pt, int ksq) {
    int p_idx = (pt == 5) ? 10 : (pt * 2 + (c ^ persp));
    return (sq ^ ORIENT_TBL[persp][ksq]) + p_idx * 64 + KING_BUCKETS[persp][ksq];
}

struct DirtyPiece {
    int count = 0;
    int from[3]{64, 64, 64};
    int to[3]{64, 64, 64};
    int color[3]{0, 0, 0};
    int pt[3]{6, 6, 6};
};

struct alignas(64) Accumulator {
    alignas(64) int16_t acc[2][FT_HALF];
    alignas(32) int32_t psqt[2][PSQT_BUCKETS];
    bool computed[2]{false, false};
    DirtyPiece dp;
};

struct LayerStack {
    alignas(64) int32_t fc0_biases[FC0_TOTAL];
    alignas(64) int8_t  fc0_weights_raw[FC0_TOTAL * FT_HALF];
    alignas(64) int8_t  fc0_weights_simd[FT_HALF / 4 * FC0_TOTAL * 4]; // chunk-scrambled

    alignas(64) int32_t fc1_biases[FC1_OUT];
    alignas(64) int8_t  fc1_weights_raw[FC1_OUT * FC1_PAD];
    alignas(64) int8_t  fc1_weights_simd[FC1_PAD / 4 * FC1_OUT * 4];

    alignas(64) int32_t fc2_biases[1];
    alignas(64) int8_t  fc2_weights[FC2_PAD];
};

struct alignas(64) NetworkData {
    alignas(64) int16_t ft_biases[FT_HALF];
    alignas(64) std::array<int16_t, FT_IN * FT_HALF> ft_weights;
    alignas(64) std::array<int32_t, FT_IN * PSQT_BUCKETS> psqt_weights;
    std::array<LayerStack, LAYER_STACKS> stacks;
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

template <typename IntType>
inline bool read_leb128(std::istream& is, IntType* out, size_t count) {
    static constexpr const char MAGIC[] = "COMPRESSED_LEB128";
    char hdr[17]{};
    is.read(hdr, 17);
    if (is.fail() || std::memcmp(hdr, MAGIC, 17) != 0) return false;

    uint32_t bytes_left = 0;
    if (!read_le_val(is, bytes_left)) return false;

    std::vector<uint8_t> buf(bytes_left);
    if (bytes_left > 0) {
        is.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(bytes_left));
        if (is.fail()) return false;
    }

    size_t pos = 0;
    for (size_t i = 0; i < count; ++i) {
        uint32_t res = 0;
        size_t shift = 0;
        while (true) {
            if (pos >= bytes_left) return false;
            uint8_t byte = buf[pos++];
            res |= static_cast<uint32_t>(byte & 0x7Fu) << shift;
            shift += 7;
            if ((byte & 0x80u) == 0) {
                if (shift < sizeof(IntType) * 8 && (byte & 0x40u) != 0) {
                    res |= (~0u << shift);
                }
                out[i] = static_cast<IntType>(res);
                break;
            }
            if (shift >= sizeof(IntType) * 8) {
                // Consume any unexpected continuation byte? No, shouldn't exceed int size,
                // wait: for int16_t shift goes 7 -> 14 -> 21 on 3rd byte!
                // Wait: in SF loop is while(shift < sizeof(IntType)*8), checked BEFORE loop bottom,
                // so 3rd byte has shift=14 at start -> breaks if (byte & 0x80) == 0.
            }
        }
    }
    return pos == bytes_left;
}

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

        uint32_t ft_hash = 0;
        if (!read_le_val(ifs, ft_hash) || ft_hash != FT_HASH) return false;

        auto data = std::make_unique<NetworkData>();
        data->description = std::move(desc);
        data->loaded_path = path;

        if (!read_leb128(ifs, data->ft_biases, FT_HALF)) return false;
        if (!read_leb128(ifs, data->ft_weights.data(), data->ft_weights.size())) return false;
        if (!read_leb128(ifs, data->psqt_weights.data(), data->psqt_weights.size())) return false;

        for (int s = 0; s < LAYER_STACKS; ++s) {
            uint32_t sh = 0;
            if (!read_le_val(ifs, sh) || sh != STACK_HASH) return false;

            LayerStack& st = data->stacks[s];
            if (!read_le(ifs, st.fc0_biases, FC0_TOTAL)) return false;
            if (!read_le(ifs, st.fc0_weights_raw, FC0_TOTAL * FT_HALF)) return false;

            // Scramble fc0 weights into 4-byte input chunks for _mm256_maddubs_epi16
            // Layout: chunk i (0..FT_HALF/4 - 1), output o (0..15), k (0..3)
            for (int o = 0; o < FC0_TOTAL; ++o) {
                for (int k = 0; k < FT_HALF; ++k) {
                    int chunk = k >> 2;
                    int rem = k & 3;
                    st.fc0_weights_simd[chunk * FC0_TOTAL * 4 + o * 4 + rem] =
                        st.fc0_weights_raw[o * FT_HALF + k];
                }
            }

            if (!read_le(ifs, st.fc1_biases, FC1_OUT)) return false;
            if (!read_le(ifs, st.fc1_weights_raw, FC1_OUT * FC1_PAD)) return false;
            for (int o = 0; o < FC1_OUT; ++o) {
                for (int k = 0; k < FC1_PAD; ++k) {
                    int chunk = k >> 2;
                    int rem = k & 3;
                    st.fc1_weights_simd[chunk * FC1_OUT * 4 + o * 4 + rem] =
                        st.fc1_weights_raw[o * FC1_PAD + k];
                }
            }

            if (!read_le(ifs, st.fc2_biases, 1)) return false;
            if (!read_le(ifs, st.fc2_weights, FC2_PAD)) return false;
        }

        // Verify exact EOF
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
        return ver == NNUE_VERSION && hash == NNUE_HASH && sz > 35000000;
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

        // Safe auto-download from verified raw URL (never invokes user strings in shell)
        std::string target_dir = fs::exists("public") ? "public/nnue"
                               : (fs::exists("../public") ? "../public/nnue" : "storage/nn-cache");
        std::error_code ec;
        fs::create_directories(target_dir, ec);
        std::string target = target_dir + "/" + DEFAULT_NET_NAME;
        std::string tmp = target + ".downloading";

        std::string cmd =
            "curl -fsSL --retry 2 --max-time 60 \"" + std::string(DEFAULT_NET_URL) + "\" -o \"" + tmp + "\" 2>/dev/null "
            "|| wget -q --tries=2 --timeout=60 -O \"" + tmp + "\" \"" + std::string(DEFAULT_NET_URL) + "\" 2>/dev/null";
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

    inline void add_feature(Accumulator& acc, int persp, int feat_idx) const {
        const int16_t* w = &net->ft_weights[static_cast<size_t>(feat_idx) * FT_HALF];
        const int32_t* pw = &net->psqt_weights[static_cast<size_t>(feat_idx) * PSQT_BUCKETS];
        int16_t* dst = acc.acc[persp];
        int32_t* pdst = acc.psqt[persp];

#if defined(__AVX2__)
        for (int j = 0; j < FT_HALF; j += 16) {
            __m256i v = _mm256_load_si256(reinterpret_cast<const __m256i*>(dst + j));
            __m256i x = _mm256_load_si256(reinterpret_cast<const __m256i*>(w + j));
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + j), _mm256_add_epi16(v, x));
        }
        __m256i pv = _mm256_load_si256(reinterpret_cast<const __m256i*>(pdst));
        __m256i px = _mm256_load_si256(reinterpret_cast<const __m256i*>(pw));
        _mm256_store_si256(reinterpret_cast<__m256i*>(pdst), _mm256_add_epi32(pv, px));
#else
        for (int j = 0; j < FT_HALF; ++j) dst[j] += w[j];
        for (int k = 0; k < PSQT_BUCKETS; ++k) pdst[k] += pw[k];
#endif
    }

    inline void sub_add_feature(Accumulator& dst_acc, const Accumulator& src_acc, int persp,
                                int rem_idx, int add_idx) const {
        const int16_t* rw = &net->ft_weights[static_cast<size_t>(rem_idx) * FT_HALF];
        const int16_t* aw = &net->ft_weights[static_cast<size_t>(add_idx) * FT_HALF];
        const int16_t* s = src_acc.acc[persp];
        int16_t* d = dst_acc.acc[persp];

        const int32_t* rpw = &net->psqt_weights[static_cast<size_t>(rem_idx) * PSQT_BUCKETS];
        const int32_t* apw = &net->psqt_weights[static_cast<size_t>(add_idx) * PSQT_BUCKETS];
        const int32_t* ps = src_acc.psqt[persp];
        int32_t* pd = dst_acc.psqt[persp];

#if defined(__AVX2__)
        for (int j = 0; j < FT_HALF; j += 16) {
            __m256i v = _mm256_load_si256(reinterpret_cast<const __m256i*>(s + j));
            __m256i vr = _mm256_load_si256(reinterpret_cast<const __m256i*>(rw + j));
            __m256i va = _mm256_load_si256(reinterpret_cast<const __m256i*>(aw + j));
            _mm256_store_si256(reinterpret_cast<__m256i*>(d + j), _mm256_add_epi16(_mm256_sub_epi16(v, vr), va));
        }
        __m256i pv = _mm256_load_si256(reinterpret_cast<const __m256i*>(ps));
        __m256i pvr = _mm256_load_si256(reinterpret_cast<const __m256i*>(rpw));
        __m256i pva = _mm256_load_si256(reinterpret_cast<const __m256i*>(apw));
        _mm256_store_si256(reinterpret_cast<__m256i*>(pd), _mm256_add_epi32(_mm256_sub_epi32(pv, pvr), pva));
#else
        for (int j = 0; j < FT_HALF; ++j) d[j] = s[j] - rw[j] + aw[j];
        for (int k = 0; k < PSQT_BUCKETS; ++k) pd[k] = ps[k] - rpw[k] + apw[k];
#endif
    }

    inline void apply_delta_inplace(Accumulator& acc, int persp, int ksq, const DirtyPiece& dp) const {
        for (int i = 0; i < dp.count; ++i) {
            if (dp.from[i] < 64) {
                int r_idx = make_feature_index(persp, dp.from[i], dp.color[i], dp.pt[i], ksq);
                const int16_t* rw = &net->ft_weights[static_cast<size_t>(r_idx) * FT_HALF];
                const int32_t* rpw = &net->psqt_weights[static_cast<size_t>(r_idx) * PSQT_BUCKETS];
#if defined(__AVX2__)
                for (int j = 0; j < FT_HALF; j += 16) {
                    __m256i v = _mm256_load_si256(reinterpret_cast<const __m256i*>(acc.acc[persp] + j));
                    __m256i vr = _mm256_load_si256(reinterpret_cast<const __m256i*>(rw + j));
                    _mm256_store_si256(reinterpret_cast<__m256i*>(acc.acc[persp] + j), _mm256_sub_epi16(v, vr));
                }
                __m256i pv = _mm256_load_si256(reinterpret_cast<const __m256i*>(acc.psqt[persp]));
                __m256i pvr = _mm256_load_si256(reinterpret_cast<const __m256i*>(rpw));
                _mm256_store_si256(reinterpret_cast<__m256i*>(acc.psqt[persp]), _mm256_sub_epi32(pv, pvr));
#else
                for (int j = 0; j < FT_HALF; ++j) acc.acc[persp][j] -= rw[j];
                for (int k = 0; k < PSQT_BUCKETS; ++k) acc.psqt[persp][k] -= rpw[k];
#endif
            }
            if (dp.to[i] < 64) {
                int a_idx = make_feature_index(persp, dp.to[i], dp.color[i], dp.pt[i], ksq);
                add_feature(acc, persp, a_idx);
            }
        }
    }

    inline void init_biases(Accumulator& acc, int persp) const {
        std::memcpy(acc.acc[persp], net->ft_biases, FT_HALF * sizeof(int16_t));
        std::memset(acc.psqt[persp], 0, PSQT_BUCKETS * sizeof(int32_t));
    }

    // Evaluates already-updated accumulator pair (returns internal SF value; divide by 328 * 100 for cp)
    inline int evaluate_raw(const Accumulator& acc, int stm, int total_pieces,
                            int* out_psqt = nullptr, int* out_pos = nullptr, bool adjusted = true) const {
        int bucket = std::clamp((total_pieces - 1) / 4, 0, LAYER_STACKS - 1);
        const int persp[2] = { stm, stm ^ 1 };

        int32_t psqt = (acc.psqt[persp[0]][bucket] - acc.psqt[persp[1]][bucket]) / 2;

        alignas(64) uint8_t ft_out[FT_HALF];
#if defined(__AVX2__)
        const __m256i zero = _mm256_setzero_si256();
        const __m256i one  = _mm256_set1_epi16(127);
        for (int p = 0; p < 2; ++p) {
            int offset = (FT_HALF / 2) * p;
            const __m256i* in0 = reinterpret_cast<const __m256i*>(&acc.acc[persp[p]][0]);
            const __m256i* in1 = reinterpret_cast<const __m256i*>(&acc.acc[persp[p]][FT_HALF / 2]);
            __m256i* out = reinterpret_cast<__m256i*>(ft_out + offset);
            for (int j = 0; j < (FT_HALF / 2) / 32; ++j) {
                __m256i s0a = _mm256_max_epi16(_mm256_min_epi16(in0[j * 2 + 0], one), zero);
                __m256i s0b = _mm256_max_epi16(_mm256_min_epi16(in0[j * 2 + 1], one), zero);
                __m256i s1a = _mm256_max_epi16(_mm256_min_epi16(in1[j * 2 + 0], one), zero);
                __m256i s1b = _mm256_max_epi16(_mm256_min_epi16(in1[j * 2 + 1], one), zero);
                __m256i pa = _mm256_srli_epi16(_mm256_mullo_epi16(s0a, s1a), 7);
                __m256i pb = _mm256_srli_epi16(_mm256_mullo_epi16(s0b, s1b), 7);
                __m256i compacted = _mm256_packs_epi16(pa, pb);
                out[j] = _mm256_permute4x64_epi64(compacted, 0b11011000);
            }
        }
#else
        for (int p = 0; p < 2; ++p) {
            int offset = (FT_HALF / 2) * p;
            for (int j = 0; j < FT_HALF / 2; ++j) {
                int s0 = std::clamp<int>(acc.acc[persp[p]][j], 0, 127);
                int s1 = std::clamp<int>(acc.acc[persp[p]][j + FT_HALF / 2], 0, 127);
                ft_out[offset + j] = static_cast<uint8_t>((s0 * s1) / 128);
            }
        }
#endif

        const LayerStack& st = net->stacks[bucket];
        alignas(64) int32_t fc0_out[FC0_TOTAL];

#if defined(__AVX2__)
        {
            const __m256i ones16 = _mm256_set1_epi16(1);
            __m256i a0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc0_biases[0]));
            __m256i a1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc0_biases[8]));
            const uint32_t* in32 = reinterpret_cast<const uint32_t*>(ft_out);
            constexpr int NUM_CHUNKS = FT_HALF / 4; // 384
            for (int c = 0; c < NUM_CHUNKS; ++c) {
                uint32_t v = in32[c];
                if (v == 0) continue;
                __m256i inv = _mm256_set1_epi32(static_cast<int32_t>(v));
                const __m256i* wptr = reinterpret_cast<const __m256i*>(&st.fc0_weights_simd[c * FC0_TOTAL * 4]);
                __m256i p0 = _mm256_maddubs_epi16(inv, wptr[0]);
                __m256i p1 = _mm256_maddubs_epi16(inv, wptr[1]);
                a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(p0, ones16));
                a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(p1, ones16));
            }
            _mm256_store_si256(reinterpret_cast<__m256i*>(&fc0_out[0]), a0);
            _mm256_store_si256(reinterpret_cast<__m256i*>(&fc0_out[8]), a1);
        }
#else
        for (int o = 0; o < FC0_TOTAL; ++o) fc0_out[o] = st.fc0_biases[o];
        for (int k = 0; k < FT_HALF; ++k) {
            uint8_t v = ft_out[k];
            if (!v) continue;
            for (int o = 0; o < FC0_TOTAL; ++o) {
                fc0_out[o] += static_cast<int32_t>(st.fc0_weights_raw[o * FT_HALF + k]) * v;
            }
        }
#endif

        alignas(64) uint8_t fc1_in[FC1_PAD]{};
        for (int i = 0; i < FC0_OUT; ++i) {
            int64_t x = fc0_out[i];
            int64_t sq = ((x * x) >> (2 * WEIGHT_SHIFT)) / 128;
            fc1_in[i] = static_cast<uint8_t>(std::clamp<int64_t>(sq, 0, 127));
            fc1_in[FC0_OUT + i] = static_cast<uint8_t>(std::clamp<int>(fc0_out[i] >> WEIGHT_SHIFT, 0, 127));
        }

        alignas(64) int32_t fc1_out[FC1_OUT];
#if defined(__AVX2__)
        {
            const __m256i ones16 = _mm256_set1_epi16(1);
            __m256i r0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc1_biases[0]));
            __m256i r1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc1_biases[8]));
            __m256i r2 = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc1_biases[16]));
            __m256i r3 = _mm256_load_si256(reinterpret_cast<const __m256i*>(&st.fc1_biases[24]));
            const uint32_t* in32 = reinterpret_cast<const uint32_t*>(fc1_in);
            for (int c = 0; c < FC1_PAD / 4; ++c) {
                __m256i inv = _mm256_set1_epi32(static_cast<int32_t>(in32[c]));
                const __m256i* wptr = reinterpret_cast<const __m256i*>(&st.fc1_weights_simd[c * FC1_OUT * 4]);
                r0 = _mm256_add_epi32(r0, _mm256_madd_epi16(_mm256_maddubs_epi16(inv, wptr[0]), ones16));
                r1 = _mm256_add_epi32(r1, _mm256_madd_epi16(_mm256_maddubs_epi16(inv, wptr[1]), ones16));
                r2 = _mm256_add_epi32(r2, _mm256_madd_epi16(_mm256_maddubs_epi16(inv, wptr[2]), ones16));
                r3 = _mm256_add_epi32(r3, _mm256_madd_epi16(_mm256_maddubs_epi16(inv, wptr[3]), ones16));
            }
            _mm256_store_si256(reinterpret_cast<__m256i*>(&fc1_out[0]), r0);
            _mm256_store_si256(reinterpret_cast<__m256i*>(&fc1_out[8]), r1);
            _mm256_store_si256(reinterpret_cast<__m256i*>(&fc1_out[16]), r2);
            _mm256_store_si256(reinterpret_cast<__m256i*>(&fc1_out[24]), r3);
        }
#else
        for (int o = 0; o < FC1_OUT; ++o) {
            int32_t s = st.fc1_biases[o];
            for (int k = 0; k < FC1_IN; ++k) {
                s += static_cast<int32_t>(st.fc1_weights_raw[o * FC1_PAD + k]) * fc1_in[k];
            }
            fc1_out[o] = s;
        }
#endif

        alignas(32) uint8_t fc2_in[FC2_PAD];
        for (int i = 0; i < FC1_OUT; ++i) {
            fc2_in[i] = static_cast<uint8_t>(std::clamp<int>(fc1_out[i] >> WEIGHT_SHIFT, 0, 127));
        }

        int32_t fc2_sum = st.fc2_biases[0];
#if defined(__AVX2__)
        {
            const __m256i ones16 = _mm256_set1_epi16(1);
            __m256i inv = _mm256_load_si256(reinterpret_cast<const __m256i*>(fc2_in));
            __m256i wv  = _mm256_load_si256(reinterpret_cast<const __m256i*>(st.fc2_weights));
            __m256i prod32 = _mm256_madd_epi16(_mm256_maddubs_epi16(inv, wv), ones16);
            __m128i lo = _mm256_castsi256_si128(prod32);
            __m128i hi = _mm256_extracti128_si256(prod32, 1);
            __m128i s128 = _mm_add_epi32(lo, hi);
            s128 = _mm_add_epi32(s128, _mm_shuffle_epi32(s128, _MM_SHUFFLE(1, 0, 3, 2)));
            s128 = _mm_add_epi32(s128, _mm_shuffle_epi32(s128, _MM_SHUFFLE(2, 3, 0, 1)));
            fc2_sum += _mm_cvtsi128_si32(s128);
        }
#else
        for (int k = 0; k < FC2_IN; ++k) {
            fc2_sum += static_cast<int32_t>(st.fc2_weights[k]) * fc2_in[k];
        }
#endif

        int32_t fwd_out = (fc0_out[FC0_OUT] * (600 * OUTPUT_SCALE)) / (127 * (1 << WEIGHT_SHIFT));
        int32_t positional = fc2_sum + fwd_out;

        if (out_psqt) *out_psqt = psqt / OUTPUT_SCALE;
        if (out_pos) *out_pos = positional / OUTPUT_SCALE;

        if (adjusted) {
            constexpr int delta = 24;
            return ((1024 - delta) * psqt + (1024 + delta) * positional) / (1024 * OUTPUT_SCALE);
        }
        return (psqt + positional) / OUTPUT_SCALE;
    }

    // Exact scalar reference for verification against AVX2 path
    int evaluate_raw_scalar_ref(const Accumulator& acc, int stm, int total_pieces) const {
        int bucket = std::clamp((total_pieces - 1) / 4, 0, LAYER_STACKS - 1);
        const int persp[2] = { stm, stm ^ 1 };
        int32_t psqt = (acc.psqt[persp[0]][bucket] - acc.psqt[persp[1]][bucket]) / 2;

        uint8_t ft_out[FT_HALF];
        for (int p = 0; p < 2; ++p) {
            int offset = (FT_HALF / 2) * p;
            for (int j = 0; j < FT_HALF / 2; ++j) {
                int s0 = std::clamp<int>(acc.acc[persp[p]][j], 0, 127);
                int s1 = std::clamp<int>(acc.acc[persp[p]][j + FT_HALF / 2], 0, 127);
                ft_out[offset + j] = static_cast<uint8_t>((s0 * s1) / 128);
            }
        }
        const LayerStack& st = net->stacks[bucket];
        int32_t fc0_out[FC0_TOTAL];
        for (int o = 0; o < FC0_TOTAL; ++o) {
            int32_t s = st.fc0_biases[o];
            for (int k = 0; k < FT_HALF; ++k) {
                s += static_cast<int32_t>(st.fc0_weights_raw[o * FT_HALF + k]) * ft_out[k];
            }
            fc0_out[o] = s;
        }
        uint8_t fc1_in[FC1_PAD]{};
        for (int i = 0; i < FC0_OUT; ++i) {
            int64_t x = fc0_out[i];
            int64_t sq = ((x * x) >> (2 * WEIGHT_SHIFT)) / 128;
            fc1_in[i] = static_cast<uint8_t>(std::clamp<int64_t>(sq, 0, 127));
            fc1_in[FC0_OUT + i] = static_cast<uint8_t>(std::clamp<int>(fc0_out[i] >> WEIGHT_SHIFT, 0, 127));
        }
        int32_t fc1_out[FC1_OUT];
        for (int o = 0; o < FC1_OUT; ++o) {
            int32_t s = st.fc1_biases[o];
            for (int k = 0; k < FC1_IN; ++k) {
                s += static_cast<int32_t>(st.fc1_weights_raw[o * FC1_PAD + k]) * fc1_in[k];
            }
            fc1_out[o] = s;
        }
        uint8_t fc2_in[FC2_PAD]{};
        for (int i = 0; i < FC1_OUT; ++i) {
            fc2_in[i] = static_cast<uint8_t>(std::clamp<int>(fc1_out[i] >> WEIGHT_SHIFT, 0, 127));
        }
        int32_t fc2_sum = st.fc2_biases[0];
        for (int k = 0; k < FC2_IN; ++k) {
            fc2_sum += static_cast<int32_t>(st.fc2_weights[k]) * fc2_in[k];
        }
        int32_t fwd_out = (fc0_out[FC0_OUT] * (600 * OUTPUT_SCALE)) / (127 * (1 << WEIGHT_SHIFT));
        int32_t positional = fc2_sum + fwd_out;
        constexpr int delta = 24;
        return ((1024 - delta) * psqt + (1024 + delta) * positional) / (1024 * OUTPUT_SCALE);
    }
};

} // namespace BerserkerNNUE
