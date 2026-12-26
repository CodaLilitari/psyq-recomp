/* Optional, guest-thread-only observations and presentation edits. See docs/presentation.md.
 * The guest GPU and GTE never read the edited results. No SDL dependency. */
#ifndef PSX_PRESENTATION_H
#define PSX_PRESENTATION_H

#include <stdint.h>

typedef struct psx_projection {
    int32_t local[3];                 /* input before rotation and translation */
    float camera[3];                  /* camera space, pre-saturation */
    int32_t x, y;                     /* integer SXY, including saturation */
    float screen_x, screen_y;         /* before truncation and saturation */
    float lens_x, lens_y;             /* projection distance in each axis */
} psx_projection;

typedef struct psx_render_vertex {
    float x, y, u, v;
    uint8_t r, g, b, a;
    uint32_t tpage, clut, texwin, flags;
} psx_render_vertex;

typedef struct psx_render_tile {
    uint16_t u, v, w, h;               /* texels relative to the triangle's page */
} psx_render_tile;

/* Optional neighboring surface. It inherits the draw state of its host triangle.
 * Use the same split policy, with its own edge points when splitting. */
typedef struct psx_render_patch {
    psx_render_vertex corner[3];       /* x, y, u, v and RGB only */
    psx_render_tile tile;
    float edge[3][2];
} psx_render_patch;

typedef struct psx_render_edit {
    psx_render_tile tile;              /* optional HD lookup before upload bounds */
    int split;                         /* split into four triangles if nonzero */
    float edge[3][2];                  /* projected midpoints opposite each corner */
    const psx_render_patch *before;    /* borrowed through submission, never a stack temporary */
} psx_render_edit;

/* Set in psx_game_init before running the game. Either may remain NULL. Neither callback owns
 * its arguments. The filter receives triples of vertices in draw order and one zeroed edit
 * per triple. Modify only vertex positions and RGB. A zero count still ends a frame. */
extern void (*psx_projection_hook)(const psx_projection *point);
extern void (*psx_render_filter)(psx_render_vertex *vertices, psx_render_edit *edits, uint32_t triangles);

#endif
