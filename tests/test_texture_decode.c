/* Pixel oracle for packed block rows, odd mip sizes and padded source pitch. */
#include "../host/d3d9_format.c"
#include <assert.h>

static uint32_t seed = 1234567;
static uint8_t random_byte(void) { seed = seed * 1664525u + 1013904223u; return seed >> 24; }

int main(void)
{
    /* D3DSAMP_SRGBTEXTURE: L8 is linearized, A8L8, A8 and the signed and float formats are not. */
    const uint32_t srgb[] = { 21, 22, 50, FOURCC('D','X','T','1'), FOURCC('D','X','T','3'), FOURCC('D','X','T','5') };
    const uint32_t linear[] = { 0, 23, 28, 35, 51, 60, 63, 81, 113, FOURCC('A','T','I','1'), FOURCC('A','T','I','2') };
    for (unsigned i = 0; i < sizeof srgb / sizeof *srgb; ++i) assert(d3d_format_srgb_read(srgb[i]));
    for (unsigned i = 0; i < sizeof linear / sizeof *linear; ++i) assert(!d3d_format_srgb_read(linear[i]));
    /* 16-bit unorm: float textures without GL_EXT_texture_norm16, stored as they are and renderable with it. */
    const uint32_t wide[] = { 81, 34, 36 };
    const uint16_t texels[4] = { 0, 1, 32768, 65535 };
    for (int norm16 = 0; norm16 < 2; ++norm16) {
        for (unsigned i = 0; i < 3; ++i) {
            const d3d_format *f = d3d_format_find(wide[i]);
            uint32_t width = 64 / f->bits;
            void *owned; size_t bytes;
            assert(f->is_float == !norm16 && f->render_target == (norm16 && wide[i] != 81));
            const void *gl = d3d_format_convert(f, (const uint8_t *)texels, width, 1, 8, &owned, &bytes, 0);
            assert(bytes == (norm16 ? 8 : 16) && bytes == width * f->gl_bits / 8);
            if (norm16) assert(!memcmp(gl, texels, 8));
            else for (int k = 0; k < 4; ++k) assert(((const float *)gl)[k] == (float)texels[k] / 65535.0f);
            free(owned);
        }
        d3d_format_use_norm16();
    }
    assert(!d3d_format_find(113)->conv && d3d_format_find(113)->is_float && d3d_format_find(21)->gl_bits == 32);
    /* A depth texel is one value: two texels read two values, not eight. */
    float depth[8];
    d3d_gl_layout_to_rgba(GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, texels + 2, 2, depth);
    assert(depth[0] == 32768 / 65535.0f && depth[4] == 1.0f && depth[1] == 0 && depth[3] == 1);
    const int convs[] = { CONV_DXT1, CONV_DXT3, CONV_DXT5, CONV_ATI1, CONV_ATI2 };
    unsigned checked = 0;
    for (unsigned c = 0; c < 5; ++c) for (uint32_t w = 1; w <= 33; ++w) for (uint32_t h = 1; h <= 17; ++h) {
        uint32_t channels = c < 3 ? 4 : c == 3 ? 1 : 2, block = c == 0 || c == 3 ? 8 : 16;
        uint32_t pitch = ((w + 3) / 4 + 1) * block;
        size_t raw_size = (size_t)pitch * ((h + 3) / 4), size = (size_t)w * h * channels;
        uint8_t *raw = malloc(raw_size), *out = malloc(size + 32);
        assert(raw && out);
        for (size_t i = 0; i < raw_size; ++i) raw[i] = random_byte();
        memset(out, 0xa5, size + 32);
        decode_blocks(convs[c], raw, w, h, pitch, out, channels);
        for (uint32_t y = 0; y < h; ++y) for (uint32_t x = 0; x < w; ++x) {
            const uint8_t *b = raw + (size_t)(y / 4) * pitch + (x / 4) * block;
            unsigned at = y % 4 * 4 + x % 4;
            uint8_t expected[16][4], alpha[16], green[16];
            if (c < 3) {
                decode_color_block(b + (c ? 8 : 0), expected, c != 0);
                if (c == 1) expected[at][3] = ((b[at / 2] >> (4 * (at & 1))) & 15) * 17;
                if (c == 2) { decode_alpha_block(b, alpha); expected[at][3] = alpha[at]; }
            } else {
                decode_alpha_block(b, alpha);
                expected[at][0] = alpha[at];
                if (c == 4) {
                    decode_alpha_block(b, green); decode_alpha_block(b + 8, alpha);
                    expected[at][0] = alpha[at]; expected[at][1] = green[at];
                }
            }
            assert(!memcmp(out + ((size_t)y * w + x) * channels, expected[at], channels));
        }
        for (size_t i = size; i < size + 32; ++i) assert(out[i] == 0xa5);
        free(raw); free(out); ++checked;
    }
    printf("PASS %u texture decodes: DXT1/3/5 and ATI1/2, transparency, odd mips, padded pitch, pixel coordinates and output guards\n", checked);
    return 0;
}
