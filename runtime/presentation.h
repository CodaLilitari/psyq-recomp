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
    float w;                          /* distance from the viewer, for texturing in perspective; 1 as recorded */
} psx_render_vertex;

typedef struct psx_render_tile {
    uint16_t u, v, w, h;               /* texels relative to the triangle's page */
} psx_render_tile;

/* Where the kept picture (psx_render_keep) lies on the triangle's page, in texels. It may reach beyond the page. */
typedef struct psx_render_kept {
    float x, y, w, h;                  /* w = 0: draw the texture as usual */
} psx_render_kept;

/* Optional neighboring surface. It inherits the draw state and the kept picture of its host triangle.
 * Use the same split policy, with its own edge points when splitting. */
typedef struct psx_render_patch {
    psx_render_vertex corner[3];       /* x, y, u, v, w and RGB only; w = 0 counts as 1 */
    psx_render_tile tile;
    float edge[3][2];
} psx_render_patch;

typedef struct psx_render_edit {
    uint32_t packet;                   /* given: guest address of the drawing command's first word, or 0 */
    int16_t origin[2];                 /* given: the drawing offset, already added to x and y */
    int16_t area[4];                   /* given: the drawing area, left, top, right and bottom, all inside */
    psx_render_tile tile;              /* optional HD lookup before upload bounds */
    psx_render_kept kept;              /* optional: show the kept picture instead of the texture */
    int split;                         /* split into four triangles if nonzero */
    float edge[3][2];                  /* projected midpoints opposite each corner */
    const psx_render_patch *before;    /* borrowed through submission, never a stack temporary */
} psx_render_edit;

/* Set in psx_game_init before running the game. Either may remain NULL. Neither callback owns
 * its arguments. The filter receives triples of vertices in draw order and one edit per triple,
 * zeroed except for what it is given. Modify only vertex positions, w and RGB, and u and v where the
 * kept picture is shown. A zero count still ends a frame. */
extern void (*psx_projection_hook)(const psx_projection *point);
extern void (*psx_render_filter)(psx_render_vertex *vertices, psx_render_edit *edits, uint32_t triangles);

/* Nonzero while the filter arranges flat pictures for a wide screen itself. The expanded 16:9 view then
 * keeps its full width also without 3D, and only 24-bit movies get bars. Read once for each frame. */
extern int psx_render_fills_wide;

/* Keep this part of the picture as it has been drawn so far, at the renderer's resolution. For a game that
 * reads its own screen back and shows it again as a texture. Guest thread only; the last call counts. */
void psx_render_keep(uint32_t x, uint32_t y, uint32_t w, uint32_t h);

/* Nonzero: the points that follow are projected as on the console, without the wide view's narrowing. For a
 * routine whose points only fill the screen, such as a field of stars. Guest thread only. */
extern int psx_projection_unwidened;

#endif
