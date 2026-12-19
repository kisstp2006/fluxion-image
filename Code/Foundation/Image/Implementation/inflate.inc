/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* zlib-wrapped DEFLATE (RFC 1950, 1951), decompressed into a buffer whose
 * size is known in advance: a PNG's rows say exactly how many bytes the
 * stream must make, so more or fewer is a corrupt file.
 *
 * Bits are read least significant first from a 64-bit buffer refilled a
 * word at a time. Huffman codes are looked up in two levels: a main table
 * indexed by the next 11 bits (8 for distances), and small subtables for the
 * rarer longer codes. A length or distance entry carries its base and its
 * number of extra bits, so a match costs two lookups and no other table.
 *
 * Included into fluxion_image.c, which provides fx_load64le and friends. */

/* The literal/length main table's index: twelve bits for a picture big enough
 * that its blocks are long, eleven for a small one, where building the
 * table is a larger part of the work. */
#define FX_LITLEN_BITS 12
#define FX_LITLEN_BITS_SMALL 11
#define FX_LITLEN_SMALL_BELOW (128u << 10)
#define FX_DIST_BITS 8
/* Main table plus every subtable. The prefixes whose longest code is L bits
 * long hold the n_L codes of that length, consecutive in canonical order, so
 * there are at most n_L / 2^(L-root) + 2 of them, each 2^(L-root) entries:
 * all the subtables together are at most the number of codes plus twice the
 * largest subtable of every length. fx_build_table checks it anyway. */
#define FX_LITLEN_ENOUGH ((1 << FX_LITLEN_BITS) + 288 + 2 * (2 + 4 + 8 + 16))
#define FX_DIST_ENOUGH (256 + 32 + 2 * (2 + 4 + 8 + 16 + 32 + 64 + 128))

/* An entry: bits 0-3 the codeword's length (or, for a subtable pointer, the
 * subtable's index bits), bits 4-7 the extra bits after it, bits 8-11 its
 * kind, bits 16-31 its value: the literal, the length or distance base, or
 * where the subtable starts. */
#define FX_E_LITERAL 0x100u
#define FX_E_END 0x200u
#define FX_E_SUB 0x400u
#define FX_E_INVALID 0x800u
#define FX_E_LENGTH 0x000u
/* With FX_E_LITERAL, in the main literal/length table: two literals, the
 * first in bits 16-23 and the second in bits 24-31, whose codes together are
 * no longer than the index - bits 0-3 their two lengths summed. */
#define FX_E_PAIR 0x1000u

static const uint16_t fx_len_base[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                         35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t fx_len_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                         3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t fx_dist_base[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                          193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
                                          6145, 8193, 12289, 16385, 24577};
static const uint8_t fx_dist_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
                                          6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
static const uint8_t fx_clen_order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

typedef struct fx_inflate {
    uint64_t bit_buffer;
    unsigned bit_count;
    const uint8_t *input;
    const uint8_t *input_start;
    const uint8_t *input_end;
    size_t bytes_past_end; /* zero bytes made up past the end */
    uint32_t literal_length_table[FX_LITLEN_ENOUGH];
    uint32_t distance_table[FX_DIST_ENOUGH];
} fx_inflate;

static FX_ALWAYS_INLINE uint32_t fx_reverse_bits(uint32_t code, unsigned length) {
    uint32_t reversed = 0;
    for (unsigned bit_index = 0; bit_index < length; bit_index++) {
        reversed = (reversed << 1) | (code & 1);
        code >>= 1;
    }
    return reversed;
}

/* Bytes of input not yet taken into the bit buffer. */
static FX_ALWAYS_INLINE size_t fx_in_left(const fx_inflate *state) { return (size_t)(state->input_end - state->input); }

/* Refill so at least 56 bits are buffered. Past the end of the input, zero
 * bytes, counted in `bytes_past_end`: whether they were used is checked where
 * it matters (fx_inflate_overrun). `input` itself never passes the end. */
static FX_ALWAYS_INLINE void fx_refill(fx_inflate *state) {
    if (fx_in_left(state) >= 8) {
        state->bit_buffer |= fx_load64le(state->input) << state->bit_count;
        state->input += (63 - state->bit_count) >> 3;
        state->bit_count |= 56;
    } else {
        /* At most 63 bits, as the fast path above assumes. */
        while (state->bit_count <= 55) {
            uint64_t byte = 0;
            if (state->input < state->input_end)
                byte = *state->input++;
            else
                state->bytes_past_end++;
            state->bit_buffer |= byte << state->bit_count;
            state->bit_count += 8;
        }
    }
}

/* Whether bits past the real end of the input have been consumed: more
 * made-up bytes than whole bytes still buffered, which are the latest. */
static FX_ALWAYS_INLINE int fx_inflate_overrun(const fx_inflate *state) {
    return state->bytes_past_end > (state->bit_count >> 3);
}

/* The next whole byte of input, the bit buffer's whole bytes given back -
 * after aligning to a byte - or NULL if that is past the end. */
static FX_ALWAYS_INLINE const uint8_t *fx_inflate_byte_at(const fx_inflate *state) {
    size_t buffered = state->bit_count >> 3;
    if (state->bytes_past_end > buffered) return NULL;
    return state->input - (buffered - state->bytes_past_end);
}

/* Build a decoding table from code lengths. Returns 0, or -1 for a set of
 * lengths that is no code: oversubscribed, or incomplete - except no codes at
 * all, and (`allow_single`) one code of one bit, which is how a block with one
 * distance says so. `values`, `extras` and `kinds` say what each symbol
 * means; the entries no code reaches are invalid, and fail when read. */
static int fx_build_table(uint32_t *table, unsigned capacity, unsigned table_bits, const uint8_t *lengths,
                          unsigned symbol_count, const uint16_t *values, const uint8_t *extras, const uint32_t *kinds,
                          int allow_single) {
    unsigned length_counts[16] = {0};
    unsigned offsets[17];
    uint16_t sorted_symbols[320];
    unsigned main_size = 1u << table_bits;

    for (unsigned symbol = 0; symbol < symbol_count; symbol++) length_counts[lengths[symbol]]++;
    length_counts[0] = 0;
    int codes_left = 1;
    unsigned longest_length = 0;
    for (unsigned code_length = 1; code_length <= 15; code_length++) {
        codes_left <<= 1;
        codes_left -= (int)length_counts[code_length];
        if (codes_left < 0) return -1;
        if (length_counts[code_length]) longest_length = code_length;
    }
    if (codes_left > 0 && longest_length != 0 && !(allow_single && longest_length == 1 && length_counts[1] == 1))
        return -1;
    for (unsigned entry_index = 0; entry_index < main_size; entry_index++) table[entry_index] = FX_E_INVALID;

    offsets[1] = 0;
    for (unsigned code_length = 1; code_length <= 15; code_length++)
        offsets[code_length + 1] = offsets[code_length] + length_counts[code_length];
    for (unsigned symbol = 0; symbol < symbol_count; symbol++)
        if (lengths[symbol]) sorted_symbols[offsets[lengths[symbol]]++] = (uint16_t)symbol;
    unsigned total = offsets[16];

    /* Canonical codes, in sorted order. */
    unsigned next_subtable = main_size;
    unsigned sorted_index = 0;
    uint32_t codes[320];
    uint8_t code_lengths[320];
    {
        uint32_t next_code = 0;
        unsigned position = 0;
        for (unsigned code_length = 1; code_length <= 15; code_length++) {
            for (unsigned code_index = 0; code_index < length_counts[code_length]; code_index++) {
                codes[position] = next_code++;
                code_lengths[position] = (uint8_t)code_length;
                position++;
            }
            next_code <<= 1;
        }
    }

    while (sorted_index < total) {
        unsigned symbol = sorted_symbols[sorted_index];
        unsigned code_length = code_lengths[sorted_index];
        uint32_t entry_base = (uint32_t)values[symbol] << 16 | (uint32_t)extras[symbol] << 4 | kinds[symbol];
        if (code_length <= table_bits) {
            uint32_t reversed = fx_reverse_bits(codes[sorted_index], code_length);
            for (uint32_t entry_index = reversed; entry_index < main_size; entry_index += 1u << code_length)
                table[entry_index] = entry_base | code_length;
            sorted_index++;
            continue;
        }
        /* A group of long codes sharing their first table_bits bits. */
        uint32_t prefix = codes[sorted_index] >> (code_length - table_bits);
        unsigned group_end = sorted_index;
        unsigned longest_in_group = code_length;
        while (group_end < total && (codes[group_end] >> (code_lengths[group_end] - table_bits)) == prefix) {
            longest_in_group = code_lengths[group_end];
            group_end++;
        }
        unsigned subtable_bits = longest_in_group - table_bits;
        unsigned subtable_size = 1u << subtable_bits;
        if (next_subtable + subtable_size > capacity) return -1;
        for (unsigned entry_index = 0; entry_index < subtable_size; entry_index++)
            table[next_subtable + entry_index] = FX_E_INVALID;
        table[fx_reverse_bits(prefix, table_bits)] = (uint32_t)next_subtable << 16 | FX_E_SUB | subtable_bits;
        for (unsigned member = sorted_index; member < group_end; member++) {
            unsigned member_symbol = sorted_symbols[member];
            unsigned suffix_length = code_lengths[member] - table_bits;
            uint32_t suffix = codes[member] & ((1u << suffix_length) - 1);
            uint32_t reversed = fx_reverse_bits(suffix, suffix_length);
            uint32_t entry = (uint32_t)values[member_symbol] << 16 | (uint32_t)extras[member_symbol] << 4 |
                             kinds[member_symbol] | suffix_length;
            for (uint32_t entry_index = reversed; entry_index < subtable_size; entry_index += 1u << suffix_length)
                table[next_subtable + entry_index] = entry;
        }
        next_subtable += subtable_size;
        sorted_index = group_end;
    }
    return 0;
}

/* Where the code at an index is a literal and the bits after it hold all of
 * another literal's code, the entry becomes both: half the look-ups for a run
 * of literals. Downwards, so that the entry an index leads on to - at a
 * smaller index, the first code's bits shifted out - is still a single one
 * when it is read. */
static void fx_pair_literals(uint32_t *table, unsigned table_bits) {
    for (uint32_t index = 1u << table_bits; index-- > 0;) {
        uint32_t first = table[index];
        if ((first & (FX_E_LITERAL | FX_E_SUB | FX_E_INVALID)) != FX_E_LITERAL) continue;
        unsigned first_length = first & 15;
        uint32_t second = table[index >> first_length];
        if ((second & (FX_E_LITERAL | FX_E_SUB | FX_E_INVALID)) != FX_E_LITERAL) continue;
        unsigned second_length = second & 15;
        if (first_length + second_length > table_bits) continue;
        table[index] = (first & 0x00FF0000u) | (second & 0x00FF0000u) << 8 | FX_E_LITERAL | FX_E_PAIR |
                       (first_length + second_length);
    }
}

/* The meaning of each literal/length symbol and each distance symbol. */
static void fx_symbol_meanings(uint16_t *literal_values, uint8_t *literal_extras, uint32_t *literal_kinds,
                               uint16_t *distance_values, uint8_t *distance_extras, uint32_t *distance_kinds) {
    for (unsigned symbol = 0; symbol < 256; symbol++) {
        literal_values[symbol] = (uint16_t)symbol;
        literal_extras[symbol] = 0;
        literal_kinds[symbol] = FX_E_LITERAL;
    }
    literal_values[256] = 0;
    literal_extras[256] = 0;
    literal_kinds[256] = FX_E_END;
    for (unsigned symbol = 257; symbol < 288; symbol++) {
        if (symbol < 286) {
            literal_values[symbol] = fx_len_base[symbol - 257];
            literal_extras[symbol] = fx_len_extra[symbol - 257];
            literal_kinds[symbol] = FX_E_LENGTH;
        } else {
            literal_values[symbol] = 0;
            literal_extras[symbol] = 0;
            literal_kinds[symbol] = FX_E_INVALID;
        }
    }
    for (unsigned symbol = 0; symbol < 32; symbol++) {
        if (symbol < 30) {
            distance_values[symbol] = fx_dist_base[symbol];
            distance_extras[symbol] = fx_dist_extra[symbol];
            distance_kinds[symbol] = 0;
        } else {
            distance_values[symbol] = 0;
            distance_extras[symbol] = 0;
            distance_kinds[symbol] = FX_E_INVALID;
        }
    }
}

/* Look one code up: returns the final entry, having consumed its bits. */
static FX_ALWAYS_INLINE uint32_t fx_decode(fx_inflate *state, const uint32_t *table, unsigned table_bits) {
    uint32_t entry = table[state->bit_buffer & ((1u << table_bits) - 1)];
    if (FX_UNLIKELY(entry & FX_E_SUB)) {
        state->bit_buffer >>= table_bits;
        state->bit_count -= table_bits;
        entry = table[(entry >> 16) + (uint32_t)(state->bit_buffer & ((1u << (entry & 15)) - 1))];
    }
    unsigned code_length = entry & 15;
    state->bit_buffer >>= code_length;
    state->bit_count -= code_length;
    return entry;
}

static FX_ALWAYS_INLINE uint32_t fx_take(fx_inflate *state, unsigned bits_wanted) {
    uint32_t value = (uint32_t)(state->bit_buffer & ((1ull << bits_wanted) - 1));
    state->bit_buffer >>= bits_wanted;
    state->bit_count -= bits_wanted;
    return value;
}

static uint32_t fx_adler32(const uint8_t *data, size_t length) {
    uint32_t byte_sum = 1, running_sum = 0;
#if FX_SSE2
    /* 32 bytes a step: the plain sum by SAD, the weighted one (32 down to 1)
     * by multiply-add, and the earlier steps' sums kept to add 32 times over.
     * 173 steps keep every lane inside 32 bits. */
    const __m128i zero = _mm_setzero_si128();
    const __m128i weights_32_to_25 = _mm_setr_epi16(32, 31, 30, 29, 28, 27, 26, 25);
    const __m128i weights_24_to_17 = _mm_setr_epi16(24, 23, 22, 21, 20, 19, 18, 17);
    const __m128i weights_16_to_9 = _mm_setr_epi16(16, 15, 14, 13, 12, 11, 10, 9);
    const __m128i weights_8_to_1 = _mm_setr_epi16(8, 7, 6, 5, 4, 3, 2, 1);
    while (length >= 32) {
        size_t chunk = length < 173 * 32 ? length & ~(size_t)31 : 173 * 32;
        length -= chunk;
        uint64_t running_sum_wide = running_sum + (uint64_t)byte_sum * chunk;
        __m128i byte_sums = zero, weighted_sums = zero, earlier_byte_sums = zero;
        do {
            __m128i low_bytes = _mm_loadu_si128((const __m128i *)data);
            __m128i high_bytes = _mm_loadu_si128((const __m128i *)(data + 16));
            earlier_byte_sums = _mm_add_epi32(earlier_byte_sums, byte_sums);
            byte_sums = _mm_add_epi32(byte_sums, _mm_add_epi32(_mm_sad_epu8(low_bytes, zero),
                                                               _mm_sad_epu8(high_bytes, zero)));
            weighted_sums = _mm_add_epi32(weighted_sums,
                                          _mm_madd_epi16(_mm_unpacklo_epi8(low_bytes, zero), weights_32_to_25));
            weighted_sums = _mm_add_epi32(weighted_sums,
                                          _mm_madd_epi16(_mm_unpackhi_epi8(low_bytes, zero), weights_24_to_17));
            weighted_sums = _mm_add_epi32(weighted_sums,
                                          _mm_madd_epi16(_mm_unpacklo_epi8(high_bytes, zero), weights_16_to_9));
            weighted_sums = _mm_add_epi32(weighted_sums,
                                          _mm_madd_epi16(_mm_unpackhi_epi8(high_bytes, zero), weights_8_to_1));
            data += 32;
            chunk -= 32;
        } while (chunk);
        uint32_t byte_sum_lanes[4], weighted_sum_lanes[4], earlier_sum_lanes[4];
        _mm_storeu_si128((__m128i *)byte_sum_lanes, byte_sums);
        _mm_storeu_si128((__m128i *)weighted_sum_lanes, weighted_sums);
        _mm_storeu_si128((__m128i *)earlier_sum_lanes, earlier_byte_sums);
        uint64_t byte_total = (uint64_t)byte_sum_lanes[0] + byte_sum_lanes[1] + byte_sum_lanes[2] + byte_sum_lanes[3];
        uint64_t weighted_total =
            (uint64_t)weighted_sum_lanes[0] + weighted_sum_lanes[1] + weighted_sum_lanes[2] + weighted_sum_lanes[3];
        uint64_t earlier_total =
            (uint64_t)earlier_sum_lanes[0] + earlier_sum_lanes[1] + earlier_sum_lanes[2] + earlier_sum_lanes[3];
        running_sum = (uint32_t)((running_sum_wide + weighted_total + 32 * earlier_total) % 65521);
        byte_sum = (uint32_t)((byte_sum + byte_total) % 65521);
    }
#endif
    while (length > 0) {
        size_t chunk = length < 5552 ? length : 5552;
        length -= chunk;
        while (chunk >= 16) {
            for (int byte_index = 0; byte_index < 16; byte_index++) {
                byte_sum += data[byte_index];
                running_sum += byte_sum;
            }
            data += 16;
            chunk -= 16;
        }
        while (chunk--) {
            byte_sum += *data++;
            running_sum += byte_sum;
        }
        byte_sum %= 65521;
        running_sum %= 65521;
    }
    return running_sum << 16 | byte_sum;
}

/* Copy a match of `length` bytes from `distance` back. The output has at
 * least FX_SLACK bytes of room after its end for word copies - of up to
 * sixteen bytes - to run over. */
#define FX_SLACK 32

static FX_ALWAYS_INLINE void fx_copy_match(uint8_t *destination, size_t distance, size_t length) {
    const uint8_t *source = destination - distance;
#if FX_SSE2
    if (distance >= 16) {
        uint8_t *end = destination + length;
        do {
            _mm_storeu_si128((__m128i *)destination, _mm_loadu_si128((const __m128i *)source));
            destination += 16;
            source += 16;
        } while (destination < end);
        return;
    }
#endif
    if (distance >= 8) {
        uint8_t *end = destination + length;
        do {
            fx_store64(destination, fx_load64(source));
            destination += 8;
            source += 8;
        } while (destination < end);
    } else if (distance == 1) {
        uint64_t repeated_byte = (uint64_t)source[0] * 0x0101010101010101ull;
        uint8_t *end = destination + length;
        do {
            fx_store64(destination, repeated_byte);
            destination += 8;
        } while (destination < end);
    } else {
        /* A pattern shorter than a word: write it out byte by byte until a
         * whole number of periods is at least eight long, then copy words
         * from that far back, which is the same pattern. */
        size_t step = distance * ((8 + distance - 1) / distance);
        size_t first_bytes = length < step ? length : step;
        for (size_t byte_index = 0; byte_index < first_bytes; byte_index++)
            destination[byte_index] = source[byte_index];
        if (length > first_bytes) {
            uint8_t *copy_to = destination + first_bytes;
            uint8_t *end = destination + length;
            do {
                fx_store64(copy_to, fx_load64(copy_to - step));
                copy_to += 8;
            } while (copy_to < end);
        }
    }
}

/* Decompress a zlib stream of exactly `wanted` bytes into out: more or fewer
 * is a corrupt stream. out must have FX_SLACK bytes of room after wanted.
 * The Adler-32 at the end is checked when `verify` asks. Returns
 * FX_IMAGE_OK or FX_IMAGE_CORRUPT_IMAGE_DATA. */
static fx_image_status fx_zlib_inflate(fx_inflate *state, const uint8_t *input, size_t input_length, uint8_t *out,
                                       size_t wanted, int verify) {
    if (input_length < 2) return FX_IMAGE_CORRUPT_IMAGE_DATA;
    /* DEFLATE with a window of at most 32 KiB. The rest of the header - its
     * check bits and the preset-dictionary flag no PNG may set - is not
     * looked at, as Zig's reader, which this one replaces, did not. */
    unsigned method_byte = input[0];
    if ((method_byte & 15) != 8 || (method_byte >> 4) > 7) return FX_IMAGE_CORRUPT_IMAGE_DATA;

    state->bit_buffer = 0;
    state->bit_count = 0;
    state->input_start = input;
    state->bytes_past_end = 0;
    state->input = input + 2;
    state->input_end = input + input_length;

    uint16_t literal_values[288];
    uint8_t literal_extras[288];
    uint32_t literal_kinds[288];
    uint16_t distance_values[32];
    uint8_t distance_extras[32];
    uint32_t distance_kinds[32];
    fx_symbol_meanings(literal_values, literal_extras, literal_kinds, distance_values, distance_extras, distance_kinds);

    uint8_t *output_at = out;
    uint8_t *const output_end = out + wanted;
    const unsigned literal_bits = wanted < FX_LITLEN_SMALL_BELOW ? FX_LITLEN_BITS_SMALL : FX_LITLEN_BITS;
    int last_block;
    do {
        fx_refill(state);
        last_block = (int)fx_take(state, 1);
        unsigned block_type = fx_take(state, 2);
        if (block_type == 0) {
            /* Stored: to a byte boundary, then LEN and NLEN. */
            fx_take(state, state->bit_count & 7);
            const uint8_t *stored = fx_inflate_byte_at(state);
            state->bit_buffer = 0;
            state->bit_count = 0;
            if (!stored || (size_t)(state->input_end - stored) < 4) return FX_IMAGE_CORRUPT_IMAGE_DATA;
            unsigned stored_length = stored[0] | (unsigned)stored[1] << 8;
            unsigned stored_length_complement = stored[2] | (unsigned)stored[3] << 8;
            stored += 4;
            if ((stored_length ^ 0xFFFFu) != stored_length_complement) return FX_IMAGE_CORRUPT_IMAGE_DATA;
            if ((size_t)(state->input_end - stored) < stored_length) return FX_IMAGE_CORRUPT_IMAGE_DATA;
            if ((size_t)(output_end - output_at) < stored_length) return FX_IMAGE_CORRUPT_IMAGE_DATA;
            FX_MEMCPY(output_at, stored, stored_length);
            output_at += stored_length;
            state->input = stored + stored_length;
            state->bytes_past_end = 0;
            continue;
        }
        if (block_type == 3) return FX_IMAGE_CORRUPT_IMAGE_DATA;

        uint8_t lengths[288 + 32];
        unsigned literal_count, distance_count;
        if (block_type == 1) {
            literal_count = 288;
            distance_count = 32;
            for (unsigned symbol = 0; symbol < 144; symbol++) lengths[symbol] = 8;
            for (unsigned symbol = 144; symbol < 256; symbol++) lengths[symbol] = 9;
            for (unsigned symbol = 256; symbol < 280; symbol++) lengths[symbol] = 7;
            for (unsigned symbol = 280; symbol < 288; symbol++) lengths[symbol] = 8;
            for (unsigned symbol = 0; symbol < 32; symbol++) lengths[288 + symbol] = 5;
        } else {
            literal_count = fx_take(state, 5) + 257;
            distance_count = fx_take(state, 5) + 1;
            unsigned code_length_count = fx_take(state, 4) + 4;
            if (literal_count > 286 || distance_count > 30) return FX_IMAGE_CORRUPT_IMAGE_DATA;
            uint8_t code_length_lengths[19] = {0};
            for (unsigned order_index = 0; order_index < code_length_count; order_index++) {
                fx_refill(state);
                code_length_lengths[fx_clen_order[order_index]] = (uint8_t)fx_take(state, 3);
            }
            uint32_t code_length_table[128];
            uint16_t code_length_values[19];
            uint8_t code_length_extras[19];
            uint32_t code_length_kinds[19];
            for (unsigned symbol = 0; symbol < 19; symbol++) {
                code_length_values[symbol] = (uint16_t)symbol;
                code_length_extras[symbol] = 0;
                code_length_kinds[symbol] = FX_E_LITERAL;
            }
            if (fx_build_table(code_length_table, 128, 7, code_length_lengths, 19, code_length_values,
                               code_length_extras, code_length_kinds, 0) != 0)
                return FX_IMAGE_CORRUPT_IMAGE_DATA;
            unsigned position = 0;
            while (position < literal_count + distance_count) {
                fx_refill(state);
                uint32_t entry = code_length_table[state->bit_buffer & 127];
                if (entry & FX_E_INVALID) return FX_IMAGE_CORRUPT_IMAGE_DATA;
                fx_take(state, entry & 15);
                unsigned symbol = entry >> 16;
                if (symbol < 16) {
                    lengths[position++] = (uint8_t)symbol;
                } else {
                    unsigned repeat;
                    uint8_t value = 0;
                    if (symbol == 16) {
                        if (position == 0) return FX_IMAGE_CORRUPT_IMAGE_DATA;
                        value = lengths[position - 1];
                        repeat = 3 + fx_take(state, 2);
                    } else if (symbol == 17) {
                        repeat = 3 + fx_take(state, 3);
                    } else {
                        repeat = 11 + fx_take(state, 7);
                    }
                    if (position + repeat > literal_count + distance_count) return FX_IMAGE_CORRUPT_IMAGE_DATA;
                    while (repeat--) lengths[position++] = value;
                }
            }
            if (lengths[256] == 0) return FX_IMAGE_CORRUPT_IMAGE_DATA;
            /* The distance lengths follow the literal ones directly. */
            for (unsigned symbol = distance_count; symbol > 0; symbol--)
                lengths[288 + symbol - 1] = lengths[literal_count + symbol - 1];
            for (unsigned symbol = literal_count; symbol < 288; symbol++) lengths[symbol] = 0;
            for (unsigned symbol = distance_count; symbol < 32; symbol++) lengths[288 + symbol] = 0;
            literal_count = 288;
            distance_count = 32;
        }
        if (fx_build_table(state->literal_length_table, FX_LITLEN_ENOUGH, literal_bits, lengths, literal_count,
                           literal_values, literal_extras, literal_kinds, 1) != 0)
            return FX_IMAGE_CORRUPT_IMAGE_DATA;
        fx_pair_literals(state->literal_length_table, literal_bits);
        if (fx_build_table(state->distance_table, FX_DIST_ENOUGH, FX_DIST_BITS, lengths + 288, distance_count,
                           distance_values, distance_extras, distance_kinds, 1) != 0)
            return FX_IMAGE_CORRUPT_IMAGE_DATA;

        /* The symbols. First while the input has 32 bytes left and the output
         * room for the most one turn can write (two pairs of literals and a
         * 258-byte match), with no bounds to check but the distance. The bit
         * buffer, the input and the output are locals here, where the
         * compiler can keep them in registers: through the state, every byte
         * written could be one of them as far as it knows.
         *
         * Each turn starts with at least 56 bits. A literal, or a pair, is at
         * most FX_LITLEN_BITS of them when it is in the main table (a longer
         * code goes through a subtable), so three leave at least 23, enough
         * for the next look-up; a length and its extra bits, then a distance
         * and its extra bits, are at most 15 + 5 + 15 + 13 = 48. A literal's
         * entry has no extra bits, so its length is its low six bits, which
         * is how a shift by it is taken anyway: no masking on the way from one
         * look-up to the next. */
        int ended = 0;
        if (fx_in_left(state) >= 32 && (size_t)(output_end - output_at) >= 264) {
            uint64_t bits = state->bit_buffer;
            unsigned bit_count = state->bit_count;
            const uint8_t *in = state->input;
            const uint8_t *const in_fast_end = state->input_end - 32;
            uint8_t *op = output_at;
            uint8_t *const out_fast_end = output_end - 264;
            const uint32_t *const literal_table = state->literal_length_table;
            const uint32_t *const distance_table = state->distance_table;
            const uint32_t literal_mask = (1u << literal_bits) - 1;
#define FX_REFILL() (bits |= fx_load64le(in) << bit_count, in += (63 - bit_count) >> 3, bit_count |= 56)
#define FX_CONSUME(count) (bits >>= (count), bit_count -= (count))
            int corrupt = 0;
            while (in <= in_fast_end && op <= out_fast_end) {
                FX_REFILL();
                uint32_t entry = literal_table[bits & literal_mask];
                if (entry & FX_E_LITERAL) {
                    FX_CONSUME(entry & 63);
                    op[0] = (uint8_t)(entry >> 16);
                    op[1] = (uint8_t)(entry >> 24);
                    op += 1 + ((entry >> 12) & 1);
                    entry = literal_table[bits & literal_mask];
                    if (entry & FX_E_LITERAL) {
                        FX_CONSUME(entry & 63);
                        op[0] = (uint8_t)(entry >> 16);
                        op[1] = (uint8_t)(entry >> 24);
                        op += 1 + ((entry >> 12) & 1);
                        entry = literal_table[bits & literal_mask];
                        if (entry & FX_E_LITERAL) {
                            FX_CONSUME(entry & 63);
                            op[0] = (uint8_t)(entry >> 16);
                            op[1] = (uint8_t)(entry >> 24);
                            op += 1 + ((entry >> 12) & 1);
                            continue;
                        }
                    }
                    FX_REFILL();
                }
                if (FX_UNLIKELY(entry & FX_E_SUB)) {
                    FX_CONSUME(literal_bits);
                    entry = literal_table[(entry >> 16) + (uint32_t)(bits & ((1u << (entry & 15)) - 1))];
                    if (entry & FX_E_LITERAL) {
                        FX_CONSUME(entry & 15);
                        *op++ = (uint8_t)(entry >> 16);
                        continue;
                    }
                }
                if (FX_UNLIKELY(entry & (FX_E_END | FX_E_INVALID))) {
                    if (entry & FX_E_INVALID) {
                        corrupt = 1;
                        break;
                    }
                    FX_CONSUME(entry & 15);
                    ended = 1;
                    break;
                }
                /* A length, its extra bits after its code. */
                unsigned code_length = entry & 15, extra_bits = (entry >> 4) & 15;
                size_t length = (entry >> 16) + (size_t)((bits >> code_length) & ((1u << extra_bits) - 1));
                FX_CONSUME(code_length + extra_bits);
                uint32_t distance_entry = distance_table[bits & ((1u << FX_DIST_BITS) - 1)];
                if (FX_UNLIKELY(distance_entry & FX_E_SUB)) {
                    FX_CONSUME(FX_DIST_BITS);
                    distance_entry =
                        distance_table[(distance_entry >> 16) + (uint32_t)(bits & ((1u << (distance_entry & 15)) - 1))];
                }
                if (FX_UNLIKELY(distance_entry & FX_E_INVALID)) {
                    corrupt = 1;
                    break;
                }
                code_length = distance_entry & 15;
                extra_bits = (distance_entry >> 4) & 15;
                size_t distance = (distance_entry >> 16) + (size_t)((bits >> code_length) & ((1u << extra_bits) - 1));
                FX_CONSUME(code_length + extra_bits);
                if (FX_UNLIKELY(distance > (size_t)(op - out))) {
                    corrupt = 1;
                    break;
                }
                fx_copy_match(op, distance, length);
                op += length;
            }
#undef FX_REFILL
#undef FX_CONSUME
            if (corrupt) return FX_IMAGE_CORRUPT_IMAGE_DATA;
            state->bit_buffer = bits;
            state->bit_count = bit_count;
            state->input = in;
            output_at = op;
        }
        /* Then carefully, to the end of the block. */
        while (!ended) {
            fx_refill(state);
            uint32_t entry = fx_decode(state, state->literal_length_table, literal_bits);
            if (entry & FX_E_LITERAL) {
                if (FX_UNLIKELY(output_at >= output_end)) return FX_IMAGE_CORRUPT_IMAGE_DATA;
                *output_at++ = (uint8_t)(entry >> 16);
                if (entry & FX_E_PAIR) {
                    if (FX_UNLIKELY(output_at >= output_end)) return FX_IMAGE_CORRUPT_IMAGE_DATA;
                    *output_at++ = (uint8_t)(entry >> 24);
                }
                /* Another literal often follows; the buffer still has bits
                 * for one more code (56 - 15 - 15 >= 0). */
                entry = fx_decode(state, state->literal_length_table, literal_bits);
                if (entry & FX_E_LITERAL) {
                    if (FX_UNLIKELY(output_at >= output_end)) return FX_IMAGE_CORRUPT_IMAGE_DATA;
                    *output_at++ = (uint8_t)(entry >> 16);
                    if (entry & FX_E_PAIR) {
                        if (FX_UNLIKELY(output_at >= output_end)) return FX_IMAGE_CORRUPT_IMAGE_DATA;
                        *output_at++ = (uint8_t)(entry >> 24);
                    }
                    continue;
                }
                fx_refill(state);
            }
            if (FX_UNLIKELY(entry & (FX_E_END | FX_E_INVALID))) {
                if (entry & FX_E_INVALID) return FX_IMAGE_CORRUPT_IMAGE_DATA;
                break;
            }
            size_t length = (entry >> 16) + fx_take(state, (entry >> 4) & 15);
            uint32_t distance_entry = fx_decode(state, state->distance_table, FX_DIST_BITS);
            if (FX_UNLIKELY(distance_entry & FX_E_INVALID)) return FX_IMAGE_CORRUPT_IMAGE_DATA;
            fx_refill(state);
            size_t distance = (distance_entry >> 16) + fx_take(state, (distance_entry >> 4) & 15);
            if (FX_UNLIKELY(distance > (size_t)(output_at - out))) return FX_IMAGE_CORRUPT_IMAGE_DATA;
            if (FX_UNLIKELY(length > (size_t)(output_end - output_at))) return FX_IMAGE_CORRUPT_IMAGE_DATA;
            fx_copy_match(output_at, distance, length);
            output_at += length;
        }
        if (fx_inflate_overrun(state)) return FX_IMAGE_CORRUPT_IMAGE_DATA;
    } while (!last_block);

    if (output_at != output_end) return FX_IMAGE_CORRUPT_IMAGE_DATA;
    /* The Adler-32 of what came out, after the last block, byte aligned: it
     * must be there, and is checked when asked. */
    fx_take(state, state->bit_count & 7);
    const uint8_t *trailer = fx_inflate_byte_at(state);
    if (!trailer || (size_t)(state->input_end - trailer) < 4) return FX_IMAGE_CORRUPT_IMAGE_DATA;
    if (!verify) return FX_IMAGE_OK;
    uint32_t stated_checksum =
        (uint32_t)trailer[0] << 24 | (uint32_t)trailer[1] << 16 | (uint32_t)trailer[2] << 8 | trailer[3];
    if (stated_checksum != fx_adler32(out, wanted)) return FX_IMAGE_CORRUPT_IMAGE_DATA;
    return FX_IMAGE_OK;

}
