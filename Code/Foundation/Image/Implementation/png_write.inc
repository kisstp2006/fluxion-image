/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* PNG, written: eight bits a channel, RGB or RGBA, not interlaced.
 *
 * A row mostly of runs is left unfiltered; any other gets whichever of the
 * five filters leaves it smallest by the usual measure, the sum of its bytes
 * taken as signed. The rows are deflated (deflate.inc) into IDAT chunks of
 * up to half a MiB.
 *
 * Included into fluxion_image.c, after deflate.inc. */

/* Where things sit in the scratch. */
typedef struct fx_png_writing {
    size_t row_bytes; /* bytes in a row of the picture written, without its filter byte */
    size_t raw_bytes; /* the rows, each behind its filter byte */
    size_t channels;  /* in the file: 3 or 4 */
    size_t deflate_at, stage_at, raw_at, rows_at, total;
} fx_png_writing;

static FX_ALWAYS_INLINE size_t fx_align64(size_t size) { return (size + 63) & ~(size_t)63; }

static size_t fx_source_bpp(const fx_image_source *source) { return source->format == FX_IMAGE_RGB8 ? 3 : 4; }

/* The checks both writers make on what they are handed. */
static fx_image_status fx_source_check(const fx_image_source *source) {
    if (!source) return FX_IMAGE_INVALID_ARGUMENT;
    if (source->format != FX_IMAGE_RGBA8 && source->format != FX_IMAGE_RGB8) return FX_IMAGE_INVALID_ARGUMENT;
    if (source->origin != FX_IMAGE_TOP_LEFT && source->origin != FX_IMAGE_BOTTOM_LEFT) return FX_IMAGE_INVALID_ARGUMENT;
    if (source->width == 0 || source->height == 0) return FX_IMAGE_EMPTY_IMAGE;
    const uint64_t row_bytes = (uint64_t)source->width * fx_source_bpp(source);
    if (source->row_pitch < row_bytes) return FX_IMAGE_PIXELS_TOO_SHORT;
    /* row_pitch * (height - 1) + row_bytes, without overflowing. */
    if (source->height > 1 && source->row_pitch > (UINT64_MAX - row_bytes) / (source->height - 1))
        return FX_IMAGE_PIXELS_TOO_SHORT;
    if (source->pixels_size < source->row_pitch * (source->height - 1) + row_bytes) return FX_IMAGE_PIXELS_TOO_SHORT;
    if (!source->pixels) return FX_IMAGE_INVALID_ARGUMENT;
    return FX_IMAGE_OK;
}

/* Row pixel_y of the picture, counted from the top. */
static FX_ALWAYS_INLINE const uint8_t *fx_source_row(const fx_image_source *source, uint32_t pixel_y) {
    uint32_t stored_row = source->origin == FX_IMAGE_BOTTOM_LEFT ? source->height - 1 - pixel_y : pixel_y;
    return (const uint8_t *)source->pixels + (size_t)stored_row * (size_t)source->row_pitch;
}

static fx_image_status fx_png_writing_of(const fx_image_source *source, const fx_image_png_options *options,
                                         fx_png_writing *writing) {
    fx_image_status status = fx_source_check(source);
    if (status != FX_IMAGE_OK) return status;
    writing->channels = source->format == FX_IMAGE_RGBA8 && options && options->keep_alpha ? 4 : 3;
    const uint64_t row_bytes = (uint64_t)source->width * writing->channels;
    const uint64_t raw_bytes = (row_bytes + 1) * source->height;
    /* DEFLATE's stream is counted in int32 here, and a PNG's rows in uint32. */
    if (raw_bytes > (uint64_t)INT32_MAX - 64) return FX_IMAGE_TOO_LARGE;
    writing->row_bytes = (size_t)row_bytes;
    writing->raw_bytes = (size_t)raw_bytes;
    writing->deflate_at = 0;
    writing->stage_at = fx_align64(sizeof(fx_deflate));
    writing->raw_at = writing->stage_at + fx_align64(8 + FX_DEFLATE_STAGE + 8);
    writing->rows_at = writing->raw_at + fx_align64(writing->raw_bytes + 8);
    /* Two rows of the picture as the file has it, the one before and this
     * one, each behind eight bytes of nought for the filters to look left
     * into; and the row of nought above the first. */
    const size_t padded = fx_align64(8 + writing->row_bytes);
    writing->total = writing->rows_at + 3 * padded;
    return FX_IMAGE_OK;
}

/* The sum of the bytes as signed: how well a filtered row may compress. */
static FX_ALWAYS_INLINE uint64_t fx_signed_sum(const uint8_t *bytes, size_t length) {
    uint64_t sum = 0;
    size_t index = 0;
#if FX_SSE2
    __m128i accumulator = _mm_setzero_si128();
    const __m128i zero = _mm_setzero_si128();
    for (; index + 16 <= length; index += 16) {
        __m128i loaded = _mm_loadu_si128((const __m128i *)(bytes + index));
        accumulator = _mm_add_epi64(accumulator, _mm_sad_epu8(_mm_min_epu8(loaded, _mm_sub_epi8(zero, loaded)), zero));
    }
    sum = (uint64_t)_mm_cvtsi128_si64(accumulator) +
          (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(accumulator, accumulator));
#endif
    for (; index < length; index++) sum += bytes[index] < 128 ? bytes[index] : 256 - bytes[index];
    return sum;
}

/* How many of a row's bytes are the same as the pixel's to the left. */
static FX_ALWAYS_INLINE size_t fx_png_run_bytes(const uint8_t *current, size_t length, size_t bytes_per_pixel) {
    size_t same = 0, index = bytes_per_pixel;
#if FX_SSE2
    for (; index + 16 <= length; index += 16) {
        __m128i equal = _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(current + index)),
                                       _mm_loadu_si128((const __m128i *)(current + index - bytes_per_pixel)));
        unsigned mask = (unsigned)_mm_movemask_epi8(equal);
        mask = mask - ((mask >> 1) & 0x5555u);
        mask = (mask & 0x3333u) + ((mask >> 2) & 0x3333u);
        mask = (mask + (mask >> 4)) & 0x0F0Fu;
        same += (mask + (mask >> 8)) & 0x1Fu;
    }
#endif
    for (; index < length; index++) same += current[index] == current[index - bytes_per_pixel];
    return same;
}

/* Filter `current` (which has bytes_per_pixel bytes of nought before it, as
 * `above` has) by filter filter_type into filtered. */
static FX_ALWAYS_INLINE void fx_png_filter(unsigned filter_type, const uint8_t *current, const uint8_t *above, size_t length,
                                   size_t bytes_per_pixel, uint8_t *filtered) {
    const uint8_t *left = current - bytes_per_pixel, *above_left = above - bytes_per_pixel;
    switch (filter_type) {
    case 0: FX_MEMCPY(filtered, current, length); break;
    case 1:
        for (size_t index = 0; index < length; index++) filtered[index] = (uint8_t)(current[index] - left[index]);
        break;
    case 2:
        for (size_t index = 0; index < length; index++) filtered[index] = (uint8_t)(current[index] - above[index]);
        break;
    case 3:
        for (size_t index = 0; index < length; index++)
            filtered[index] = (uint8_t)(current[index] - ((left[index] + above[index]) >> 1));
        break;
    default:
        for (size_t index = 0; index < length; index++)
            filtered[index] = (uint8_t)(current[index] - fx_paeth(left[index], above[index], above_left[index]));
        break;
    }
}

typedef struct fx_png_drain_context {
    const fx_image_writer *writer;
} fx_png_drain_context;

/* Hand what is staged out as one IDAT chunk: the eight bytes before the
 * stage and the four after it are kept for its length, type and CRC. */
static fx_image_status fx_png_drain(void *context, const uint8_t *bytes, size_t length) {
    const fx_png_drain_context *drain_context = (const fx_png_drain_context *)context;
    if (length == 0) return FX_IMAGE_OK;
    uint8_t *chunk = (uint8_t *)bytes - 8;
    chunk[0] = (uint8_t)(length >> 24);
    chunk[1] = (uint8_t)(length >> 16);
    chunk[2] = (uint8_t)(length >> 8);
    chunk[3] = (uint8_t)length;
    chunk[4] = 'I', chunk[5] = 'D', chunk[6] = 'A', chunk[7] = 'T';
    uint32_t crc = fx_crc32_update(0, chunk + 4, 4 + length);
    uint8_t *chunk_end = (uint8_t *)bytes + length;
    chunk_end[0] = (uint8_t)(crc >> 24);
    chunk_end[1] = (uint8_t)(crc >> 16);
    chunk_end[2] = (uint8_t)(crc >> 8);
    chunk_end[3] = (uint8_t)crc;
    int write_result = drain_context->writer->write(drain_context->writer->context, chunk, 12 + length);
    return write_result == 0 ? FX_IMAGE_OK : FX_IMAGE_WRITE_FAILED;
}

static void fx_put_be32(uint8_t *destination, uint32_t value) {
    destination[0] = (uint8_t)(value >> 24);
    destination[1] = (uint8_t)(value >> 16);
    destination[2] = (uint8_t)(value >> 8);
    destination[3] = (uint8_t)value;
}

FX_IMAGE_API fx_image_status fx_image_png_encode_scratch(const fx_image_source *source, const fx_image_png_options *options,
                                                          uint64_t *scratch_size) {
    if (!scratch_size) return FX_IMAGE_INVALID_ARGUMENT;
    *scratch_size = 0;
    fx_png_writing writing;
    fx_image_status status = fx_png_writing_of(source, options, &writing);
    if (status != FX_IMAGE_OK) return status;
    *scratch_size = fx_scratch_padded(writing.total);
    return FX_IMAGE_OK;
}

FX_IMAGE_API uint64_t fx_image_png_encode_bound(const fx_image_source *source, const fx_image_png_options *options) {
    fx_png_writing writing;
    if (fx_png_writing_of(source, options, &writing) != FX_IMAGE_OK) return 0;
    /* Every block costs no more than stored would, and every block but the
     * last holds 32 Ki symbols of at least a byte each. */
    uint64_t deflated = (uint64_t)writing.raw_bytes + 11 * ((uint64_t)writing.raw_bytes / 32767 + 1) + 6;
    uint64_t chunks = deflated / (FX_DEFLATE_STAGE_LOW) + 1;
    return 8 + 25 + 12 + deflated + 12 * chunks;
}

FX_IMAGE_API fx_image_status fx_image_png_encode(const fx_image_source *source, const fx_image_png_options *options,
                                                 void *scratch_memory, const fx_image_writer *writer) {
    if (!writer || !writer->write || !scratch_memory) return FX_IMAGE_INVALID_ARGUMENT;
    fx_png_writing writing;
    fx_image_status status = fx_png_writing_of(source, options, &writing);
    if (status != FX_IMAGE_OK) return status;
    uint8_t *scratch = fx_scratch_aligned(scratch_memory, writing.total);
    const size_t source_bytes_per_pixel = fx_source_bpp(source), bytes_per_pixel = writing.channels,
                 row_bytes = writing.row_bytes;

    /* The rows, filtered. */
    uint8_t *raw = scratch + writing.raw_at;
    const size_t padded = fx_align64(8 + row_bytes);
    uint8_t *zero_row = scratch + writing.rows_at;
    uint8_t *rows[2] = {zero_row + padded, zero_row + 2 * padded};
    FX_MEMSET(zero_row, 0, 8 + row_bytes);
    FX_MEMSET(rows[0], 0, 8);
    FX_MEMSET(rows[1], 0, 8);
    const uint8_t *above = zero_row + 8;
    for (uint32_t pixel_y = 0; pixel_y < source->height; pixel_y++) {
        const uint8_t *source_row = fx_source_row(source, pixel_y);
        uint8_t *current = rows[pixel_y & 1] + 8;
        if (source_bytes_per_pixel == bytes_per_pixel) {
            FX_MEMCPY(current, source_row, row_bytes);
        } else {
            size_t pixel_x = 0;
            for (; pixel_x + 1 < source->width; pixel_x++)
                FX_MEMCPY(current + pixel_x * 3, source_row + pixel_x * 4, 4); /* the fourth is overwritten */
            FX_MEMCPY(current + pixel_x * 3, source_row + pixel_x * 4, 3);
        }
        uint8_t *filtered = raw + (size_t)pixel_y * (row_bytes + 1);
        /* A row mostly of runs - flat colour, nothing - is left as it is:
         * DEFLATE finds its repeats better unfiltered than any filter makes
         * them. Any other gets the filter that leaves it smallest, tried
         * into the row's place in raw, then written again with the one
         * chosen. */
        unsigned best_filter = 0;
        if (fx_png_run_bytes(current, row_bytes, bytes_per_pixel) * 4 < row_bytes * 3) {
            uint64_t best_sum = UINT64_MAX;
            for (unsigned filter_type = 0; filter_type < 5; filter_type++) {
                fx_png_filter(filter_type, current, above, row_bytes, bytes_per_pixel, filtered + 1);
                uint64_t sum = fx_signed_sum(filtered + 1, row_bytes);
                if (sum < best_sum) best_sum = sum, best_filter = filter_type;
            }
        }
        filtered[0] = (uint8_t)best_filter;
        if (best_filter != 4) fx_png_filter(best_filter, current, above, row_bytes, bytes_per_pixel, filtered + 1);
        above = current;
    }

    /* The signature and the header. */
    uint8_t header[8 + 25];
    FX_MEMCPY(header, fx_png_signature, 8);
    fx_put_be32(header + 8, 13);
    FX_MEMCPY(header + 12, "IHDR", 4);
    fx_put_be32(header + 16, source->width);
    fx_put_be32(header + 20, source->height);
    header[24] = 8;                            /* bits a channel */
    header[25] = bytes_per_pixel == 4 ? 6 : 2; /* RGBA, or RGB */
    header[26] = header[27] = header[28] = 0;
    fx_put_be32(header + 29, fx_crc32_update(0, header + 12, 17));
    if (writer->write(writer->context, header, sizeof header) != 0) return FX_IMAGE_WRITE_FAILED;

    fx_deflate *deflater = (fx_deflate *)(scratch + writing.deflate_at);
    int level = options ? options->level : 0;
    fx_deflate_init(deflater, scratch + writing.stage_at + 8, level);
    fx_png_drain_context context = {writer};
    status = fx_deflate_stream(deflater, raw, writing.raw_bytes, level >= 1 && level <= 2 ? 1 : level >= 7 ? 3 : 2,
                               fx_png_drain, &context);
    if (status != FX_IMAGE_OK) return status;
    status = fx_png_drain(&context, deflater->stage, deflater->staged);
    if (status != FX_IMAGE_OK) return status;

    static const uint8_t end[12] = {0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
    if (writer->write(writer->context, end, sizeof end) != 0) return FX_IMAGE_WRITE_FAILED;
    return FX_IMAGE_OK;
}
