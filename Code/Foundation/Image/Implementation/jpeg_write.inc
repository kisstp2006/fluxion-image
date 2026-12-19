/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* JPEG, written: baseline, three components, the standard's tables scaled
 * for a quality as libjpeg scales them, 4:2:0 or 4:4:4.
 *
 * The file is the same, byte for byte, as the one the library's first
 * writer (Zig) made: the same floats, summed in the same order, rounded the
 * same way. Only how many are worked on at once differs - eight frequencies
 * of a row side by side, each in its own lane, which changes no sum.
 *
 * Included into fluxion_image.c, after jpeg.inc (the zigzag order and the
 * eight-float vectors). */

/* The forward DCT's basis, [frequency][sample]: (frequency ? 1 : 1/sqrt 2) / 2
 * * cos((2 sample + 1) frequency pi / 16) as the first writer worked it out in
 * single precision - which is not quite the decoder's table, and must not be. */
static const uint32_t fx_fdct_basis_bits[8][8] = {
    {0x3eb504f3u, 0x3eb504f3u, 0x3eb504f3u, 0x3eb504f3u, 0x3eb504f3u, 0x3eb504f3u, 0x3eb504f3u, 0x3eb504f3u},
    {0x3efb14beu, 0x3ed4db31u, 0x3e8e39d9u, 0x3dc7c5bcu, 0xbdc7c5c2u, 0xbe8e39dcu, 0xbed4db32u, 0xbefb14bfu},
    {0x3eec835eu, 0x3e43ef15u, 0xbe43ef18u, 0xbeec8360u, 0xbeec835eu, 0xbe43ef0bu, 0x3e43ef1bu, 0x3eec835fu},
    {0x3ed4db31u, 0xbdc7c5c2u, 0xbefb14bfu, 0xbe8e39d6u, 0x3e8e39ddu, 0x3efb14beu, 0x3dc7c5b1u, 0xbed4db34u},
    {0x3eb504f3u, 0xbeb504f3u, 0xbeb504f1u, 0x3eb504f7u, 0x3eb504f3u, 0xbeb504fbu, 0xbeb504efu, 0x3eb504f4u},
    {0x3e8e39d9u, 0xbefb14bfu, 0x3dc7c5c8u, 0x3ed4db2du, 0xbed4db34u, 0xbdc7c5bbu, 0x3efb14bfu, 0xbe8e39e4u},
    {0x3e43ef15u, 0xbeec835eu, 0x3eec835fu, 0xbe43ef25u, 0xbe43ef06u, 0x3eec835bu, 0xbeec8362u, 0x3e43ef25u},
    {0x3dc7c5bcu, 0xbe8e39d6u, 0x3ed4db2du, 0xbefb14bdu, 0x3efb14c1u, 0xbed4db31u, 0x3e8e39e9u, 0xbdc7c614u},
};

static FX_ALWAYS_INLINE float fx_fdct_basis(unsigned frequency, unsigned sample) {
    float value;
    FX_MEMCPY(&value, &fx_fdct_basis_bits[frequency][sample], 4);
    return value;
}

#if defined(__AVX__) && !defined(FX_IMAGE_NO_SIMD)
static FX_ALWAYS_INLINE void fx_f8_store(fx_f8 vector, float *destination) { _mm256_storeu_ps(destination, vector); }
#elif FX_SSE2
static FX_ALWAYS_INLINE void fx_f8_store(fx_f8 vector, float *destination) {
    _mm_storeu_ps(destination, vector.low);
    _mm_storeu_ps(destination + 4, vector.high);
}
#else
static FX_ALWAYS_INLINE void fx_f8_store(fx_f8 vector, float *destination) {
    for (int lane = 0; lane < 8; lane++) destination[lane] = vector.lanes[lane];
}
#endif

/* ---- tables */

static const uint8_t fx_jw_luma_table[64] = {
    16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,  14, 13, 16, 24, 40,  57,  69,  56,
    14, 17, 22, 29, 51,  87,  80,  62,  18, 22, 37, 56, 68,  109, 103, 77,  24, 35, 55, 64, 81,  104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99,
};

static const uint8_t fx_jw_chroma_table[64] = {
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
};

static const uint8_t fx_jw_dc_luma_counts[16] = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
static const uint8_t fx_jw_dc_chroma_counts[16] = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
static const uint8_t fx_jw_dc_symbols[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};

static const uint8_t fx_jw_ac_luma_counts[16] = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
static const uint8_t fx_jw_ac_luma_symbols[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14,
    0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09,
    0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a,
    0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65,
    0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88,
    0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9,
    0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca,
    0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea,
    0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa,
};

static const uint8_t fx_jw_ac_chroma_counts[16] = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
static const uint8_t fx_jw_ac_chroma_symbols[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32,
    0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16,
    0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39,
    0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64,
    0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86,
    0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8,
    0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9,
    0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa,
};

/* Each symbol's code in the low 16 bits and its length above them. */
typedef struct fx_jw_codes {
    uint32_t code_of[256];
} fx_jw_codes;

static void fx_jw_codes_of(fx_jw_codes *codes, const uint8_t *counts, const uint8_t *symbols) {
    FX_MEMSET(codes, 0, sizeof *codes);
    uint32_t code = 0;
    unsigned next = 0;
    for (unsigned length = 1; length <= 16; length++) {
        for (unsigned symbol_index = 0; symbol_index < counts[length - 1]; symbol_index++)
            codes->code_of[symbols[next++]] = (uint32_t)length << 16 | code++;
        code <<= 1;
    }
}

static void fx_jw_scaled(const uint8_t *base, unsigned quality, uint8_t *scaled_table) {
    uint32_t clamped_quality = quality < 1 ? 1 : quality > 100 ? 100 : quality;
    uint32_t scale = clamped_quality < 50 ? 5000 / clamped_quality : 200 - 2 * clamped_quality;
    for (unsigned index = 0; index < 64; index++) {
        uint32_t scaled = ((uint32_t)base[index] * scale + 50) / 100;
        scaled_table[index] = (uint8_t)(scaled < 1 ? 1 : scaled > 255 ? 255 : scaled);
    }
}

/* ---- the bits, most significant first, every 0xFF followed by a nought */

#define FX_JW_BUFFER 16384

typedef struct fx_jw {
    const fx_image_writer *writer;
    uint64_t held_bits;
    unsigned held_count;
    size_t used;
    int failed;
    uint8_t buffer[FX_JW_BUFFER];
} fx_jw;

static void fx_jw_flush_buffer(fx_jw *bit_writer) {
    if (bit_writer->used && !bit_writer->failed &&
        bit_writer->writer->write(bit_writer->writer->context, bit_writer->buffer, bit_writer->used) != 0)
        bit_writer->failed = 1;
    bit_writer->used = 0;
}

static void fx_jw_bytes(fx_jw *bit_writer, const void *bytes, size_t length) {
    const uint8_t *from = (const uint8_t *)bytes;
    while (length) {
        if (bit_writer->used == FX_JW_BUFFER) fx_jw_flush_buffer(bit_writer);
        size_t room = FX_JW_BUFFER - bit_writer->used, chunk = length < room ? length : room;
        FX_MEMCPY(bit_writer->buffer + bit_writer->used, from, chunk);
        bit_writer->used += chunk;
        from += chunk;
        length -= chunk;
    }
}

/* Up to 32 bits, at most 24 of them held over. */
static FX_ALWAYS_INLINE void fx_jw_put(fx_jw *bit_writer, uint32_t code, unsigned length) {
    bit_writer->held_bits = bit_writer->held_bits << length | code;
    bit_writer->held_count += length;
    if (bit_writer->held_count >= 32) {
        bit_writer->held_count -= 32;
        uint32_t word = (uint32_t)(bit_writer->held_bits >> bit_writer->held_count);
        uint8_t *output = bit_writer->buffer + bit_writer->used;
        /* No byte 0xFF: four at once. */
        const uint32_t inverse = ~word; /* a byte of nought where word has 0xFF */
        if (((inverse - 0x01010101u) & ~inverse & 0x80808080u) == 0) {
            output[0] = (uint8_t)(word >> 24);
            output[1] = (uint8_t)(word >> 16);
            output[2] = (uint8_t)(word >> 8);
            output[3] = (uint8_t)word;
            bit_writer->used += 4;
        } else {
            for (int shift = 24; shift >= 0; shift -= 8) {
                uint8_t output_byte = (uint8_t)(word >> shift);
                output[0] = output_byte;
                output++;
                bit_writer->used++;
                if (output_byte == 0xFF) *output++ = 0, bit_writer->used++;
            }
        }
        bit_writer->held_bits &= ((uint64_t)1 << bit_writer->held_count) - 1;
    }
}

/* What is held, out a byte at a time, the last filled with ones. */
static void fx_jw_finish(fx_jw *bit_writer) {
    if (bit_writer->held_count & 7)
        fx_jw_put(bit_writer, (1u << (8 - (bit_writer->held_count & 7))) - 1, 8 - (bit_writer->held_count & 7));
    while (bit_writer->held_count >= 8) {
        bit_writer->held_count -= 8;
        uint8_t output_byte = (uint8_t)(bit_writer->held_bits >> bit_writer->held_count);
        bit_writer->buffer[bit_writer->used++] = output_byte;
        if (output_byte == 0xFF) bit_writer->buffer[bit_writer->used++] = 0;
    }
    bit_writer->held_bits = 0;
}

static FX_ALWAYS_INLINE unsigned fx_jw_size(int32_t value) {
    uint32_t magnitude = (uint32_t)(value < 0 ? -value : value);
    unsigned bit_count = 0;
    while (magnitude) bit_count++, magnitude >>= 1;
    return bit_count;
}

static FX_ALWAYS_INLINE void fx_jw_symbol(fx_jw *bit_writer, const fx_jw_codes *codes, unsigned symbol) {
    uint32_t entry = codes->code_of[symbol];
    fx_jw_put(bit_writer, entry & 0xFFFF, entry >> 16);
}

static FX_ALWAYS_INLINE void fx_jw_value(fx_jw *bit_writer, int32_t value, unsigned size) {
    if (!size) return;
    uint32_t bits = (uint32_t)(value < 0 ? value - 1 : value);
    fx_jw_put(bit_writer, bits & ((1u << size) - 1), size);
}

/* ---- a block */

/* The block's frequencies, row by row: its rows transformed, then its
 * columns, eight frequencies at once. */
static FX_ALWAYS_INLINE void fx_fdct(const float *block, const fx_f8 *basis_transposed, float *frequencies) {
    fx_f8 rows[8];
    for (unsigned sample_y = 0; sample_y < 8; sample_y++) {
        fx_f8 sum = fx_f8_zero();
        for (unsigned sample_x = 0; sample_x < 8; sample_x++)
            sum = fx_f8_add(sum, fx_f8_mul(fx_f8_splat(block[sample_y * 8 + sample_x]), basis_transposed[sample_x]));
        rows[sample_y] = sum;
    }
    for (unsigned frequency_v = 0; frequency_v < 8; frequency_v++) {
        fx_f8 sum = fx_f8_zero();
        for (unsigned sample_y = 0; sample_y < 8; sample_y++)
            sum = fx_f8_add(sum, fx_f8_mul(rows[sample_y], fx_f8_splat(fx_fdct_basis(frequency_v, sample_y))));
        fx_f8_store(sum, frequencies + frequency_v * 8);
    }
}

static FX_ALWAYS_INLINE void fx_jw_block(fx_jw *bit_writer, const float *samples, const fx_f8 *basis_transposed,
                                  const float *quantisers, int32_t *previous_dc, const fx_jw_codes *dc,
                                  const fx_jw_codes *ac) {
    float coefficients[64];
    fx_fdct(samples, basis_transposed, coefficients);
    int32_t quantised[64];
    for (unsigned index = 0; index < 64; index++) {
        /* round(coefficient / quantiser), half away from nought, kept to ten bits. */
        float scaled = coefficients[index] / quantisers[index];
        scaled = scaled < -1023.0f ? -1023.0f : scaled > 1023.0f ? 1023.0f : scaled;
        int32_t truncated = (int32_t)scaled;
        float fraction = scaled - (float)truncated;
        quantised[index] = truncated + (fraction >= 0.5f) - (fraction <= -0.5f);
    }

    int32_t difference = quantised[0] - *previous_dc;
    *previous_dc = quantised[0];
    unsigned size = fx_jw_size(difference);
    fx_jw_symbol(bit_writer, dc, size);
    fx_jw_value(bit_writer, difference, size);

    unsigned run = 0;
    for (unsigned zigzag_index = 1; zigzag_index < 64; zigzag_index++) {
        int32_t coefficient = quantised[fx_jpeg_natural[zigzag_index]];
        if (coefficient == 0) {
            run++;
            continue;
        }
        while (run > 15) {
            fx_jw_symbol(bit_writer, ac, 0xF0);
            run -= 16;
        }
        unsigned bits = fx_jw_size(coefficient);
        fx_jw_symbol(bit_writer, ac, run << 4 | bits);
        fx_jw_value(bit_writer, coefficient, bits);
        run = 0;
    }
    if (run > 0) fx_jw_symbol(bit_writer, ac, 0x00);
}

/* ---- the encoder */

FX_IMAGE_API uint64_t fx_image_jpeg_encode_bound(const fx_image_source *source, const fx_image_jpeg_options *options) {
    if (fx_source_check(source) != FX_IMAGE_OK || source->width > 65535 || source->height > 65535) return 0;
    const int half = !options || options->chroma == FX_IMAGE_CHROMA_HALF;
    const uint64_t side = half ? 16 : 8;
    const uint64_t mcu_count = (source->width + side - 1) / side * ((source->height + side - 1) / side);
    /* A block: at most 11 + 11 bits for its first coefficient and 16 + 10
     * for each of the rest; every byte of it maybe 0xFF and stuffed. */
    return 1024 + mcu_count * (half ? 6 : 3) * 2 * ((22 + 63 * 26 + 7) / 8);
}

FX_IMAGE_API fx_image_status fx_image_jpeg_encode(const fx_image_source *source, const fx_image_jpeg_options *options,
                                                  const fx_image_writer *writer) {
    if (!writer || !writer->write || !source) return FX_IMAGE_INVALID_ARGUMENT;
    /* In the order the first writer checked. */
    if (source->width == 0 || source->height == 0) return FX_IMAGE_EMPTY_IMAGE;
    if (source->width > 65535 || source->height > 65535) return FX_IMAGE_TOO_LARGE;
    fx_image_status status = fx_source_check(source);
    if (status != FX_IMAGE_OK) return status;
    const unsigned quality = options ? options->quality : 90;
    const int half = !options || options->chroma == FX_IMAGE_CHROMA_HALF;
    if (options && options->chroma != FX_IMAGE_CHROMA_HALF && options->chroma != FX_IMAGE_CHROMA_FULL)
        return FX_IMAGE_INVALID_ARGUMENT;

    uint8_t luma_table[64], chroma_table[64];
    fx_jw_scaled(fx_jw_luma_table, quality, luma_table);
    fx_jw_scaled(fx_jw_chroma_table, quality, chroma_table);

    fx_jw bit_writer;
    bit_writer.writer = writer;
    bit_writer.held_bits = 0;
    bit_writer.held_count = 0;
    bit_writer.used = 0;
    bit_writer.failed = 0;

    /* The start, and JFIF's marker: version 1.1, no density, no thumbnail. */
    static const uint8_t start[20] = {0xFF, 0xD8, 0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0};
    fx_jw_bytes(&bit_writer, start, sizeof start);
    /* The quantisation tables, in the order the coefficients are sent. */
    {
        uint8_t quantisation_segment[4 + 2 * 65] = {0xFF, 0xDB, 0, 2 + 2 * 65};
        quantisation_segment[4] = 0;
        quantisation_segment[4 + 65] = 1;
        for (unsigned zigzag_index = 0; zigzag_index < 64; zigzag_index++) {
            quantisation_segment[5 + zigzag_index] = luma_table[fx_jpeg_natural[zigzag_index]];
            quantisation_segment[5 + 65 + zigzag_index] = chroma_table[fx_jpeg_natural[zigzag_index]];
        }
        fx_jw_bytes(&bit_writer, quantisation_segment, sizeof quantisation_segment);
    }
    /* The frame. */
    {
        uint8_t frame_header[19] = {0xFF, 0xC0, 0, 17, 8};
        frame_header[5] = (uint8_t)(source->height >> 8);
        frame_header[6] = (uint8_t)source->height;
        frame_header[7] = (uint8_t)(source->width >> 8);
        frame_header[8] = (uint8_t)source->width;
        const uint8_t components[10] = {3, 1, (uint8_t)(half ? 0x22 : 0x11), 0, 2, 0x11, 1, 3, 0x11, 1};
        FX_MEMCPY(frame_header + 9, components, 10);
        fx_jw_bytes(&bit_writer, frame_header, sizeof frame_header);
    }
    /* The four Huffman tables. */
    {
        const uint8_t *counts[4] = {fx_jw_dc_luma_counts, fx_jw_ac_luma_counts, fx_jw_dc_chroma_counts,
                                    fx_jw_ac_chroma_counts};
        const uint8_t *symbols[4] = {fx_jw_dc_symbols, fx_jw_ac_luma_symbols, fx_jw_dc_symbols,
                                     fx_jw_ac_chroma_symbols};
        const unsigned lengths[4] = {12, 162, 12, 162};
        const uint8_t ids[4] = {0x00, 0x10, 0x01, 0x11};
        unsigned length = 2;
        for (int table = 0; table < 4; table++) length += 1 + 16 + lengths[table];
        uint8_t huffman_header[4] = {0xFF, 0xC4, (uint8_t)(length >> 8), (uint8_t)length};
        fx_jw_bytes(&bit_writer, huffman_header, 4);
        for (int table = 0; table < 4; table++) {
            fx_jw_bytes(&bit_writer, &ids[table], 1);
            fx_jw_bytes(&bit_writer, counts[table], 16);
            fx_jw_bytes(&bit_writer, symbols[table], lengths[table]);
        }
    }
    /* The one scan. */
    static const uint8_t sos[14] = {0xFF, 0xDA, 0, 12, 3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0};
    fx_jw_bytes(&bit_writer, sos, sizeof sos);

    fx_jw_codes dc_luma, dc_chroma, ac_luma, ac_chroma;
    fx_jw_codes_of(&dc_luma, fx_jw_dc_luma_counts, fx_jw_dc_symbols);
    fx_jw_codes_of(&dc_chroma, fx_jw_dc_chroma_counts, fx_jw_dc_symbols);
    fx_jw_codes_of(&ac_luma, fx_jw_ac_luma_counts, fx_jw_ac_luma_symbols);
    fx_jw_codes_of(&ac_chroma, fx_jw_ac_chroma_counts, fx_jw_ac_chroma_symbols);

    float luma_quantisers[64], chroma_quantisers[64];
    for (unsigned index = 0; index < 64; index++)
        luma_quantisers[index] = (float)luma_table[index], chroma_quantisers[index] = (float)chroma_table[index];

    /* basis_transposed[sample] holds basis[frequency][sample] for the eight frequencies. */
    fx_f8 basis_transposed[8];
    for (unsigned sample = 0; sample < 8; sample++) {
        float column[8];
        for (unsigned frequency = 0; frequency < 8; frequency++) column[frequency] = fx_fdct_basis(frequency, sample);
        basis_transposed[sample] = fx_f8_load(column);
    }

    const unsigned side = half ? 16 : 8;
    const size_t bytes_per_pixel = fx_source_bpp(source);
    int32_t previous_dc[3] = {0, 0, 0};
    /* One MCU's three planes, level-shifted; past the picture's right and
     * bottom edge, its last column and row again. */
    float planes[3][16 * 16];
    float block[64];
    const fx_f8 luma_from_red = fx_f8_splat(0.299f), luma_from_green = fx_f8_splat(0.587f),
                luma_from_blue = fx_f8_splat(0.114f), luma_offset = fx_f8_splat(-128.0f);
    const fx_f8 chroma_blue_from_red = fx_f8_splat(-0.168736f), chroma_blue_from_green = fx_f8_splat(-0.331264f),
                chroma_blue_from_blue = fx_f8_splat(0.5f);
    const fx_f8 chroma_red_from_red = fx_f8_splat(0.5f), chroma_red_from_green = fx_f8_splat(-0.418688f),
                chroma_red_from_blue = fx_f8_splat(-0.081312f);

    for (uint32_t mcu_top = 0; mcu_top < source->height; mcu_top += side) {
        for (uint32_t mcu_left = 0; mcu_left < source->width; mcu_left += side) {
            for (unsigned offset_y = 0; offset_y < side; offset_y++) {
                uint32_t pixel_y = mcu_top + offset_y < source->height ? mcu_top + offset_y : source->height - 1;
                const uint8_t *source_row = fx_source_row(source, pixel_y);
                for (unsigned offset_x = 0; offset_x < side; offset_x += 8) {
                    float red[8], green[8], blue[8];
                    if (mcu_left + offset_x + 8 <= source->width) {
                        const uint8_t *pixels = source_row + (size_t)(mcu_left + offset_x) * bytes_per_pixel;
                        for (unsigned lane = 0; lane < 8; lane++) {
                            red[lane] = (float)pixels[lane * bytes_per_pixel];
                            green[lane] = (float)pixels[lane * bytes_per_pixel + 1];
                            blue[lane] = (float)pixels[lane * bytes_per_pixel + 2];
                        }
                    } else {
                        for (unsigned lane = 0; lane < 8; lane++) {
                            uint32_t pixel_x = mcu_left + offset_x + lane < source->width ? mcu_left + offset_x + lane
                                                                                          : source->width - 1;
                            const uint8_t *pixel = source_row + (size_t)pixel_x * bytes_per_pixel;
                            red[lane] = (float)pixel[0];
                            green[lane] = (float)pixel[1];
                            blue[lane] = (float)pixel[2];
                        }
                    }
                    fx_f8 red_vector = fx_f8_load(red), green_vector = fx_f8_load(green),
                          blue_vector = fx_f8_load(blue);
                    /* 0.299 red + 0.587 green + 0.114 blue - 128, left to right; a
                     * difference is the sum with the other negated, exactly. */
                    fx_f8 luma = fx_f8_add(fx_f8_add(fx_f8_add(fx_f8_mul(luma_from_red, red_vector),
                                                               fx_f8_mul(luma_from_green, green_vector)),
                                                     fx_f8_mul(luma_from_blue, blue_vector)),
                                           luma_offset);
                    fx_f8 chroma_blue = fx_f8_add(fx_f8_add(fx_f8_mul(chroma_blue_from_red, red_vector),
                                                            fx_f8_mul(chroma_blue_from_green, green_vector)),
                                                  fx_f8_mul(chroma_blue_from_blue, blue_vector));
                    fx_f8 chroma_red = fx_f8_add(fx_f8_add(fx_f8_mul(chroma_red_from_red, red_vector),
                                                           fx_f8_mul(chroma_red_from_green, green_vector)),
                                                 fx_f8_mul(chroma_red_from_blue, blue_vector));
                    fx_f8_store(luma, &planes[0][offset_y * 16 + offset_x]);
                    fx_f8_store(chroma_blue, &planes[1][offset_y * 16 + offset_x]);
                    fx_f8_store(chroma_red, &planes[2][offset_y * 16 + offset_x]);
                }
            }
            if (half) {
                static const unsigned block_offsets[4][2] = {{0, 0}, {8, 0}, {0, 8}, {8, 8}};
                for (int luma_block = 0; luma_block < 4; luma_block++) {
                    for (unsigned block_y = 0; block_y < 8; block_y++)
                        for (unsigned block_x = 0; block_x < 8; block_x++) {
                            /* 0 + sample, times 1: sample itself. */
                            float sample = 0.0f;
                            const unsigned *offset = block_offsets[luma_block];
                            sample += planes[0][(offset[1] + block_y) * 16 + offset[0] + block_x];
                            block[block_y * 8 + block_x] = sample;
                        }
                    fx_jw_block(&bit_writer, block, basis_transposed, luma_quantisers, &previous_dc[0], &dc_luma,
                                &ac_luma);
                }
                for (int component = 1; component < 3; component++) {
                    for (unsigned block_y = 0; block_y < 8; block_y++)
                        for (unsigned block_x = 0; block_x < 8; block_x++) {
                            const float *square = &planes[component][(block_y * 2) * 16 + block_x * 2];
                            float sample = 0.0f;
                            sample += square[0];
                            sample += square[1];
                            sample += square[16];
                            sample += square[17];
                            block[block_y * 8 + block_x] = sample * 0.25f;
                        }
                    fx_jw_block(&bit_writer, block, basis_transposed, chroma_quantisers, &previous_dc[component],
                                &dc_chroma, &ac_chroma);
                }
            } else {
                for (int component = 0; component < 3; component++) {
                    for (unsigned block_y = 0; block_y < 8; block_y++)
                        for (unsigned block_x = 0; block_x < 8; block_x++) {
                            float sample = 0.0f;
                            sample += planes[component][block_y * 16 + block_x];
                            block[block_y * 8 + block_x] = sample;
                        }
                    fx_jw_block(&bit_writer, block, basis_transposed, component ? chroma_quantisers : luma_quantisers,
                                &previous_dc[component], component ? &dc_chroma : &dc_luma,
                                component ? &ac_chroma : &ac_luma);
                }
            }
            if (bit_writer.used > FX_JW_BUFFER - 4096) {
                fx_jw_flush_buffer(&bit_writer);
                if (bit_writer.failed) return FX_IMAGE_WRITE_FAILED;
            }
        }
    }
    fx_jw_finish(&bit_writer);
    static const uint8_t end[2] = {0xFF, 0xD9};
    fx_jw_bytes(&bit_writer, end, 2);
    fx_jw_flush_buffer(&bit_writer);
    return bit_writer.failed ? FX_IMAGE_WRITE_FAILED : FX_IMAGE_OK;
}
