/* Functions of PSY-Q's libraries that need no device, in C, for a port to call (docs/port.md): what the libraries calculate,
 * and what they write into memory for the GPU.
 *
 * They give what Sony's give, to the last bit, and leave the same in the GTE, since a game's own code may go on from there.
 * Where that ends, the comment says so. They were written from what the functions do, called from outside with millions of
 * arguments, and from psx-spx on the GTE and the GPU's packets. tests/test_psyq.py compares them.
 *
 * Those that work with the GTE, as the roots do too, or with the BIOS have it from port_cpu (port.h), which a game sets in
 * psx_game_init.
 */
#ifndef PSYQ_H
#define PSYQ_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Angles have 4096 to a turn. Sines, roots and the parts of a rotation have 4096 for 1. */
typedef struct psyq_vector { int32_t x, y, z, pad; } psyq_vector;
typedef struct psyq_matrix { int16_t m[3][3], pad; int32_t t[3]; } psyq_matrix;     /* rows, and what is added to the result */

/* ---- libgte: numbers (psyq_gte.c) ------------------------------------------------------------------------------------- */

/* The sine and cosine of an angle, to the nearest whole number */
int32_t psyq_rsin(int32_t angle);
int32_t psyq_rcos(int32_t angle);
/* The angle at which a point is seen from 0: -2048 to 2048, and 0 for (0, 0). It is less than one off. The library stops the
 * program if one of the two is 0 and the other -80000000h; this gives 0. */
int32_t psyq_ratan2(int32_t y, int32_t x);
/* Square roots: of 100 it is 10 with the first, and of 4096 it is 4096 with the second. They come from the first seven or eight
 * bits of the number, are up to 0.8 percent too small, and are cut off. A negative number gets one as well. */
int32_t psyq_square_root0(int32_t of);
int32_t psyq_square_root12(int32_t of);

/* A vector of the same direction that is 4096 long, or up to 0.8 percent more, and 0 if it is 0. They give the square of the
 * length. Only the lower 16 bits of each part count. A vector longer than 46340 stops the library with an overflow. These go
 * on. */
int32_t psyq_vector_normal(const psyq_vector *v, psyq_vector *result);
int32_t psyq_vector_normal_s(const psyq_vector *v, int16_t result[3]);
int32_t psyq_vector_normal_ss(const int16_t v[3], int16_t result[3]);

/* ---- libgte: matrices (psyq_gte.c) ------------------------------------------------------------------------------------ */

/* The rotation by three angles, about x, y and z. The letters say in which order the three are multiplied. Without any it is
 * XYZ. Those with _gte leave something in the GTE, and some elements are one more or less with them. */
void psyq_rot_matrix(const int16_t angles[3], psyq_matrix *result);
void psyq_rot_matrix_yxz(const int16_t angles[3], psyq_matrix *result);
void psyq_rot_matrix_zxy(const int16_t angles[3], psyq_matrix *result);
/* Some versions reflect each quarter turn about 1023 rather than 1024.
 * These affect matrices only. rsin and rcos stay the same. */
void psyq_rot_matrix_1023(const int16_t angles[3], psyq_matrix *result);
void psyq_rot_matrix_zyx_1023(const int16_t angles[3], psyq_matrix *result);
void psyq_rot_axis_1023(int axis, int32_t angle, psyq_matrix *m);
void psyq_scale_matrix(psyq_matrix *m, const psyq_vector *scale);
void psyq_scale_matrix_local(psyq_matrix *m, const psyq_vector *scale);
void psyq_rot_matrix_gte(const int16_t angles[3], psyq_matrix *result);
void psyq_rot_matrix_yxz_gte(const int16_t angles[3], psyq_matrix *result);
void psyq_rot_matrix_zyx_gte(const int16_t angles[3], psyq_matrix *result);

/* The product of two rotations: into a third matrix, into the first, into the second. The first stays set in the GTE. */
void psyq_mul_matrix0(const psyq_matrix *a, const psyq_matrix *b, psyq_matrix *result);
void psyq_mul_matrix(psyq_matrix *a, const psyq_matrix *b);
void psyq_mul_matrix2(const psyq_matrix *a, psyq_matrix *b);
/* A rotation applied to a vector, without what the matrix adds. It stays set in the GTE. */
void psyq_apply_matrix(const psyq_matrix *m, const int16_t v[3], psyq_vector *result);
void psyq_apply_matrix_sv(const psyq_matrix *m, const int16_t v[3], int16_t result[3]);
void psyq_apply_matrix_lv(const psyq_matrix *m, const psyq_vector *v, psyq_vector *result);

/* ---- libgte: the GTE (psyq_gte.c) ------------------------------------------------------------------------------------- */

/* Switches the GTE on, with the middle of the picture at 0, 0 and the screen 1000 from the eye */
void psyq_init_geom(void);
/* Fog that begins at one depth and is full at another, for a screen that far from the eye. It has to be 100 deep at least, or
 * nothing changes. The library stops the program if the distance is 0; this changes nothing. */
void psyq_set_fog_near_far(int32_t begins, int32_t full, int32_t distance);
/* With only one fog plane the other is five times nearer or farther.
 * Callers own the stack so separate game instances do not share it. */
void psyq_set_fog_near(int32_t near_depth, int32_t distance);
void psyq_set_fog_far(int32_t far_depth, int32_t distance);
typedef struct psyq_matrix_stack {
    uint32_t bytes; /* offset of the next slot, relative to matrix */
    psyq_matrix matrix[20];
} psyq_matrix_stack;
void psyq_push_matrix(psyq_matrix_stack *stack);
void psyq_pop_matrix(psyq_matrix_stack *stack);
void psyq_set_rot_matrix(const psyq_matrix *m);
void psyq_set_light_matrix(const psyq_matrix *m);
void psyq_set_color_matrix(const psyq_matrix *m);
void psyq_set_back_color(int32_t r, int32_t g, int32_t b);
void psyq_set_far_color(int32_t r, int32_t g, int32_t b);
void psyq_get_geom_offset(int32_t *x, int32_t *y);
void psyq_transpose_matrix(const psyq_matrix *m, psyq_matrix *result);
void psyq_trans_matrix(psyq_matrix *m, const psyq_vector *v);
void psyq_set_trans_matrix(const psyq_matrix *m);
void psyq_read_rot_matrix(psyq_matrix *result);         /* and what it adds */
void psyq_set_geom_offset(int32_t x, int32_t y);        /* where the middle of the picture is */
void psyq_set_geom_screen(int32_t distance);
/* A point on the screen: x in the lower half of `place` and y in the upper one. Gives a quarter of the depth. */
int32_t psyq_rot_trans_pers(const int16_t v[3], uint32_t *place, int32_t *depth_cue, int32_t *flags);
void psyq_rot_trans(const int16_t v[3], psyq_vector *result, int32_t *flags);
/* Draws a surface of one color in 4 pieces, in 16 if `times` is 2, and so on: DivideF4. Its corners come in the order of a Z.
 * Nothing is drawn of a surface that is seen from behind, and pieces that are too near or beside the picture are left out.
 * Packets and order are in the game's memory. Gives the place after the packets. For 0 times the library goes on until nothing is
 * left to see, which for most surfaces is never. This draws nothing then. With more than 5 the library overruns its room. */
uint32_t *psyq_divide_f4(const int16_t *const corners[4], uint32_t color, uint32_t *packets, uint32_t *order, int32_t times,
                         int32_t width, int32_t height);

/* ---- libgpu: what the GPU is given (psyq_gpu.c) ----------------------------------------------------------------------- */

/* A TIM has an optional colour table and one pixel block. Offsets are
 * relative to the start of this image. A missing table has zero offsets.
 * Returns the byte offset of the next image, or zero on an invalid header. */
typedef struct psyq_tim {
    uint32_t mode, clut_rect, clut_data, pixel_rect, pixel_data;
} psyq_tim;
uint32_t psyq_read_tim(const void *source, uint32_t available, psyq_tim *image);

typedef struct psyq_rect { int16_t x, y, w, h; } psyq_rect;
typedef struct psyq_draw_env {                          /* where and how the GPU draws: Sony's DRAWENV */
    psyq_rect clip;
    int16_t offset[2];
    psyq_rect texture_window;
    uint16_t texture_page;
    uint8_t dither, draw_shown, clear, r, g, b;
    uint32_t packet[16];                                /* the library's own */
} psyq_draw_env;
typedef struct psyq_disp_env { psyq_rect shown, screen; uint8_t interlaced, colors_24_bit, pad[2]; } psyq_disp_env;

/* The usual settings for a picture at a place in video memory: dithered, with texture page 10, and not cleared first. A picture
 * of no more lines than a television shows may be drawn into while it is seen. `pal`: SetVideoMode has been given 1. */
void psyq_set_def_draw_env(psyq_draw_env *env, int32_t x, int32_t y, int32_t w, int32_t h, int pal);
void psyq_set_def_disp_env(psyq_disp_env *env, int32_t x, int32_t y, int32_t w, int32_t h);

/* Texture pages and palettes as packets name them (psx-spx, "GPU Rendering Attributes"). `colors`: 0 for 4 bits a point, 1 for
 * 8 and 2 for 15. `blending`: how it mixes with the picture behind it */
uint32_t psyq_get_tpage(int32_t colors, int32_t blending, int32_t x, int32_t y);
uint32_t psyq_get_clut(int32_t x, int32_t y);

/* The head of a packet: how many words it has, and the GPU's command. All else is for whoever draws to fill in. */
void psyq_set_poly_f3(void *packet);
void psyq_set_poly_g3(void *packet);
void psyq_set_poly_gt3(void *packet);
void psyq_set_poly_f4(void *packet);
void psyq_set_poly_ft3(void *packet);
void psyq_set_poly_ft4(void *packet);
void psyq_set_poly_g4(void *packet);
void psyq_set_poly_gt4(void *packet);
void psyq_set_sprt16(void *packet);
void psyq_set_tile(void *packet);
void psyq_set_line_g4(void *packet);
void psyq_set_shade_tex(void *packet, int32_t raw);    /* raw texture, ignoring the packet's color */
void psyq_set_line_f2(void *packet);
void psyq_set_line_f3(void *packet);                    /* with the word that ends a line of any length */
void psyq_set_line_g2(void *packet);
void psyq_set_semi_trans(void *packet, int32_t on);     /* lets the picture behind it show through */
/* Whole packets, for settings: the part of video memory that is drawn in, what is added to all places, and a texture page */
void psyq_set_draw_area(void *packet, const psyq_rect *area);
void psyq_set_tex_window(void *packet, const psyq_rect *window);
void psyq_set_draw_mode(void *packet, int32_t draw_shown, int32_t dither, uint32_t texture_page, const psyq_rect *window);
void psyq_set_draw_offset(void *packet, const int16_t offset[2]);
void psyq_set_draw_tpage(void *packet, int32_t draw_shown, int32_t dither, uint32_t texture_page);

/* ---- libpress (psyq_press.c) ------------------------------------------------------------------------------------------ */

/* Unpacks a movie's frame, version 1, 2 or 3 of the format, into codes for the MDEC: DecDCTvlc. First comes the word that tells
 * the MDEC how many there are, from the head of the frame, and behind them as many ends of blocks as there is room for by that
 * word. Both are in the game's memory. A frame that has no end stops at the end of it; the library writes on. */
void psyq_dec_dct_vlc(const uint16_t *frame, uint16_t *codes);

/* As above, with the fixed extra block seen on SLUS_005.62. Allow space for the command, all decoded codes rounded
 * to a whole word, then 32 more words. The word count sent to the MDEC still comes from the input header. */
void psyq_dec_dct_vlc_block(const uint16_t *frame, uint16_t *codes);

/* For a game that has scrambled its movies: every halfword behind the head of a frame is XORed with a key. The version in the head
 * may be scrambled as well, so the game says which it is, 2 or 3. 64 ends of blocks follow the codes, in version 2 from the next
 * whole word on. Seen on SLUS_005.62, whose movies are all of version 3. */
void psyq_dec_dct_vlc_scrambled(const uint16_t *frame, uint16_t *codes, int version, uint16_t key);

/* ---- libspu (psyq_spu.c) ---------------------------------------------------------------------------------------------- */

/* Begins a list of what is free in the sound chip's memory, for a number of blocks: a first entry of two words, which are where
 * it begins, with bit 30 set, and how many bytes there are. It answers with the number, or 0 and no list if that is not above 0.
 * The library also notes where the list is. This does not: there is no function here that would take something from it. */
int32_t psyq_spu_init_malloc(int32_t blocks, uint32_t *list);
/* The answer to how sound shall get to the chip: 1 for 1, which is without the DMA, and 0, with it, for all else. It does not
 * matter to libspu.c, where all sound that is sent has arrived at once. */
int32_t psyq_spu_set_transfer_mode(int32_t mode);

/* ---- libapi (psyq_api.c) ---------------------------------------------------------------------------------------------- */

/* No interrupts from here on: gives 1 if there were any before. And on again, whatever was before. */
int32_t psyq_enter_critical_section(void);
void psyq_exit_critical_section(void);

/* Pad buffers and the legacy button word are addresses in game memory. */
void psyq_pad_init(uint32_t destination);
int32_t psyq_init_pad(uint32_t first, int32_t first_size, uint32_t second, int32_t second_size);
int32_t psyq_start_pad(void);
void psyq_init_card(int32_t mode);
void psyq_start_card(void);
void psyq_stop_card(void);
int32_t psyq_card_clear(int32_t channel);

#ifdef __cplusplus
}
#endif
#endif
