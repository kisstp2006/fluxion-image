/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* The simpler formats, read: TGA, BMP, QOI and Radiance HDR.
 *
 * Each has a header that says everything the picture's size depends on, so
 * planning reads only that - and, for the uncompressed ones, checks the file
 * is long enough for the pixels it claims. What a run-length coded body
 * holds is found out as it is decoded, so its errors (a file cut short, a run
 * past the picture's end) are reported by the decode, not the plan.
 *
 * Included into fluxion_image.c, which provides the plan's magic and the
 * options' defaults. */

#include "srgb_table.inc"

static FX_ALWAYS_INLINE uint16_t fx_le16(const uint8_t *bytes) { return (uint16_t)(bytes[0] | bytes[1] << 8); }

static FX_ALWAYS_INLINE uint32_t fx_le32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static int fx_starts_with_text(const uint8_t *bytes, size_t length, const char *text) {
    size_t text_length = 0;
    while (text[text_length]) text_length++;
    return fx_starts_with(bytes, length, (const uint8_t *)text, text_length);
}

static FX_ALWAYS_INLINE void fx_put_pixel(uint8_t *destination, uint8_t red, uint8_t green, uint8_t blue, uint8_t alpha) {
    destination[0] = red;
    destination[1] = green;
    destination[2] = blue;
    destination[3] = alpha;
}

/* A sample of `bits` bits, as eight: the top of it when it has more, spread
 * over the whole range when it has fewer. */
static FX_ALWAYS_INLINE uint8_t fx_scale_to_byte(uint32_t value, unsigned bits) {
    if (bits == 0) return 0;
    if (bits >= 8) return (uint8_t)(value >> (bits - 8));
    const uint32_t largest = (1u << bits) - 1;
    return (uint8_t)((value * 255 + largest / 2) / largest);
}

/* Every alpha nought means the alpha was never written: a 32-bit BMP or TGA
 * whose fourth byte is padding. Such a picture is opaque. */
static void fx_opaque_if_no_alpha(uint8_t *pixels, uint64_t pixel_count) {
    for (uint64_t index = 0; index < pixel_count; index++)
        if (pixels[index * 4 + 3] != 0) return;
    for (uint64_t index = 0; index < pixel_count; index++) pixels[index * 4 + 3] = 255;
}

/* The plan's common part, and the checks every format makes of a size. */
static fx_image_status fx_plan_picture(fx_image_plan *plan, fx_image_kind kind, uint64_t width, uint64_t height,
                                       uint64_t scratch_size, size_t length, const fx_image_decode_options *options) {
    if (width == 0 || height == 0 || width > UINT32_MAX || height > UINT32_MAX) return FX_IMAGE_BAD_HEADER;
    const uint64_t pixel_count = width * height;
    if (pixel_count > options->max_pixels) return FX_IMAGE_IMAGE_TOO_LARGE;
    /* Room for the float pixels too: sixteen bytes each. */
    if (pixel_count > (uint64_t)SIZE_MAX / 16 || scratch_size > (uint64_t)SIZE_MAX) return FX_IMAGE_IMAGE_TOO_LARGE;
    plan->width = (uint32_t)width;
    plan->height = (uint32_t)height;
    plan->kind = (uint32_t)kind;
    plan->pixels_size = pixel_count * 4;
    plan->scratch_size = fx_scratch_padded(scratch_size);
    plan->internal[0] = FX_PLAN_MAGIC;
    plan->internal[1] = length;
    return FX_IMAGE_OK;
}

/* ------------------------------------------------------------------- TGA */

/* Truevision's TGA: an 18-byte header, an optional colour map, and the
 * pixels - colour-mapped, true colour or grey, each raw or run-length coded -
 * from the bottom row up unless the header says otherwise. It has no
 * signature, so it is the last thing a file is taken for. */

typedef struct fx_tga_header {
    uint32_t width, height;
    unsigned image_type;       /* 1, 2, 3; 9, 10, 11 for the same run-length coded */
    unsigned pixel_bits;
    unsigned bytes_per_pixel;
    unsigned map_first;        /* the colour map's first index */
    unsigned map_length;       /* how many entries it has */
    unsigned map_entry_bits;
    unsigned map_entry_bytes;
    int top_down;
    int right_to_left;
    int run_length_coded;
    int colour_mapped;
    int grey;
    size_t map_offset;
    size_t data_offset;
} fx_tga_header;

/* The header, checked; status says why not. */
static int fx_tga_header_read(const uint8_t *bytes, size_t length, fx_tga_header *header, fx_image_status *status) {
    *status = FX_IMAGE_BAD_HEADER;
    if (length < 18) {
        *status = FX_IMAGE_TRUNCATED;
        return 0;
    }
    const unsigned id_length = bytes[0], colour_map_type = bytes[1], image_type = bytes[2];
    const unsigned descriptor = bytes[17];
    if (colour_map_type > 1) return 0;
    if (image_type != 1 && image_type != 2 && image_type != 3 && image_type != 9 && image_type != 10 && image_type != 11)
        return 0;
    if (descriptor & 0xC0) return 0; /* interleaved rows: nothing writes them */
    header->image_type = image_type;
    header->run_length_coded = image_type >= 9;
    header->colour_mapped = (image_type & 7) == 1;
    header->grey = (image_type & 7) == 3;
    header->map_first = fx_le16(bytes + 3);
    header->map_length = fx_le16(bytes + 5);
    header->map_entry_bits = bytes[7];
    header->width = fx_le16(bytes + 12);
    header->height = fx_le16(bytes + 14);
    header->pixel_bits = bytes[16];
    header->top_down = (descriptor & 0x20) != 0;
    header->right_to_left = (descriptor & 0x10) != 0;
    if (header->width == 0 || header->height == 0) return 0;

    const unsigned bits = header->pixel_bits;
    if (header->colour_mapped) {
        if (colour_map_type != 1 || header->map_length == 0) return 0;
        if (bits != 8 && bits != 16) return 0;
        const unsigned entry = header->map_entry_bits;
        if (entry != 15 && entry != 16 && entry != 24 && entry != 32) return 0;
    } else if (header->grey) {
        if (bits != 8 && bits != 16) return 0;
    } else if (bits != 15 && bits != 16 && bits != 24 && bits != 32) {
        return 0;
    }
    header->bytes_per_pixel = (bits + 7) / 8;
    header->map_entry_bytes = (header->map_entry_bits + 7) / 8;
    header->map_offset = 18 + (size_t)id_length;
    /* A map may be there, and skipped, beside true colour too. */
    const size_t map_bytes = colour_map_type ? (size_t)header->map_length * header->map_entry_bytes : 0;
    header->data_offset = header->map_offset + map_bytes;
    *status = FX_IMAGE_OK;
    return 1;
}

/* Fifteen or sixteen bits, five a channel, little-endian: opaque, as other
 * readers take it. */
static FX_ALWAYS_INLINE void fx_tga_five_bits(const uint8_t *source, uint8_t *destination) {
    const unsigned value = fx_le16(source);
    fx_put_pixel(destination, fx_scale_to_byte((value >> 10) & 31, 5), fx_scale_to_byte((value >> 5) & 31, 5),
                 fx_scale_to_byte(value & 31, 5), 255);
}

/* One true-colour or grey pixel, or a colour-map entry. */
static FX_ALWAYS_INLINE void fx_tga_colour(const uint8_t *source, unsigned bits, int grey, uint8_t *destination) {
    if (grey) {
        fx_put_pixel(destination, source[0], source[0], source[0], bits == 16 ? source[1] : 255);
        return;
    }
    switch (bits) {
    case 15:
    case 16: fx_tga_five_bits(source, destination); break;
    case 24: fx_put_pixel(destination, source[2], source[1], source[0], 255); break;
    default: fx_put_pixel(destination, source[2], source[1], source[0], source[3]); break;
    }
}

static fx_image_status fx_tga_plan(const uint8_t *bytes, size_t length, const fx_image_decode_options *options,
                                   fx_image_plan *plan) {
    fx_tga_header header;
    fx_image_status status;
    if (!fx_tga_header_read(bytes, length, &header, &status)) return status;
    if (header.data_offset > length) return FX_IMAGE_TRUNCATED;
    const uint64_t pixel_count = (uint64_t)header.width * header.height;
    if (!header.run_length_coded && (uint64_t)(length - header.data_offset) / header.bytes_per_pixel < pixel_count)
        return FX_IMAGE_TRUNCATED;
    return fx_plan_picture(plan, FX_IMAGE_KIND_TGA, header.width, header.height, 0, length, options);
}

/* `count` pixels from `source`, as the file stores them, into RGBA. The
 * kind of pixel is decided once for the stretch, not once a pixel. */
static fx_image_status fx_tga_convert(const fx_tga_header *header, const uint8_t *map_bytes, const uint8_t *source,
                                      size_t count, uint8_t *destination) {
    if (header->colour_mapped) {
        for (size_t pixel = 0; pixel < count; pixel++) {
            const unsigned index = header->bytes_per_pixel == 1 ? source[pixel] : fx_le16(source + pixel * 2);
            if (index < header->map_first || index - header->map_first >= header->map_length)
                return FX_IMAGE_CORRUPT_IMAGE_DATA;
            fx_tga_colour(map_bytes + (size_t)(index - header->map_first) * header->map_entry_bytes,
                          header->map_entry_bits, 0, destination + pixel * 4);
        }
        return FX_IMAGE_OK;
    }
    if (header->grey) {
        for (size_t pixel = 0; pixel < count; pixel++)
            fx_tga_colour(source + pixel * header->bytes_per_pixel, header->pixel_bits, 1, destination + pixel * 4);
        return FX_IMAGE_OK;
    }
    switch (header->pixel_bits) {
    case 32:
        /* Blue, green, red, alpha to red, green, blue, alpha: a word at a time. */
        for (size_t pixel = 0; pixel < count; pixel++) {
            uint32_t value;
            FX_MEMCPY(&value, source + pixel * 4, 4);
            value = (value & 0xFF00FF00u) | (value >> 16 & 0xFFu) | (value & 0xFFu) << 16;
            FX_MEMCPY(destination + pixel * 4, &value, 4);
        }
        break;
    case 24:
        for (size_t pixel = 0; pixel < count; pixel++) {
            const uint8_t *stored = source + pixel * 3;
            fx_put_pixel(destination + pixel * 4, stored[2], stored[1], stored[0], 255);
        }
        break;
    default:
        for (size_t pixel = 0; pixel < count; pixel++) fx_tga_five_bits(source + pixel * 2, destination + pixel * 4);
        break;
    }
    return FX_IMAGE_OK;
}

/* Where the file's row `row` goes: the picture comes out top row first. */
static FX_ALWAYS_INLINE uint8_t *fx_tga_row(const fx_tga_header *header, uint8_t *pixels, uint32_t row) {
    const uint32_t target = header->top_down ? row : header->height - 1 - row;
    return pixels + (size_t)target * header->width * 4;
}

/* What a file cut short did not reach: from `column` of `row` on, nought. */
static fx_image_status fx_tga_cut_short(const fx_tga_header *header, uint8_t *pixels, uint32_t row, uint32_t column) {
    for (; row < header->height; row++, column = 0)
        FX_MEMSET(fx_tga_row(header, pixels, row) + (size_t)column * 4, 0, (size_t)(header->width - column) * 4);
    return FX_IMAGE_TRUNCATED;
}

static fx_image_status fx_tga_decode(const uint8_t *bytes, size_t length, uint8_t *pixels) {
    fx_tga_header header;
    fx_image_status status;
    if (!fx_tga_header_read(bytes, length, &header, &status)) return status;
    if (header.data_offset > length) return FX_IMAGE_TRUNCATED;
    const uint8_t *map_bytes = bytes + header.map_offset;
    const unsigned pixel_bytes = header.bytes_per_pixel;
    const uint32_t width = header.width;
    const uint8_t *input = bytes + header.data_offset;
    const uint8_t *input_end = bytes + length;
    uint32_t row = 0, column = 0;

    if (!header.run_length_coded) {
        const size_t row_bytes = (size_t)width * pixel_bytes;
        for (; row < header.height; row++, input += row_bytes) {
            if ((size_t)(input_end - input) < row_bytes) return fx_tga_cut_short(&header, pixels, row, 0);
            status = fx_tga_convert(&header, map_bytes, input, width, fx_tga_row(&header, pixels, row));
            if (status != FX_IMAGE_OK) return status;
        }
    } else {
        /* Packets of up to 128 pixels, a pixel repeated or given one by one,
         * free to run on from one row into the next. */
        while (row < header.height) {
            if (input >= input_end) return fx_tga_cut_short(&header, pixels, row, column);
            const unsigned packet = *input++;
            size_t count = (packet & 0x7F) + 1;
            const int repeats = (packet & 0x80) != 0;
            uint8_t colour[4];
            if (repeats) {
                if ((size_t)(input_end - input) < pixel_bytes) return fx_tga_cut_short(&header, pixels, row, column);
                status = fx_tga_convert(&header, map_bytes, input, 1, colour);
                if (status != FX_IMAGE_OK) return status;
                input += pixel_bytes;
            } else if ((size_t)(input_end - input) / pixel_bytes < count) {
                count = (size_t)(input_end - input) / pixel_bytes; /* what there is, then cut short */
            }
            const size_t given = count;
            while (count > 0 && row < header.height) {
                const size_t stretch = count < width - column ? count : width - column;
                uint8_t *destination = fx_tga_row(&header, pixels, row) + (size_t)column * 4;
                if (repeats) {
                    for (size_t pixel = 0; pixel < stretch; pixel++) FX_MEMCPY(destination + pixel * 4, colour, 4);
                } else {
                    status = fx_tga_convert(&header, map_bytes, input, stretch, destination);
                    if (status != FX_IMAGE_OK) return status;
                    input += stretch * pixel_bytes;
                }
                count -= stretch;
                column += (uint32_t)stretch;
                if (column == width) column = 0, row++;
            }
            if (!repeats && given < (packet & 0x7F) + 1u && row < header.height)
                return fx_tga_cut_short(&header, pixels, row, column);
        }
    }
    if (header.right_to_left) {
        for (uint32_t row_index = 0; row_index < header.height; row_index++) {
            uint8_t *line = pixels + (size_t)row_index * width * 4;
            for (uint32_t left = 0, right = width - 1; left < right; left++, right--) {
                uint8_t held[4];
                FX_MEMCPY(held, line + (size_t)left * 4, 4);
                FX_MEMCPY(line + (size_t)left * 4, line + (size_t)right * 4, 4);
                FX_MEMCPY(line + (size_t)right * 4, held, 4);
            }
        }
    }
    /* Thirty-two bits with every alpha nought: the alpha was never kept. */
    const int has_alpha = header.colour_mapped ? header.map_entry_bits == 32 : header.pixel_bits == 32;
    if (has_alpha) fx_opaque_if_no_alpha(pixels, (uint64_t)width * header.height);
    return FX_IMAGE_OK;
}

/* Whether a file's first bytes make a TGA header: the last guess made. */
static int fx_tga_looks_like(const uint8_t *bytes, size_t length) {
    fx_tga_header header;
    fx_image_status status;
    return length >= 18 && fx_tga_header_read(bytes, length, &header, &status);
}

/* ------------------------------------------------------------------- BMP */

/* Windows' bitmap: "BM", a file header, one of the DIB headers (OS/2's 12
 * bytes, or 40 to 124), a palette for eight bits a pixel or fewer, and the
 * rows, each padded to four bytes, from the bottom up unless the height is
 * negative. Uncompressed at 1, 2, 4, 8, 16, 24 and 32 bits, with masks for
 * the 16- and 32-bit kinds, and the RLE8 and RLE4 run-length codings. */

enum { FX_BMP_RGB = 0, FX_BMP_RLE8 = 1, FX_BMP_RLE4 = 2, FX_BMP_BITFIELDS = 3, FX_BMP_ALPHA_BITFIELDS = 6 };

typedef struct fx_bmp_channel {
    uint32_t mask;
    unsigned shift;
    unsigned bits;
} fx_bmp_channel;

typedef struct fx_bmp_header {
    uint32_t width, height;
    int top_down;
    unsigned bits;
    unsigned compression;
    size_t data_offset;
    size_t palette_offset;
    unsigned palette_entries;
    unsigned palette_entry_bytes;
    size_t row_bytes;
    fx_bmp_channel channels[4]; /* red, green, blue, alpha */
    int alpha_may_be_padding;  /* the fourth byte of BI_RGB's 32 bits */
} fx_bmp_header;

static void fx_bmp_channel_of(uint32_t mask, fx_bmp_channel *channel) {
    channel->mask = mask;
    channel->shift = 0;
    channel->bits = 0;
    if (!mask) return;
    while (!(mask & 1)) mask >>= 1, channel->shift++;
    while (mask & 1) mask >>= 1, channel->bits++;
}

static FX_ALWAYS_INLINE uint8_t fx_bmp_sample(uint32_t value, const fx_bmp_channel *channel) {
    return fx_scale_to_byte((value & channel->mask) >> channel->shift, channel->bits);
}

static int fx_bmp_header_read(const uint8_t *bytes, size_t length, fx_bmp_header *header, fx_image_status *status) {
    *status = FX_IMAGE_TRUNCATED;
    if (length < 18) return 0;
    *status = FX_IMAGE_BAD_HEADER;
    if (bytes[0] != 'B' || bytes[1] != 'M') return 0;
    const uint32_t header_size = fx_le32(bytes + 14);
    if (header_size != 12 && header_size < 40) return 0;
    if (header_size > 1024) return 0;
    if (length < 14 + (size_t)header_size) {
        *status = FX_IMAGE_TRUNCATED;
        return 0;
    }
    header->data_offset = fx_le32(bytes + 10);
    uint32_t masks[4] = {0, 0, 0, 0};
    uint32_t colours_used = 0;
    int masks_given = 0;
    size_t after_header = 14 + (size_t)header_size;
    if (header_size == 12) {
        header->width = fx_le16(bytes + 18);
        const uint32_t height = fx_le16(bytes + 20);
        header->height = height;
        header->top_down = 0;
        header->bits = fx_le16(bytes + 24);
        header->compression = FX_BMP_RGB;
        header->palette_entry_bytes = 3;
    } else {
        const int32_t width = (int32_t)fx_le32(bytes + 18), height = (int32_t)fx_le32(bytes + 22);
        if (width <= 0 || height == 0 || height == INT32_MIN) return 0;
        header->width = (uint32_t)width;
        header->top_down = height < 0;
        header->height = (uint32_t)(height < 0 ? -height : height);
        header->bits = fx_le16(bytes + 28);
        header->compression = fx_le32(bytes + 30);
        colours_used = fx_le32(bytes + 46);
        header->palette_entry_bytes = 4;
        const int bitfields = header->compression == FX_BMP_BITFIELDS || header->compression == FX_BMP_ALPHA_BITFIELDS;
        if (bitfields) {
            /* In the header from 52 bytes on; after a 40-byte one. */
            const unsigned mask_count = header->compression == FX_BMP_ALPHA_BITFIELDS || header_size >= 56 ? 4 : 3;
            const size_t masks_at = 14 + 40;
            if (length < masks_at + 4 * (size_t)mask_count) {
                *status = FX_IMAGE_TRUNCATED;
                return 0;
            }
            for (unsigned index = 0; index < mask_count; index++) masks[index] = fx_le32(bytes + masks_at + 4 * index);
            if (header_size == 40) after_header += 4 * (size_t)mask_count;
            masks_given = 1;
        }
    }
    if (header->width == 0 || header->height == 0) return 0;
    const unsigned bits = header->bits;
    switch (header->compression) {
    case FX_BMP_RGB:
        if (bits != 1 && bits != 2 && bits != 4 && bits != 8 && bits != 16 && bits != 24 && bits != 32) return 0;
        break;
    case FX_BMP_RLE8:
        if (bits != 8 || header->top_down) return 0;
        break;
    case FX_BMP_RLE4:
        if (bits != 4 || header->top_down) return 0;
        break;
    case FX_BMP_BITFIELDS:
    case FX_BMP_ALPHA_BITFIELDS:
        if (bits != 16 && bits != 32) return 0;
        break;
    default: *status = FX_IMAGE_UNSUPPORTED_CODING; return 0; /* JPEG or PNG inside, and the rest */
    }

    header->alpha_may_be_padding = 0;
    if (!masks_given) {
        if (bits == 16) {
            masks[0] = 0x7C00, masks[1] = 0x03E0, masks[2] = 0x001F;
        } else if (bits == 32) {
            masks[0] = 0x00FF0000, masks[1] = 0x0000FF00, masks[2] = 0x000000FF, masks[3] = 0xFF000000;
        }
    }
    /* Writers that give an alpha mask often leave its bits nought all the same. */
    header->alpha_may_be_padding = bits == 32;
    for (unsigned index = 0; index < 4; index++) fx_bmp_channel_of(masks[index], &header->channels[index]);

    header->palette_entries = 0;
    header->palette_offset = after_header;
    if (bits <= 8) {
        unsigned entries = colours_used ? colours_used : 1u << bits;
        if (entries > 256) entries = 256;
        header->palette_entries = entries;
        if (header->palette_offset + (size_t)entries * header->palette_entry_bytes > length) {
            *status = FX_IMAGE_TRUNCATED;
            return 0;
        }
    }
    header->row_bytes = (size_t)(((uint64_t)header->width * bits + 31) / 32 * 4);
    if (header->data_offset > length) {
        *status = FX_IMAGE_TRUNCATED;
        return 0;
    }
    *status = FX_IMAGE_OK;
    return 1;
}

static fx_image_status fx_bmp_plan(const uint8_t *bytes, size_t length, const fx_image_decode_options *options,
                                   fx_image_plan *plan) {
    fx_bmp_header header;
    fx_image_status status;
    if (!fx_bmp_header_read(bytes, length, &header, &status)) return status;
    const int run_length = header.compression == FX_BMP_RLE8 || header.compression == FX_BMP_RLE4;
    if (!run_length && (uint64_t)(length - header.data_offset) / header.row_bytes < header.height)
        return FX_IMAGE_TRUNCATED;
    return fx_plan_picture(plan, FX_IMAGE_KIND_BMP, header.width, header.height, 0, length, options);
}

/* A palette entry, blue first. Past the palette: black. */
static FX_ALWAYS_INLINE void fx_bmp_palette_colour(const uint8_t *bytes, const fx_bmp_header *header, unsigned index,
                                            uint8_t *destination) {
    if (index >= header->palette_entries) {
        fx_put_pixel(destination, 0, 0, 0, 255);
        return;
    }
    const uint8_t *entry = bytes + header->palette_offset + (size_t)index * header->palette_entry_bytes;
    fx_put_pixel(destination, entry[2], entry[1], entry[0], 255);
}

/* The run-length codings: runs of one index (two alternating, for RLE4),
 * stretches given whole, and escapes for a row's end, the picture's end and
 * a jump ahead. What no run reaches is left transparent. A file that ends
 * without the end marker ends there. */
static fx_image_status fx_bmp_decode_run_length(const uint8_t *bytes, size_t length, const fx_bmp_header *header,
                                                uint8_t *pixels) {
    FX_MEMSET(pixels, 0, (size_t)header->width * header->height * 4);
    const int four_bit = header->compression == FX_BMP_RLE4;
    const uint8_t *input = bytes + header->data_offset;
    const uint8_t *input_end = bytes + length;
    uint32_t column = 0, row_from_bottom = 0;
    while (row_from_bottom < header->height && input_end - input >= 2) {
        const unsigned count = input[0], value = input[1];
        input += 2;
        uint8_t *row = pixels + (size_t)(header->height - 1 - row_from_bottom) * header->width * 4;
        if (count > 0) {
            for (unsigned step = 0; step < count; step++, column++) {
                if (column >= header->width) continue;
                const unsigned index = four_bit ? (step & 1 ? value & 15 : value >> 4) : value;
                fx_bmp_palette_colour(bytes, header, index, row + (size_t)column * 4);
            }
            continue;
        }
        if (value == 0) { /* the row's end */
            column = 0;
            row_from_bottom++;
        } else if (value == 1) { /* the picture's end */
            break;
        } else if (value == 2) { /* a jump right and up */
            if (input_end - input < 2) break;
            column += input[0];
            row_from_bottom += input[1];
            input += 2;
        } else { /* `value` indices given whole, padded to two bytes */
            const size_t given_bytes = four_bit ? (value + 1) / 2 : value;
            const size_t padded_bytes = (given_bytes + 1) & ~(size_t)1;
            if ((size_t)(input_end - input) < given_bytes) return FX_IMAGE_TRUNCATED;
            for (unsigned step = 0; step < value; step++, column++) {
                if (column >= header->width) continue;
                const unsigned index = four_bit ? (step & 1 ? input[step / 2] & 15 : input[step / 2] >> 4) : input[step];
                fx_bmp_palette_colour(bytes, header, index, row + (size_t)column * 4);
            }
            input += (size_t)(input_end - input) < padded_bytes ? given_bytes : padded_bytes;
        }
    }
    return FX_IMAGE_OK;
}

static fx_image_status fx_bmp_decode(const uint8_t *bytes, size_t length, uint8_t *pixels) {
    fx_bmp_header header;
    fx_image_status status;
    if (!fx_bmp_header_read(bytes, length, &header, &status)) return status;
    if (header.compression == FX_BMP_RLE8 || header.compression == FX_BMP_RLE4)
        return fx_bmp_decode_run_length(bytes, length, &header, pixels);
    if ((uint64_t)(length - header.data_offset) / header.row_bytes < header.height) return FX_IMAGE_TRUNCATED;

    const uint32_t width = header.width;
    const unsigned bits = header.bits;
    for (uint32_t row_index = 0; row_index < header.height; row_index++) {
        const uint32_t source_row = header.top_down ? row_index : header.height - 1 - row_index;
        const uint8_t *source = bytes + header.data_offset + (size_t)source_row * header.row_bytes;
        uint8_t *destination = pixels + (size_t)row_index * width * 4;
        if (bits <= 8) {
            const unsigned per_byte = 8 / bits, low_mask = (1u << bits) - 1;
            for (uint32_t column = 0; column < width; column++) {
                const unsigned shift = 8 - bits * (column % per_byte + 1);
                const unsigned index = (source[column / per_byte] >> shift) & low_mask;
                fx_bmp_palette_colour(bytes, &header, index, destination + (size_t)column * 4);
            }
        } else if (bits == 24) {
            for (uint32_t column = 0; column < width; column++) {
                const uint8_t *pixel = source + (size_t)column * 3;
                fx_put_pixel(destination + (size_t)column * 4, pixel[2], pixel[1], pixel[0], 255);
            }
        } else {
            const fx_bmp_channel *channels = header.channels;
            for (uint32_t column = 0; column < width; column++) {
                const uint32_t value = bits == 16 ? fx_le16(source + (size_t)column * 2) : fx_le32(source + (size_t)column * 4);
                const uint8_t alpha = channels[3].mask ? fx_bmp_sample(value, &channels[3]) : 255;
                fx_put_pixel(destination + (size_t)column * 4, fx_bmp_sample(value, &channels[0]),
                             fx_bmp_sample(value, &channels[1]), fx_bmp_sample(value, &channels[2]), alpha);
            }
        }
    }
    if (header.alpha_may_be_padding) fx_opaque_if_no_alpha(pixels, (uint64_t)width * header.height);
    return FX_IMAGE_OK;
}

static int fx_bmp_looks_like(const uint8_t *bytes, size_t length) {
    if (length < 18 || bytes[0] != 'B' || bytes[1] != 'M') return 0;
    const uint32_t header_size = fx_le32(bytes + 14);
    return header_size == 12 || header_size == 40 || header_size == 52 || header_size == 56 || header_size == 64 ||
           header_size == 108 || header_size == 124;
}

/* ------------------------------------------------------------------- QOI */

/* The Quite OK Image format: "qoif", the size, and a stream of small codes
 * against the previous pixel and a 64-entry table of recent ones, ending in
 * seven zero bytes and a one. Its whole body is codes, so planning reads the
 * header and the decode finds out whether there were enough of them. */

enum {
    FX_QOI_HEADER_BYTES = 14,
    FX_QOI_OP_RGB = 0xFE,
    FX_QOI_OP_RGBA = 0xFF,
    FX_QOI_OP_INDEX = 0x00, /* the top two bits of the rest */
    FX_QOI_OP_DIFF = 0x40,
    FX_QOI_OP_LUMA = 0x80,
    FX_QOI_OP_RUN = 0xC0
};

static fx_image_status fx_qoi_plan(const uint8_t *bytes, size_t length, const fx_image_decode_options *options,
                                   fx_image_plan *plan) {
    if (length < FX_QOI_HEADER_BYTES) return FX_IMAGE_TRUNCATED;
    if (!fx_starts_with_text(bytes, length, "qoif")) return FX_IMAGE_BAD_HEADER;
    const unsigned channels = bytes[12], colour_space = bytes[13];
    if ((channels != 3 && channels != 4) || colour_space > 1) return FX_IMAGE_BAD_HEADER;
    return fx_plan_picture(plan, FX_IMAGE_KIND_QOI, fx_be32(bytes + 4), fx_be32(bytes + 8), 0, length, options);
}

static fx_image_status fx_qoi_decode(const uint8_t *bytes, size_t length, uint32_t width, uint32_t height,
                                     uint8_t *pixels) {
    const uint8_t *input = bytes + FX_QOI_HEADER_BYTES;
    const uint8_t *input_end = bytes + length;
    uint8_t recent[64][4];
    FX_MEMSET(recent, 0, sizeof recent);
    uint8_t red = 0, green = 0, blue = 0, alpha = 255;
    uint8_t *output = pixels;
    uint8_t *const output_end = pixels + (size_t)width * height * 4;
    while (output < output_end) {
        if (input >= input_end) break;
        const unsigned code = *input++;
        if (code >= FX_QOI_OP_RUN && code < FX_QOI_OP_RGB) {
            /* The pixel before, 1 to 62 times more. */
            size_t repeat = (code & 0x3F) + 1;
            if (repeat > (size_t)(output_end - output) / 4) repeat = (size_t)(output_end - output) / 4;
            const uint8_t pixel[4] = {red, green, blue, alpha};
            for (size_t step = 0; step < repeat; step++, output += 4) FX_MEMCPY(output, pixel, 4);
            FX_MEMCPY(recent[(red * 3 + green * 5 + blue * 7 + alpha * 11) % 64], pixel, 4);
            continue;
        }
        if (code == FX_QOI_OP_RGB) {
            if (input_end - input < 3) break;
            red = input[0], green = input[1], blue = input[2];
            input += 3;
        } else if (code == FX_QOI_OP_RGBA) {
            if (input_end - input < 4) break;
            red = input[0], green = input[1], blue = input[2], alpha = input[3];
            input += 4;
        } else {
            const unsigned operand = code & 0x3F;
            switch (code & 0xC0) {
            case FX_QOI_OP_INDEX:
                red = recent[operand][0], green = recent[operand][1];
                blue = recent[operand][2], alpha = recent[operand][3];
                break;
            case FX_QOI_OP_DIFF:
                red = (uint8_t)(red + ((operand >> 4) & 3) - 2);
                green = (uint8_t)(green + ((operand >> 2) & 3) - 2);
                blue = (uint8_t)(blue + (operand & 3) - 2);
                break;
            default: { /* FX_QOI_OP_LUMA */
                if (input >= input_end) goto cut_short;
                const unsigned second = *input++;
                const int green_difference = (int)operand - 32;
                red = (uint8_t)(red + green_difference - 8 + (int)(second >> 4));
                green = (uint8_t)(green + green_difference);
                blue = (uint8_t)(blue + green_difference - 8 + (int)(second & 15));
                break;
            }
            }
        }
        const uint8_t pixel[4] = {red, green, blue, alpha};
        FX_MEMCPY(output, pixel, 4);
        FX_MEMCPY(recent[(red * 3 + green * 5 + blue * 7 + alpha * 11) % 64], pixel, 4);
        output += 4;
    }
    if (output == output_end) return FX_IMAGE_OK;
cut_short:
    FX_MEMSET(output, 0, (size_t)(output_end - output));
    return FX_IMAGE_TRUNCATED;
}

/* ------------------------------------------------------------------- HDR */

/* Radiance's RGBE: a text header ending in an empty line, the size as
 * "-Y height +X width", and scanlines of four bytes a pixel - red, green and
 * blue sharing the fourth as their exponent - each run-length coded a
 * channel at a time, or (in old files) flat with runs of the pixel before.
 *
 * The light is linear and may be far past one. fx_image_decode_float gives
 * it as it is; fx_image_decode clamps it to one and encodes it with the sRGB
 * curve, as eight bits a channel. */

typedef struct fx_hdr_header {
    uint32_t width, height;
    int bottom_up;
    size_t data_offset;
} fx_hdr_header;

/* One line of the header, without its newline; 0 when the file ends first. */
static int fx_hdr_line(const uint8_t *bytes, size_t length, size_t *position, const uint8_t **line,
                       size_t *line_length) {
    const size_t start = *position;
    size_t end = start;
    while (end < length && bytes[end] != '\n') end++;
    if (end >= length) return 0;
    *line = bytes + start;
    *line_length = end - start;
    *position = end + 1;
    return 1;
}

/* A decimal number at *cursor, moving past it; 0 when there is none. */
static int fx_hdr_number(const uint8_t **cursor, const uint8_t *end, uint32_t *number) {
    const uint8_t *at_digit = *cursor;
    uint64_t value = 0;
    if (at_digit >= end || *at_digit < '0' || *at_digit > '9') return 0;
    while (at_digit < end && *at_digit >= '0' && *at_digit <= '9') {
        value = value * 10 + (uint64_t)(*at_digit++ - '0');
        if (value > UINT32_MAX) return 0;
    }
    *cursor = at_digit;
    *number = (uint32_t)value;
    return 1;
}

/* `word` at *cursor, after any spaces, moving past it and the spaces after. */
static int fx_hdr_word(const uint8_t **cursor, const uint8_t *end, const char *word) {
    const uint8_t *at_letter = *cursor;
    while (at_letter < end && *at_letter == ' ') at_letter++;
    for (; *word; word++, at_letter++)
        if (at_letter >= end || *at_letter != (uint8_t)*word) return 0;
    while (at_letter < end && *at_letter == ' ') at_letter++;
    *cursor = at_letter;
    return 1;
}

static fx_image_status fx_hdr_header_read(const uint8_t *bytes, size_t length, fx_hdr_header *header) {
    size_t position = 0;
    const uint8_t *line;
    size_t line_length;
    if (!fx_hdr_line(bytes, length, &position, &line, &line_length)) return FX_IMAGE_TRUNCATED;
    if (!fx_starts_with_text(line, line_length, "#?RADIANCE") && !fx_starts_with_text(line, line_length, "#?RGBE"))
        return FX_IMAGE_BAD_HEADER;
    for (;;) {
        if (!fx_hdr_line(bytes, length, &position, &line, &line_length)) return FX_IMAGE_TRUNCATED;
        if (line_length > 0 && line[line_length - 1] == '\r') line_length--;
        if (line_length == 0) break;
        if (fx_starts_with_text(line, line_length, "FORMAT=")) {
            if (fx_starts_with_text(line, line_length, "FORMAT=32-bit_rle_xyze")) return FX_IMAGE_UNSUPPORTED_COLOUR;
            if (!fx_starts_with_text(line, line_length, "FORMAT=32-bit_rle_rgbe")) return FX_IMAGE_UNSUPPORTED_COLOUR;
        }
        /* EXPOSURE, GAMMA, PRIMARIES, the program's name: not needed to read it. */
    }
    if (!fx_hdr_line(bytes, length, &position, &line, &line_length)) return FX_IMAGE_TRUNCATED;
    const uint8_t *cursor = line, *line_end = line + line_length;
    if (line_end > cursor && line_end[-1] == '\r') line_end--;
    uint32_t height, width;
    if (fx_hdr_word(&cursor, line_end, "-Y")) {
        header->bottom_up = 0;
    } else if (fx_hdr_word(&cursor, line_end, "+Y")) {
        header->bottom_up = 1;
    } else {
        /* "+X" or "-X" first: stored a column at a time, which nothing writes. */
        const int columns_first = fx_hdr_word(&cursor, line_end, "+X") || fx_hdr_word(&cursor, line_end, "-X");
        return columns_first ? FX_IMAGE_UNSUPPORTED_CODING : FX_IMAGE_BAD_HEADER;
    }
    if (!fx_hdr_number(&cursor, line_end, &height)) return FX_IMAGE_BAD_HEADER;
    if (!fx_hdr_word(&cursor, line_end, "+X")) return FX_IMAGE_BAD_HEADER;
    if (!fx_hdr_number(&cursor, line_end, &width)) return FX_IMAGE_BAD_HEADER;
    if (width == 0 || height == 0) return FX_IMAGE_BAD_HEADER;
    header->width = width;
    header->height = height;
    header->data_offset = position;
    return FX_IMAGE_OK;
}

static fx_image_status fx_hdr_plan(const uint8_t *bytes, size_t length, const fx_image_decode_options *options,
                                   fx_image_plan *plan) {
    fx_hdr_header header;
    const fx_image_status status = fx_hdr_header_read(bytes, length, &header);
    if (status != FX_IMAGE_OK) return status;
    /* A scanline's four channels, gathered before they are put together. */
    return fx_plan_picture(plan, FX_IMAGE_KIND_HDR, header.width, header.height, (uint64_t)header.width * 4, length,
                           options);
}

/* One scanline into `scanline`, four bytes a pixel, red, green, blue and the
 * exponent. `planes` is width * 4 bytes to gather the new coding's channels
 * in. Returns how far the input got; NULL when it ran out or broke. */
static const uint8_t *fx_hdr_scanline(const uint8_t *input, const uint8_t *input_end, uint32_t width,
                                      uint8_t *scanline, uint8_t *planes, fx_image_status *status) {
    *status = FX_IMAGE_TRUNCATED;
    if (input_end - input < 4) return NULL;
    const int new_coding = width >= 8 && width <= 0x7FFF && input[0] == 2 && input[1] == 2 && !(input[2] & 0x80);
    if (new_coding) {
        if (((uint32_t)input[2] << 8 | input[3]) != width) {
            *status = FX_IMAGE_CORRUPT_IMAGE_DATA;
            return NULL;
        }
        input += 4;
        for (unsigned channel = 0; channel < 4; channel++) {
            uint8_t *plane = planes + (size_t)channel * width;
            uint32_t filled = 0;
            while (filled < width) {
                if (input >= input_end) return NULL;
                unsigned count = *input++;
                if (count > 128) { /* a run of one byte */
                    count -= 128;
                    if (count > width - filled) {
                        *status = FX_IMAGE_CORRUPT_IMAGE_DATA;
                        return NULL;
                    }
                    if (input >= input_end) return NULL;
                    FX_MEMSET(plane + filled, *input++, count);
                } else { /* bytes given one by one */
                    if (count == 0 || count > width - filled) {
                        *status = FX_IMAGE_CORRUPT_IMAGE_DATA;
                        return NULL;
                    }
                    if ((size_t)(input_end - input) < count) return NULL;
                    FX_MEMCPY(plane + filled, input, count);
                    input += count;
                }
                filled += count;
            }
        }
        for (uint32_t column = 0; column < width; column++)
            for (unsigned channel = 0; channel < 4; channel++)
                scanline[(size_t)column * 4 + channel] = planes[(size_t)channel * width + column];
        return input;
    }
    /* Flat, with the old runs: a pixel of 1, 1, 1 and a count repeats the one
     * before, count times; consecutive runs make bigger counts. */
    uint32_t filled = 0;
    unsigned run_shift = 0;
    while (filled < width) {
        if (input_end - input < 4) return NULL;
        if (input[0] == 1 && input[1] == 1 && input[2] == 1) {
            if (filled == 0 || run_shift > 24) {
                *status = FX_IMAGE_CORRUPT_IMAGE_DATA;
                return NULL;
            }
            uint64_t count = (uint64_t)input[3] << run_shift;
            if (count > width - filled) count = width - filled;
            for (uint64_t step = 0; step < count; step++, filled++)
                FX_MEMCPY(scanline + (size_t)filled * 4, scanline + (size_t)(filled - 1) * 4, 4);
            run_shift += 8;
        } else {
            FX_MEMCPY(scanline + (size_t)filled * 4, input, 4);
            filled++;
            run_shift = 0;
        }
        input += 4;
    }
    return input;
}

/* 2 to the power `exponent`, for -149 to 127, made from its bits. */
static FX_ALWAYS_INLINE float fx_power_of_two(int exponent) {
    uint32_t bits;
    if (exponent >= -126) {
        bits = (uint32_t)(exponent + 127) << 23;
    } else {
        bits = 1u << (exponent + 149); /* below the normal range */
    }
    float value;
    FX_MEMCPY(&value, &bits, 4);
    return value;
}

/* An RGBE pixel as three floats: each mantissa byte over 256, times 2 to the
 * shared exponent less 128 - as Greg Ward's rgbe.c reads it, and the loaders
 * built on it. An exponent of nought is black. */
static FX_ALWAYS_INLINE void fx_rgbe_to_float(const uint8_t *rgbe, float *destination) {
    if (rgbe[3] == 0) {
        destination[0] = destination[1] = destination[2] = 0.0f;
    } else {
        const float scale = fx_power_of_two((int)rgbe[3] - (128 + 8));
        destination[0] = (float)rgbe[0] * scale;
        destination[1] = (float)rgbe[1] * scale;
        destination[2] = (float)rgbe[2] * scale;
    }
    destination[3] = 1.0f;
}

static FX_ALWAYS_INLINE uint8_t fx_linear_to_srgb_byte(float linear) {
    if (!(linear > 0.0f)) return 0; /* NaN too */
    if (linear >= 1.0f) return 255;
    return fx_srgb_table[(int)(linear * (float)(FX_SRGB_STEPS - 1) + 0.5f)];
}

/* Into eight-bit RGBA (`as_float` 0) or float RGBA (`as_float` 1). A file
 * cut short gives the rows it had, the rest black, and TRUNCATED. */
static fx_image_status fx_hdr_decode(const uint8_t *bytes, size_t length, void *pixels, uint8_t *scratch,
                                     int as_float) {
    fx_hdr_header header;
    fx_image_status status = fx_hdr_header_read(bytes, length, &header);
    if (status != FX_IMAGE_OK) return status;
    const uint32_t width = header.width;
    const size_t pixel_bytes = as_float ? 16 : 4;
    const uint8_t *input = bytes + header.data_offset;
    const uint8_t *input_end = bytes + length;
    /* The scanline is read into the row it becomes: four bytes a pixel fit in
     * the first quarter of a float row, or exactly in an eight-bit one, and
     * each pixel is widened from the last backwards. */
    for (uint32_t row_index = 0; row_index < header.height; row_index++) {
        const uint32_t target_row = header.bottom_up ? header.height - 1 - row_index : row_index;
        uint8_t *row = (uint8_t *)pixels + (size_t)target_row * width * pixel_bytes;
        const uint8_t *next = fx_hdr_scanline(input, input_end, width, row, scratch, &status);
        if (!next) {
            for (uint32_t rest = row_index; rest < header.height; rest++) {
                const uint32_t blank_row = header.bottom_up ? header.height - 1 - rest : rest;
                uint8_t *blank = (uint8_t *)pixels + (size_t)blank_row * width * pixel_bytes;
                FX_MEMSET(blank, 0, (size_t)width * pixel_bytes);
                if (as_float)
                    for (uint32_t column = 0; column < width; column++) ((float *)blank)[(size_t)column * 4 + 3] = 1.0f;
                else
                    for (uint32_t column = 0; column < width; column++) blank[(size_t)column * 4 + 3] = 255;
            }
            return status;
        }
        input = next;
        if (as_float) {
            float *floats = (float *)row;
            for (uint32_t column = width; column-- > 0;) {
                uint8_t rgbe[4];
                FX_MEMCPY(rgbe, row + (size_t)column * 4, 4);
                fx_rgbe_to_float(rgbe, floats + (size_t)column * 4);
            }
        } else {
            for (uint32_t column = 0; column < width; column++) {
                uint8_t *pixel = row + (size_t)column * 4;
                float light[4];
                fx_rgbe_to_float(pixel, light);
                fx_put_pixel(pixel, fx_linear_to_srgb_byte(light[0]), fx_linear_to_srgb_byte(light[1]),
                             fx_linear_to_srgb_byte(light[2]), 255);
            }
        }
    }
    return FX_IMAGE_OK;
}

static int fx_hdr_looks_like(const uint8_t *bytes, size_t length) {
    return fx_starts_with_text(bytes, length, "#?RADIANCE") || fx_starts_with_text(bytes, length, "#?RGBE");
}
