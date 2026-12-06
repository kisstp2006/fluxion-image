/* SPDX-License-Identifier: BSD-2-Clause */
/* Fluxion Image: the C core. One translation unit, so every hot loop is
 * visible to the optimiser whole. Nothing here calls the C library: memcpy
 * and memset are the compiler's builtins, so it builds for a browser with
 * no libc as well. */

#include "fluxion_image.h"

#if defined(__GNUC__) || defined(__clang__)
# define FX_INLINE inline __attribute__((always_inline))
# define FX_LIKELY(condition) __builtin_expect(!!(condition), 1)
# define FX_UNLIKELY(condition) __builtin_expect(!!(condition), 0)
# define FX_MEMCPY(destination, source, size) __builtin_memcpy((destination), (source), (size))
# define FX_MEMSET(destination, value, size) __builtin_memset((destination), (value), (size))
#else
# include <string.h>
# define FX_INLINE __forceinline
# define FX_LIKELY(condition) (condition)
# define FX_UNLIKELY(condition) (condition)
# define FX_MEMCPY(destination, source, size) memcpy((destination), (source), (size))
# define FX_MEMSET(destination, value, size) memset((destination), (value), (size))
#endif

#if !defined(FX_IMAGE_NO_SIMD) && (defined(__SSE2__) || defined(_M_X64))
# include <emmintrin.h>
# define FX_SSE2 1
#endif

static FX_INLINE uint64_t fx_load64(const void *source) {
    uint64_t value;
    FX_MEMCPY(&value, source, 8);
    return value;
}
static FX_INLINE void fx_store64(void *destination, uint64_t value) { FX_MEMCPY(destination, &value, 8); }
static FX_INLINE uint32_t fx_load32(const void *source) {
    uint32_t value;
    FX_MEMCPY(&value, source, 4);
    return value;
}
static FX_INLINE void fx_store32(void *destination, uint32_t value) { FX_MEMCPY(destination, &value, 4); }

static FX_INLINE int fx_little_endian(void) {
    const uint16_t one = 1;
    return *(const uint8_t *)&one == 1;
}

static FX_INLINE uint64_t fx_load64le(const uint8_t *source) {
    if (fx_little_endian()) return fx_load64(source);
    uint64_t value = 0;
    for (int byte_index = 7; byte_index >= 0; byte_index--) value = value << 8 | source[byte_index];
    return value;
}

static FX_INLINE uint32_t fx_be32(const uint8_t *source) {
    return (uint32_t)source[0] << 24 | (uint32_t)source[1] << 16 | (uint32_t)source[2] << 8 | source[3];
}
static FX_INLINE uint16_t fx_be16(const uint8_t *source) { return (uint16_t)(source[0] << 8 | source[1]); }

#include "crc_tables.inc"

static uint32_t fx_crc32_update(uint32_t crc, const uint8_t *bytes, size_t length) {
    crc = ~crc;
    while (length >= 8) {
        uint32_t first_word =
            (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
        first_word ^= crc;
        crc = fx_crc_table[7][first_word & 0xFF] ^ fx_crc_table[6][(first_word >> 8) & 0xFF] ^
              fx_crc_table[5][(first_word >> 16) & 0xFF] ^ fx_crc_table[4][first_word >> 24] ^
              fx_crc_table[3][bytes[4]] ^ fx_crc_table[2][bytes[5]] ^ fx_crc_table[1][bytes[6]] ^
              fx_crc_table[0][bytes[7]];
        bytes += 8;
        length -= 8;
    }
    while (length--) crc = (crc >> 8) ^ fx_crc_table[0][(crc ^ *bytes++) & 0xFF];
    return ~crc;
}

#include "inflate.inc"

/* ------------------------------------------------------------------ common */

#define FX_DEFAULT_MAX_PIXELS (UINT64_C(64) << 20)

static const uint8_t fx_png_signature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
static const uint8_t fx_jpeg_signature[3] = {0xFF, 0xD8, 0xFF};

FX_IMAGE_API uint32_t fx_image_abi_version(void) { return FX_IMAGE_ABI_VERSION; }

FX_IMAGE_API fx_image_decode_options fx_image_default_decode_options(void) {
    fx_image_decode_options defaults;
    defaults.max_pixels = FX_DEFAULT_MAX_PIXELS;
    defaults.verify_checksums = 1;
    return defaults;
}

static fx_image_decode_options fx_options_or_default(const fx_image_decode_options *options) {
    return options ? *options : fx_image_default_decode_options();
}

static int fx_starts_with(const uint8_t *bytes, size_t length, const uint8_t *prefix, size_t prefix_length) {
    if (length < prefix_length) return 0;
    for (size_t byte_index = 0; byte_index < prefix_length; byte_index++)
        if (bytes[byte_index] != prefix[byte_index]) return 0;
    return 1;
}

static FX_INLINE size_t fx_align8(size_t size) { return (size + 7) & ~(size_t)7; }

/* Scratch is the caller's, and may sit at any address: a plan asks for
 * fifteen bytes more than the work needs, and the work starts at the first
 * multiple of sixteen in it, where its tables and floats may be read whole. */
static FX_INLINE uint64_t fx_scratch_padded(uint64_t size) { return size ? size + 15 : 0; }
/* No scratch asked for, none touched: an empty one may be any pointer. */
static FX_INLINE uint8_t *fx_scratch_aligned(void *scratch, uint64_t scratch_size) {
    if (!scratch || !scratch_size) return NULL;
    return (uint8_t *)scratch + ((16 - ((uintptr_t)scratch & 15)) & 15);
}

/* -------------------------------------------------------------------- PNG */

enum { FX_GREY = 0, FX_RGB = 2, FX_PALETTE = 3, FX_GREY_ALPHA = 4, FX_RGBA = 6 };

typedef struct fx_png_header {
    uint32_t width, height;
    uint8_t bit_depth, colour_type, interlace_method;
} fx_png_header;

static unsigned fx_png_channels(unsigned colour_type) {
    switch (colour_type) {
    case FX_GREY:
    case FX_PALETTE: return 1;
    case FX_GREY_ALPHA: return 2;
    case FX_RGB: return 3;
    default: return 4;
    }
}

static int fx_png_allows(unsigned colour_type, unsigned bit_depth) {
    switch (colour_type) {
    case FX_GREY: return bit_depth == 1 || bit_depth == 2 || bit_depth == 4 || bit_depth == 8 || bit_depth == 16;
    case FX_PALETTE: return bit_depth == 1 || bit_depth == 2 || bit_depth == 4 || bit_depth == 8;
    default: return bit_depth == 8 || bit_depth == 16;
    }
}

typedef struct fx_chunks {
    const uint8_t *bytes;
    size_t length, position;
    int verify_checksums;
} fx_chunks;

typedef struct fx_chunk {
    const uint8_t *kind;
    const uint8_t *data;
    uint32_t length;
} fx_chunk;

/* 1 with a chunk, 0 at the end, or an error. */
static int fx_chunks_next(fx_chunks *chunks, fx_chunk *chunk, fx_image_status *status) {
    if (chunks->position >= chunks->length) return 0;
    if (chunks->length - chunks->position < 12) {
        *status = FX_IMAGE_TRUNCATED;
        return -1;
    }
    uint32_t length = fx_be32(chunks->bytes + chunks->position);
    if (length > chunks->length - chunks->position - 12) {
        *status = FX_IMAGE_TRUNCATED;
        return -1;
    }
    const uint8_t *kind = chunks->bytes + chunks->position + 4;
    const uint8_t *data = kind + 4;
    if (chunks->verify_checksums) {
        uint32_t crc = fx_crc32_update(0, kind, 4 + (size_t)length);
        if (crc != fx_be32(data + length)) {
            *status = FX_IMAGE_BAD_CHECKSUM;
            return -1;
        }
    }
    chunks->position += 12 + (size_t)length;
    chunk->kind = kind;
    chunk->data = data;
    chunk->length = length;
    return 1;
}

static FX_INLINE int fx_is(const uint8_t *kind, const char *name) {
    return kind[0] == (uint8_t)name[0] && kind[1] == (uint8_t)name[1] && kind[2] == (uint8_t)name[2] &&
           kind[3] == (uint8_t)name[3];
}

static fx_image_status fx_png_header_read(fx_chunks *chunks, fx_png_header *header) {
    fx_chunk first;
    fx_image_status status = FX_IMAGE_OK;
    int result = fx_chunks_next(chunks, &first, &status);
    if (result < 0) return status;
    if (result == 0) return FX_IMAGE_TRUNCATED;
    if (!fx_is(first.kind, "IHDR") || first.length < 13) return FX_IMAGE_BAD_HEADER;
    header->width = fx_be32(first.data);
    header->height = fx_be32(first.data + 4);
    header->bit_depth = first.data[8];
    header->colour_type = first.data[9];
    if (header->colour_type != FX_GREY && header->colour_type != FX_RGB && header->colour_type != FX_PALETTE &&
        header->colour_type != FX_GREY_ALPHA && header->colour_type != FX_RGBA)
        return FX_IMAGE_UNSUPPORTED_COLOUR;
    if (first.data[10] != 0 || first.data[11] != 0) return FX_IMAGE_BAD_HEADER;
    if (header->width == 0 || header->height == 0) return FX_IMAGE_BAD_HEADER;
    if (!fx_png_allows(header->colour_type, header->bit_depth)) return FX_IMAGE_BAD_HEADER;
    header->interlace_method = first.data[12];
    return FX_IMAGE_OK;
}

static uint64_t fx_png_stride(const fx_png_header *header) {
    return ((uint64_t)header->width * fx_png_channels(header->colour_type) * header->bit_depth + 7) / 8;
}

#define FX_PLAN_MAGIC UINT64_C(0x46584D47504C414E) /* "FXMGPLAN" */

FX_IMAGE_API fx_image_status fx_image_png_plan(const void *input_bytes, size_t length,
                                               const fx_image_decode_options *options, fx_image_plan *plan) {
    const uint8_t *bytes = (const uint8_t *)input_bytes;
    if (!plan || (!bytes && length)) return FX_IMAGE_INVALID_ARGUMENT;
    FX_MEMSET(plan, 0, sizeof *plan);
    fx_image_decode_options resolved_options = fx_options_or_default(options);
    if (!fx_starts_with(bytes, length, fx_png_signature, 8)) return FX_IMAGE_NOT_A_PNG;

    fx_chunks chunks = {bytes, length, 8, resolved_options.verify_checksums != 0};
    fx_png_header header;
    fx_image_status status = fx_png_header_read(&chunks, &header);
    if (status != FX_IMAGE_OK) return status;
    if (header.interlace_method != 0) return FX_IMAGE_UNSUPPORTED_INTERLACE;
    uint64_t pixel_count = (uint64_t)header.width * header.height;
    if (pixel_count > resolved_options.max_pixels) return FX_IMAGE_IMAGE_TOO_LARGE;
    if (pixel_count > (uint64_t)SIZE_MAX / 4) return FX_IMAGE_IMAGE_TOO_LARGE;

    uint64_t idat_length = 0, idat_chunks = 0;
    int has_palette = 0;
    fx_chunk chunk;
    int result;
    while ((result = fx_chunks_next(&chunks, &chunk, &status)) > 0) {
        if (fx_is(chunk.kind, "IEND")) break;
        if (fx_is(chunk.kind, "IDAT")) {
            idat_length += chunk.length;
            idat_chunks++;
        } else if (fx_is(chunk.kind, "PLTE")) {
            if (chunk.length % 3 != 0 || chunk.length > 256 * 3) return FX_IMAGE_CORRUPT_IMAGE_DATA;
            has_palette = chunk.length > 0;
        } else if (fx_is(chunk.kind, "tRNS")) {
            switch (header.colour_type) {
            case FX_PALETTE:
                if (chunk.length > 256) return FX_IMAGE_CORRUPT_IMAGE_DATA;
                break;
            case FX_GREY:
                if (chunk.length < 2) return FX_IMAGE_CORRUPT_IMAGE_DATA;
                break;
            case FX_RGB:
                if (chunk.length < 6) return FX_IMAGE_CORRUPT_IMAGE_DATA;
                break;
            default: return FX_IMAGE_CORRUPT_IMAGE_DATA;
            }
        }
    }
    if (result < 0) return status;
    if (idat_length == 0) return FX_IMAGE_MISSING_IMAGE_DATA;
    if (header.colour_type == FX_PALETTE && !has_palette) return FX_IMAGE_MISSING_PALETTE;

    uint64_t stride = fx_png_stride(&header);
    uint64_t inflated_size = (stride + 1) * header.height;
    /* DEFLATE cannot make more than 1032 bytes of each one it is given (a
     * 258-byte match in two bits), so rows the data could never fill are
     * corrupt now, before anything is allocated for them. */
    if (inflated_size / 1032 > idat_length + 64) return FX_IMAGE_CORRUPT_IMAGE_DATA;
    /* The rows, and the image data joined when it is in more than one
     * chunk; one chunk is read where it lies. */
    uint64_t scratch = (idat_chunks > 1 ? fx_align8((size_t)idat_length) : 0) + inflated_size + FX_SLACK;
    if (scratch > (uint64_t)SIZE_MAX) return FX_IMAGE_IMAGE_TOO_LARGE;

    plan->width = header.width;
    plan->height = header.height;
    plan->kind = FX_IMAGE_KIND_PNG;
    plan->pixels_size = pixel_count * 4;
    plan->scratch_size = fx_scratch_padded(scratch);
    plan->internal[0] = FX_PLAN_MAGIC;
    plan->internal[1] = length;
    plan->internal[2] = idat_length;
    plan->internal[3] = (uint64_t)header.bit_depth | (uint64_t)header.colour_type << 8;
    plan->internal[4] = stride;
    plan->internal[5] = inflated_size;
    plan->internal[6] = idat_chunks;
    plan->internal[7] = resolved_options.verify_checksums != 0;
    return FX_IMAGE_OK;
}

/* ---- Undoing the filters: one row, from `in` into `out` - the same row,
 * undone in place, or the picture's own row when it is already RGBA - against
 * the row above, undone already.
 *
 * Every filter is integer arithmetic on bytes, so the vector versions below
 * give exactly what the plain loops give: they only do several bytes, or a
 * whole pixel, at once. A row's bytes past its stride are never written, and
 * never read but from `in` and `previous`, which have the next row or slack
 * after them. */

static FX_INLINE uint8_t fx_paeth(uint8_t left, uint8_t above, uint8_t upper_left) {
    int estimate = (int)left + above - upper_left;
    int distance_left = estimate > left ? estimate - left : left - estimate;
    int distance_above = estimate > above ? estimate - above : above - estimate;
    int distance_upper_left = estimate > upper_left ? estimate - upper_left : upper_left - estimate;
    if (distance_left <= distance_above && distance_left <= distance_upper_left) return left;
    if (distance_above <= distance_upper_left) return above;
    return upper_left;
}

/* The plain loops, from `offset` on: each byte against the one bytes_per_pixel
 * before it, which out already holds. */
static FX_INLINE void fx_sub_tail(uint8_t *out, const uint8_t *in, size_t offset, size_t stride,
                                  size_t bytes_per_pixel) {
    for (; offset < bytes_per_pixel && offset < stride; offset++) out[offset] = in[offset];
    for (; offset < stride; offset++) out[offset] = (uint8_t)(in[offset] + out[offset - bytes_per_pixel]);
}
static FX_INLINE void fx_avg_tail(uint8_t *out, const uint8_t *in, const uint8_t *previous, size_t offset,
                                  size_t stride, size_t bytes_per_pixel) {
    if (offset == 0 && bytes_per_pixel <= 2) {
        /* One or two bytes a pixel: the byte to the left kept in a register
         * rather than read back from what was just written, which costs a
         * store's round trip on every byte. */
        unsigned left0 = 0, left1 = 0;
        if (bytes_per_pixel == 1) {
            for (; offset < stride; offset++) {
                left0 = (in[offset] + ((left0 + previous[offset]) >> 1)) & 0xFF;
                out[offset] = (uint8_t)left0;
            }
            return;
        }
        for (; offset + 2 <= stride; offset += 2) {
            left0 = (in[offset] + ((left0 + previous[offset]) >> 1)) & 0xFF;
            left1 = (in[offset + 1] + ((left1 + previous[offset + 1]) >> 1)) & 0xFF;
            out[offset] = (uint8_t)left0;
            out[offset + 1] = (uint8_t)left1;
        }
        if (offset < stride) out[offset] = (uint8_t)(in[offset] + ((left0 + previous[offset]) >> 1));
        return;
    }
    for (; offset < bytes_per_pixel && offset < stride; offset++)
        out[offset] = (uint8_t)(in[offset] + (previous[offset] >> 1));
    for (; offset < stride; offset++)
        out[offset] = (uint8_t)(in[offset] + (((unsigned)out[offset - bytes_per_pixel] + previous[offset]) >> 1));
}
static FX_INLINE void fx_paeth_tail(uint8_t *out, const uint8_t *in, const uint8_t *previous, size_t offset,
                                    size_t stride, size_t bytes_per_pixel) {
    if (offset == 0 && bytes_per_pixel == 1) {
        uint8_t left = 0, upper_left = 0;
        for (; offset < stride; offset++) {
            uint8_t above = previous[offset];
            left = (uint8_t)(in[offset] + fx_paeth(left, above, upper_left));
            upper_left = above;
            out[offset] = left;
        }
        return;
    }
    for (; offset < bytes_per_pixel && offset < stride; offset++)
        out[offset] = (uint8_t)(in[offset] + previous[offset]);
    for (; offset < stride; offset++)
        out[offset] = (uint8_t)(in[offset] + fx_paeth(out[offset - bytes_per_pixel], previous[offset],
                                                      previous[offset - bytes_per_pixel]));
}

#if FX_SSE2
# if defined(__SSSE3__)
#  include <tmmintrin.h>
# endif
static FX_INLINE __m128i fx_load16(const uint8_t *source) { return _mm_loadu_si128((const __m128i *)source); }
static FX_INLINE void fx_store16(uint8_t *destination, __m128i value) {
    _mm_storeu_si128((__m128i *)destination, value);
}
/* The first twelve bytes only: the four after them may be a row still to be
 * undone. */
static FX_INLINE void fx_store12(uint8_t *destination, __m128i value) {
    _mm_storel_epi64((__m128i *)destination, value);
    fx_store32(destination + 8, (uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(value, 8)));
}
/* Pixels of three bytes, each in the first three bytes of its own register,
 * side by side again. */
static FX_INLINE __m128i fx_join3(__m128i p0, __m128i p1, __m128i p2, __m128i p3) {
    const __m128i three = _mm_setr_epi8(-1, -1, -1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    return _mm_or_si128(_mm_or_si128(_mm_and_si128(p0, three), _mm_slli_si128(_mm_and_si128(p1, three), 3)),
                        _mm_or_si128(_mm_slli_si128(_mm_and_si128(p2, three), 6),
                                     _mm_slli_si128(_mm_and_si128(p3, three), 9)));
}
static FX_INLINE __m128i fx_join4(__m128i p0, __m128i p1, __m128i p2, __m128i p3) {
    return _mm_unpacklo_epi64(_mm_unpacklo_epi32(p0, p1), _mm_unpacklo_epi32(p2, p3));
}

/* Sub: a running sum of pixels. Within sixteen bytes it is a prefix sum by
 * shifted adds; the last pixel of the run before is added to all of them. */
static void fx_sub_sse2(uint8_t *out, const uint8_t *in, size_t stride, size_t bytes_per_pixel) {
    __m128i carry = _mm_setzero_si128();
    size_t offset = 0;
    switch (bytes_per_pixel) {
    case 1:
        for (; offset + 16 <= stride; offset += 16) {
            __m128i x = fx_load16(in + offset);
            x = _mm_add_epi8(x, _mm_slli_si128(x, 1));
            x = _mm_add_epi8(x, _mm_slli_si128(x, 2));
            x = _mm_add_epi8(x, _mm_slli_si128(x, 4));
            x = _mm_add_epi8(_mm_add_epi8(x, _mm_slli_si128(x, 8)), carry);
            fx_store16(out + offset, x);
            carry = _mm_srli_si128(x, 15);
            carry = _mm_unpacklo_epi8(carry, carry);
            carry = _mm_shuffle_epi32(_mm_shufflelo_epi16(carry, 0), 0);
        }
        break;
    case 2:
        for (; offset + 16 <= stride; offset += 16) {
            __m128i x = fx_load16(in + offset);
            x = _mm_add_epi8(x, _mm_slli_si128(x, 2));
            x = _mm_add_epi8(x, _mm_slli_si128(x, 4));
            x = _mm_add_epi8(_mm_add_epi8(x, _mm_slli_si128(x, 8)), carry);
            fx_store16(out + offset, x);
            carry = _mm_shuffle_epi32(_mm_shufflehi_epi16(x, 0xFF), 0xFF);
        }
        break;
    case 3:
        for (; offset + 16 <= stride; offset += 12) {
            __m128i x = fx_load16(in + offset);
            x = _mm_add_epi8(x, _mm_slli_si128(x, 3));
            x = _mm_add_epi8(_mm_add_epi8(x, _mm_slli_si128(x, 6)), carry);
            fx_store12(out + offset, x);
            carry = _mm_srli_si128(_mm_slli_si128(x, 4), 13);
            carry = _mm_or_si128(carry, _mm_slli_si128(carry, 3));
            carry = _mm_or_si128(carry, _mm_slli_si128(carry, 6));
        }
        break;
    case 4:
        for (; offset + 16 <= stride; offset += 16) {
            __m128i x = fx_load16(in + offset);
            x = _mm_add_epi8(x, _mm_slli_si128(x, 4));
            x = _mm_add_epi8(_mm_add_epi8(x, _mm_slli_si128(x, 8)), carry);
            fx_store16(out + offset, x);
            carry = _mm_shuffle_epi32(x, 0xFF);
        }
        break;
    case 6:
        for (; offset + 16 <= stride; offset += 12) {
            __m128i x = fx_load16(in + offset);
            x = _mm_add_epi8(_mm_add_epi8(x, _mm_slli_si128(x, 6)), carry);
            fx_store12(out + offset, x);
            carry = _mm_srli_si128(_mm_slli_si128(x, 4), 10);
            carry = _mm_or_si128(carry, _mm_slli_si128(carry, 6));
        }
        break;
    case 8:
        for (; offset + 16 <= stride; offset += 16) {
            __m128i x = fx_load16(in + offset);
            x = _mm_add_epi8(_mm_add_epi8(x, _mm_slli_si128(x, 8)), carry);
            fx_store16(out + offset, x);
            carry = _mm_unpackhi_epi64(x, x);
        }
        break;
    default: break;
    }
    fx_sub_tail(out, in, offset, stride, bytes_per_pixel);
}

/* Up, sixteen bytes at a time. */
static void fx_up_sse2(uint8_t *out, const uint8_t *in, const uint8_t *previous, size_t stride) {
    size_t offset = 0;
    for (; offset + 16 <= stride; offset += 16)
        fx_store16(out + offset, _mm_add_epi8(fx_load16(in + offset), fx_load16(previous + offset)));
    for (; offset < stride; offset++) out[offset] = (uint8_t)(in[offset] + previous[offset]);
}

/* (a + b) >> 1 a byte at a time: the rounded-up average, less one where it
 * rounded. */
static FX_INLINE __m128i fx_average_down(__m128i a, __m128i b) {
    return _mm_sub_epi8(_mm_avg_epu8(a, b), _mm_and_si128(_mm_xor_si128(a, b), _mm_set1_epi8(1)));
}

/* Average and Paeth: each pixel needs the one before it undone, so they go a
 * pixel at a time - but four pixels' bytes are loaded at once and each pixel
 * shifted down to the bottom of a register, where it is worked on whole. */
static void fx_avg_sse2(uint8_t *out, const uint8_t *in, const uint8_t *previous, size_t stride,
                        size_t bytes_per_pixel) {
    __m128i left = _mm_setzero_si128();
    size_t offset = 0;
    if (bytes_per_pixel == 4) {
        for (; offset + 16 <= stride; offset += 16) {
            __m128i x = fx_load16(in + offset), above = fx_load16(previous + offset);
            __m128i p0 = _mm_add_epi8(x, fx_average_down(left, above));
            __m128i p1 = _mm_add_epi8(_mm_srli_si128(x, 4), fx_average_down(p0, _mm_srli_si128(above, 4)));
            __m128i p2 = _mm_add_epi8(_mm_srli_si128(x, 8), fx_average_down(p1, _mm_srli_si128(above, 8)));
            __m128i p3 = _mm_add_epi8(_mm_srli_si128(x, 12), fx_average_down(p2, _mm_srli_si128(above, 12)));
            fx_store16(out + offset, fx_join4(p0, p1, p2, p3));
            left = p3;
        }
    } else {
        for (; offset + 16 <= stride; offset += 12) {
            __m128i x = fx_load16(in + offset), above = fx_load16(previous + offset);
            __m128i p0 = _mm_add_epi8(x, fx_average_down(left, above));
            __m128i p1 = _mm_add_epi8(_mm_srli_si128(x, 3), fx_average_down(p0, _mm_srli_si128(above, 3)));
            __m128i p2 = _mm_add_epi8(_mm_srli_si128(x, 6), fx_average_down(p1, _mm_srli_si128(above, 6)));
            __m128i p3 = _mm_add_epi8(_mm_srli_si128(x, 9), fx_average_down(p2, _mm_srli_si128(above, 9)));
            fx_store12(out + offset, fx_join3(p0, p1, p2, p3));
            left = p3;
        }
    }
    fx_avg_tail(out, in, previous, offset, stride, bytes_per_pixel);
}

static FX_INLINE __m128i fx_abs16(__m128i value) {
# if defined(__SSSE3__)
    return _mm_abs_epi16(value);
# else
    return _mm_max_epi16(value, _mm_sub_epi16(_mm_setzero_si128(), value));
# endif
}

/* One pixel's Paeth predictor, its channels in sixteen-bit lanes. With the
 * estimate left + above - upper_left: the distance to left is above -
 * upper_left, which the row above alone gives (`from_left`, signed); to above,
 * left - upper_left; to upper_left, the two summed. The nearest wins, left
 * before above before upper_left - libpng's way. */
static FX_INLINE __m128i fx_paeth_pick(__m128i left, __m128i above, __m128i upper_left, __m128i from_left) {
    __m128i from_above = _mm_sub_epi16(left, upper_left);
    __m128i from_upper_left = fx_abs16(_mm_add_epi16(from_above, from_left));
    from_above = fx_abs16(from_above);
    from_left = fx_abs16(from_left);
    __m128i smallest = _mm_min_epi16(from_upper_left, _mm_min_epi16(from_left, from_above));
    __m128i take_above = _mm_cmpeq_epi16(smallest, from_above);
    __m128i take_left = _mm_cmpeq_epi16(smallest, from_left);
    __m128i above_or_upper_left = _mm_or_si128(_mm_and_si128(take_above, above), _mm_andnot_si128(take_above, upper_left));
    return _mm_or_si128(_mm_and_si128(take_left, left), _mm_andnot_si128(take_left, above_or_upper_left));
}

static void fx_paeth_sse2(uint8_t *out, const uint8_t *in, const uint8_t *previous, size_t stride,
                          size_t bytes_per_pixel) {
    const __m128i zero = _mm_setzero_si128(), low_bytes = _mm_set1_epi16(0xFF);
    __m128i left = zero, upper_left = zero;
    size_t offset = 0;
    const int step = (int)bytes_per_pixel;
    for (; offset + 16 <= stride; offset += 4 * bytes_per_pixel) {
        __m128i x = fx_load16(in + offset), above_bytes = fx_load16(previous + offset);
        __m128i pixels[4];
        for (int index = 0; index < 4; index++) {
            __m128i above, current;
            switch (index * step) { /* constant shifts, unrolled */
            case 0: above = above_bytes; current = x; break;
            case 3: above = _mm_srli_si128(above_bytes, 3); current = _mm_srli_si128(x, 3); break;
            case 4: above = _mm_srli_si128(above_bytes, 4); current = _mm_srli_si128(x, 4); break;
            case 6: above = _mm_srli_si128(above_bytes, 6); current = _mm_srli_si128(x, 6); break;
            case 8: above = _mm_srli_si128(above_bytes, 8); current = _mm_srli_si128(x, 8); break;
            case 9: above = _mm_srli_si128(above_bytes, 9); current = _mm_srli_si128(x, 9); break;
            default: above = _mm_srli_si128(above_bytes, 12); current = _mm_srli_si128(x, 12); break;
            }
            above = _mm_unpacklo_epi8(above, zero);
            current = _mm_unpacklo_epi8(current, zero);
            __m128i pick = fx_paeth_pick(left, above, upper_left, _mm_sub_epi16(above, upper_left));
            left = _mm_and_si128(_mm_add_epi16(current, pick), low_bytes);
            upper_left = above;
            pixels[index] = _mm_packus_epi16(left, left);
        }
        if (bytes_per_pixel == 4)
            fx_store16(out + offset, fx_join4(pixels[0], pixels[1], pixels[2], pixels[3]));
        else
            fx_store12(out + offset, fx_join3(pixels[0], pixels[1], pixels[2], pixels[3]));
    }
    fx_paeth_tail(out, in, previous, offset, stride, bytes_per_pixel);
}
#endif

/* One row. previous is NULL for the first, which is against a row of noughts:
 * Up changes nothing, Average halves the left, and Paeth picks the left. The
 * filter is checked by the caller. */
static void fx_unfilter_row(unsigned filter, uint8_t *out, const uint8_t *in, const uint8_t *previous,
                            size_t stride, size_t bytes_per_pixel) {
    if (!previous) {
        if (filter == 2) filter = 0;
        if (filter == 4) filter = 1;
        if (filter == 3) {
            for (size_t offset = 0; offset < stride; offset++)
                out[offset] = (uint8_t)(in[offset] + (offset >= bytes_per_pixel ? out[offset - bytes_per_pixel] >> 1 : 0));
            return;
        }
    }
    switch (filter) {
    case 0:
        if (out != in) FX_MEMCPY(out, in, stride);
        return;
    case 1:
#if FX_SSE2
        fx_sub_sse2(out, in, stride, bytes_per_pixel);
#else
        fx_sub_tail(out, in, 0, stride, bytes_per_pixel);
#endif
        return;
    case 2:
#if FX_SSE2
        fx_up_sse2(out, in, previous, stride);
#else
        for (size_t offset = 0; offset < stride; offset++) out[offset] = (uint8_t)(in[offset] + previous[offset]);
#endif
        return;
    case 3:
#if FX_SSE2
        if (bytes_per_pixel == 3 || bytes_per_pixel == 4) {
            fx_avg_sse2(out, in, previous, stride, bytes_per_pixel);
            return;
        }
#endif
        fx_avg_tail(out, in, previous, 0, stride, bytes_per_pixel);
        return;
    default:
#if FX_SSE2
        if (bytes_per_pixel == 3 || bytes_per_pixel == 4) {
            fx_paeth_sse2(out, in, previous, stride, bytes_per_pixel);
            return;
        }
#endif
        fx_paeth_tail(out, in, previous, 0, stride, bytes_per_pixel);
        return;
    }
}

/* ---- Whatever the file held, as RGBA: one row. */

typedef struct fx_png_colours {
    uint32_t lookup[256];         /* a palette's entries as RGBA words, in memory order */
    uint8_t out_of_palette[256];  /* which indices are past the palette */
    unsigned palette_length;
    int has_transparent;
    uint16_t transparent[3];
} fx_png_colours;

static FX_INLINE unsigned fx_sample(const uint8_t *row, size_t index, unsigned bit_depth) {
    switch (bit_depth) {
    case 1: return (row[index >> 3] >> (7 - (index & 7))) & 1;
    case 2: return (row[index >> 2] >> (6 - 2 * (index & 3))) & 3;
    case 4: return (row[index >> 1] >> ((index & 1) ? 0 : 4)) & 15;
    case 8: return row[index];
    default: return fx_be16(row + index * 2);
    }
}

static FX_INLINE uint8_t fx_to_byte(unsigned sample, unsigned bit_depth) {
    switch (bit_depth) {
    case 1: return sample ? 255 : 0;
    case 2: return (uint8_t)(sample * 85);
    case 4: return (uint8_t)(sample * 17);
    case 8: return (uint8_t)sample;
    default: return (uint8_t)(sample >> 8);
    }
}

static FX_INLINE uint32_t fx_rgba(uint8_t red, uint8_t green, uint8_t blue, uint8_t alpha) {
    uint8_t channels[4] = {red, green, blue, alpha};
    return fx_load32(channels);
}

/* Samples of 1, 2 or 4 bits (or 8, for a table of 256), each looked up in
 * lookup; out_of_palette says which index is past the palette. Returns
 * non-zero if one was. */
static FX_INLINE unsigned fx_expand_packed(const uint8_t *row, uint32_t width, unsigned bit_depth,
                                           const uint32_t *lookup, const uint8_t *out_of_palette, uint8_t *output) {
    const unsigned samples_per_byte = 8 / bit_depth, sample_mask = (1u << bit_depth) - 1;
    unsigned any_out_of_palette = 0;
    uint32_t pixel_x = 0;
    for (; pixel_x + samples_per_byte <= width; pixel_x += samples_per_byte) {
        unsigned packed_byte = *row++;
        for (unsigned sample_index = 0; sample_index < samples_per_byte; sample_index++) {
            unsigned sample = (packed_byte >> (8 - bit_depth * (sample_index + 1))) & sample_mask;
            any_out_of_palette |= out_of_palette[sample];
            fx_store32(output + (size_t)(pixel_x + sample_index) * 4, lookup[sample]);
        }
    }
    if (pixel_x < width) {
        unsigned packed_byte = *row;
        for (unsigned sample_index = 0; pixel_x < width; sample_index++, pixel_x++) {
            unsigned sample = (packed_byte >> (8 - bit_depth * (sample_index + 1))) & sample_mask;
            any_out_of_palette |= out_of_palette[sample];
            fx_store32(output + (size_t)pixel_x * 4, lookup[sample]);
        }
    }
    return any_out_of_palette;
}

static int fx_expand_row(const fx_png_header *header, const fx_png_colours *colours, const uint8_t *row,
                         uint8_t *output) {
    const uint32_t width = header->width;
    const unsigned bit_depth = header->bit_depth;
    switch (header->colour_type) {
    case FX_RGBA:
        if (bit_depth == 8) {
            FX_MEMCPY(output, row, (size_t)width * 4);
        } else {
            for (uint32_t pixel_x = 0; pixel_x < width; pixel_x++) {
                const uint8_t *source = row + (size_t)pixel_x * 8;
                output[pixel_x * 4 + 0] = source[0];
                output[pixel_x * 4 + 1] = source[2];
                output[pixel_x * 4 + 2] = source[4];
                output[pixel_x * 4 + 3] = source[6];
            }
        }
        return 0;
    case FX_RGB:
        if (bit_depth == 8) {
            if (!colours->has_transparent || colours->transparent[0] > 255 || colours->transparent[1] > 255 ||
                colours->transparent[2] > 255) {
                uint32_t pixel_x = 0;
                /* Four bytes read, three used, the fourth set to opaque. */
                for (; pixel_x + 1 < width; pixel_x++)
                    fx_store32(output + (size_t)pixel_x * 4,
                               fx_load32(row + (size_t)pixel_x * 3) | fx_rgba(0, 0, 0, 255));
                for (; pixel_x < width; pixel_x++)
                    fx_store32(output + (size_t)pixel_x * 4,
                               fx_rgba(row[pixel_x * 3], row[pixel_x * 3 + 1], row[pixel_x * 3 + 2], 255));
            } else {
                for (uint32_t pixel_x = 0; pixel_x < width; pixel_x++) {
                    const uint8_t *source = row + (size_t)pixel_x * 3;
                    uint8_t alpha = (source[0] == colours->transparent[0] && source[1] == colours->transparent[1] &&
                                     source[2] == colours->transparent[2])
                                        ? 0
                                        : 255;
                    fx_store32(output + (size_t)pixel_x * 4, fx_rgba(source[0], source[1], source[2], alpha));
                }
            }
        } else {
            for (uint32_t pixel_x = 0; pixel_x < width; pixel_x++) {
                const uint8_t *source = row + (size_t)pixel_x * 6;
                unsigned red = fx_be16(source), green = fx_be16(source + 2), blue = fx_be16(source + 4);
                uint8_t alpha = (colours->has_transparent && red == colours->transparent[0] &&
                                 green == colours->transparent[1] && blue == colours->transparent[2])
                                    ? 0
                                    : 255;
                fx_store32(output + (size_t)pixel_x * 4, fx_rgba(source[0], source[2], source[4], alpha));
            }
        }
        return 0;
    case FX_GREY_ALPHA:
        for (uint32_t pixel_x = 0; pixel_x < width; pixel_x++) {
            uint8_t grey, alpha;
            if (bit_depth == 8) {
                grey = row[pixel_x * 2];
                alpha = row[pixel_x * 2 + 1];
            } else {
                grey = row[pixel_x * 4];
                alpha = row[pixel_x * 4 + 2];
            }
            fx_store32(output + (size_t)pixel_x * 4, fx_rgba(grey, grey, grey, alpha));
        }
        return 0;
    case FX_GREY:
        if (bit_depth == 8 && !colours->has_transparent) {
            uint32_t pixel_x = 0;
#if FX_SSE2
            /* Sixteen greys: each byte doubled, then paired with an opaque
             * alpha, then the pairs of pairs. */
            const __m128i opaque = _mm_set1_epi8(-1);
            for (; pixel_x + 16 <= width; pixel_x += 16) {
                __m128i grey = _mm_loadu_si128((const __m128i *)(row + pixel_x));
                __m128i grey_grey_low = _mm_unpacklo_epi8(grey, grey), grey_grey_high = _mm_unpackhi_epi8(grey, grey);
                __m128i grey_alpha_low = _mm_unpacklo_epi8(grey, opaque), grey_alpha_high = _mm_unpackhi_epi8(grey, opaque);
                uint8_t *destination = output + (size_t)pixel_x * 4;
                _mm_storeu_si128((__m128i *)destination, _mm_unpacklo_epi16(grey_grey_low, grey_alpha_low));
                _mm_storeu_si128((__m128i *)(destination + 16), _mm_unpackhi_epi16(grey_grey_low, grey_alpha_low));
                _mm_storeu_si128((__m128i *)(destination + 32), _mm_unpacklo_epi16(grey_grey_high, grey_alpha_high));
                _mm_storeu_si128((__m128i *)(destination + 48), _mm_unpackhi_epi16(grey_grey_high, grey_alpha_high));
            }
#endif
            for (; pixel_x < width; pixel_x++) {
                uint8_t grey = row[pixel_x];
                fx_store32(output + (size_t)pixel_x * 4, fx_rgba(grey, grey, grey, 255));
            }
        } else if (bit_depth <= 8) {
            switch (bit_depth) {
            case 1: (void)fx_expand_packed(row, width, 1, colours->lookup, colours->out_of_palette, output); break;
            case 2: (void)fx_expand_packed(row, width, 2, colours->lookup, colours->out_of_palette, output); break;
            case 4: (void)fx_expand_packed(row, width, 4, colours->lookup, colours->out_of_palette, output); break;
            default:
                for (uint32_t pixel_x = 0; pixel_x < width; pixel_x++)
                    fx_store32(output + (size_t)pixel_x * 4, colours->lookup[row[pixel_x]]);
            }
        } else {
            for (uint32_t pixel_x = 0; pixel_x < width; pixel_x++) {
                unsigned grey_sample = fx_sample(row, pixel_x, bit_depth);
                uint8_t grey = fx_to_byte(grey_sample, bit_depth);
                uint8_t alpha = (colours->has_transparent && grey_sample == colours->transparent[0]) ? 0 : 255;
                fx_store32(output + (size_t)pixel_x * 4, fx_rgba(grey, grey, grey, alpha));
            }
        }
        return 0;
    default: /* palette */
        if (bit_depth == 8) {
            for (uint32_t pixel_x = 0; pixel_x < width; pixel_x++) {
                unsigned palette_index = row[pixel_x];
                if (FX_UNLIKELY(palette_index >= colours->palette_length)) return -1;
                fx_store32(output + (size_t)pixel_x * 4, colours->lookup[palette_index]);
            }
        } else {
            unsigned any_out_of_palette;
            switch (bit_depth) {
            case 1:
                any_out_of_palette =
                    fx_expand_packed(row, width, 1, colours->lookup, colours->out_of_palette, output);
                break;
            case 2:
                any_out_of_palette =
                    fx_expand_packed(row, width, 2, colours->lookup, colours->out_of_palette, output);
                break;
            default:
                any_out_of_palette =
                    fx_expand_packed(row, width, 4, colours->lookup, colours->out_of_palette, output);
                break;
            }
            if (FX_UNLIKELY(any_out_of_palette)) return -1;
        }
        return 0;
    }
}

static fx_image_status fx_png_decode(const uint8_t *bytes, size_t length, const fx_image_plan *plan, uint8_t *pixels,
                                     uint8_t *scratch) {
    fx_png_header header;
    header.width = plan->width;
    header.height = plan->height;
    header.bit_depth = (uint8_t)(plan->internal[3] & 0xFF);
    header.colour_type = (uint8_t)(plan->internal[3] >> 8);
    header.interlace_method = 0;
    const size_t idat_total = (size_t)plan->internal[2];
    const size_t stride = (size_t)plan->internal[4];
    const size_t inflated_size = (size_t)plan->internal[5];

    const int joined = plan->internal[6] > 1;
    uint8_t *joined_idat = joined ? scratch : NULL;
    const uint8_t *compressed = joined_idat;
    uint8_t *filtered_rows = scratch + (joined ? fx_align8(idat_total) : 0);
    fx_inflate inflater; /* 13 KiB of tables, on the stack */

    /* The chunks again - their checksums already checked by the plan - for
     * the palette, the transparency and the image data, joined. */
    fx_png_colours colours;
    colours.palette_length = 0;
    colours.has_transparent = 0;
    uint8_t palette[256][3];
    uint8_t alphas[256];
    unsigned alphas_length = 0;
    fx_chunks chunks = {bytes, length, 8, 0};
    fx_chunk chunk;
    fx_image_status status = FX_IMAGE_OK;
    size_t idat_offset = 0;
    (void)fx_chunks_next(&chunks, &chunk, &status); /* IHDR */
    while (fx_chunks_next(&chunks, &chunk, &status) > 0) {
        if (fx_is(chunk.kind, "IEND")) break;
        if (fx_is(chunk.kind, "IDAT")) {
            if (idat_offset + chunk.length > idat_total) return FX_IMAGE_INVALID_ARGUMENT;
            if (joined)
                FX_MEMCPY(joined_idat + idat_offset, chunk.data, chunk.length);
            else
                compressed = chunk.data;
            idat_offset += chunk.length;
        } else if (fx_is(chunk.kind, "PLTE")) {
            colours.palette_length = chunk.length / 3;
            for (unsigned entry = 0; entry < colours.palette_length; entry++) {
                palette[entry][0] = chunk.data[entry * 3];
                palette[entry][1] = chunk.data[entry * 3 + 1];
                palette[entry][2] = chunk.data[entry * 3 + 2];
            }
        } else if (fx_is(chunk.kind, "tRNS")) {
            if (header.colour_type == FX_PALETTE) {
                alphas_length = chunk.length;
                FX_MEMCPY(alphas, chunk.data, chunk.length);
            } else if (header.colour_type == FX_GREY) {
                uint16_t transparent_grey = fx_be16(chunk.data);
                colours.transparent[0] = colours.transparent[1] = colours.transparent[2] =
                    transparent_grey;
                colours.has_transparent = 1;
            } else {
                colours.transparent[0] = fx_be16(chunk.data);
                colours.transparent[1] = fx_be16(chunk.data + 2);
                colours.transparent[2] = fx_be16(chunk.data + 4);
                colours.has_transparent = 1;
            }
        }
    }
    if (idat_offset != idat_total) return FX_IMAGE_INVALID_ARGUMENT;
    if (header.colour_type == FX_PALETTE) {
        for (unsigned entry = 0; entry < 256; entry++) {
            colours.lookup[entry] =
                entry < colours.palette_length
                    ? fx_rgba(palette[entry][0], palette[entry][1], palette[entry][2],
                              entry < alphas_length ? alphas[entry] : 255)
                    : 0;
            colours.out_of_palette[entry] = entry >= colours.palette_length;
        }
    } else if (header.colour_type == FX_GREY && header.bit_depth <= 8) {
        /* Every grey a sample can be, with its alpha. */
        const unsigned grey_levels = 1u << header.bit_depth;
        for (unsigned level = 0; level < grey_levels; level++) {
            uint8_t grey = fx_to_byte(level, header.bit_depth);
            colours.lookup[level] =
                fx_rgba(grey, grey, grey, (colours.has_transparent && level == colours.transparent[0]) ? 0 : 255);
            colours.out_of_palette[level] = 0;
        }
    }

    status = fx_zlib_inflate(&inflater, compressed, idat_total, filtered_rows, inflated_size, (int)plan->internal[7]);
    if (status != FX_IMAGE_OK) return status;

    /* Every row: its filter undone against the row above, which is already
     * undone, and then spread into RGBA while it is still in cache. The
     * filters are all checked before the first is undone, so a bad one is
     * BadFilter whichever row it is on, as the reference decoder says. */
    for (uint32_t row_index = 0; row_index < header.height; row_index++)
        if (filtered_rows[(size_t)row_index * (stride + 1)] > 4) return FX_IMAGE_BAD_FILTER;

    const unsigned bits_per_pixel = fx_png_channels(header.colour_type) * header.bit_depth;
    const size_t bytes_per_pixel = bits_per_pixel / 8 ? bits_per_pixel / 8 : 1;
    /* Eight-bit RGBA rows are the picture's rows: undone straight into it,
     * against the row above there. Any other kind is undone where it lies
     * and then spread into RGBA while it is still in cache. */
    const int straight = header.colour_type == FX_RGBA && header.bit_depth == 8;
    const uint8_t *previous = NULL;
    for (uint32_t row_index = 0; row_index < header.height; row_index++) {
        const uint8_t *start = filtered_rows + (size_t)row_index * (stride + 1);
        uint8_t *row = filtered_rows + (size_t)row_index * (stride + 1) + 1;
        if (straight) {
            uint8_t *out = pixels + (size_t)row_index * stride;
            fx_unfilter_row(start[0], out, row, previous, stride, bytes_per_pixel);
            previous = out;
            continue;
        }
        fx_unfilter_row(start[0], row, row, previous, stride, bytes_per_pixel);
        previous = row;
        if (fx_expand_row(&header, &colours, row, pixels + (size_t)row_index * header.width * 4) != 0)
            return FX_IMAGE_CORRUPT_IMAGE_DATA;
    }
    return FX_IMAGE_OK;
}

/* ---------------------------------------------------------------- dispatch */

FX_IMAGE_API fx_image_status fx_image_jpeg_plan(const void *bytes, size_t length, const fx_image_decode_options *options,
                                                fx_image_plan *plan);
static fx_image_status fx_jpeg_decode(const uint8_t *bytes, size_t length, const fx_image_plan *plan, uint8_t *pixels,
                                      uint8_t *scratch);

/* TGA, BMP, QOI and Radiance HDR. */
#include "formats.inc"

/* By the first bytes: the formats with signatures first, and TGA, which has
 * none, only when its header holds together. */
FX_IMAGE_API fx_image_kind fx_image_kind_of(const void *input_bytes, size_t length) {
    const uint8_t *bytes = (const uint8_t *)input_bytes;
    if (!bytes) return FX_IMAGE_KIND_NONE;
    if (fx_starts_with(bytes, length, fx_png_signature, 8)) return FX_IMAGE_KIND_PNG;
    if (fx_starts_with(bytes, length, fx_jpeg_signature, 3)) return FX_IMAGE_KIND_JPEG;
    if (fx_starts_with_text(bytes, length, "qoif")) return FX_IMAGE_KIND_QOI;
    if (fx_hdr_looks_like(bytes, length)) return FX_IMAGE_KIND_HDR;
    if (fx_bmp_looks_like(bytes, length)) return FX_IMAGE_KIND_BMP;
    if (fx_tga_looks_like(bytes, length)) return FX_IMAGE_KIND_TGA;
    return FX_IMAGE_KIND_NONE;
}

FX_IMAGE_API fx_image_status fx_image_plan_decode(const void *input_bytes, size_t length,
                                                  const fx_image_decode_options *options, fx_image_plan *plan) {
    const uint8_t *bytes = (const uint8_t *)input_bytes;
    if (!plan || (!bytes && length)) return FX_IMAGE_INVALID_ARGUMENT;
    const fx_image_decode_options resolved_options = fx_options_or_default(options);
    fx_image_status status;
    FX_MEMSET(plan, 0, sizeof *plan);
    switch (fx_image_kind_of(bytes, length)) {
    case FX_IMAGE_KIND_PNG: return fx_image_png_plan(bytes, length, options, plan);
    case FX_IMAGE_KIND_JPEG: return fx_image_jpeg_plan(bytes, length, options, plan);
    case FX_IMAGE_KIND_TGA: status = fx_tga_plan(bytes, length, &resolved_options, plan); break;
    case FX_IMAGE_KIND_BMP: status = fx_bmp_plan(bytes, length, &resolved_options, plan); break;
    case FX_IMAGE_KIND_QOI: status = fx_qoi_plan(bytes, length, &resolved_options, plan); break;
    case FX_IMAGE_KIND_HDR: status = fx_hdr_plan(bytes, length, &resolved_options, plan); break;
    default: return FX_IMAGE_UNKNOWN_FORMAT;
    }
    if (status != FX_IMAGE_OK) FX_MEMSET(plan, 0, sizeof *plan);
    return status;
}

static fx_image_status fx_decode_checked(const void *bytes, size_t length, const fx_image_plan *plan, void *pixels,
                                         void *scratch) {
    if (!plan || !bytes || !pixels || plan->internal[0] != FX_PLAN_MAGIC || plan->internal[1] != length)
        return FX_IMAGE_INVALID_ARGUMENT;
    if (plan->scratch_size && !scratch) return FX_IMAGE_INVALID_ARGUMENT;
    return FX_IMAGE_OK;
}

FX_IMAGE_API fx_image_status fx_image_decode(const void *input_bytes, size_t length, const fx_image_plan *plan,
                                             void *output_pixels, void *output_scratch) {
    const fx_image_status checked = fx_decode_checked(input_bytes, length, plan, output_pixels, output_scratch);
    if (checked != FX_IMAGE_OK) return checked;
    const uint8_t *bytes = (const uint8_t *)input_bytes;
    uint8_t *pixels = (uint8_t *)output_pixels, *scratch = fx_scratch_aligned(output_scratch, plan->scratch_size);
    switch (plan->kind) {
    case FX_IMAGE_KIND_PNG: return fx_png_decode(bytes, length, plan, pixels, scratch);
    case FX_IMAGE_KIND_JPEG: return fx_jpeg_decode(bytes, length, plan, pixels, scratch);
    case FX_IMAGE_KIND_TGA: return fx_tga_decode(bytes, length, pixels);
    case FX_IMAGE_KIND_BMP: return fx_bmp_decode(bytes, length, pixels);
    case FX_IMAGE_KIND_QOI: return fx_qoi_decode(bytes, length, plan->width, plan->height, pixels);
    case FX_IMAGE_KIND_HDR: return fx_hdr_decode(bytes, length, pixels, scratch, 0);
    default: return FX_IMAGE_INVALID_ARGUMENT;
    }
}

FX_IMAGE_API fx_image_status fx_image_decode_float(const void *input_bytes, size_t length, const fx_image_plan *plan,
                                                   void *output_pixels, void *output_scratch) {
    const fx_image_status checked = fx_decode_checked(input_bytes, length, plan, output_pixels, output_scratch);
    if (checked != FX_IMAGE_OK) return checked;
    if (((uintptr_t)output_pixels & 3) != 0) return FX_IMAGE_INVALID_ARGUMENT;
    if (plan->kind == FX_IMAGE_KIND_HDR)
        return fx_hdr_decode((const uint8_t *)input_bytes, length, output_pixels, fx_scratch_aligned(output_scratch, plan->scratch_size), 1);
    /* Eight bits a channel into the first quarter, then each value widened,
     * from the last backwards so that none is overwritten before it is read. */
    const fx_image_status status = fx_image_decode(input_bytes, length, plan, output_pixels, output_scratch);
    if (status != FX_IMAGE_OK && status != FX_IMAGE_TRUNCATED) return status;
    const uint8_t *bytes = (const uint8_t *)output_pixels;
    float *floats = (float *)output_pixels;
    for (uint64_t value_index = (uint64_t)plan->width * plan->height * 4; value_index-- > 0;)
        floats[value_index] = (float)bytes[value_index] * (1.0f / 255.0f);
    return status;
}

FX_IMAGE_API fx_image_status fx_image_size(const void *input_bytes, size_t length, uint32_t *width, uint32_t *height) {
    const uint8_t *bytes = (const uint8_t *)input_bytes;
    if (!width || !height || (!bytes && length)) return FX_IMAGE_INVALID_ARGUMENT;
    if (fx_starts_with(bytes, length, fx_png_signature, 8)) {
        fx_chunks chunks = {bytes, length, 8, 0};
        fx_png_header header;
        fx_image_status status = fx_png_header_read(&chunks, &header);
        if (status != FX_IMAGE_OK) return status;
        *width = header.width;
        *height = header.height;
        return FX_IMAGE_OK;
    }
    if (fx_image_kind_of(bytes, length) == FX_IMAGE_KIND_NONE) return FX_IMAGE_UNKNOWN_FORMAT;
    fx_image_plan plan;
    fx_image_decode_options size_options = fx_image_default_decode_options();
    size_options.max_pixels = UINT64_MAX;
    fx_image_status status = fx_image_plan_decode(bytes, length, &size_options, &plan);
    if (status != FX_IMAGE_OK) return status;
    *width = plan.width;
    *height = plan.height;
    return FX_IMAGE_OK;
}

#include "jpeg.inc"

/* ---------------------------------------------------------------- writing */

#include "deflate.inc"
#include "png_write.inc"
#include "jpeg_write.inc"

FX_IMAGE_API int fx_image_buffer_write(void *buffer, const void *bytes, size_t length) {
    fx_image_buffer *output_buffer = (fx_image_buffer *)buffer;
    if (!output_buffer || (length && !bytes)) return -1;
    if (length > output_buffer->capacity - output_buffer->length) return -1;
    if (length) FX_MEMCPY((uint8_t *)output_buffer->data + output_buffer->length, bytes, length);
    output_buffer->length += length;
    return 0;
}
