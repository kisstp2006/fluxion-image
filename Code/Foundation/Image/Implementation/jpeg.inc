/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* JPEG, read: Huffman coding, baseline, extended and progressive, eight bits
 * a sample, any sampling, restart markers, Adobe's CMYK and YCCK, Exif's
 * orientation. Arithmetic coding, lossless, hierarchical and twelve-bit
 * files are refused by name.
 *
 * Every scan's coefficients go into one store per component, whichever order
 * the file sends them in. Once the file is read, each block is dequantised
 * and turned back into samples by a float inverse DCT; then, a row of the
 * picture at a time, each component is brought up to the picture's size as
 * libjpeg does by default (a triangle filter where it was halved), turned
 * into RGBA and written where Exif's orientation puts it.
 *
 * The same file decodes to the same bytes on every machine: the float sums
 * are done in one order, never fused into multiply-adds, and rounded half
 * away from nought.
 *
 * The file is walked twice, by the same code: once by the plan, which reads
 * every segment but skips the coded data, and once by the decode. So the
 * scratch layout the plan sized is the one the decode finds, and every error
 * about the file's structure up to its first scan is the plan's; one after
 * it is the decode's, after that scan's coded data, as the file has them.
 *
 * Included into fluxion_image.c. */

#if defined(__clang__)
# pragma STDC FP_CONTRACT OFF
#elif defined(__GNUC__)
# pragma GCC optimize("fp-contract=off")
#endif

#if defined(__AVX__) && !defined(FX_IMAGE_NO_SIMD)
# include <immintrin.h>
#endif

#define FX_JPEG_MAX_COMPONENTS 4

/* Where each coefficient, sent in zigzag order, sits in its block - and
 * sixteen more, all the last, so a run past the end in a damaged file writes
 * somewhere harmless. */
static const uint8_t fx_jpeg_natural[80] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,
    6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31,
    39, 46, 53, 60, 61, 54, 47, 55, 62, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63};

/* ------------------------------------------------------------- the tables */

/* A canonical Huffman table: the first nine bits of every code looked up at
 * once, the longer ones found by length. */
typedef struct fx_huffman {
    int defined;
    uint16_t fast[512];    /* length << 8 | value, or 0 where the code is longer */
    int32_t max_code[17];  /* the largest code of each length, or -1 */
    int32_t offset[17];    /* where each length's values start, less its first code */
    uint8_t values[256];
    uint8_t counts[16];    /* how many codes of each length, 1 to 16 */
    /* An AC table's, in the scratch: for each fast_ac_bits-bit prefix, what
     * the code there says, when the code and the extra bits after it both
     * fit - the bits they use, the run of noughts before, and the
     * coefficient (FX_JPEG_AC_*); 0 where they do not. */
    int32_t *fast_ac;
    unsigned fast_ac_bits;
    int fast_ac_ready;
} fx_huffman;

/* The fast AC look-ups' width: eleven bits catch nearly every code with its
 * extra bits, but are 8 KiB a table to clear and fill and to touch for the
 * first time - more than a small picture's whole decode saves by them. */
#define FX_JPEG_AC_BITS 11
#define FX_JPEG_AC_BITS_SMALL 8
#define FX_JPEG_AC_SMALL_BELOW (256u * 256u)
/* An end of block, for this block alone; sixteen noughts, with nothing after. */
#define FX_JPEG_AC_END 0x1000
#define FX_JPEG_AC_SKIP 0x2000
/* The scratch's first bytes: the four AC tables' fast look-ups. */
#define FX_JPEG_TABLES_SIZE(bits) (4 * (sizeof(int32_t) << (bits)))

/* Build a table from the counts of each length and the values; with
 * `check_only` (a plan), only whether the codes fit. */
static fx_image_status fx_huffman_build(fx_huffman *table, const uint8_t *counts, const uint8_t *values, size_t total,
                                        int check_only) {
    table->defined = 1;
    table->fast_ac_ready = 0;
    if (!check_only) {
        for (unsigned length = 0; length < 16; length++) table->counts[length] = counts[length];
        FX_MEMSET(table->fast, 0, sizeof table->fast);
        FX_MEMSET(table->values, 0, sizeof table->values);
        FX_MEMCPY(table->values, values, total);
        table->max_code[0] = -1;
        table->offset[0] = 0;
    }
    uint32_t code = 0;
    unsigned value_index = 0;
    for (unsigned length = 1; length <= 16; length++) {
        unsigned code_count = counts[length - 1];
        /* A code that does not fit in its length is no table at all. */
        if (code_count && code + code_count - 1 >= (1u << length)) return FX_IMAGE_CORRUPT_IMAGE_DATA;
        if (!check_only) {
            table->offset[length] = (int32_t)value_index - (int32_t)code;
            if (length <= 9) {
                const unsigned shift = 9 - length;
                for (unsigned code_index = 0; code_index < code_count; code_index++) {
                    const uint16_t entry = (uint16_t)(length << 8 | table->values[value_index + code_index]);
                    for (uint32_t slot = (code + code_index) << shift; slot < (code + code_index + 1) << shift; slot++)
                        table->fast[slot] = entry;
                }
            }
            table->max_code[length] = code_count > 0 ? (int32_t)(code + code_count - 1) : -1;
        }
        code += code_count;
        value_index += code_count;
        code <<= 1;
    }
    return FX_IMAGE_OK;
}

/* The fast AC look-ups, made in `memory` the first time a scan needs them:
 * every code of up to `bits` bits, in canonical order, over every prefix
 * that starts with it. */
static void fx_huffman_fast_ac(fx_huffman *table, unsigned bits, int32_t *memory) {
    if (table->fast_ac_ready) return;
    table->fast_ac = memory;
    table->fast_ac_bits = bits;
    FX_MEMSET(table->fast_ac, 0, sizeof(int32_t) << bits);
    uint32_t code = 0;
    unsigned value_index = 0;
    for (unsigned length = 1; length <= bits; length++) {
        for (unsigned code_index = 0; code_index < table->counts[length - 1]; code_index++, code++, value_index++) {
            const unsigned symbol = table->values[value_index], run = symbol >> 4, size = symbol & 15;
            const uint32_t first = code << (bits - length), end = (code + 1) << (bits - length);
            for (uint32_t prefix = first; prefix < end; prefix++) {
                int32_t entry = 0;
                if (size == 0) {
                    /* An end of more blocks than this one reads more bits. */
                    if (run == 0) entry = FX_JPEG_AC_END | (int32_t)length;
                    else if (run == 15) entry = FX_JPEG_AC_SKIP | 15 << 8 | (int32_t)length;
                } else if (length + size <= bits) {
                    int32_t coefficient = (int32_t)((prefix >> (bits - length - size)) & ((1u << size) - 1));
                    if (coefficient < (1 << (size - 1))) coefficient = coefficient - (1 << size) + 1;
                    entry = (int32_t)((uint32_t)coefficient << 16) | (int32_t)(run << 8 | (length + size));
                }
                table->fast_ac[prefix] = entry;
            }
        }
        code <<= 1;
    }
    table->fast_ac_ready = 1;
}

/* ------------------------------------------------------------ the bits */

/* A scan's coded data, the stuffed nought after each 0xFF taken out. At a
 * marker it stops and hands out noughts, so a scan cut short ends rather than
 * reading the next segment as pictures. Bits are taken from the top. */
typedef struct fx_jbits {
    const uint8_t *bytes;
    size_t length;
    size_t position;  /* the next byte to take */
    uint64_t held;    /* the bits taken and not yet used: the low `held_count` */
    unsigned held_count;
    int stopped;      /* at the marker at marker_position */
    size_t marker_position;
} fx_jbits;

static FX_ALWAYS_INLINE uint64_t fx_load64be(const uint8_t *bytes) {
#if defined(__GNUC__) || defined(__clang__)
    if (fx_little_endian()) return __builtin_bswap64(fx_load64(bytes));
#endif
    uint64_t value = 0;
    for (int byte_index = 0; byte_index < 8; byte_index++) value = value << 8 | bytes[byte_index];
    return value;
}

static void fx_jbits_fill_slow(fx_jbits *reader) {
    while (reader->held_count <= 56) {
        unsigned byte = 0;
        if (!reader->stopped && reader->position < reader->length) {
            byte = reader->bytes[reader->position];
            if (byte == 0xFF) {
                size_t next = reader->position + 1;
                while (next < reader->length && reader->bytes[next] == 0xFF) next++;
                if (next < reader->length && reader->bytes[next] == 0x00) {
                    reader->position = next + 1;
                } else {
                    reader->stopped = 1;
                    reader->marker_position = reader->position;
                    byte = 0;
                }
            } else {
                reader->position++;
            }
        }
        reader->held = reader->held << 8 | byte;
        reader->held_count += 8;
    }
}

/* At least 57 bits held. A word at a time where the next eight bytes hold no
 * 0xFF, which is nearly always. */
static FX_ALWAYS_INLINE void fx_jbits_fill(fx_jbits *reader) {
    if (reader->held_count > 56) return;
    if (FX_LIKELY(!reader->stopped && reader->length - reader->position >= 8)) {
        uint64_t word = fx_load64be(reader->bytes + reader->position);
        uint64_t inverted = ~word;
        if (!((inverted - 0x0101010101010101ull) & ~inverted & 0x8080808080808080ull)) {
            unsigned byte_count = (64 - reader->held_count) >> 3;
            reader->held = byte_count == 8 ? word : (reader->held << (8 * byte_count)) | (word >> (64 - 8 * byte_count));
            reader->position += byte_count;
            reader->held_count += 8 * byte_count;
            return;
        }
    }
    fx_jbits_fill_slow(reader);
}

static FX_ALWAYS_INLINE uint32_t fx_jbits_peek(const fx_jbits *reader, unsigned bit_count) {
    return (uint32_t)((reader->held >> (reader->held_count - bit_count)) & ((1ull << bit_count) - 1));
}

static FX_ALWAYS_INLINE uint32_t fx_jbits_take(fx_jbits *reader, unsigned bit_count) {
    if (bit_count == 0) return 0;
    if (reader->held_count < bit_count) fx_jbits_fill(reader);
    uint32_t value = fx_jbits_peek(reader, bit_count);
    reader->held_count -= bit_count;
    return value;
}

/* bit_count bits as the signed number they stand for: those below half the
 * range are negative. */
static FX_ALWAYS_INLINE int32_t fx_jbits_signed(fx_jbits *reader, unsigned bit_count) {
    if (bit_count == 0) return 0;
    int32_t value = (int32_t)fx_jbits_take(reader, bit_count);
    int32_t half = (int32_t)1 << (bit_count - 1);
    return value < half ? value - ((int32_t)1 << bit_count) + 1 : value;
}

/* Past the restart marker that comes next: the bits held are padding. */
static void fx_jbits_restart(fx_jbits *reader) {
    size_t position = reader->stopped ? reader->marker_position : reader->position;
    while (position + 1 < reader->length) {
        if (reader->bytes[position] == 0xFF) {
            unsigned kind = reader->bytes[position + 1];
            if (kind >= 0xD0 && kind <= 0xD7) {
                position += 2;
                break;
            }
            /* Another marker: the restart is missing, and what follows is
             * not this scan's. */
            if (kind != 0x00 && kind != 0xFF) break;
        }
        position++;
    }
    reader->position = position < reader->length ? position : reader->length;
    reader->held = 0;
    reader->held_count = 0;
    reader->stopped = 0;
}

/* Where the segment after the scan starts. */
static size_t fx_jbits_next_marker(const fx_jbits *reader) {
    size_t position = reader->stopped ? reader->marker_position : reader->position;
    for (; position + 1 < reader->length; position++) {
        if (reader->bytes[position] != 0xFF) continue;
        unsigned kind = reader->bytes[position + 1];
        if (kind == 0x00 || kind == 0xFF || (kind >= 0xD0 && kind <= 0xD7)) continue;
        return position;
    }
    return reader->length;
}

/* One symbol, or -1 for a code the table does not have. */
static FX_ALWAYS_INLINE int fx_huffman_decode(const fx_huffman *table, fx_jbits *reader) {
    fx_jbits_fill(reader);
    unsigned fast_entry = table->fast[fx_jbits_peek(reader, 9)];
    if (FX_LIKELY(fast_entry != 0)) {
        reader->held_count -= fast_entry >> 8;
        return (int)(fast_entry & 0xFF);
    }
    uint32_t sixteen = fx_jbits_peek(reader, 16);
    for (unsigned length = 10; length <= 16; length++) {
        int32_t code = (int32_t)(sixteen >> (16 - length));
        if (code <= table->max_code[length]) {
            reader->held_count -= length;
            int32_t value_index = code + table->offset[length];
            if (value_index < 0 || value_index > 255) return -1;
            return table->values[value_index];
        }
    }
    return -1;
}

/* ------------------------------------------------------------ the blocks */

typedef struct fx_jcoded {
    fx_jbits reader;
    /* The band; the bit sent before (0 the first time); the bit now. */
    unsigned band_start, band_end, previous_bit, current_bit;
    uint32_t end_of_band_run; /* blocks still to come with nothing more in the band */
} fx_jcoded;

static FX_ALWAYS_INLINE int16_t fx_clamp_coefficient(int64_t value) {
    return (int16_t)(value < -32768 ? -32768 : value > 32767 ? 32767 : value);
}

static fx_image_status fx_jpeg_first_dc(fx_jcoded *coder, int16_t *coefficients, int32_t *dc_prediction,
                                        const fx_huffman *table) {
    int size = fx_huffman_decode(table, &coder->reader);
    if (size < 0 || size > 16) return FX_IMAGE_CORRUPT_IMAGE_DATA;
    *dc_prediction = (int32_t)((uint32_t)*dc_prediction + (uint32_t)fx_jbits_signed(&coder->reader, (unsigned)size));
    coefficients[0] = fx_clamp_coefficient((int64_t)*dc_prediction * ((int64_t)1 << coder->current_bit));
    return FX_IMAGE_OK;
}

static FX_ALWAYS_INLINE fx_image_status fx_jpeg_first_ac(fx_jcoded *coder, int16_t *coefficients, const fx_huffman *table) {
    if (coder->end_of_band_run > 0) {
        coder->end_of_band_run--;
        return FX_IMAGE_OK;
    }
    const unsigned current_bit = coder->current_bit, band_end = coder->band_end;
    const unsigned fast_bits = table->fast_ac_bits, fast_mask = (1u << fast_bits) - 1;
    /* The bits held, as locals the fast path keeps in registers; the reader
     * itself is brought up to date only to be refilled and for the slow
     * path. Refilled less often than before every symbol, it hands out the
     * same bits, but where it has read to - which a restart and the scan's
     * end look at - lags; so on the way out it is filled as it would have
     * been at the last symbol's start (`last_held`, the count there), which
     * leaves it exactly where filling before every symbol does. */
    uint64_t held = coder->reader.held;
    unsigned held_count = coder->reader.held_count, last_held = 64;
    for (unsigned zigzag = coder->band_start > 1 ? coder->band_start : 1; zigzag <= band_end; zigzag++) {
        if (FX_UNLIKELY(held_count < fast_bits)) {
            coder->reader.held = held;
            coder->reader.held_count = held_count;
            fx_jbits_fill(&coder->reader);
            held = coder->reader.held;
            held_count = coder->reader.held_count;
        }
        /* A code and its extra bits in one look, when they fit; an end of
         * block, or a run of sixteen noughts, likewise. */
        int32_t fast = table->fast_ac[(held >> (held_count - fast_bits)) & fast_mask];
        if (FX_LIKELY(fast != 0)) {
            last_held = held_count;
            held_count -= (unsigned)fast & 31;
            if (fast & FX_JPEG_AC_END) break;
            zigzag += ((unsigned)fast >> 8) & 15;
            if (!(fast & FX_JPEG_AC_SKIP))
                coefficients[fx_jpeg_natural[zigzag]] =
                    fx_clamp_coefficient((int64_t)(fast >> 16) * ((int64_t)1 << current_bit));
            continue;
        }
        coder->reader.held = held;
        coder->reader.held_count = held_count;
        int symbol = fx_huffman_decode(table, &coder->reader);
        if (FX_UNLIKELY(symbol < 0)) return FX_IMAGE_CORRUPT_IMAGE_DATA;
        unsigned run = (unsigned)symbol >> 4, size = (unsigned)symbol & 15;
        if (size != 0) {
            zigzag += run;
            coefficients[fx_jpeg_natural[zigzag]] =
                fx_clamp_coefficient((int64_t)fx_jbits_signed(&coder->reader, size) * ((int64_t)1 << current_bit));
        } else if (run == 15) {
            zigzag += 15;
        } else {
            /* End of band, for this block and as many more as it says. */
            uint32_t blocks = 1u << run;
            if (run > 0) blocks += fx_jbits_take(&coder->reader, run);
            coder->end_of_band_run = blocks - 1;
            return FX_IMAGE_OK;
        }
        held = coder->reader.held;
        held_count = coder->reader.held_count;
        last_held = 64; /* filled before that symbol already */
    }
    coder->reader.held = held;
    if (last_held <= 56) {
        coder->reader.held_count = last_held;
        fx_jbits_fill(&coder->reader);
        held_count = coder->reader.held_count - (last_held - held_count);
    }
    coder->reader.held_count = held_count;
    return FX_IMAGE_OK;
}

/* One correction bit: a one adds this pass's bit to the coefficient's size,
 * away from nought, unless it is there already. */
static FX_ALWAYS_INLINE void fx_jpeg_correct(fx_jcoded *coder, int16_t *coefficient, int bit_value) {
    if (fx_jbits_take(&coder->reader, 1) == 0) return;
    if ((*coefficient & bit_value) != 0) return;
    *coefficient = (int16_t)(*coefficient + (*coefficient >= 0 ? bit_value : -bit_value));
}

/* A lower bit of every coefficient in the band, as libjpeg's
 * decode_mcu_AC_refine. */
static fx_image_status fx_jpeg_refine_ac(fx_jcoded *coder, int16_t *coefficients, const fx_huffman *table) {
    const int bit_value = 1 << coder->current_bit;
    unsigned zigzag = coder->band_start;
    const unsigned band_end = coder->band_end;
    if (coder->end_of_band_run == 0) {
        for (; zigzag <= band_end; zigzag++) {
            int symbol = fx_huffman_decode(table, &coder->reader);
            if (symbol < 0) return FX_IMAGE_CORRUPT_IMAGE_DATA;
            int run = symbol >> 4;
            unsigned size = (unsigned)symbol & 15;
            int value = 0;
            if (size != 0) {
                /* A new coefficient is always one bit, and its sign. */
                value = fx_jbits_take(&coder->reader, 1) == 1 ? bit_value : -bit_value;
            } else if (run != 15) {
                coder->end_of_band_run = 1u << run;
                if (run > 0) coder->end_of_band_run += fx_jbits_take(&coder->reader, (unsigned)run);
                break;
            }
            /* Past the coefficients already sent, correcting each, and run of
             * those still nought, to the one that is new. */
            for (; zigzag <= band_end; zigzag++) {
                int16_t *coefficient = &coefficients[fx_jpeg_natural[zigzag]];
                if (*coefficient != 0) {
                    fx_jpeg_correct(coder, coefficient, bit_value);
                } else {
                    if (run == 0) break;
                    run--;
                }
            }
            if (value != 0 && zigzag <= 63) coefficients[fx_jpeg_natural[zigzag]] = (int16_t)value;
        }
    }
    if (coder->end_of_band_run > 0) {
        /* The rest of the band has nothing new: only corrections. */
        for (; zigzag <= band_end; zigzag++) {
            int16_t *coefficient = &coefficients[fx_jpeg_natural[zigzag]];
            if (*coefficient != 0) fx_jpeg_correct(coder, coefficient, bit_value);
        }
        coder->end_of_band_run--;
    }
    return FX_IMAGE_OK;
}

static FX_ALWAYS_INLINE fx_image_status fx_jpeg_block(fx_jcoded *coder, int16_t *coefficients, int32_t *dc_prediction,
                                               const fx_huffman *dc_table, const fx_huffman *ac_table) {
    if (coder->band_start == 0) {
        if (coder->previous_bit == 0) {
            fx_image_status status = fx_jpeg_first_dc(coder, coefficients, dc_prediction, dc_table);
            if (status != FX_IMAGE_OK) return status;
        } else if (fx_jbits_take(&coder->reader, 1) == 1) {
            coefficients[0] = (int16_t)(coefficients[0] | (1 << coder->current_bit));
        }
        if (coder->band_end == 0) return FX_IMAGE_OK;
    }
    if (coder->previous_bit == 0) return fx_jpeg_first_ac(coder, coefficients, ac_table);
    return fx_jpeg_refine_ac(coder, coefficients, ac_table);
}

/* ------------------------------------------------------------ the file */

typedef struct fx_jpeg_component {
    uint8_t identifier, horizontal_sampling, vertical_sampling, quantisation_slot;
    int has_quantisation;
    uint16_t quantisation[64]; /* the table as it stood when its first scan began */
    uint32_t blocks_across, blocks_down; /* as many as whole MCUs cover */
    uint32_t used_across, used_down;     /* those that hold the picture */
    uint32_t width, height;              /* its samples, before upsampling */
    int32_t dc_prediction;
    int scanned;                                  /* a scan has filled its coefficients */
    uint64_t coefficients_offset, samples_offset; /* in the scratch */
    int16_t *coefficients;
    uint8_t *samples;
    size_t stride;
} fx_jpeg_component;

typedef struct fx_jpeg {
    const uint8_t *bytes;
    size_t length;
    uint64_t max_pixels;
    uint8_t *scratch; /* NULL while planning */
    unsigned ac_bits; /* the fast AC look-ups' width, from the picture's size */

    uint16_t quantisation[4][64];
    int has_quantisation[4];
    fx_huffman dc_tables[4], ac_tables[4];
    uint32_t restart_interval;

    int framed, progressive;
    uint32_t width, height;
    fx_jpeg_component components[FX_JPEG_MAX_COMPONENTS];
    unsigned component_count;
    unsigned max_horizontal_sampling, max_vertical_sampling;
    uint32_t mcus_across, mcus_down;
    size_t scan_count;
    uint64_t rows_offset, sums_offset, scratch_size;

    int jfif;
    int adobe_transform; /* the transform byte of an Adobe marker, or -1 */
    unsigned orientation;
} fx_jpeg;

static FX_ALWAYS_INLINE uint32_t fx_div_ceil(uint32_t numerator, uint32_t denominator) {
    return (uint32_t)(((uint64_t)numerator + denominator - 1) / denominator);
}
static FX_ALWAYS_INLINE uint64_t fx_align16(uint64_t size) { return (size + 15) & ~(uint64_t)15; }

static fx_image_status fx_jpeg_frame(fx_jpeg *decoder, const uint8_t *body, size_t body_length, int progressive) {
    if (decoder->framed) return FX_IMAGE_BAD_HEADER;
    if (body_length < 6) return FX_IMAGE_CORRUPT_IMAGE_DATA;
    if (body[0] != 8) return FX_IMAGE_UNSUPPORTED_PRECISION;
    uint32_t height = fx_be16(body + 1), width = fx_be16(body + 3);
    unsigned component_count = body[5];
    if (width == 0 || height == 0) return FX_IMAGE_BAD_HEADER;
    if (component_count != 1 && component_count != 3 && component_count != 4) return FX_IMAGE_UNSUPPORTED_COLOUR;
    if (body_length < 6 + (size_t)component_count * 3) return FX_IMAGE_CORRUPT_IMAGE_DATA;
    if ((uint64_t)width * height > decoder->max_pixels) return FX_IMAGE_IMAGE_TOO_LARGE;

    decoder->width = width;
    decoder->height = height;
    decoder->progressive = progressive;
    for (unsigned index = 0; index < component_count; index++) {
        const uint8_t *specification = body + 6 + index * 3;
        unsigned horizontal = specification[1] >> 4, vertical = specification[1] & 15;
        if (horizontal < 1 || horizontal > 4 || vertical < 1 || vertical > 4 || specification[2] > 3)
            return FX_IMAGE_BAD_HEADER;
        fx_jpeg_component *component = &decoder->components[index];
        FX_MEMSET(component, 0, sizeof *component);
        component->identifier = specification[0];
        component->horizontal_sampling = (uint8_t)horizontal;
        component->vertical_sampling = (uint8_t)vertical;
        component->quantisation_slot = specification[2];
        if (horizontal > decoder->max_horizontal_sampling) decoder->max_horizontal_sampling = horizontal;
        if (vertical > decoder->max_vertical_sampling) decoder->max_vertical_sampling = vertical;
    }
    decoder->mcus_across = fx_div_ceil(width, 8 * decoder->max_horizontal_sampling);
    decoder->mcus_down = fx_div_ceil(height, 8 * decoder->max_vertical_sampling);

    /* The scratch: the AC tables' fast look-ups, every component's
     * coefficients, then its samples, then a row of each component at the
     * picture's width and one of RGBA. */
    decoder->ac_bits = (uint64_t)width * height < FX_JPEG_AC_SMALL_BELOW ? FX_JPEG_AC_BITS_SMALL : FX_JPEG_AC_BITS;
    uint64_t offset = FX_JPEG_TABLES_SIZE(decoder->ac_bits);
    for (unsigned index = 0; index < component_count; index++) {
        fx_jpeg_component *component = &decoder->components[index];
        component->width = fx_div_ceil(width * component->horizontal_sampling, decoder->max_horizontal_sampling);
        component->height = fx_div_ceil(height * component->vertical_sampling, decoder->max_vertical_sampling);
        component->blocks_across = decoder->mcus_across * component->horizontal_sampling;
        component->blocks_down = decoder->mcus_down * component->vertical_sampling;
        component->used_across = fx_div_ceil(component->width, 8);
        component->used_down = fx_div_ceil(component->height, 8);
        component->stride = (size_t)component->blocks_across * 8;
        component->coefficients_offset = offset;
        offset += fx_align16((uint64_t)component->blocks_across * component->blocks_down * 64 * sizeof(int16_t));
    }
    for (unsigned index = 0; index < component_count; index++) {
        fx_jpeg_component *component = &decoder->components[index];
        component->samples_offset = offset;
        offset += fx_align16((uint64_t)component->blocks_across * 8 * component->blocks_down * 8);
    }
    decoder->rows_offset = offset;
    offset += fx_align16((uint64_t)component_count * width) + fx_align16((uint64_t)width * 4);
    decoder->sums_offset = offset;
    offset += ((uint64_t)width + 32) * sizeof(uint16_t);
    if (offset > (uint64_t)SIZE_MAX) return FX_IMAGE_IMAGE_TOO_LARGE;
    decoder->scratch_size = offset;

    if (decoder->scratch) {
        for (unsigned index = 0; index < component_count; index++) {
            fx_jpeg_component *component = &decoder->components[index];
            component->coefficients = (int16_t *)(decoder->scratch + component->coefficients_offset);
            component->samples = decoder->scratch + component->samples_offset;
            /* A progressive file's blocks are added to scan by scan, so they
             * start at nought; a sequential file's are each zeroed as its
             * one scan reaches it, while it is in the cache anyway. */
            if (progressive)
                FX_MEMSET(component->coefficients, 0,
                          (size_t)component->blocks_across * component->blocks_down * 64 * sizeof(int16_t));
        }
    }
    decoder->component_count = component_count;
    decoder->framed = 1;
    return FX_IMAGE_OK;
}

static fx_image_status fx_jpeg_huffman_tables(fx_jpeg *decoder, const uint8_t *body, size_t body_length) {
    size_t offset = 0;
    while (offset < body_length) {
        if (body_length - offset < 17) return FX_IMAGE_CORRUPT_IMAGE_DATA;
        unsigned table_class = body[offset] >> 4, slot = body[offset] & 15;
        if (table_class > 1 || slot > 3) return FX_IMAGE_CORRUPT_IMAGE_DATA;
        const uint8_t *counts = body + offset + 1;
        size_t total = 0;
        for (int length_index = 0; length_index < 16; length_index++) total += counts[length_index];
        if (total > 256 || body_length - offset - 17 < total) return FX_IMAGE_CORRUPT_IMAGE_DATA;
        fx_huffman *table = table_class == 0 ? &decoder->dc_tables[slot] : &decoder->ac_tables[slot];
        fx_image_status status = fx_huffman_build(table, counts, body + offset + 17, total, decoder->scratch == NULL);
        if (status != FX_IMAGE_OK) return status;
        offset += 17 + total;
    }
    return FX_IMAGE_OK;
}

static fx_image_status fx_jpeg_quant_tables(fx_jpeg *decoder, const uint8_t *body, size_t body_length) {
    size_t offset = 0;
    while (offset < body_length) {
        unsigned wide = body[offset] >> 4, slot = body[offset] & 15;
        if (wide > 1 || slot > 3) return FX_IMAGE_CORRUPT_IMAGE_DATA;
        size_t size = wide ? 128 : 64;
        if (body_length - offset - 1 < size) return FX_IMAGE_CORRUPT_IMAGE_DATA;
        for (unsigned zigzag = 0; zigzag < 64; zigzag++)
            decoder->quantisation[slot][fx_jpeg_natural[zigzag]] =
                wide ? fx_be16(body + offset + 1 + zigzag * 2) : body[offset + 1 + zigzag];
        decoder->has_quantisation[slot] = 1;
        offset += 1 + size;
    }
    return FX_IMAGE_OK;
}

/* Every restart_interval MCUs the coder starts afresh after a restart
 * marker: the bits left over are padding, and the DC values are sent against
 * nought again. */
static FX_ALWAYS_INLINE void fx_jpeg_restart_if_due(const fx_jpeg *decoder, fx_jcoded *coder, fx_jpeg_component **in_scan,
                                             unsigned component_count, uint32_t *mcus_left) {
    if (decoder->restart_interval == 0) return;
    if (*mcus_left == 0) {
        fx_jbits_restart(&coder->reader);
        coder->end_of_band_run = 0;
        for (unsigned index = 0; index < component_count; index++) in_scan[index]->dc_prediction = 0;
        *mcus_left = decoder->restart_interval;
    }
    (*mcus_left)--;
}

/* A scan's header, then its coded data from `data_offset`; *next_segment is
 * where the segment after it starts. */
static fx_image_status fx_jpeg_scan(fx_jpeg *decoder, const uint8_t *body, size_t body_length, size_t data_offset,
                                    size_t *next_segment) {
    if (!decoder->framed) return FX_IMAGE_MISSING_IMAGE_DATA;
    if (body_length < 1) return FX_IMAGE_CORRUPT_IMAGE_DATA;
    unsigned component_count = body[0];
    if (component_count < 1 || component_count > decoder->component_count ||
        body_length < 1 + (size_t)component_count * 2 + 3)
        return FX_IMAGE_CORRUPT_IMAGE_DATA;
    fx_jpeg_component *in_scan[FX_JPEG_MAX_COMPONENTS];
    unsigned dc_slots[FX_JPEG_MAX_COMPONENTS], ac_slots[FX_JPEG_MAX_COMPONENTS];
    for (unsigned index = 0; index < component_count; index++) {
        unsigned identifier = body[1 + index * 2], tables = body[2 + index * 2];
        fx_jpeg_component *component = NULL;
        for (unsigned candidate = 0; candidate < decoder->component_count; candidate++)
            if (decoder->components[candidate].identifier == identifier) {
                component = &decoder->components[candidate];
                break;
            }
        if (!component) return FX_IMAGE_CORRUPT_IMAGE_DATA;
        in_scan[index] = component;
        dc_slots[index] = tables >> 4;
        ac_slots[index] = tables & 15;
        if (dc_slots[index] > 3 || ac_slots[index] > 3) return FX_IMAGE_CORRUPT_IMAGE_DATA;
        if (!component->has_quantisation) {
            if (!decoder->has_quantisation[component->quantisation_slot]) return FX_IMAGE_MISSING_TABLE;
            FX_MEMCPY(component->quantisation, decoder->quantisation[component->quantisation_slot],
                      sizeof component->quantisation);
            component->has_quantisation = 1;
        }
    }
    const uint8_t *tail = body + 1 + (size_t)component_count * 2;
    fx_jcoded coder;
    coder.band_start = tail[0];
    coder.band_end = tail[1];
    coder.previous_bit = tail[2] >> 4;
    coder.current_bit = tail[2] & 15;
    coder.end_of_band_run = 0;
    if (!decoder->progressive) {
        coder.band_start = 0;
        coder.band_end = 63;
        coder.previous_bit = 0;
        coder.current_bit = 0;
    } else {
        if (coder.band_end > 63 || coder.band_start > coder.band_end || coder.current_bit > 13)
            return FX_IMAGE_CORRUPT_IMAGE_DATA;
        /* The DC coefficient goes alone; the others a component at a time. */
        if ((coder.band_start == 0) != (coder.band_end == 0)) return FX_IMAGE_CORRUPT_IMAGE_DATA;
        if (coder.band_start > 0 && component_count != 1) return FX_IMAGE_CORRUPT_IMAGE_DATA;
    }
    const fx_huffman *dc_tables[FX_JPEG_MAX_COMPONENTS], *ac_tables[FX_JPEG_MAX_COMPONENTS];
    for (unsigned index = 0; index < component_count; index++) {
        dc_tables[index] = &decoder->dc_tables[dc_slots[index]];
        ac_tables[index] = &decoder->ac_tables[ac_slots[index]];
        if (coder.band_start == 0 && coder.previous_bit == 0 && !dc_tables[index]->defined)
            return FX_IMAGE_MISSING_TABLE;
        if (coder.band_end > 0 && !ac_tables[index]->defined) return FX_IMAGE_MISSING_TABLE;
    }

    coder.reader.bytes = decoder->bytes;
    coder.reader.length = decoder->length;
    coder.reader.position = data_offset;
    coder.reader.held = 0;
    coder.reader.held_count = 0;
    coder.reader.stopped = 0;
    coder.reader.marker_position = 0;

    if (decoder->scratch) {
        if (coder.band_end > 0 && coder.previous_bit == 0)
            for (unsigned index = 0; index < component_count; index++)
                fx_huffman_fast_ac(&decoder->ac_tables[ac_slots[index]], decoder->ac_bits,
                                   (int32_t *)(decoder->scratch + (size_t)ac_slots[index] * (sizeof(int32_t) << decoder->ac_bits)));
        int fresh[FX_JPEG_MAX_COMPONENTS];
        for (unsigned index = 0; index < component_count; index++) {
            in_scan[index]->dc_prediction = 0;
            fresh[index] = !decoder->progressive && !in_scan[index]->scanned;
            in_scan[index]->scanned = 1;
        }
        uint32_t mcus_left = decoder->restart_interval;
        if (component_count == 1) {
            /* One component: its blocks in order, each its own MCU. */
            fx_jpeg_component *component = in_scan[0];
            for (uint32_t block_row = 0; block_row < component->used_down; block_row++) {
                int16_t *row = component->coefficients + (size_t)block_row * component->blocks_across * 64;
                for (uint32_t block_column = 0; block_column < component->used_across; block_column++) {
                    fx_jpeg_restart_if_due(decoder, &coder, in_scan, component_count, &mcus_left);
                    if (fresh[0]) FX_MEMSET(row + (size_t)block_column * 64, 0, 64 * sizeof(int16_t));
                    fx_image_status status = fx_jpeg_block(&coder, row + (size_t)block_column * 64,
                                                           &component->dc_prediction, dc_tables[0], ac_tables[0]);
                    if (status != FX_IMAGE_OK) return status;
                }
            }
        } else {
            for (uint32_t mcu_row = 0; mcu_row < decoder->mcus_down; mcu_row++) {
                for (uint32_t mcu_column = 0; mcu_column < decoder->mcus_across; mcu_column++) {
                    fx_jpeg_restart_if_due(decoder, &coder, in_scan, component_count, &mcus_left);
                    for (unsigned index = 0; index < component_count; index++) {
                        fx_jpeg_component *component = in_scan[index];
                        for (unsigned row_in_mcu = 0; row_in_mcu < component->vertical_sampling; row_in_mcu++) {
                            for (unsigned column_in_mcu = 0; column_in_mcu < component->horizontal_sampling;
                                 column_in_mcu++) {
                                size_t block_column = (size_t)mcu_column * component->horizontal_sampling + column_in_mcu,
                                       block_row = (size_t)mcu_row * component->vertical_sampling + row_in_mcu;
                                int16_t *block = component->coefficients +
                                                 (block_row * component->blocks_across + block_column) * 64;
                                if (fresh[index]) FX_MEMSET(block, 0, 64 * sizeof(int16_t));
                                fx_image_status status = fx_jpeg_block(&coder, block, &component->dc_prediction,
                                                                       dc_tables[index], ac_tables[index]);
                                if (status != FX_IMAGE_OK) return status;
                            }
                        }
                    }
                }
            }
        }
    }
    decoder->scan_count++;
    *next_segment = fx_jbits_next_marker(&coder.reader);
    return FX_IMAGE_OK;
}

static FX_ALWAYS_INLINE uint32_t fx_exif_u32(const uint8_t *bytes, int little_endian) {
    return little_endian ? (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 |
                               (uint32_t)bytes[3] << 24
                         : fx_be32(bytes);
}
static FX_ALWAYS_INLINE unsigned fx_exif_u16(const uint8_t *bytes, int little_endian) {
    return little_endian ? (unsigned)(bytes[0] | bytes[1] << 8) : fx_be16(bytes);
}

/* The orientation tag of an Exif segment's TIFF block, 1 to 8, or 0 if it has
 * none that makes sense. */
static unsigned fx_exif_orientation(const uint8_t *tiff, size_t tiff_length) {
    if (tiff_length < 8) return 0;
    int little_endian;
    if (tiff[0] == 'I' && tiff[1] == 'I')
        little_endian = 1;
    else if (tiff[0] == 'M' && tiff[1] == 'M')
        little_endian = 0;
    else
        return 0;
    uint32_t first = fx_exif_u32(tiff + 4, little_endian);
    if (first > tiff_length || tiff_length - first < 2) return 0;
    unsigned entries = fx_exif_u16(tiff + first, little_endian);
    for (unsigned index = 0; index < entries; index++) {
        size_t offset = (size_t)first + 2 + (size_t)index * 12;
        if (offset + 12 > tiff_length) return 0;
        const uint8_t *entry = tiff + offset;
        if (fx_exif_u16(entry, little_endian) != 0x0112) continue;
        /* A SHORT, whose value sits in the first two bytes of the four. */
        if (fx_exif_u16(entry + 2, little_endian) != 3) return 0;
        unsigned value = fx_exif_u16(entry + 8, little_endian);
        return value >= 1 && value <= 8 ? value : 0;
    }
    return 0;
}

static int fx_jpeg_body_starts(const uint8_t *body, size_t body_length, const char *prefix, size_t prefix_length) {
    if (body_length < prefix_length) return 0;
    for (size_t index = 0; index < prefix_length; index++)
        if (body[index] != (uint8_t)prefix[index]) return 0;
    return 1;
}

/* Every segment in turn, the scans' coded data with them, to the end of the
 * picture - or of the file, where one is cut short after a scan. */
static fx_image_status fx_jpeg_walk(fx_jpeg *decoder) {
    const uint8_t *bytes = decoder->bytes;
    const size_t length = decoder->length;
    size_t position = 2;
    for (;;) {
        /* Anything between segments is walked past, as libjpeg does. */
        while (position < length && bytes[position] != 0xFF) position++;
        while (position < length && bytes[position] == 0xFF) position++;
        if (position >= length) return decoder->scan_count ? FX_IMAGE_OK : FX_IMAGE_TRUNCATED;
        unsigned marker = bytes[position++];
        if (marker == 0xD9) return FX_IMAGE_OK;
        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;
        if (length - position < 2) return decoder->scan_count ? FX_IMAGE_OK : FX_IMAGE_TRUNCATED;
        size_t segment_length = fx_be16(bytes + position);
        if (segment_length < 2) return FX_IMAGE_CORRUPT_IMAGE_DATA;
        if (length - position < segment_length) return decoder->scan_count ? FX_IMAGE_OK : FX_IMAGE_TRUNCATED;
        const uint8_t *body = bytes + position + 2;
        const size_t body_length = segment_length - 2;
        position += segment_length;
        fx_image_status status = FX_IMAGE_OK;
        switch (marker) {
        case 0xC0:
        case 0xC1:
        case 0xC2: status = fx_jpeg_frame(decoder, body, body_length, marker == 0xC2); break;
        case 0xC3:
        case 0xC5:
        case 0xC6:
        case 0xC7:
        case 0xC9:
        case 0xCA:
        case 0xCB:
        case 0xCD:
        case 0xCE:
        case 0xCF: return FX_IMAGE_UNSUPPORTED_CODING;
        case 0xC4: status = fx_jpeg_huffman_tables(decoder, body, body_length); break;
        case 0xDB: status = fx_jpeg_quant_tables(decoder, body, body_length); break;
        case 0xDD:
            if (body_length < 2) return FX_IMAGE_CORRUPT_IMAGE_DATA;
            decoder->restart_interval = fx_be16(body);
            break;
        case 0xDA: status = fx_jpeg_scan(decoder, body, body_length, position, &position); break;
        case 0xE0:
            if (fx_jpeg_body_starts(body, body_length, "JFIF\0", 5)) decoder->jfif = 1;
            break;
        case 0xE1:
            if (fx_jpeg_body_starts(body, body_length, "Exif\0\0", 6)) {
                unsigned orientation = fx_exif_orientation(body + 6, body_length - 6);
                decoder->orientation = orientation ? orientation : 1;
            }
            break;
        case 0xEE:
            if (body_length >= 12 && fx_jpeg_body_starts(body, body_length, "Adobe", 5))
                decoder->adobe_transform = body[11];
            break;
        default: break;
        }
        if (status != FX_IMAGE_OK) return status;
    }
}

static fx_image_status fx_jpeg_read(fx_jpeg *decoder, const uint8_t *bytes, size_t length, uint64_t max_pixels,
                                    uint8_t *scratch) {
    /* Not the whole of it: the tables are 40 KiB, and only what says which
     * are there needs to start at nought. */
    FX_MEMSET(decoder->has_quantisation, 0, sizeof decoder->has_quantisation);
    for (int slot = 0; slot < 4; slot++) {
        decoder->dc_tables[slot].defined = decoder->ac_tables[slot].defined = 0;
        decoder->dc_tables[slot].fast_ac = decoder->ac_tables[slot].fast_ac = NULL;
    }
    decoder->restart_interval = 0;
    decoder->framed = decoder->progressive = 0;
    decoder->width = decoder->height = 0;
    decoder->component_count = 0;
    decoder->mcus_across = decoder->mcus_down = 0;
    decoder->scan_count = 0;
    decoder->rows_offset = decoder->sums_offset = decoder->scratch_size = 0;
    decoder->jfif = 0;
    decoder->bytes = bytes;
    decoder->length = length;
    decoder->max_pixels = max_pixels;
    decoder->scratch = scratch;
    decoder->max_horizontal_sampling = 1;
    decoder->max_vertical_sampling = 1;
    decoder->adobe_transform = -1;
    decoder->orientation = 1;
    fx_image_status status = fx_jpeg_walk(decoder);
    /* A fault in the file after a scan is left to the decode, which reads
     * that scan's coded data first: a fault in it comes first, as it does in
     * the file. */
    if (status != FX_IMAGE_OK && !(scratch == NULL && decoder->scan_count > 0)) return status;
    if (!decoder->framed || decoder->scan_count == 0) return FX_IMAGE_MISSING_IMAGE_DATA;
    /* A sequential file's component no scan reached: all nought, grey. */
    if (scratch && !decoder->progressive)
        for (unsigned index = 0; index < decoder->component_count; index++) {
            fx_jpeg_component *component = &decoder->components[index];
            if (!component->scanned)
                FX_MEMSET(component->coefficients, 0,
                          (size_t)component->blocks_across * component->blocks_down * 64 * sizeof(int16_t));
        }
    return FX_IMAGE_OK;
}

FX_IMAGE_API fx_image_status fx_image_jpeg_plan(const void *bytes, size_t length, const fx_image_decode_options *options,
                                                fx_image_plan *plan) {
    if (!plan || (!bytes && length)) return FX_IMAGE_INVALID_ARGUMENT;
    FX_MEMSET(plan, 0, sizeof *plan);
    if (!fx_starts_with((const uint8_t *)bytes, length, fx_jpeg_signature, 3)) return FX_IMAGE_NOT_A_JPEG;
    fx_image_decode_options settings = fx_options_or_default(options);
    fx_jpeg decoder;
    fx_image_status status = fx_jpeg_read(&decoder, (const uint8_t *)bytes, length, settings.max_pixels, NULL);
    if (status != FX_IMAGE_OK) return status;
    const int swapped = decoder.orientation >= 5;
    plan->width = swapped ? decoder.height : decoder.width;
    plan->height = swapped ? decoder.width : decoder.height;
    plan->kind = FX_IMAGE_KIND_JPEG;
    plan->pixels_size = (uint64_t)decoder.width * decoder.height * 4;
    plan->scratch_size = fx_scratch_padded(decoder.scratch_size);
    plan->internal[0] = FX_PLAN_MAGIC;
    plan->internal[1] = length;
    plan->internal[2] = decoder.scratch_size;
    return FX_IMAGE_OK;
}

/* ------------------------------------------------------- back to samples */

static const uint32_t fx_idct_cosine_bits[8][8] = {
    {0x3eb504f3u, 0x3eb504f3u, 0x3eb504f3u, 0x3eb504f3u, 0x3eb504f3u, 0x3eb504f3u, 0x3eb504f3u, 0x3eb504f3u},
    {0x3efb14beu, 0x3ed4db31u, 0x3e8e39dau, 0x3dc7c5c2u, 0xbdc7c5c2u, 0xbe8e39dau, 0xbed4db31u, 0xbefb14beu},
    {0x3eec835eu, 0x3e43ef15u, 0xbe43ef15u, 0xbeec835eu, 0xbeec835eu, 0xbe43ef15u, 0x3e43ef15u, 0x3eec835eu},
    {0x3ed4db31u, 0xbdc7c5c2u, 0xbefb14beu, 0xbe8e39dau, 0x3e8e39dau, 0x3efb14beu, 0x3dc7c5c2u, 0xbed4db31u},
    {0x3eb504f3u, 0xbeb504f3u, 0xbeb504f3u, 0x3eb504f3u, 0x3eb504f3u, 0xbeb504f3u, 0xbeb504f3u, 0x3eb504f3u},
    {0x3e8e39dau, 0xbefb14beu, 0x3dc7c5c2u, 0x3ed4db31u, 0xbed4db31u, 0xbdc7c5c2u, 0x3efb14beu, 0xbe8e39dau},
    {0x3e43ef15u, 0xbeec835eu, 0x3eec835eu, 0xbe43ef15u, 0xbe43ef15u, 0x3eec835eu, 0xbeec835eu, 0x3e43ef15u},
    {0x3dc7c5c2u, 0xbe8e39dau, 0x3ed4db31u, 0xbefb14beu, 0x3efb14beu, 0xbed4db31u, 0x3e8e39dau, 0xbdc7c5c2u},
};

/* cos[frequency][position] = (frequency ? 1 : 1/sqrt 2) / 2 * cos((2 position + 1) frequency pi / 16), as
 * floats. */
static FX_ALWAYS_INLINE float fx_idct_cos(unsigned frequency, unsigned position) {
    float cosine;
    FX_MEMCPY(&cosine, &fx_idct_cosine_bits[frequency][position], 4);
    return cosine;
}

/* Eight floats, the eight samples of a row of a block: AVX, two SSE halves,
 * or a plain array - the same sums in the same order whichever it is. The
 * fields (low and high, or lanes) are also read by jpeg_write.inc. */
#if defined(__AVX__) && !defined(FX_IMAGE_NO_SIMD)
typedef __m256 fx_f8;
static FX_ALWAYS_INLINE fx_f8 fx_f8_zero(void) { return _mm256_setzero_ps(); }
static FX_ALWAYS_INLINE fx_f8 fx_f8_splat(float value) { return _mm256_set1_ps(value); }
static FX_ALWAYS_INLINE fx_f8 fx_f8_load(const float *source) { return _mm256_loadu_ps(source); }
static FX_ALWAYS_INLINE fx_f8 fx_f8_add(fx_f8 left, fx_f8 right) { return _mm256_add_ps(left, right); }
static FX_ALWAYS_INLINE fx_f8 fx_f8_mul(fx_f8 left, fx_f8 right) { return _mm256_mul_ps(left, right); }
/* Rounded half away from nought, kept to 0..255, as eight bytes. */
static FX_ALWAYS_INLINE void fx_f8_store_bytes(fx_f8 value, uint8_t *out) {
    value = _mm256_min_ps(_mm256_max_ps(value, _mm256_setzero_ps()), _mm256_set1_ps(255.0f));
    __m256 truncated = _mm256_cvtepi32_ps(_mm256_cvttps_epi32(value));
    __m256 round_up = _mm256_cmp_ps(_mm256_sub_ps(value, truncated), _mm256_set1_ps(0.5f), _CMP_GE_OQ);
    truncated = _mm256_add_ps(truncated, _mm256_and_ps(round_up, _mm256_set1_ps(1.0f)));
    __m256i integers = _mm256_cvttps_epi32(truncated);
    __m128i words = _mm_packs_epi32(_mm256_castsi256_si128(integers), _mm256_extractf128_si256(integers, 1));
    _mm_storel_epi64((__m128i *)out, _mm_packus_epi16(words, words));
}
#elif FX_SSE2
typedef struct { __m128 low, high; } fx_f8;
static FX_ALWAYS_INLINE fx_f8 fx_f8_zero(void) { fx_f8 result = {_mm_setzero_ps(), _mm_setzero_ps()}; return result; }
static FX_ALWAYS_INLINE fx_f8 fx_f8_splat(float value) {
    fx_f8 result = {_mm_set1_ps(value), _mm_set1_ps(value)};
    return result;
}
static FX_ALWAYS_INLINE fx_f8 fx_f8_load(const float *source) {
    fx_f8 result = {_mm_loadu_ps(source), _mm_loadu_ps(source + 4)};
    return result;
}
static FX_ALWAYS_INLINE fx_f8 fx_f8_add(fx_f8 left, fx_f8 right) {
    fx_f8 result = {_mm_add_ps(left.low, right.low), _mm_add_ps(left.high, right.high)};
    return result;
}
static FX_ALWAYS_INLINE fx_f8 fx_f8_mul(fx_f8 left, fx_f8 right) {
    fx_f8 result = {_mm_mul_ps(left.low, right.low), _mm_mul_ps(left.high, right.high)};
    return result;
}
static FX_ALWAYS_INLINE __m128i fx_f4_round(__m128 value) {
    value = _mm_min_ps(_mm_max_ps(value, _mm_setzero_ps()), _mm_set1_ps(255.0f));
    __m128i truncated = _mm_cvttps_epi32(value);
    __m128 round_up = _mm_cmpge_ps(_mm_sub_ps(value, _mm_cvtepi32_ps(truncated)), _mm_set1_ps(0.5f));
    return _mm_sub_epi32(truncated, _mm_castps_si128(round_up));
}
static FX_ALWAYS_INLINE void fx_f8_store_bytes(fx_f8 value, uint8_t *out) {
    __m128i words = _mm_packs_epi32(fx_f4_round(value.low), fx_f4_round(value.high));
    _mm_storel_epi64((__m128i *)out, _mm_packus_epi16(words, words));
}
#else
typedef struct { float lanes[8]; } fx_f8;
static FX_ALWAYS_INLINE fx_f8 fx_f8_zero(void) {
    fx_f8 result;
    for (int lane = 0; lane < 8; lane++) result.lanes[lane] = 0.0f;
    return result;
}
static FX_ALWAYS_INLINE fx_f8 fx_f8_splat(float value) {
    fx_f8 result;
    for (int lane = 0; lane < 8; lane++) result.lanes[lane] = value;
    return result;
}
static FX_ALWAYS_INLINE fx_f8 fx_f8_load(const float *source) {
    fx_f8 result;
    for (int lane = 0; lane < 8; lane++) result.lanes[lane] = source[lane];
    return result;
}
static FX_ALWAYS_INLINE fx_f8 fx_f8_add(fx_f8 left, fx_f8 right) {
    for (int lane = 0; lane < 8; lane++) left.lanes[lane] = left.lanes[lane] + right.lanes[lane];
    return left;
}
static FX_ALWAYS_INLINE fx_f8 fx_f8_mul(fx_f8 left, fx_f8 right) {
    for (int lane = 0; lane < 8; lane++) left.lanes[lane] = left.lanes[lane] * right.lanes[lane];
    return left;
}
static FX_ALWAYS_INLINE void fx_f8_store_bytes(fx_f8 values, uint8_t *out) {
    for (int lane = 0; lane < 8; lane++) {
        float value = values.lanes[lane] < 0.0f ? 0.0f : values.lanes[lane] > 255.0f ? 255.0f : values.lanes[lane];
        int truncated = (int)value;
        out[lane] = (uint8_t)(truncated + (value - (float)truncated >= 0.5f));
    }
}
#endif

/* Rounded half away from nought and kept to 0..255, one float. */
static FX_ALWAYS_INLINE uint8_t fx_round_byte(float value) {
    value = value < 0.0f ? 0.0f : value > 255.0f ? 255.0f : value;
    int truncated = (int)value;
    return (uint8_t)(truncated + (value - (float)truncated >= 0.5f));
}

/* Whether any of a block's 63 AC coefficients is not nought. */
static FX_ALWAYS_INLINE int fx_block_has_ac(const int16_t *coefficients) {
#if FX_SSE2
    __m128i any = _mm_and_si128(_mm_loadu_si128((const __m128i *)coefficients),
                                _mm_setr_epi16(0, -1, -1, -1, -1, -1, -1, -1));
    for (int row = 1; row < 8; row++)
        any = _mm_or_si128(any, _mm_loadu_si128((const __m128i *)(coefficients + row * 8)));
    return _mm_movemask_epi8(_mm_cmpeq_epi16(any, _mm_setzero_si128())) != 0xFFFF;
#else
    for (int index = 1; index < 64; index++)
        if (coefficients[index]) return 1;
    return 0;
#endif
}

static FX_ALWAYS_INLINE unsigned fx_lowest_bit(unsigned bits) {
#if defined(__GNUC__) || defined(__clang__)
    return (unsigned)__builtin_ctz(bits);
#else
    unsigned index = 0;
    while (!(bits & 1)) {
        bits >>= 1;
        index++;
    }
    return index;
#endif
}

/* Which of a block's eight rows of coefficients hold anything, a bit each. */
static FX_ALWAYS_INLINE unsigned fx_rows_used(const int16_t *coefficients) {
    unsigned used = 0;
#if FX_SSE2
    const __m128i zero = _mm_setzero_si128();
    for (unsigned row = 0; row < 8; row++)
        used |= (unsigned)(_mm_movemask_epi8(_mm_cmpeq_epi16(_mm_loadu_si128((const __m128i *)(coefficients + row * 8)),
                                                             zero)) != 0xFFFF)
                << row;
#else
    for (unsigned row = 0; row < 8; row++) {
        const int16_t *coefficient = coefficients + row * 8;
        used |= (unsigned)((coefficient[0] | coefficient[1] | coefficient[2] | coefficient[3] | coefficient[4] |
                            coefficient[5] | coefficient[6] | coefficient[7]) != 0)
                << row;
    }
#endif
    return used;
}

/* One block: dequantised, through the inverse DCT row by row and then column
 * by column, written as eight rows of eight samples.
 *
 * The sums are the reference's, in its order. A coefficient of nought adds a
 * product of nought, which changes no sum (one that starts at +0 can never
 * become -0), so rows of noughts are left out. A block with only its DC is
 * one value: every row's sum is the same product, every column's the same.
 *
 * `quantisation` is the table as floats: a coefficient times its step as
 * floats is the exact product rounded once, as the integer product made a
 * float is. The columns are summed a row of coefficients at a time into all
 * eight output rows at once, which adds the same terms to each output row in
 * the same order as summing it alone, and leaves the rows of noughts out
 * without asking eight times. */
static void fx_idct_block(const int16_t *coefficients, const float *quantisation, uint8_t *out, size_t stride,
                          const fx_f8 *basis) {
    if (!fx_block_has_ac(coefficients)) {
        const float dc_cosine = fx_idct_cos(0, 0);
        float row_sum = ((float)coefficients[0] * quantisation[0]) * dc_cosine;
        float sample = 128.0f + dc_cosine * row_sum;
        uint64_t eight = (uint64_t)fx_round_byte(sample) * 0x0101010101010101ull;
        for (unsigned sample_row = 0; sample_row < 8; sample_row++) fx_store64(out + sample_row * stride, eight);
        return;
    }
    fx_f8 rows[8];
    const unsigned rows_used = fx_rows_used(coefficients);
    for (unsigned left = rows_used; left; left &= left - 1) {
        const unsigned frequency_v = fx_lowest_bit(left);
        const int16_t *row = coefficients + frequency_v * 8;
        const float *steps = quantisation + frequency_v * 8;
        float dequantised[8];
#if FX_SSE2
        __m128i row_words = _mm_loadu_si128((const __m128i *)row);
        /* The last coefficient that is not nought: the terms after it are
         * products of nought. */
        const unsigned nonzero =
            ~(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi16(row_words, _mm_setzero_si128())) & 0xFFFF;
        const unsigned last = (31 - (unsigned)__builtin_clz(nonzero)) >> 1;
        _mm_storeu_ps(dequantised, _mm_mul_ps(_mm_cvtepi32_ps(_mm_srai_epi32(_mm_unpacklo_epi16(row_words, row_words), 16)),
                                              _mm_loadu_ps(steps)));
        _mm_storeu_ps(dequantised + 4,
                      _mm_mul_ps(_mm_cvtepi32_ps(_mm_srai_epi32(_mm_unpackhi_epi16(row_words, row_words), 16)),
                                 _mm_loadu_ps(steps + 4)));
#else
        unsigned last = 0;
        for (unsigned frequency_u = 0; frequency_u < 8; frequency_u++) {
            dequantised[frequency_u] = (float)row[frequency_u] * steps[frequency_u];
            if (row[frequency_u]) last = frequency_u;
        }
#endif
        fx_f8 sum = fx_f8_mul(fx_f8_splat(dequantised[0]), basis[0]);
        for (unsigned frequency_u = 1; frequency_u <= last; frequency_u++)
            sum = fx_f8_add(sum, fx_f8_mul(fx_f8_splat(dequantised[frequency_u]), basis[frequency_u]));
        rows[frequency_v] = sum;
    }
#if FX_SSE2 && !(defined(__AVX__) && !defined(FX_IMAGE_NO_SIMD))
    /* Eight rows of two SSE halves are more registers than there are: the
     * left four columns, then the right four. */
    for (unsigned half = 0; half < 2; half++) {
        __m128 samples[8];
        for (unsigned sample_row = 0; sample_row < 8; sample_row++) samples[sample_row] = _mm_set1_ps(128.0f);
        for (unsigned left = rows_used; left; left &= left - 1) {
            const unsigned frequency_v = fx_lowest_bit(left);
            const __m128 row = half ? rows[frequency_v].high : rows[frequency_v].low;
            for (unsigned sample_row = 0; sample_row < 8; sample_row++)
                samples[sample_row] =
                    _mm_add_ps(samples[sample_row], _mm_mul_ps(_mm_set1_ps(fx_idct_cos(frequency_v, sample_row)), row));
        }
        for (unsigned sample_row = 0; sample_row < 8; sample_row++) {
            __m128i words = _mm_packs_epi32(fx_f4_round(samples[sample_row]), _mm_setzero_si128());
            fx_store32(out + sample_row * stride + half * 4, (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(words, words)));
        }
    }
#else
    fx_f8 samples[8];
    for (unsigned sample_row = 0; sample_row < 8; sample_row++) samples[sample_row] = fx_f8_splat(128.0f);
    for (unsigned left = rows_used; left; left &= left - 1) {
        const unsigned frequency_v = fx_lowest_bit(left);
        const fx_f8 row = rows[frequency_v];
        for (unsigned sample_row = 0; sample_row < 8; sample_row++)
            samples[sample_row] =
                fx_f8_add(samples[sample_row], fx_f8_mul(fx_f8_splat(fx_idct_cos(frequency_v, sample_row)), row));
    }
    for (unsigned sample_row = 0; sample_row < 8; sample_row++) fx_f8_store_bytes(samples[sample_row], out + sample_row * stride);
#endif
}

/* ---------------------------------------------------------- back to pixels */

static FX_ALWAYS_INLINE size_t fx_clamp_index(int64_t index, uint32_t count) {
    return index < 0 ? 0 : index > (int64_t)count - 1 ? (size_t)count - 1 : (size_t)index;
}

/* A row doubled across by the triangle filter, from sums[-1..count] (sums[-1]
 * and sums[count] repeating the ends):
 * out[2i] = (3 sums[i] + sums[i-1] + even) >> shift,
 * out[2i+1] = (3 sums[i] + sums[i+1] + odd) >> shift. */
static FX_ALWAYS_INLINE void fx_double_across(const uint16_t *sums, uint32_t count, uint8_t *line, uint32_t out_width,
                                       unsigned even, unsigned odd, unsigned shift) {
    uint32_t index = 0;
#if FX_SSE2
    const __m128i even_bias = _mm_set1_epi16((short)even), odd_bias = _mm_set1_epi16((short)odd);
    const __m128i shift_count = _mm_cvtsi32_si128((int)shift);
    for (; index + 8 <= count && 2 * (index + 8) <= out_width; index += 8) {
        __m128i here = _mm_loadu_si128((const __m128i *)(sums + index));
        __m128i left = _mm_loadu_si128((const __m128i *)(sums + index - 1));
        __m128i right = _mm_loadu_si128((const __m128i *)(sums + index + 1));
        __m128i three = _mm_add_epi16(_mm_add_epi16(here, here), here);
        __m128i even_samples = _mm_srl_epi16(_mm_add_epi16(_mm_add_epi16(three, left), even_bias), shift_count);
        __m128i odd_samples = _mm_srl_epi16(_mm_add_epi16(_mm_add_epi16(three, right), odd_bias), shift_count);
        _mm_storeu_si128((__m128i *)(line + 2 * index), _mm_or_si128(even_samples, _mm_slli_epi16(odd_samples, 8)));
    }
#endif
    for (; index < count; index++) {
        unsigned three = 3u * sums[index];
        if (2 * index < out_width) line[2 * index] = (uint8_t)((three + sums[(int64_t)index - 1] + even) >> shift);
        if (2 * index + 1 < out_width) line[2 * index + 1] = (uint8_t)((three + sums[index + 1] + odd) >> shift);
    }
}

/* One row of a component at the picture's size. Halved across, down or both,
 * it is brought up by libjpeg's triangle filters - each new sample three
 * parts the nearest and one part the next - and any other factor by
 * repeating each sample. `sums_buffer` has room for the component's width and
 * 32 more 16-bit sums. */
static void fx_upsample_row(const fx_jpeg_component *component, unsigned max_horizontal, unsigned max_vertical,
                            uint32_t out_row, uint8_t *line, uint32_t out_width, uint16_t *sums_buffer) {
    const unsigned across = max_horizontal / component->horizontal_sampling,
                   down = max_vertical / component->vertical_sampling;
    const int whole = component->horizontal_sampling * across == max_horizontal &&
                      component->vertical_sampling * down == max_vertical;
    const uint8_t *samples = component->samples;
    const size_t stride = component->stride;
    const uint32_t width = component->width, height = component->height;
    uint16_t *sums = sums_buffer + 8; /* sums[-1] is there */
    if (whole && across == 1 && down == 1) {
        FX_MEMCPY(line, samples + (size_t)out_row * stride, out_width);
    } else if (whole && across == 2 && down == 1) {
        const uint8_t *row = samples + (size_t)out_row * stride;
        for (uint32_t column = 0; column < width; column++) sums[column] = row[column];
        sums[-1] = sums[0];
        sums[width] = sums[width - 1];
        fx_double_across(sums, width, line, out_width, 1, 2, 2);
    } else if (whole && down == 2 && (across == 1 || across == 2)) {
        const uint32_t closest_row = out_row / 2;
        const size_t other_row = out_row % 2 == 0 ? fx_clamp_index((int64_t)closest_row - 1, height)
                                                  : fx_clamp_index((int64_t)closest_row + 1, height);
        const uint8_t *closest = samples + (size_t)closest_row * stride, *other = samples + other_row * stride;
        if (across == 1) {
            const unsigned bias = out_row % 2 == 0 ? 1 : 2;
            uint32_t column = 0;
#if FX_SSE2
            const __m128i zero = _mm_setzero_si128(), bias_lanes = _mm_set1_epi16((short)bias);
            for (; column + 16 <= out_width; column += 16) {
                __m128i closest_bytes = _mm_loadu_si128((const __m128i *)(closest + column));
                __m128i other_bytes = _mm_loadu_si128((const __m128i *)(other + column));
                __m128i closest_low = _mm_unpacklo_epi8(closest_bytes, zero),
                        closest_high = _mm_unpackhi_epi8(closest_bytes, zero);
                __m128i other_low = _mm_unpacklo_epi8(other_bytes, zero),
                        other_high = _mm_unpackhi_epi8(other_bytes, zero);
                __m128i low_half = _mm_srli_epi16(
                    _mm_add_epi16(_mm_add_epi16(_mm_add_epi16(_mm_add_epi16(closest_low, closest_low), closest_low),
                                                other_low),
                                  bias_lanes),
                    2);
                __m128i high_half = _mm_srli_epi16(
                    _mm_add_epi16(_mm_add_epi16(_mm_add_epi16(_mm_add_epi16(closest_high, closest_high), closest_high),
                                                other_high),
                                  bias_lanes),
                    2);
                _mm_storeu_si128((__m128i *)(line + column), _mm_packus_epi16(low_half, high_half));
            }
#endif
            for (; column < out_width; column++)
                line[column] = (uint8_t)((3u * closest[column] + other[column] + bias) >> 2);
        } else {
            uint32_t column = 0;
#if FX_SSE2
            const __m128i zero = _mm_setzero_si128();
            for (; column + 16 <= width; column += 16) {
                __m128i closest_bytes = _mm_loadu_si128((const __m128i *)(closest + column));
                __m128i other_bytes = _mm_loadu_si128((const __m128i *)(other + column));
                __m128i closest_low = _mm_unpacklo_epi8(closest_bytes, zero),
                        closest_high = _mm_unpackhi_epi8(closest_bytes, zero);
                __m128i other_low = _mm_unpacklo_epi8(other_bytes, zero),
                        other_high = _mm_unpackhi_epi8(other_bytes, zero);
                _mm_storeu_si128((__m128i *)(sums + column),
                                 _mm_add_epi16(_mm_add_epi16(_mm_add_epi16(closest_low, closest_low), closest_low),
                                               other_low));
                _mm_storeu_si128((__m128i *)(sums + column + 8),
                                 _mm_add_epi16(_mm_add_epi16(_mm_add_epi16(closest_high, closest_high), closest_high),
                                               other_high));
            }
#endif
            for (; column < width; column++) sums[column] = (uint16_t)(3u * closest[column] + other[column]);
            sums[-1] = sums[0];
            sums[width] = sums[width - 1];
            fx_double_across(sums, width, line, out_width, 8, 7, 4);
        }
    } else {
        size_t source_row = (size_t)out_row * component->vertical_sampling / max_vertical;
        if (source_row > height - 1) source_row = height - 1;
        const uint8_t *row = samples + source_row * stride;
        for (uint32_t out_column = 0; out_column < out_width; out_column++) {
            size_t source_column = (size_t)out_column * component->horizontal_sampling / max_horizontal;
            if (source_column > width - 1) source_column = width - 1;
            line[out_column] = row[source_column];
        }
    }
}

static FX_ALWAYS_INLINE uint8_t fx_clamp_byte(int32_t value) { return (uint8_t)(value < 0 ? 0 : value > 255 ? 255 : value); }

/* JFIF's YCbCr to RGB, in libjpeg's fixed point. */
static FX_ALWAYS_INLINE void fx_ycc_to_rgb(unsigned luma_sample, unsigned blue_sample, unsigned red_sample, uint8_t *out) {
    const int32_t luma = (int32_t)luma_sample, blue = (int32_t)blue_sample - 128, red = (int32_t)red_sample - 128,
                  half = 1 << 15;
    out[0] = fx_clamp_byte(luma + ((91881 * red + half) >> 16));
    out[1] = fx_clamp_byte(luma + ((-22554 * blue - 46802 * red + half) >> 16));
    out[2] = fx_clamp_byte(luma + ((116130 * blue + half) >> 16));
}

/* A row of YCbCr as RGBA. Eight pixels at a time in 16-bit lanes, each
 * constant over 32767 split into 65536 times a whole number and a rest, so
 * the sums are libjpeg's to the bit:
 *   91881 r = 65536 r + 26345 r
 *   -46802 r = -65536 r + 18734 r
 *   116130 b = 131072 b - 14942 b */
static void fx_ycc_row(const uint8_t *luma_plane, const uint8_t *blue_plane, const uint8_t *red_plane, uint32_t width,
                       uint8_t *out) {
    uint32_t pixel_x = 0;
#if FX_SSE2
    const __m128i zero = _mm_setzero_si128(), centre = _mm_set1_epi16(128), two = _mm_set1_epi16(2);
    const __m128i red_factors = _mm_set1_epi32(26345 | 16384 << 16);
    const __m128i green_factors = _mm_set1_epi32((int)((uint32_t)(uint16_t)-22554 | (uint32_t)18734 << 16));
    const __m128i blue_factors = _mm_set1_epi32((int)((uint32_t)(uint16_t)-14942 | (uint32_t)16384 << 16));
    const __m128i half = _mm_set1_epi32(32768), opaque = _mm_set1_epi8(-1);
    for (; pixel_x + 8 <= width; pixel_x += 8) {
        __m128i luma = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)(luma_plane + pixel_x)), zero);
        __m128i blue =
            _mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)(blue_plane + pixel_x)), zero), centre);
        __m128i red =
            _mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)(red_plane + pixel_x)), zero), centre);
        __m128i red_low = _mm_srai_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(red, two), red_factors), 16);
        __m128i red_high = _mm_srai_epi32(_mm_madd_epi16(_mm_unpackhi_epi16(red, two), red_factors), 16);
        __m128i green_low =
            _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(blue, red), green_factors), half), 16);
        __m128i green_high =
            _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(_mm_unpackhi_epi16(blue, red), green_factors), half), 16);
        __m128i blue_low = _mm_srai_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(blue, two), blue_factors), 16);
        __m128i blue_high = _mm_srai_epi32(_mm_madd_epi16(_mm_unpackhi_epi16(blue, two), blue_factors), 16);
        __m128i red_out = _mm_add_epi16(_mm_add_epi16(luma, red), _mm_packs_epi32(red_low, red_high));
        __m128i green_out = _mm_add_epi16(_mm_sub_epi16(luma, red), _mm_packs_epi32(green_low, green_high));
        __m128i blue_out =
            _mm_add_epi16(_mm_add_epi16(luma, _mm_add_epi16(blue, blue)), _mm_packs_epi32(blue_low, blue_high));
        __m128i red_bytes = _mm_packus_epi16(red_out, red_out), green_bytes = _mm_packus_epi16(green_out, green_out),
                blue_bytes = _mm_packus_epi16(blue_out, blue_out);
        __m128i red_green = _mm_unpacklo_epi8(red_bytes, green_bytes),
                blue_alpha = _mm_unpacklo_epi8(blue_bytes, opaque);
        _mm_storeu_si128((__m128i *)(out + (size_t)pixel_x * 4), _mm_unpacklo_epi16(red_green, blue_alpha));
        _mm_storeu_si128((__m128i *)(out + (size_t)pixel_x * 4 + 16), _mm_unpackhi_epi16(red_green, blue_alpha));
    }
#endif
    for (; pixel_x < width; pixel_x++) {
        uint8_t *pixel = out + (size_t)pixel_x * 4;
        fx_ycc_to_rgb(luma_plane[pixel_x], blue_plane[pixel_x], red_plane[pixel_x], pixel);
        pixel[3] = 255;
    }
}

/* How much light is left of one ink under black. Inverted, the ink is stored
 * as the light it leaves, as Adobe's programs write it. */
static FX_ALWAYS_INLINE uint8_t fx_ink_to_light(unsigned ink, unsigned black, int inverted) {
    unsigned ink_light = inverted ? ink : 255 - ink, black_light = inverted ? black : 255 - black;
    return (uint8_t)((ink_light * black_light + 127) / 255);
}

enum { FX_JPEG_UNKNOWN, FX_JPEG_NONE, FX_JPEG_YCC, FX_JPEG_YCCK };

/* What the components are, as libjpeg decides it. */
static int fx_jpeg_transform(const fx_jpeg *decoder) {
    if (decoder->component_count == 3) {
        if (decoder->jfif) return FX_JPEG_YCC;
        if (decoder->adobe_transform >= 0) return decoder->adobe_transform == 0 ? FX_JPEG_NONE : FX_JPEG_YCC;
        if (decoder->components[0].identifier == 'R' && decoder->components[1].identifier == 'G' &&
            decoder->components[2].identifier == 'B')
            return FX_JPEG_NONE;
        return FX_JPEG_YCC;
    }
    if (decoder->component_count == 4)
        return decoder->adobe_transform >= 0 && decoder->adobe_transform == 2 ? FX_JPEG_YCCK : FX_JPEG_NONE;
    return FX_JPEG_UNKNOWN;
}

static void fx_jpeg_colour_row(const fx_jpeg *decoder, int transform, uint8_t *const *planes, uint32_t width,
                               uint8_t *out) {
    switch (decoder->component_count) {
    case 1: {
        const uint8_t *grey = planes[0];
        uint32_t pixel_x = 0;
#if FX_SSE2
        const __m128i opaque = _mm_set1_epi8(-1);
        for (; pixel_x + 16 <= width; pixel_x += 16) {
            __m128i grey_bytes = _mm_loadu_si128((const __m128i *)(grey + pixel_x));
            __m128i grey_grey_low = _mm_unpacklo_epi8(grey_bytes, grey_bytes),
                    grey_grey_high = _mm_unpackhi_epi8(grey_bytes, grey_bytes);
            __m128i grey_alpha_low = _mm_unpacklo_epi8(grey_bytes, opaque),
                    grey_alpha_high = _mm_unpackhi_epi8(grey_bytes, opaque);
            uint8_t *pixel = out + (size_t)pixel_x * 4;
            _mm_storeu_si128((__m128i *)pixel, _mm_unpacklo_epi16(grey_grey_low, grey_alpha_low));
            _mm_storeu_si128((__m128i *)(pixel + 16), _mm_unpackhi_epi16(grey_grey_low, grey_alpha_low));
            _mm_storeu_si128((__m128i *)(pixel + 32), _mm_unpacklo_epi16(grey_grey_high, grey_alpha_high));
            _mm_storeu_si128((__m128i *)(pixel + 48), _mm_unpackhi_epi16(grey_grey_high, grey_alpha_high));
        }
#endif
        for (; pixel_x < width; pixel_x++)
            fx_store32(out + (size_t)pixel_x * 4, fx_rgba(grey[pixel_x], grey[pixel_x], grey[pixel_x], 255));
        break;
    }
    case 3: {
        const uint8_t *first = planes[0], *second = planes[1], *third = planes[2];
        if (transform == FX_JPEG_NONE) {
            for (uint32_t pixel_x = 0; pixel_x < width; pixel_x++)
                fx_store32(out + (size_t)pixel_x * 4, fx_rgba(first[pixel_x], second[pixel_x], third[pixel_x], 255));
        } else {
            fx_ycc_row(first, second, third, width, out);
        }
        break;
    }
    default: {
        /* CMYK, or YCCK - CMY sent as YCbCr. An Adobe file stores them
         * inverted. */
        const int inverted = decoder->adobe_transform >= 0;
        for (uint32_t pixel_x = 0; pixel_x < width; pixel_x++) {
            unsigned black = planes[3][pixel_x];
            uint8_t cmy[3] = {planes[0][pixel_x], planes[1][pixel_x], planes[2][pixel_x]};
            if (transform == FX_JPEG_YCCK) {
                uint8_t rgb[3];
                fx_ycc_to_rgb(cmy[0], cmy[1], cmy[2], rgb);
                cmy[0] = (uint8_t)(255 - rgb[0]);
                cmy[1] = (uint8_t)(255 - rgb[1]);
                cmy[2] = (uint8_t)(255 - rgb[2]);
            }
            uint8_t *pixel = out + (size_t)pixel_x * 4;
            pixel[0] = fx_ink_to_light(cmy[0], black, inverted);
            pixel[1] = fx_ink_to_light(cmy[1], black, inverted);
            pixel[2] = fx_ink_to_light(cmy[2], black, inverted);
            pixel[3] = 255;
        }
    }
    }
}

static fx_image_status fx_jpeg_decode(const uint8_t *bytes, size_t length, const fx_image_plan *plan, uint8_t *pixels,
                                      uint8_t *scratch) {
    fx_jpeg *decoder = (fx_jpeg *)0;
    fx_jpeg state;
    decoder = &state;
    /* The plan's checks already passed for these bytes; a picture bigger
     * than it said would be another file. */
    fx_image_status status = fx_jpeg_read(decoder, bytes, length, UINT64_MAX, scratch);
    if (decoder->scratch_size > plan->internal[2] || decoder->scratch_size > plan->scratch_size)
        return FX_IMAGE_INVALID_ARGUMENT;
    if (status != FX_IMAGE_OK) return status;

    /* Every component's blocks back to samples. One no scan reached is grey,
     * its coefficients all nought. */
    fx_f8 basis[8];
    for (unsigned frequency = 0; frequency < 8; frequency++) {
        float cosines[8];
        for (unsigned position = 0; position < 8; position++) cosines[position] = fx_idct_cos(frequency, position);
        basis[frequency] = fx_f8_load(cosines);
    }
    for (unsigned index = 0; index < decoder->component_count; index++) {
        fx_jpeg_component *component = &decoder->components[index];
        float table[64];
        for (int entry = 0; entry < 64; entry++)
            table[entry] = component->has_quantisation ? (float)component->quantisation[entry] : 1.0f;
        for (uint32_t block_row = 0; block_row < component->used_down; block_row++) {
            const int16_t *coefficients = component->coefficients + (size_t)block_row * component->blocks_across * 64;
            uint8_t *out = component->samples + (size_t)block_row * 8 * component->stride;
            for (uint32_t block_column = 0; block_column < component->used_across; block_column++)
                fx_idct_block(coefficients + (size_t)block_column * 64, table, out + (size_t)block_column * 8,
                              component->stride, basis);
        }
    }

    /* Then a row of the picture at a time: each component brought up to it,
     * turned into RGBA, and put where the orientation says. */
    const uint32_t width = decoder->width, height = decoder->height;
    uint8_t *planes[FX_JPEG_MAX_COMPONENTS];
    for (unsigned index = 0; index < decoder->component_count; index++)
        planes[index] = scratch + decoder->rows_offset + (size_t)index * width;
    uint8_t *rgba = scratch + decoder->rows_offset + fx_align16((uint64_t)decoder->component_count * width);
    uint16_t *sums_buffer = (uint16_t *)(scratch + decoder->sums_offset);
    const int transform = fx_jpeg_transform(decoder);
    const unsigned orientation = decoder->orientation;
    const size_t out_width = orientation >= 5 ? height : width;
    for (uint32_t pixel_y = 0; pixel_y < height; pixel_y++) {
        for (unsigned index = 0; index < decoder->component_count; index++)
            fx_upsample_row(&decoder->components[index], decoder->max_horizontal_sampling,
                            decoder->max_vertical_sampling, pixel_y, planes[index], width, sums_buffer);
        if (orientation == 1) {
            fx_jpeg_colour_row(decoder, transform, planes, width, pixels + (size_t)pixel_y * width * 4);
            continue;
        }
        fx_jpeg_colour_row(decoder, transform, planes, width, rgba);
        for (uint32_t pixel_x = 0; pixel_x < width; pixel_x++) {
            size_t target_x, target_y;
            switch (orientation) {
            case 2: target_x = width - 1 - pixel_x; target_y = pixel_y; break;
            case 3: target_x = width - 1 - pixel_x; target_y = height - 1 - pixel_y; break;
            case 4: target_x = pixel_x; target_y = height - 1 - pixel_y; break;
            case 5: target_x = pixel_y; target_y = pixel_x; break;
            case 6: target_x = height - 1 - pixel_y; target_y = pixel_x; break;
            case 7: target_x = height - 1 - pixel_y; target_y = width - 1 - pixel_x; break;
            default: target_x = pixel_y; target_y = width - 1 - pixel_x; break; /* 8 */
            }
            FX_MEMCPY(pixels + (target_y * out_width + target_x) * 4, rgba + (size_t)pixel_x * 4, 4);
        }
    }
    return FX_IMAGE_OK;
}
