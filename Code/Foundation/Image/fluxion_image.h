/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef FLUXION_IMAGE_H
#define FLUXION_IMAGE_H

/* Fluxion Image - PNGs and JPEGs, read into RGBA and written from it; TGAs,
 * BMPs, QOIs and Radiance HDRs, read.
 *
 * C11, one translation unit (Implementation/fluxion_image.c), nothing from the C
 * library but memcpy and memset. The library allocates nothing: the caller
 * hands it what it works in. Reading one is two calls:
 *
 *     fx_image_plan plan;
 *     fx_image_status s = fx_image_plan_decode(bytes, len, NULL, &plan);
 *     // plan.width, plan.height; plan.pixels_size bytes for the picture,
 *     // plan.scratch_size bytes it needs while it works
 *     s = fx_image_decode(bytes, len, &plan, pixels, scratch);
 *
 * What comes out is always RGBA, eight bits a channel, top row first,
 * tightly packed: width * height * 4 bytes, whatever the file held.
 *
 * Writing one goes to an fx_image_writer, a callback; fx_image_buffer_write
 * is one for memory the caller owns. See "writing" below.
 *
 * Every function may be called from any thread; nothing here keeps state
 * between calls. */

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32) && defined(FX_IMAGE_SHARED)
# if defined(FX_IMAGE_BUILD)
#  define FX_IMAGE_API __declspec(dllexport)
# else
#  define FX_IMAGE_API __declspec(dllimport)
# endif
#elif defined(FX_IMAGE_SHARED) && defined(FX_IMAGE_BUILD) && defined(__GNUC__)
# define FX_IMAGE_API __attribute__((visibility("default")))
#else
# define FX_IMAGE_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define FX_IMAGE_ABI_VERSION 1

/* The numbers are part of the ABI: new ones are added at the end. */
typedef enum fx_image_status {
    FX_IMAGE_OK = 0,
    /* Either format. */
    FX_IMAGE_UNKNOWN_FORMAT = 1,     /* the first bytes of no format read here */
    FX_IMAGE_TRUNCATED = 2,          /* the file ends before it should */
    FX_IMAGE_BAD_HEADER = 3,         /* a header that describes no picture */
    FX_IMAGE_UNSUPPORTED_COLOUR = 4, /* a colour type or component count not read; HDR's XYZE */
    FX_IMAGE_MISSING_IMAGE_DATA = 5, /* no IDAT; no frame or scan */
    FX_IMAGE_CORRUPT_IMAGE_DATA = 6, /* the coded data says nothing the format can say */
    FX_IMAGE_IMAGE_TOO_LARGE = 7,    /* more pixels than max_pixels */
    /* PNG. */
    FX_IMAGE_NOT_A_PNG = 8,
    FX_IMAGE_BAD_CHECKSUM = 9,
    FX_IMAGE_UNSUPPORTED_INTERLACE = 10,
    FX_IMAGE_BAD_FILTER = 11,
    FX_IMAGE_MISSING_PALETTE = 12,
    /* JPEG. */
    FX_IMAGE_NOT_A_JPEG = 13,
    FX_IMAGE_UNSUPPORTED_CODING = 14,    /* arithmetic, lossless, hierarchical; a BMP holding a PNG or JPEG */
    FX_IMAGE_UNSUPPORTED_PRECISION = 15, /* other than eight bits a sample */
    FX_IMAGE_MISSING_TABLE = 16,
    /* Calling it. */
    FX_IMAGE_INVALID_ARGUMENT = 17,  /* a NULL that may not be, a plan from another file */
    FX_IMAGE_BUFFER_TOO_SMALL = 18,
    /* Writing. */
    FX_IMAGE_EMPTY_IMAGE = 19,       /* a width or height of zero */
    FX_IMAGE_PIXELS_TOO_SHORT = 20,  /* fewer bytes than row_pitch * height */
    FX_IMAGE_TOO_LARGE = 21,         /* a side a JPEG cannot say; a PNG past 2 GiB of rows */
    FX_IMAGE_WRITE_FAILED = 22       /* the writer said no */
} fx_image_status;

typedef enum fx_image_kind {
    FX_IMAGE_KIND_NONE = 0,
    FX_IMAGE_KIND_PNG = 1,
    FX_IMAGE_KIND_JPEG = 2,
    FX_IMAGE_KIND_TGA = 3,
    FX_IMAGE_KIND_BMP = 4,
    FX_IMAGE_KIND_QOI = 5,
    FX_IMAGE_KIND_HDR = 6  /* Radiance RGBE: light past one; see fx_image_decode_float */
} fx_image_kind;

typedef struct fx_image_decode_options {
    /* The most pixels a file may claim. */
    uint64_t max_pixels;
    /* Check every PNG chunk against its CRC, and the image data against
     * its zlib stream's Adler-32. */
    int verify_checksums;
} fx_image_decode_options;

/* Default: max_pixels 64 Mi, checksums verified. */
FX_IMAGE_API fx_image_decode_options fx_image_default_decode_options(void);

/* What reading a file will take. Filled in by fx_image_plan_decode; hand
 * it, unchanged, to fx_image_decode with the same bytes. */
typedef struct fx_image_plan {
    uint32_t width;
    uint32_t height;
    uint32_t kind;          /* fx_image_kind */
    uint32_t reserved0;
    uint64_t pixels_size;   /* width * height * 4 */
    uint64_t scratch_size;  /* bytes fx_image_decode works in */
    uint64_t internal[8];   /* private */
} fx_image_plan;

FX_IMAGE_API uint32_t fx_image_abi_version(void);

/* What the first bytes say it is. A TGA has no signature: a file is taken
 * for one only when it is no other kind and its header holds together. */
FX_IMAGE_API fx_image_kind fx_image_kind_of(const void *bytes, size_t length);

/* Width and height from the header alone, without checking the rest. */
FX_IMAGE_API fx_image_status fx_image_size(const void *bytes, size_t length, uint32_t *width, uint32_t *height);

/* Read the headers and everything that decides how big the result is.
 * options may be NULL for the defaults. Any error a decode would report
 * about the file's structure is reported here - but for what a JPEG holds
 * after its first scan, and what the run-length coded body of a TGA, BMP,
 * QOI or HDR holds, which fx_image_decode reports, so that a file cut short
 * or damaged late still gives the picture as far as it got. */
FX_IMAGE_API fx_image_status fx_image_plan_decode(const void *bytes, size_t length,
                                                  const fx_image_decode_options *options,
                                                  fx_image_plan *plan);
/* The same, refusing a file of the other kind: FX_IMAGE_NOT_A_PNG or
 * FX_IMAGE_NOT_A_JPEG where fx_image_plan_decode says UNKNOWN_FORMAT. */
FX_IMAGE_API fx_image_status fx_image_png_plan(const void *bytes, size_t length,
                                               const fx_image_decode_options *options,
                                               fx_image_plan *plan);
FX_IMAGE_API fx_image_status fx_image_jpeg_plan(const void *bytes, size_t length,
                                                const fx_image_decode_options *options,
                                                fx_image_plan *plan);

/* Decode into pixels (plan->pixels_size bytes) using scratch
 * (plan->scratch_size bytes, at any address; may be NULL when that is 0).
 *
 * An HDR's light is clamped to one and encoded with the sRGB curve. A file
 * cut short gives FX_IMAGE_TRUNCATED, and pixels holds what it had. */
FX_IMAGE_API fx_image_status fx_image_decode(const void *bytes, size_t length,
                                             const fx_image_plan *plan,
                                             void *pixels, void *scratch);

/* The same as floats: RGBA, four a pixel, plan->pixels_size * 4 bytes,
 * aligned to four. An HDR gives its linear light as it is, past one where it
 * is; every other kind its eight-bit values over 255, as stored. */
FX_IMAGE_API fx_image_status fx_image_decode_float(const void *bytes, size_t length,
                                                   const fx_image_plan *plan,
                                                   void *pixels, void *scratch);

/* ------------------------------------------------------------------ writing */

typedef enum fx_image_format {
    FX_IMAGE_RGBA8 = 0,
    FX_IMAGE_RGB8 = 1
} fx_image_format;

typedef enum fx_image_origin {
    FX_IMAGE_TOP_LEFT = 0,
    FX_IMAGE_BOTTOM_LEFT = 1 /* what glReadPixels hands back */
} fx_image_origin;

/* A rectangle of pixels the caller owns. */
typedef struct fx_image_source {
    uint32_t width;
    uint32_t height;
    const void *pixels;
    uint64_t pixels_size; /* at least row_pitch * (height - 1) + width * bytes per pixel */
    uint64_t row_pitch;
    uint32_t format;      /* fx_image_format */
    uint32_t origin;      /* fx_image_origin */
} fx_image_source;

/* Where the file goes. write is called with the bytes in order, a piece at
 * a time; it returns 0 when it took them all, anything else to stop the
 * writing with FX_IMAGE_WRITE_FAILED. */
typedef int (*fx_image_write_fn)(void *context, const void *bytes, size_t length);

typedef struct fx_image_writer {
    fx_image_write_fn write;
    void *context;
} fx_image_writer;

/* Memory the caller owns, as a writer: fx_image_buffer_write with an
 * fx_image_buffer as its context appends to data, and refuses what would
 * not fit. length is how much is written so far. */
typedef struct fx_image_buffer {
    void *data;
    size_t capacity;
    size_t length;
} fx_image_buffer;

FX_IMAGE_API int fx_image_buffer_write(void *buffer, const void *bytes, size_t length);

/* PNG: eight bits a channel, RGB, or RGBA when keep_alpha (and the source
 * has alpha). Each row is filtered whichever way suits it, and deflated.
 *
 *     uint64_t size;
 *     fx_image_png_encode_scratch(&source, &options, &size);
 *     // size bytes of scratch, at any address: about the picture's
 *     // size and 1.4 MiB
 *     fx_image_png_encode(&source, &options, scratch, &writer); */
typedef struct fx_image_png_options {
    uint32_t keep_alpha;
    /* 1, fastest, to 9, smallest; 0 for the default, 6. */
    int32_t level;
} fx_image_png_options;

FX_IMAGE_API fx_image_status fx_image_png_encode_scratch(const fx_image_source *source,
                                                         const fx_image_png_options *options,
                                                         uint64_t *scratch_size);
/* The most bytes the file can take, whatever the pixels; 0 for a source
 * fx_image_png_encode would refuse. */
FX_IMAGE_API uint64_t fx_image_png_encode_bound(const fx_image_source *source, const fx_image_png_options *options);
/* options may be NULL: RGB, the default level. */
FX_IMAGE_API fx_image_status fx_image_png_encode(const fx_image_source *source, const fx_image_png_options *options,
                                                 void *scratch, const fx_image_writer *writer);

/* JPEG: baseline, the standard's tables scaled for the quality as libjpeg
 * scales them. Needs no scratch. */
typedef enum fx_image_chroma {
    FX_IMAGE_CHROMA_HALF = 0, /* 4:2:0, what cameras write, a third smaller */
    FX_IMAGE_CHROMA_FULL = 1  /* 4:4:4, for hard coloured edges */
} fx_image_chroma;

typedef struct fx_image_jpeg_options {
    /* 1, smallest, to 100, least lost; 75 to 95 for a photo. */
    uint32_t quality;
    uint32_t chroma; /* fx_image_chroma */
} fx_image_jpeg_options;

/* The most bytes the file can take; 0 for a source the encoder refuses. */
FX_IMAGE_API uint64_t fx_image_jpeg_encode_bound(const fx_image_source *source, const fx_image_jpeg_options *options);
/* options may be NULL: quality 90, 4:2:0. */
FX_IMAGE_API fx_image_status fx_image_jpeg_encode(const fx_image_source *source, const fx_image_jpeg_options *options,
                                                  const fx_image_writer *writer);

#ifdef __cplusplus
}
#endif

#endif
