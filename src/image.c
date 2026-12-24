#include "image.h"
#include "cutil.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <png.h>
#include <jpeglib.h>
#include <setjmp.h>
#include <webp/decode.h>

static _Thread_local char image_error[192] = "";

static void set_error(const char *message)
{
    snprintf(image_error, sizeof(image_error), "%s", message ? message : "");
}

const char *d_image_last_error(void)
{
    return image_error;
}

static bool dimensions_ok(long width, long height)
{
    if (width <= 0 || height <= 0) { set_error("image has no area"); return false; }
    if (width > DISTILL_IMAGE_MAX_DIMENSION || height > DISTILL_IMAGE_MAX_DIMENSION) {
        set_error("image is larger than the decoder will open");
        return false;
    }
    if (width * height > DISTILL_IMAGE_MAX_PIXELS) {
        set_error("image is larger than the decoder will open");
        return false;
    }
    return true;
}

/* Straight alpha to premultiplied, in place, over a buffer already laid out
   as 0xAARRGGBB. A fully opaque image is left alone, which is the common case
   and the one worth not touching. */
static void premultiply(uint32_t *pixels, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        uint32_t pixel = pixels[i];
        uint32_t alpha = pixel >> 24;
        if (alpha == 255) continue;
        if (alpha == 0) { pixels[i] = 0; continue; }
        uint32_t red = (pixel >> 16) & 0xff, green = (pixel >> 8) & 0xff, blue = pixel & 0xff;
        red = (red * alpha + 127) / 255;
        green = (green * alpha + 127) / 255;
        blue = (blue * alpha + 127) / 255;
        pixels[i] = (alpha << 24) | (red << 16) | (green << 8) | blue;
    }
}

/* Component bytes to the packed word the paint layer expects. Written in
   terms of the uint32 value rather than byte offsets so the result does not
   depend on the machine's endianness. */
static inline uint32_t pack(uint8_t red, uint8_t green, uint8_t blue, uint8_t alpha)
{
    return ((uint32_t)alpha << 24) | ((uint32_t)red << 16) | ((uint32_t)green << 8) | blue;
}

static bool starts_with(const unsigned char *bytes, size_t length,
                        const char *magic, size_t magic_length)
{
    return length >= magic_length && memcmp(bytes, magic, magic_length) == 0;
}

const char *d_image_format_name(const unsigned char *bytes, size_t length)
{
    if (!bytes) return "";
    if (starts_with(bytes, length, "\x89PNG\r\n\x1a\n", 8)) return "png";
    if (length >= 3 && bytes[0] == 0xff && bytes[1] == 0xd8 && bytes[2] == 0xff) return "jpeg";
    if (length >= 12 && memcmp(bytes, "RIFF", 4) == 0 && memcmp(bytes + 8, "WEBP", 4) == 0) return "webp";
    if (starts_with(bytes, length, "GIF87a", 6) || starts_with(bytes, length, "GIF89a", 6)) return "gif";
    /* SVG is markup, and markup may open with a declaration, a comment or the
       element itself, so look for the element inside the opening bytes. */
    if (length >= 5) {
        size_t window = length < 512 ? length : 512;
        for (size_t i = 0; i + 4 < window; ++i)
            if (memcmp(bytes + i, "<svg", 4) == 0) return "svg";
    }
    return "";
}

typedef struct {
    const unsigned char *data;
    size_t length;
    size_t pos;
} GifReader;

static bool gif_u8(GifReader *reader, unsigned char *value)
{
    if (reader->pos >= reader->length) {
        set_error("truncated GIF");
        return false;
    }
    *value = reader->data[reader->pos++];
    return true;
}

static bool gif_u16(GifReader *reader, unsigned *value)
{
    if (reader->pos + 2 > reader->length) {
        set_error("truncated GIF");
        return false;
    }
    *value = (unsigned)reader->data[reader->pos] |
             ((unsigned)reader->data[reader->pos + 1] << 8);
    reader->pos += 2;
    return true;
}

static bool gif_skip_subblocks(GifReader *reader)
{
    for (;;) {
        unsigned char count;
        if (!gif_u8(reader, &count)) return false;
        if (!count) return true;
        if (reader->pos + count > reader->length) {
            set_error("truncated GIF");
            return false;
        }
        reader->pos += count;
    }
}

typedef struct {
    GifReader *reader;
    unsigned char block[256];
    size_t block_length, block_pos;
    uint32_t bits;
    int bit_count;
} GifBits;

static bool gif_bits_fill(GifBits *bits, int need)
{
    while (bits->bit_count < need) {
        if (bits->block_pos == bits->block_length) {
            unsigned char count;
            if (!gif_u8(bits->reader, &count)) return false;
            if (!count) {
                set_error("truncated GIF image data");
                return false;
            }
            if (bits->reader->pos + count > bits->reader->length) {
                set_error("truncated GIF");
                return false;
            }
            memcpy(bits->block, bits->reader->data + bits->reader->pos, count);
            bits->reader->pos += count;
            bits->block_length = count;
            bits->block_pos = 0;
        }
        bits->bits |= (uint32_t)bits->block[bits->block_pos++] << bits->bit_count;
        bits->bit_count += 8;
    }
    return true;
}

static bool gif_bits_read(GifBits *bits, int count, unsigned *value)
{
    if (!gif_bits_fill(bits, count)) return false;
    *value = bits->bits & ((1u << count) - 1u);
    bits->bits >>= count;
    bits->bit_count -= count;
    return true;
}

typedef struct {
    uint16_t prefix[4096];
    unsigned char suffix[4096];
    unsigned char stack[4096];
} GifLzw;

static bool gif_decode_lzw(GifReader *reader, int min_code_size,
                           unsigned char *indices, size_t pixel_count)
{
    if (min_code_size < 1 || min_code_size > 8) {
        set_error("unsupported GIF LZW code size");
        return false;
    }
    GifLzw *table = malloc(sizeof(*table));
    if (!table) {
        set_error("out of memory decoding a GIF");
        return false;
    }
    GifBits bits = {.reader = reader};
    int clear = 1 << min_code_size;
    int end = clear + 1;
    int next = clear + 2;
    int code_size = min_code_size + 1;
    int previous = -1;
    size_t produced = 0;
    bool ok = false;
    for (;;) {
        unsigned code_value = 0;
        if (!gif_bits_read(&bits, code_size, &code_value)) goto done;
        int code = (int)code_value;
        if (code == clear) {
            next = clear + 2;
            code_size = min_code_size + 1;
            previous = -1;
            continue;
        }
        if (code == end) {
            if (produced < pixel_count) set_error("truncated GIF image data");
            else ok = true;
            goto done;
        }
        if (previous < 0) {
            if (code >= clear) {
                set_error("invalid GIF image data");
                goto done;
            }
            if (produced < pixel_count) indices[produced++] = (unsigned char)code;
            if (produced >= pixel_count) { ok = true; goto done; }
            previous = code;
            continue;
        }
        int current = code;
        size_t stack_count = 0;
        unsigned char first_char = 0;
        if (current < next) {
            while (current >= clear) {
                if (stack_count >= sizeof(table->stack)) {
                    set_error("invalid GIF image data");
                    goto done;
                }
                table->stack[stack_count++] = table->suffix[current];
                current = table->prefix[current];
            }
            if (current >= clear) {
                set_error("invalid GIF image data");
                goto done;
            }
            if (stack_count >= sizeof(table->stack)) {
                set_error("invalid GIF image data");
                goto done;
            }
            table->stack[stack_count++] = (unsigned char)current;
            first_char = table->stack[stack_count - 1];
            for (size_t i = stack_count; i-- > 0;) {
                if (produced < pixel_count) indices[produced++] = table->stack[i];
            }
        } else if (current == next) {
            int walk = previous;
            while (walk >= clear) {
                if (stack_count >= sizeof(table->stack)) {
                    set_error("invalid GIF image data");
                    goto done;
                }
                table->stack[stack_count++] = table->suffix[walk];
                walk = table->prefix[walk];
            }
            if (walk >= clear || stack_count >= sizeof(table->stack)) {
                set_error("invalid GIF image data");
                goto done;
            }
            table->stack[stack_count++] = (unsigned char)walk;
            first_char = table->stack[stack_count - 1];
            for (size_t i = stack_count; i-- > 0;) {
                if (produced < pixel_count) indices[produced++] = table->stack[i];
            }
            if (produced < pixel_count) indices[produced++] = first_char;
        } else {
            set_error("invalid GIF image data");
            goto done;
        }
        if (produced >= pixel_count) { ok = true; goto done; }
        if (next < 4096) {
            table->prefix[next] = (uint16_t)previous;
            table->suffix[next] = first_char;
            ++next;
            if (next == (1 << code_size) && code_size < 12) ++code_size;
        }
        previous = code;
    }
done:
    free(table);
    return ok;
}

static bool decode_gif(const unsigned char *bytes, size_t length, DImage *out)
{
    if (length < 13) {
        set_error("truncated GIF header");
        return false;
    }
    GifReader reader = {bytes, length, 6};
    unsigned canvas_width = 0, canvas_height = 0;
    unsigned char packed = 0, background = 0, aspect = 0;
    if (!gif_u16(&reader, &canvas_width) || !gif_u16(&reader, &canvas_height) ||
        !gif_u8(&reader, &packed) || !gif_u8(&reader, &background) ||
        !gif_u8(&reader, &aspect)) return false;
    (void)background; (void)aspect;
    if (!dimensions_ok((long)canvas_width, (long)canvas_height)) return false;

    const unsigned char *global_table = NULL;
    size_t global_count = 0;
    if (packed & 0x80) {
        global_count = (size_t)1 << ((packed & 7) + 1);
        if (reader.pos + global_count * 3 > length) {
            set_error("truncated GIF color table");
            return false;
        }
        global_table = bytes + reader.pos;
        reader.pos += global_count * 3;
    }
    size_t pixel_count = (size_t)canvas_width * (size_t)canvas_height;
    uint32_t *pixels = calloc(pixel_count, sizeof(*pixels));
    if (!pixels) {
        set_error("out of memory decoding a GIF");
        return false;
    }

    bool has_transparency = false;
    unsigned transparent_index = 0;
    bool ok = false;
    for (;;) {
        unsigned char marker;
        if (!gif_u8(&reader, &marker)) goto done;
        if (marker == 0x3B) break;
        if (marker == 0x21) {
            unsigned char label;
            if (!gif_u8(&reader, &label)) goto done;
            unsigned char first_size;
            if (!gif_u8(&reader, &first_size)) goto done;
            if (first_size) {
                if (reader.pos + first_size > length) {
                    set_error("truncated GIF");
                    goto done;
                }
                if (label == 0xF9 && first_size >= 4) {
                    unsigned char control = reader.data[reader.pos];
                    has_transparency = (control & 1) != 0;
                    transparent_index = reader.data[reader.pos + 3];
                }
                reader.pos += first_size;
                if (!gif_skip_subblocks(&reader)) goto done;
            }
            continue;
        }
        if (marker != 0x2C) {
            set_error("invalid GIF block");
            goto done;
        }
        unsigned left = 0, top = 0, frame_width = 0, frame_height = 0;
        unsigned char image_packed = 0;
        if (!gif_u16(&reader, &left) || !gif_u16(&reader, &top) ||
            !gif_u16(&reader, &frame_width) || !gif_u16(&reader, &frame_height) ||
            !gif_u8(&reader, &image_packed)) goto done;
        if (!dimensions_ok((long)frame_width, (long)frame_height)) goto done;
        const unsigned char *table = global_table;
        size_t table_count = global_count;
        if (image_packed & 0x80) {
            table_count = (size_t)1 << ((image_packed & 7) + 1);
            if (reader.pos + table_count * 3 > length) {
                set_error("truncated GIF color table");
                goto done;
            }
            table = bytes + reader.pos;
            reader.pos += table_count * 3;
        }
        if (!table || !table_count) {
            set_error("GIF has no color table");
            goto done;
        }
        unsigned char min_code_size;
        if (!gif_u8(&reader, &min_code_size)) goto done;
        size_t frame_pixels = (size_t)frame_width * (size_t)frame_height;
        unsigned char *indices = malloc(frame_pixels);
        if (!indices) {
            set_error("out of memory decoding a GIF");
            goto done;
        }
        bool decoded = gif_decode_lzw(&reader, min_code_size, indices, frame_pixels);
        if (!decoded) {
            free(indices);
            goto done;
        }
        int *row_map = NULL;
        if (image_packed & 0x40) {
            row_map = malloc((size_t)frame_height * sizeof(*row_map));
            if (!row_map) {
                free(indices);
                set_error("out of memory decoding a GIF");
                goto done;
            }
            size_t row = 0;
            static const int starts[4] = {0, 4, 2, 1};
            static const int steps[4] = {8, 8, 4, 2};
            for (int pass = 0; pass < 4; ++pass)
                for (int y = starts[pass]; y < (int)frame_height; y += steps[pass])
                    row_map[row++] = y;
        }
        for (size_t seq = 0; seq < frame_height; ++seq) {
            int y = row_map ? row_map[seq] : (int)seq;
            unsigned target_y = top + (unsigned)y;
            if (target_y >= canvas_height) continue;
            for (size_t x = 0; x < frame_width; ++x) {
                unsigned target_x = left + (unsigned)x;
                if (target_x >= canvas_width) continue;
                unsigned index = indices[seq * frame_width + x];
                if (has_transparency && index == transparent_index) continue;
                if (index >= table_count) continue;
                const unsigned char *color = table + index * 3;
                pixels[(size_t)target_y * canvas_width + target_x] =
                    pack(color[0], color[1], color[2], 255);
            }
        }
        free(row_map);
        free(indices);
        out->width = (int)canvas_width;
        out->height = (int)canvas_height;
        out->pixels = pixels;
        pixels = NULL;
        ok = true;
        goto done;
    }
    set_error("GIF has no image");
done:
    free(pixels);
    return ok;
}

static bool decode_png(const unsigned char *bytes, size_t length, DImage *out)
{
    png_image image;
    memset(&image, 0, sizeof(image));
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, bytes, length)) {
        set_error(image.message[0] ? image.message : "not a readable PNG");
        return false;
    }
    if (!dimensions_ok((long)image.width, (long)image.height)) {
        png_image_free(&image);
        return false;
    }
    /* PNG_FORMAT_RGBA is component order, not word order, so the rows are
       read as bytes and packed rather than cast. */
    image.format = PNG_FORMAT_RGBA;
    size_t count = (size_t)image.width * (size_t)image.height;
    png_bytep rows = malloc(count * 4);
    uint32_t *pixels = malloc(count * sizeof(*pixels));
    if (!rows || !pixels) {
        free(rows); free(pixels);
        png_image_free(&image);
        set_error("out of memory decoding a PNG");
        return false;
    }
    if (!png_image_finish_read(&image, NULL, rows, 0, NULL)) {
        set_error(image.message[0] ? image.message : "truncated PNG");
        free(rows); free(pixels);
        png_image_free(&image);
        return false;
    }
    for (size_t i = 0; i < count; ++i)
        pixels[i] = pack(rows[i * 4], rows[i * 4 + 1], rows[i * 4 + 2], rows[i * 4 + 3]);
    free(rows);
    premultiply(pixels, count);
    out->width = (int)image.width;
    out->height = (int)image.height;
    out->pixels = pixels;
    png_image_free(&image);
    return true;
}

typedef struct {
    struct jpeg_error_mgr base;
    jmp_buf escape;
    char message[JMSG_LENGTH_MAX];
} JpegError;

static void jpeg_fail(j_common_ptr info)
{
    JpegError *error = (JpegError *)info->err;
    (*info->err->format_message)(info, error->message);
    longjmp(error->escape, 1);
}

static bool decode_jpeg(const unsigned char *bytes, size_t length, DImage *out)
{
    struct jpeg_decompress_struct info;
    JpegError error;
    uint32_t *pixels = NULL;
    unsigned char *row = NULL;
    info.err = jpeg_std_error(&error.base);
    error.base.error_exit = jpeg_fail;
    error.message[0] = 0;
    if (setjmp(error.escape)) {
        set_error(error.message[0] ? error.message : "not a readable JPEG");
        jpeg_destroy_decompress(&info);
        free(pixels); free(row);
        return false;
    }
    jpeg_create_decompress(&info);
    jpeg_mem_src(&info, bytes, (unsigned long)length);
    jpeg_read_header(&info, TRUE);
    info.out_color_space = JCS_RGB;
    jpeg_start_decompress(&info);
    if (!dimensions_ok((long)info.output_width, (long)info.output_height)) {
        jpeg_destroy_decompress(&info);
        return false;
    }
    size_t width = info.output_width, height = info.output_height;
    pixels = malloc(width * height * sizeof(*pixels));
    row = malloc(width * (size_t)info.output_components);
    if (!pixels || !row) {
        set_error("out of memory decoding a JPEG");
        jpeg_destroy_decompress(&info);
        free(pixels); free(row);
        return false;
    }
    for (size_t y = 0; y < height; ++y) {
        unsigned char *lines[1] = {row};
        jpeg_read_scanlines(&info, lines, 1);
        /* JPEG carries no alpha, so the rows are opaque and need no
           premultiplication pass. */
        if (info.output_components == 1)
            for (size_t x = 0; x < width; ++x)
                pixels[y * width + x] = pack(row[x], row[x], row[x], 255);
        else
            for (size_t x = 0; x < width; ++x)
                pixels[y * width + x] = pack(row[x * 3], row[x * 3 + 1], row[x * 3 + 2], 255);
    }
    jpeg_finish_decompress(&info);
    jpeg_destroy_decompress(&info);
    free(row);
    out->width = (int)width;
    out->height = (int)height;
    out->pixels = pixels;
    return true;
}

static bool decode_webp(const unsigned char *bytes, size_t length, DImage *out)
{
    int width = 0, height = 0;
    if (!WebPGetInfo(bytes, length, &width, &height)) {
        set_error("not a readable WebP");
        return false;
    }
    if (!dimensions_ok(width, height)) return false;
    uint8_t *rgba = WebPDecodeRGBA(bytes, length, &width, &height);
    if (!rgba) { set_error("truncated WebP"); return false; }
    size_t count = (size_t)width * (size_t)height;
    uint32_t *pixels = malloc(count * sizeof(*pixels));
    if (!pixels) {
        WebPFree(rgba);
        set_error("out of memory decoding a WebP");
        return false;
    }
    for (size_t i = 0; i < count; ++i)
        pixels[i] = pack(rgba[i * 4], rgba[i * 4 + 1], rgba[i * 4 + 2], rgba[i * 4 + 3]);
    WebPFree(rgba);
    premultiply(pixels, count);
    out->width = width;
    out->height = height;
    out->pixels = pixels;
    return true;
}

bool d_image_decode(const unsigned char *bytes, size_t length, DImage *out)
{
    if (!out) return false;
    *out = (DImage){0};
    if (!bytes || !length) { set_error("no image data"); return false; }
    set_error("");
    const char *format = d_image_format_name(bytes, length);
    if (!strcmp(format, "png")) return decode_png(bytes, length, out);
    if (!strcmp(format, "jpeg")) return decode_jpeg(bytes, length, out);
    if (!strcmp(format, "webp")) return decode_webp(bytes, length, out);
    if (!strcmp(format, "gif")) return decode_gif(bytes, length, out);
    /* Naming the format is the useful half of the failure: "no SVG decoder"
       is something a reader can act on, an empty box is not. */
    if (*format) {
        char message[64];
        snprintf(message, sizeof(message), "no decoder for %s images", format);
        set_error(message);
    } else {
        set_error("unrecognised image format");
    }
    return false;
}

bool d_image_load_file(const char *path, DImage *out)
{
    if (out) *out = (DImage){0};
    if (!path || !*path) { set_error("no image path"); return false; }
    FILE *file = d_fopen(path, "rb");
    if (!file) { set_error("cannot open the image file"); return false; }
    if (fseek(file, 0, SEEK_END) != 0) { fclose(file); set_error("cannot read the image file"); return false; }
    long size = ftell(file);
    if (size <= 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        set_error(size == 0 ? "the image file is empty" : "cannot read the image file");
        return false;
    }
    unsigned char *bytes = malloc((size_t)size);
    if (!bytes) { fclose(file); set_error("out of memory reading an image"); return false; }
    size_t read = fread(bytes, 1, (size_t)size, file);
    fclose(file);
    bool ok = read == (size_t)size && d_image_decode(bytes, read, out);
    if (read != (size_t)size) set_error("the image file ended early");
    free(bytes);
    return ok;
}

void d_image_free(DImage *image)
{
    if (!image) return;
    free(image->pixels);
    *image = (DImage){0};
}

bool d_image_resize(const DImage *source, int max_width, int max_height, DImage *out)
{
    if (!out) return false;
    *out = (DImage){0};
    if (!source || !source->pixels || source->width <= 0 || source->height <= 0 ||
        max_width <= 0 || max_height <= 0) {
        set_error("invalid image resize request");
        return false;
    }
    int target_width = source->width, target_height = source->height;
    if (target_width > max_width || target_height > max_height) {
        double sx = (double)max_width / (double)source->width;
        double sy = (double)max_height / (double)source->height;
        double scale = sx < sy ? sx : sy;
        target_width = (int)((double)source->width * scale + 0.5);
        target_height = (int)((double)source->height * scale + 0.5);
        if (target_width < 1) target_width = 1;
        if (target_height < 1) target_height = 1;
        if (target_width > max_width) target_width = max_width;
        if (target_height > max_height) target_height = max_height;
    }
    size_t count = (size_t)target_width * (size_t)target_height;
    uint32_t *pixels = malloc(count * sizeof(*pixels));
    if (!pixels) {
        set_error("out of memory resizing an image");
        return false;
    }
    if (target_width == source->width && target_height == source->height) {
        memcpy(pixels, source->pixels, count * sizeof(*pixels));
    } else {
        for (int y = 0; y < target_height; ++y) {
            int y0 = (int)((long long)y * source->height / target_height);
            int y1 = (int)((long long)(y + 1) * source->height / target_height);
            if (y1 <= y0) y1 = y0 + 1;
            for (int x = 0; x < target_width; ++x) {
                int x0 = (int)((long long)x * source->width / target_width);
                int x1 = (int)((long long)(x + 1) * source->width / target_width);
                if (x1 <= x0) x1 = x0 + 1;
                uint64_t a = 0, r = 0, g = 0, b = 0, n = 0;
                for (int sy2 = y0; sy2 < y1; ++sy2) {
                    const uint32_t *row = source->pixels + (size_t)sy2 * source->width;
                    for (int sx2 = x0; sx2 < x1; ++sx2) {
                        uint32_t pixel = row[sx2];
                        a += (pixel >> 24) & 0xff;
                        r += (pixel >> 16) & 0xff;
                        g += (pixel >> 8) & 0xff;
                        b += pixel & 0xff;
                        ++n;
                    }
                }
                pixels[(size_t)y * target_width + x] =
                    (uint32_t)(((a + n / 2) / n) << 24) |
                    (uint32_t)(((r + n / 2) / n) << 16) |
                    (uint32_t)(((g + n / 2) / n) << 8) |
                    (uint32_t)((b + n / 2) / n);
            }
        }
    }
    out->width = target_width;
    out->height = target_height;
    out->pixels = pixels;
    return true;
}

static const char base64_alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *d_image_png_data_uri(const DImage *image)
{
    if (!image || !image->pixels || image->width <= 0 || image->height <= 0) {
        set_error("no image to encode");
        return NULL;
    }
    size_t count = (size_t)image->width * (size_t)image->height;
    unsigned char *rgba = malloc(count * 4);
    if (!rgba) {
        set_error("out of memory encoding an image");
        return NULL;
    }
    for (size_t i = 0; i < count; ++i) {
        uint32_t pixel = image->pixels[i];
        unsigned alpha = (pixel >> 24) & 0xff;
        unsigned red = (pixel >> 16) & 0xff, green = (pixel >> 8) & 0xff, blue = pixel & 0xff;
        if (alpha && alpha < 255) {
            red = (red * 255 + alpha / 2) / alpha;
            green = (green * 255 + alpha / 2) / alpha;
            blue = (blue * 255 + alpha / 2) / alpha;
            if (red > 255) red = 255;
            if (green > 255) green = 255;
            if (blue > 255) blue = 255;
        } else if (!alpha) {
            red = green = blue = 0;
        }
        rgba[i * 4] = (unsigned char)red;
        rgba[i * 4 + 1] = (unsigned char)green;
        rgba[i * 4 + 2] = (unsigned char)blue;
        rgba[i * 4 + 3] = (unsigned char)alpha;
    }
    png_image png;
    memset(&png, 0, sizeof(png));
    png.version = PNG_IMAGE_VERSION;
    png.width = (png_uint_32)image->width;
    png.height = (png_uint_32)image->height;
    png.format = PNG_FORMAT_RGBA;
    png_alloc_size_t size = 0;
    if (!png_image_write_to_memory(&png, NULL, &size, 0, rgba, 0, NULL) || !size) {
        set_error("could not encode a PNG thumbnail");
        free(rgba);
        return NULL;
    }
    unsigned char *bytes = malloc(size);
    if (!bytes) {
        set_error("out of memory encoding a PNG thumbnail");
        free(rgba);
        return NULL;
    }
    memset(&png, 0, sizeof(png));
    png.version = PNG_IMAGE_VERSION;
    png.width = (png_uint_32)image->width;
    png.height = (png_uint_32)image->height;
    png.format = PNG_FORMAT_RGBA;
    if (!png_image_write_to_memory(&png, bytes, &size, 0, rgba, 0, NULL)) {
        set_error("could not encode a PNG thumbnail");
        free(bytes);
        free(rgba);
        return NULL;
    }
    free(rgba);
    static const char prefix[] = "data:image/png;base64,";
    size_t encoded = ((size + 2) / 3) * 4;
    char *uri = malloc(sizeof(prefix) - 1 + encoded + 1);
    if (!uri) {
        set_error("out of memory encoding a thumbnail URI");
        free(bytes);
        return NULL;
    }
    memcpy(uri, prefix, sizeof(prefix) - 1);
    char *out = uri + sizeof(prefix) - 1;
    for (size_t i = 0; i < size; i += 3) {
        size_t remaining = size - i;
        unsigned a = bytes[i];
        unsigned b = remaining > 1 ? bytes[i + 1] : 0;
        unsigned c = remaining > 2 ? bytes[i + 2] : 0;
        *out++ = base64_alphabet[a >> 2];
        *out++ = base64_alphabet[((a & 3) << 4) | (b >> 4)];
        *out++ = remaining > 1 ? base64_alphabet[((b & 15) << 2) | (c >> 6)] : '=';
        *out++ = remaining > 2 ? base64_alphabet[c & 63] : '=';
    }
    *out = '\0';
    free(bytes);
    return uri;
}

static int base64_value(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool d_image_decode_data_uri(const char *uri, DImage *out)
{
    if (out) *out = (DImage){0};
    if (!uri || strncmp(uri, "data:", 5) != 0) {
        set_error("not a data URI");
        return false;
    }
    const char *marker = strstr(uri + 5, ";base64,");
    if (!marker) {
        set_error("unsupported data URI encoding");
        return false;
    }
    const char *encoded = marker + 8;
    size_t length = strlen(encoded);
    if (length % 4 != 0) {
        set_error("malformed base64 image URI");
        return false;
    }
    size_t capacity = (length / 4) * 3 + 1;
    unsigned char *bytes = malloc(capacity);
    if (!bytes) {
        set_error("out of memory decoding an image URI");
        return false;
    }
    size_t written = 0;
    for (size_t i = 0; i < length; i += 4) {
        int v0 = base64_value((unsigned char)encoded[i]);
        int v1 = base64_value((unsigned char)encoded[i + 1]);
        int v2 = encoded[i + 2] == '=' ? -2 : base64_value((unsigned char)encoded[i + 2]);
        int v3 = encoded[i + 3] == '=' ? -2 : base64_value((unsigned char)encoded[i + 3]);
        if (v0 < 0 || v1 < 0 || v2 == -1 || v3 == -1 || (v2 == -2 && v3 != -2)) {
            set_error("malformed base64 image URI");
            free(bytes);
            return false;
        }
        bytes[written++] = (unsigned char)((v0 << 2) | (v1 >> 4));
        if (v2 >= 0) {
            bytes[written++] = (unsigned char)(((v1 & 15) << 4) | (v2 >> 2));
            if (v3 >= 0) bytes[written++] = (unsigned char)(((v2 & 3) << 6) | v3);
        }
    }
    bool ok = d_image_decode(bytes, written, out);
    free(bytes);
    return ok;
}
