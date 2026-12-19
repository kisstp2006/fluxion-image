/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* zlib-wrapped DEFLATE (RFC 1950, 1951), written: what a PNG's IDAT holds.
 *
 * Matches are found through hash chains over four-byte sequences in a 32 KiB
 * window, with one step of lazy matching, as zlib's middle levels do; how
 * far each chain is followed is what the level chooses. Every block of up to
 * 32 Ki symbols is written whichever way is smallest - Huffman codes made for
 * it, the fixed codes, or stored - so a block of noise costs no more than
 * itself.
 *
 * The compressed bits go into a staging buffer that the caller drains: a PNG
 * hands each drained piece out as an IDAT chunk.
 *
 * Included into fluxion_image.c, after inflate.inc (whose length and distance
 * tables it shares). */

#define FX_DEFLATE_HASH_BITS 15
#define FX_DEFLATE_HASH_SIZE (1u << FX_DEFLATE_HASH_BITS)
#define FX_DEFLATE_WINDOW 32768u
#define FX_DEFLATE_SYMBOLS 32768u
/* The staging buffer, and how full it may get before a block is written into
 * it: a block of 32 Ki symbols is at most 32 Ki times 48 bits and a header. */
#define FX_DEFLATE_STAGE (512u << 10)
#define FX_DEFLATE_STAGE_LOW (FX_DEFLATE_STAGE - (224u << 10))

typedef struct fx_deflate_level {
    unsigned max_chain;   /* candidates looked at, at most, for each position */
    unsigned good_length; /* a match this long: look at a quarter as many for the next */
    unsigned nice_length; /* a match this long: stop looking */
    unsigned lazy_length; /* a match shorter than this: see whether the next position has a longer; 0 never */
    unsigned insert_limit; /* a match longer than this: only its last positions go in the chains; 0 all */
} fx_deflate_level;

/* Chosen on pictures: lazy matching buys a photograph 1.5% at half the
 * speed, a sprite sheet nothing, so it waits for the top levels; a longer
 * chain is what a sprite sheet wants, and costs a photograph little. */
static const fx_deflate_level fx_deflate_levels[10] = {
    {0, 0, 0, 0, 0},           /* 0: the default, which is 6 */
    {4, 4, 16, 0, 16},         /* 1: fastest */
    {8, 8, 32, 0, 32},         /* 2 */
    {32, 8, 64, 0, 0},         /* 3 */
    {64, 8, 128, 0, 0},        /* 4 */
    {96, 8, 128, 0, 0},        /* 5 */
    {128, 8, 128, 0, 0},       /* 6 */
    {256, 8, 258, 0, 0},       /* 7 */
    {256, 32, 258, 16, 0},     /* 8 */
    {1024, 64, 258, 258, 0},   /* 9: smallest */
};

typedef struct fx_deflate {
    int32_t chain_head[FX_DEFLATE_HASH_SIZE];
    int32_t chain_previous[FX_DEFLATE_WINDOW];
    uint32_t symbols[FX_DEFLATE_SYMBOLS]; /* distance << 16 | length, or a literal with no distance */
    uint32_t literal_frequencies[288];
    uint32_t distance_frequencies[30];
    uint8_t length_symbols[259];   /* a length's symbol, less 257 */
    uint8_t distance_symbols[512]; /* a distance's symbol: below 257 directly, above by its top bits */
    uint8_t *stage;
    size_t staged;
    uint64_t bit_buffer;
    unsigned bit_count;
    fx_deflate_level level;
} fx_deflate;

static void fx_deflate_init(fx_deflate *encoder, uint8_t *stage, int level) {
    if (level <= 0 || level > 9) level = 6;
    encoder->level = fx_deflate_levels[level];
    for (unsigned hash = 0; hash < FX_DEFLATE_HASH_SIZE; hash++) encoder->chain_head[hash] = -1;
    encoder->stage = stage;
    encoder->staged = 0;
    encoder->bit_buffer = 0;
    encoder->bit_count = 0;
    for (unsigned symbol = 0; symbol < 29; symbol++) {
        unsigned first = fx_len_base[symbol],
                 last = symbol == 28 ? 258 : (unsigned)fx_len_base[symbol] + (1u << fx_len_extra[symbol]) - 1;
        if (symbol == 27) last = 257; /* 258 has a symbol of its own */
        for (unsigned length = first; length <= last && length <= 258; length++)
            encoder->length_symbols[length] = (uint8_t)symbol;
    }
    for (unsigned symbol = 0; symbol < 30; symbol++) {
        unsigned first = fx_dist_base[symbol],
                 last = (unsigned)fx_dist_base[symbol] + (1u << fx_dist_extra[symbol]) - 1;
        for (unsigned distance = first; distance <= last; distance++) {
            unsigned distance_less_one = distance - 1;
            if (distance_less_one < 256)
                encoder->distance_symbols[distance_less_one] = (uint8_t)symbol;
            else
                encoder->distance_symbols[256 + (distance_less_one >> 7)] = (uint8_t)symbol;
        }
    }
}

static FX_ALWAYS_INLINE unsigned fx_deflate_dist_symbol(const fx_deflate *encoder, unsigned distance) {
    unsigned distance_less_one = distance - 1;
    return distance_less_one < 256 ? encoder->distance_symbols[distance_less_one]
                                   : encoder->distance_symbols[256 + (distance_less_one >> 7)];
}

/* ---- bits, least significant first */

static FX_ALWAYS_INLINE void fx_deflate_put(fx_deflate *encoder, uint32_t value, unsigned bit_length) {
    encoder->bit_buffer |= (uint64_t)value << encoder->bit_count;
    encoder->bit_count += bit_length;
    if (encoder->bit_count >= 32) {
        uint32_t word = (uint32_t)encoder->bit_buffer;
        uint8_t *out = encoder->stage + encoder->staged;
        out[0] = (uint8_t)word;
        out[1] = (uint8_t)(word >> 8);
        out[2] = (uint8_t)(word >> 16);
        out[3] = (uint8_t)(word >> 24);
        encoder->staged += 4;
        encoder->bit_buffer >>= 32;
        encoder->bit_count -= 32;
    }
}

/* To a byte boundary, the bits held written out. */
static void fx_deflate_align(fx_deflate *encoder) {
    while (encoder->bit_count > 0) {
        encoder->stage[encoder->staged++] = (uint8_t)encoder->bit_buffer;
        encoder->bit_buffer >>= 8;
        encoder->bit_count = encoder->bit_count >= 8 ? encoder->bit_count - 8 : 0;
    }
    encoder->bit_buffer = 0;
}

/* ---- Huffman codes */

/* Code lengths of at most `limit` bits for the symbols with a frequency, as
 * short as their frequencies allow: Huffman's construction, then, where it
 * went too deep, the standard's way of moving codes up (JPEG's annex K.3). */
static void fx_huffman_lengths(const uint32_t *frequencies, unsigned symbol_count, unsigned limit, uint8_t *lengths) {
    uint16_t order[288];
    uint32_t weight[2 * 288];
    uint16_t parent[2 * 288];
    uint8_t depth[2 * 288];
    unsigned used_count = 0;
    for (unsigned symbol = 0; symbol < symbol_count; symbol++) {
        lengths[symbol] = 0;
        if (frequencies[symbol]) order[used_count++] = (uint16_t)symbol;
    }
    if (used_count == 0) return;
    if (used_count == 1) {
        lengths[order[0]] = 1;
        return;
    }
    /* By frequency, then by symbol: the same codes every time. */
    for (unsigned sorted_count = 1; sorted_count < used_count; sorted_count++) {
        uint16_t symbol = order[sorted_count];
        unsigned slot = sorted_count;
        while (slot > 0 && (frequencies[order[slot - 1]] > frequencies[symbol] ||
                            (frequencies[order[slot - 1]] == frequencies[symbol] && order[slot - 1] > symbol))) {
            order[slot] = order[slot - 1];
            slot--;
        }
        order[slot] = symbol;
    }
    for (unsigned leaf_index = 0; leaf_index < used_count; leaf_index++)
        weight[leaf_index] = frequencies[order[leaf_index]];
    /* Two queues: the leaves in order, and the joined nodes, which come out
     * in order too. */
    unsigned next_leaf = 0, next_node = used_count;
    for (unsigned new_node = used_count; new_node < 2 * used_count - 1; new_node++) {
        unsigned pick[2];
        for (int pick_index = 0; pick_index < 2; pick_index++) {
            if (next_leaf < used_count && (next_node >= new_node || weight[next_leaf] <= weight[next_node]))
                pick[pick_index] = next_leaf++;
            else
                pick[pick_index] = next_node++;
        }
        weight[new_node] = weight[pick[0]] + weight[pick[1]];
        parent[pick[0]] = parent[pick[1]] = (uint16_t)new_node;
    }
    depth[2 * used_count - 2] = 0;
    unsigned length_counts[290] = {0};
    unsigned longest = 0;
    for (int node = (int)(2 * used_count) - 3; node >= 0; node--) {
        depth[node] = (uint8_t)(depth[parent[node]] + 1 > 255 ? 255 : depth[parent[node]] + 1);
        if ((unsigned)node < used_count) {
            length_counts[depth[node]]++;
            if (depth[node] > longest) longest = depth[node];
        }
    }
    for (unsigned length = longest; length > limit; length--) {
        while (length_counts[length] > 0) {
            unsigned shorter = length - 2;
            while (length_counts[shorter] == 0) shorter--;
            length_counts[length] -= 2;
            length_counts[length - 1]++;
            length_counts[shorter + 1] += 2;
            length_counts[shorter]--;
        }
    }
    /* The longest codes to the rarest symbols. */
    unsigned position = 0;
    for (unsigned length = longest < limit ? longest : limit; length >= 1; length--)
        for (unsigned code_index = 0; code_index < length_counts[length]; code_index++)
            lengths[order[position++]] = (uint8_t)length;
}

/* Canonical codes from lengths, bit-reversed as DEFLATE sends them. */
static void fx_huffman_codes(const uint8_t *lengths, unsigned symbol_count, uint16_t *codes) {
    unsigned length_counts[16] = {0}, next_code[16];
    for (unsigned symbol = 0; symbol < symbol_count; symbol++) length_counts[lengths[symbol]]++;
    length_counts[0] = 0;
    unsigned code = 0;
    for (unsigned length = 1; length < 16; length++) {
        code = (code + length_counts[length - 1]) << 1;
        next_code[length] = code;
    }
    for (unsigned symbol = 0; symbol < symbol_count; symbol++) {
        unsigned length = lengths[symbol];
        codes[symbol] = length ? (uint16_t)fx_reverse_bits(next_code[length]++, length) : 0;
    }
}

/* ---- a block */

static FX_ALWAYS_INLINE uint8_t fx_fixed_lit_length(unsigned symbol) {
    return (uint8_t)(symbol < 144 ? 8 : symbol < 256 ? 9 : symbol < 280 ? 7 : 8);
}

/* Write the block of `symbol_count` symbols covering raw[0..raw_length). */
static void fx_deflate_block(fx_deflate *encoder, const uint8_t *raw, size_t raw_length, unsigned symbol_count,
                             int last) {
    uint32_t *literal_frequencies = encoder->literal_frequencies, *distance_frequencies = encoder->distance_frequencies;
    literal_frequencies[256] = 1;
    /* At least two codes in each, so neither is a code of one. */
    {
        unsigned used = 0;
        for (unsigned symbol = 0; symbol < 286; symbol++) used += literal_frequencies[symbol] != 0;
        if (used < 2) literal_frequencies[literal_frequencies[0] ? 1 : 0] |= 1;
        used = 0;
        for (unsigned symbol = 0; symbol < 30; symbol++) used += distance_frequencies[symbol] != 0;
        if (used < 2) {
            if (!distance_frequencies[0]) distance_frequencies[0] = 1;
            if (!distance_frequencies[1]) distance_frequencies[1] = 1;
        }
    }
    uint8_t literal_lengths[288], distance_lengths[30];
    fx_huffman_lengths(literal_frequencies, 286, 15, literal_lengths);
    literal_lengths[286] = literal_lengths[287] = 0;
    fx_huffman_lengths(distance_frequencies, 30, 15, distance_lengths);

    /* HLIT and HDIST: the literal/length and distance codes sent. */
    unsigned literal_count = 286, distance_count = 30;
    while (literal_count > 257 && literal_lengths[literal_count - 1] == 0) literal_count--;
    while (distance_count > 1 && distance_lengths[distance_count - 1] == 0) distance_count--;

    /* The lengths, run-length coded: 16 repeats the last 3-6 times, 17 and
     * 18 put 3-10 and 11-138 zeros. */
    uint8_t all_lengths[286 + 30];
    for (unsigned symbol = 0; symbol < literal_count; symbol++) all_lengths[symbol] = literal_lengths[symbol];
    for (unsigned symbol = 0; symbol < distance_count; symbol++)
        all_lengths[literal_count + symbol] = distance_lengths[symbol];
    const unsigned total = literal_count + distance_count;
    uint8_t rle_symbols[286 + 30], rle_extras[286 + 30];
    unsigned rle_count = 0;
    uint32_t code_length_frequencies[19] = {0};
    for (unsigned position = 0; position < total;) {
        unsigned value = all_lengths[position], run = 1;
        while (position + run < total && all_lengths[position + run] == value) run++;
        if (value == 0) {
            unsigned remaining = run;
            while (remaining >= 11) {
                unsigned repeat = remaining > 138 ? 138 : remaining;
                rle_symbols[rle_count] = 18;
                rle_extras[rle_count++] = (uint8_t)(repeat - 11);
                remaining -= repeat;
            }
            if (remaining >= 3) {
                rle_symbols[rle_count] = 17;
                rle_extras[rle_count++] = (uint8_t)(remaining - 3);
                remaining = 0;
            }
            while (remaining--) rle_symbols[rle_count] = 0, rle_extras[rle_count++] = 0;
        } else {
            rle_symbols[rle_count] = (uint8_t)value;
            rle_extras[rle_count++] = 0;
            unsigned remaining = run - 1;
            while (remaining >= 3) {
                unsigned repeat = remaining > 6 ? 6 : remaining;
                rle_symbols[rle_count] = 16;
                rle_extras[rle_count++] = (uint8_t)(repeat - 3);
                remaining -= repeat;
            }
            while (remaining--) rle_symbols[rle_count] = (uint8_t)value, rle_extras[rle_count++] = 0;
        }
        position += run;
    }
    for (unsigned rle_index = 0; rle_index < rle_count; rle_index++) code_length_frequencies[rle_symbols[rle_index]]++;
    /* Two codes at least here too: a code-length code of one is incomplete,
     * which inflaters refuse. */
    {
        unsigned used = 0;
        for (unsigned symbol = 0; symbol < 19; symbol++) used += code_length_frequencies[symbol] != 0;
        if (used < 2) {
            if (!code_length_frequencies[0]) code_length_frequencies[0] = 1;
            else code_length_frequencies[18] = 1;
        }
    }
    uint8_t code_length_lengths[19];
    fx_huffman_lengths(code_length_frequencies, 19, 7, code_length_lengths);
    /* HCLEN: the code-length code lengths sent. */
    unsigned code_length_count = 19;
    while (code_length_count > 4 && code_length_lengths[fx_clen_order[code_length_count - 1]] == 0)
        code_length_count--;

    /* What each way costs, in bits. */
    uint64_t extra_bits = 0, dynamic_cost = 0, fixed_cost = 0;
    for (unsigned symbol = 257; symbol < 286; symbol++)
        extra_bits += (uint64_t)literal_frequencies[symbol] * fx_len_extra[symbol - 257];
    for (unsigned symbol = 0; symbol < 30; symbol++)
        extra_bits += (uint64_t)distance_frequencies[symbol] * fx_dist_extra[symbol];
    for (unsigned symbol = 0; symbol < 286; symbol++) {
        dynamic_cost += (uint64_t)literal_frequencies[symbol] * literal_lengths[symbol];
        fixed_cost += (uint64_t)literal_frequencies[symbol] * fx_fixed_lit_length(symbol);
    }
    for (unsigned symbol = 0; symbol < 30; symbol++) {
        dynamic_cost += (uint64_t)distance_frequencies[symbol] * distance_lengths[symbol];
        fixed_cost += (uint64_t)distance_frequencies[symbol] * 5;
    }
    dynamic_cost += 3 + 5 + 5 + 4 + 3 * code_length_count + extra_bits;
    for (unsigned rle_index = 0; rle_index < rle_count; rle_index++)
        dynamic_cost += code_length_lengths[rle_symbols[rle_index]] + (rle_symbols[rle_index] == 16   ? 2
                                                                       : rle_symbols[rle_index] == 17 ? 3
                                                                       : rle_symbols[rle_index] == 18 ? 7
                                                                                                      : 0);
    fixed_cost += 3 + extra_bits;
    uint64_t stored_cost = 0;
    {
        size_t left = raw_length;
        unsigned pieces = 0;
        do {
            size_t piece = left > 65535 ? 65535 : left;
            left -= piece;
            pieces++;
        } while (left);
        stored_cost = (uint64_t)raw_length * 8 + (uint64_t)pieces * (3 + 7 + 32);
    }

    if (stored_cost <= dynamic_cost && stored_cost <= fixed_cost) {
        size_t left = raw_length;
        const uint8_t *source = raw;
        do {
            size_t piece = left > 65535 ? 65535 : left;
            left -= piece;
            fx_deflate_put(encoder, (uint32_t)(last && left == 0), 3);
            fx_deflate_align(encoder);
            uint8_t *out = encoder->stage + encoder->staged;
            out[0] = (uint8_t)piece;
            out[1] = (uint8_t)(piece >> 8);
            out[2] = (uint8_t)~piece;
            out[3] = (uint8_t)(~piece >> 8);
            FX_MEMCPY(out + 4, source, piece);
            encoder->staged += 4 + piece;
            source += piece;
        } while (left);
        return;
    }

    uint16_t literal_codes[288], distance_codes[30];
    uint8_t *chosen_literal_lengths = literal_lengths, *chosen_distance_lengths = distance_lengths;
    uint8_t fixed_literal_lengths[288], fixed_distance_lengths[30];
    if (fixed_cost < dynamic_cost) {
        for (unsigned symbol = 0; symbol < 288; symbol++) fixed_literal_lengths[symbol] = fx_fixed_lit_length(symbol);
        for (unsigned symbol = 0; symbol < 30; symbol++) fixed_distance_lengths[symbol] = 5;
        chosen_literal_lengths = fixed_literal_lengths;
        chosen_distance_lengths = fixed_distance_lengths;
        fx_deflate_put(encoder, (uint32_t)last | 1u << 1, 3);
        fx_huffman_codes(fixed_literal_lengths, 288, literal_codes);
        fx_huffman_codes(fixed_distance_lengths, 30, distance_codes);
    } else {
        fx_deflate_put(encoder, (uint32_t)last | 2u << 1, 3);
        fx_deflate_put(encoder, literal_count - 257, 5);
        fx_deflate_put(encoder, distance_count - 1, 5);
        fx_deflate_put(encoder, code_length_count - 4, 4);
        for (unsigned order_index = 0; order_index < code_length_count; order_index++)
            fx_deflate_put(encoder, code_length_lengths[fx_clen_order[order_index]], 3);
        uint16_t code_length_codes[19];
        fx_huffman_codes(code_length_lengths, 19, code_length_codes);
        for (unsigned rle_index = 0; rle_index < rle_count; rle_index++) {
            unsigned symbol = rle_symbols[rle_index];
            fx_deflate_put(encoder, code_length_codes[symbol], code_length_lengths[symbol]);
            if (symbol == 16) fx_deflate_put(encoder, rle_extras[rle_index], 2);
            else if (symbol == 17) fx_deflate_put(encoder, rle_extras[rle_index], 3);
            else if (symbol == 18) fx_deflate_put(encoder, rle_extras[rle_index], 7);
        }
        fx_huffman_codes(literal_lengths, 288, literal_codes);
        fx_huffman_codes(distance_lengths, 30, distance_codes);
    }
    for (unsigned symbol_index = 0; symbol_index < symbol_count; symbol_index++) {
        uint32_t entry = encoder->symbols[symbol_index];
        unsigned distance = entry >> 16;
        if (distance == 0) {
            unsigned literal = entry & 0xFF;
            fx_deflate_put(encoder, literal_codes[literal], chosen_literal_lengths[literal]);
        } else {
            unsigned length = entry & 0xFFFF;
            unsigned length_symbol = encoder->length_symbols[length];
            fx_deflate_put(encoder, literal_codes[257 + length_symbol], chosen_literal_lengths[257 + length_symbol]);
            if (fx_len_extra[length_symbol])
                fx_deflate_put(encoder, length - fx_len_base[length_symbol], fx_len_extra[length_symbol]);
            unsigned distance_symbol = fx_deflate_dist_symbol(encoder, distance);
            fx_deflate_put(encoder, distance_codes[distance_symbol], chosen_distance_lengths[distance_symbol]);
            if (fx_dist_extra[distance_symbol])
                fx_deflate_put(encoder, distance - fx_dist_base[distance_symbol], fx_dist_extra[distance_symbol]);
        }
    }
    fx_deflate_put(encoder, literal_codes[256], chosen_literal_lengths[256]);
}

/* ---- matching */

static FX_ALWAYS_INLINE uint32_t fx_deflate_hash(const uint8_t *bytes) {
    return (fx_load32(bytes) * 0x9E3779B1u) >> (32 - FX_DEFLATE_HASH_BITS);
}

/* How many bytes from first and second agree, up to `limit`. */
static FX_ALWAYS_INLINE unsigned fx_match_length(const uint8_t *first, const uint8_t *second, unsigned limit) {
    unsigned length = 0;
    while (length + 8 <= limit) {
        uint64_t difference = fx_load64(first + length) ^ fx_load64(second + length);
        if (difference) {
#if defined(__GNUC__) || defined(__clang__)
            if (fx_little_endian()) return length + (unsigned)(__builtin_ctzll(difference) >> 3);
#endif
            while (first[length] == second[length]) length++;
            return length;
        }
        length += 8;
    }
    while (length < limit && first[length] == second[length]) length++;
    return length;
}

/* The longest match for `position`, from the chain starting at `candidate`;
 * length 0 if none of at least four. */
static FX_ALWAYS_INLINE unsigned fx_deflate_find(const fx_deflate *encoder, const uint8_t *source, size_t source_length,
                                          size_t position, int32_t candidate, unsigned previous_length,
                                          unsigned *distance) {
    unsigned best_length = previous_length < 3 ? 3 : previous_length;
    unsigned found_length = 0;
    unsigned chain_left = encoder->level.max_chain;
    if (previous_length >= encoder->level.good_length) chain_left >>= 2;
    const unsigned limit = source_length - position < 258 ? (unsigned)(source_length - position) : 258;
    if (limit < 4 || best_length >= limit) return 0;
    const uint8_t *here = source + position;
    const int64_t lowest = (int64_t)position - FX_DEFLATE_WINDOW;
    while (candidate >= 0 && candidate > lowest && chain_left--) {
        const uint8_t *there = source + candidate;
        if (there[best_length] == here[best_length] && fx_load32(there) == fx_load32(here)) {
            unsigned length = fx_match_length(there, here, limit);
            if (length > best_length) {
                best_length = length;
                found_length = length;
                *distance = (unsigned)(position - (size_t)candidate);
                if (length >= encoder->level.nice_length || length == limit) break;
            }
        }
        candidate = encoder->chain_previous[candidate & (FX_DEFLATE_WINDOW - 1)];
    }
    return found_length;
}

static FX_ALWAYS_INLINE void fx_deflate_insert(fx_deflate *encoder, const uint8_t *source, size_t position) {
    uint32_t hash = fx_deflate_hash(source + position);
    encoder->chain_previous[position & (FX_DEFLATE_WINDOW - 1)] = encoder->chain_head[hash];
    encoder->chain_head[hash] = (int32_t)position;
}

/* The zlib stream of source[0..source_length), into the stage, which `drain`
 * empties whenever it is past half full - and at the end, the stage holding
 * the last of it. `drain` returns non-zero to stop. */
typedef fx_image_status (*fx_deflate_drain)(void *context, const uint8_t *bytes, size_t length);

static fx_image_status fx_deflate_stream(fx_deflate *encoder, const uint8_t *source, size_t source_length,
                                         int level_flag, fx_deflate_drain drain, void *context) {
    if (source_length > (size_t)INT32_MAX) return FX_IMAGE_TOO_LARGE;
    /* CMF: DEFLATE, 32 KiB window; FLG: the level, and the check bits. */
    static const uint8_t header_flags[4] = {0x01, 0x5E, 0x9C, 0xDA};
    encoder->stage[encoder->staged++] = 0x78;
    encoder->stage[encoder->staged++] = header_flags[level_flag & 3];

    FX_MEMSET(encoder->literal_frequencies, 0, sizeof encoder->literal_frequencies);
    FX_MEMSET(encoder->distance_frequencies, 0, sizeof encoder->distance_frequencies);
    unsigned symbol_count = 0;
    size_t block_start = 0;
    size_t position = 0;
    const int use_lazy = encoder->level.lazy_length > 0;
    while (position < source_length) {
        unsigned match_length = 0, match_distance = 0;
        if (source_length - position >= 4) {
            uint32_t hash = fx_deflate_hash(source + position);
            int32_t candidate = encoder->chain_head[hash];
            encoder->chain_previous[position & (FX_DEFLATE_WINDOW - 1)] = candidate;
            encoder->chain_head[hash] = (int32_t)position;
            match_length = fx_deflate_find(encoder, source, source_length, position, candidate, 0, &match_distance);
            /* One step lazy: a longer match one byte on wins, and this byte
             * goes as a literal. */
            while (use_lazy && match_length && match_length < encoder->level.lazy_length &&
                   source_length - (position + 1) >= 4) {
                uint32_t next_hash = fx_deflate_hash(source + position + 1);
                int32_t next_candidate = encoder->chain_head[next_hash];
                unsigned next_distance = 0;
                unsigned next_length = fx_deflate_find(encoder, source, source_length, position + 1, next_candidate,
                                                       match_length, &next_distance);
                if (next_length <= match_length) break;
                encoder->symbols[symbol_count++] = source[position];
                encoder->literal_frequencies[source[position]]++;
                position++;
                encoder->chain_previous[position & (FX_DEFLATE_WINDOW - 1)] = next_candidate;
                encoder->chain_head[next_hash] = (int32_t)position;
                match_length = next_length;
                match_distance = next_distance;
                if (symbol_count == FX_DEFLATE_SYMBOLS - 1) break;
            }
        }
        if (match_length >= 4) {
            encoder->symbols[symbol_count++] = (uint32_t)match_distance << 16 | match_length;
            encoder->literal_frequencies[257 + encoder->length_symbols[match_length]]++;
            encoder->distance_frequencies[fx_deflate_dist_symbol(encoder, match_distance)]++;
            size_t match_end = position + match_length;
            size_t insert_at = position + 1;
            if (encoder->level.insert_limit && match_length > encoder->level.insert_limit) insert_at = match_end - 3;
            for (; insert_at < match_end && insert_at + 4 <= source_length; insert_at++)
                fx_deflate_insert(encoder, source, insert_at);
            position = match_end;
        } else {
            encoder->symbols[symbol_count++] = source[position];
            encoder->literal_frequencies[source[position]]++;
            position++;
        }
        if (symbol_count >= FX_DEFLATE_SYMBOLS - 1 || position == source_length) {
            fx_deflate_block(encoder, source + block_start, position - block_start, symbol_count,
                             position == source_length);
            FX_MEMSET(encoder->literal_frequencies, 0, sizeof encoder->literal_frequencies);
            FX_MEMSET(encoder->distance_frequencies, 0, sizeof encoder->distance_frequencies);
            symbol_count = 0;
            block_start = position;
            if (encoder->staged > FX_DEFLATE_STAGE_LOW) {
                fx_image_status status = drain(context, encoder->stage, encoder->staged);
                if (status != FX_IMAGE_OK) return status;
                encoder->staged = 0;
            }
        }
    }
    if (source_length == 0) {
        /* An empty stream: one fixed block with nothing but its end. */
        fx_deflate_put(encoder, 1 | 1u << 1, 3);
        fx_deflate_put(encoder, 0, 7);
    }
    fx_deflate_align(encoder);
    uint32_t checksum = fx_adler32(source, source_length);
    encoder->stage[encoder->staged++] = (uint8_t)(checksum >> 24);
    encoder->stage[encoder->staged++] = (uint8_t)(checksum >> 16);
    encoder->stage[encoder->staged++] = (uint8_t)(checksum >> 8);
    encoder->stage[encoder->staged++] = (uint8_t)checksum;
    return FX_IMAGE_OK;
}
