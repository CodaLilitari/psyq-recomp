# Editing the displayed frame

A port can observe the geometry engine and refine a triangle before the hardware renderer draws it. The operations are optional. The console still sees its own integer coordinates, order of commands, texture transfers, frame timing and video memory.

[OpenEhrgeiz](https://github.com/CodaLilitari/OpenEhrgeiz) uses this separation for local fighter lighting, subpixel positions and rounded joints. [OpenTerasKasi](https://github.com/CodaLilitari/OpenTerasKasi/blob/main/docs/picture.md) uses it for steady models, textures in perspective, a widescreen picture whose menus and life bars keep their shape, and a new display for the fight. The toolkit has no character names, game addresses, palettes or model formats. See [presentation.h](../runtime/presentation.h) for the C11 contract.

## Start with a color change

Install the callbacks in the port's existing `psx_game_init` when the user requests the option and the hardware sink is present. The following example dims the recorded triangles. A real port should first isolate its own draw calls.

```c
#include "devices.h"
#include "presentation.h"

static void dim(psx_render_vertex *v, psx_render_edit *edit, uint32_t n) {
    (void)edit;
    for (uint32_t i = 0; i < 3*n; ++i) {
        v[i].r /= 2;
        v[i].g /= 2;
        v[i].b /= 2;
    }
}

/* Call from psx_game_init. */
static void display_option(int enabled) {
    psx_render_filter = enabled && psx_gpu_hw ? dim : NULL;
}
```

The [hardware renderer](../runtime/gpu_hw.c) flushes the draw list, runs the filter on the guest thread and hands off the frame. It may call the filter with `(NULL, NULL, 0)` on empty or oversized lists and on allocation failure. Use that as a frame boundary too. Never retain the input pointers. Do not call SDL, issue guest commands, change the simulation or touch another thread's state from either callback. The CPU renderer and the headless runner do not submit display lists.

## Identify the surface

1. Set `psx_projection_hook` to observe [RTPS and each point of RTPT](../runtime/gte.c). Copy the values you need before returning. The callback gives you the input vector, transformed camera coordinates before saturation, integer screen coordinates, fractional screen coordinates and the two focal scales. Widescreen affects the horizontal projection.
2. Determine which ordered list the game submits. Double buffering means the latest transform can belong to the *next* displayed frame. Bound your history and discard stale matches on a scene change or missing call.
3. Verify multiple independent attributes. Texture pages, UVs, screen coordinates and model inputs can all repeat. [psx_gpu_peek_vram](../runtime/devices.h) reads one native 16-bit word on the guest thread, wrapping at 1024 words and at the active VRAM height. It leaves the GP0 transfer cursor alone. This is the current VRAM image. A texture replaced or overwritten partway through the list may differ at draw time.
4. Skip ambiguous or clipped surfaces. For position edits, consider failing the whole connected component if any shared edge is uncertain.

Often the port can say where a triangle comes from. Each edit starts with three things filled in:

- `packet` is the guest address of the drawing command's first word, always in the form `80xxxxxxh`, or 0 for a command that was not read from memory. A [wrapper](architecture.md#native-wrappers) around the game's routine that builds the packets knows which model or panel each address belongs to. Both halves of a quad, and both passes of a blended texture, have the same address.
- `origin` is the drawing offset that is already in `x` and `y`. Take it off to compare with the coordinates in the packet.
- `area` is the drawing area. It tells the two buffers apart.

Packets get overwritten. Note them when they are built, and forget them when the filter has seen the list they belong to.

## Describe the edits

Each triple of vertices has one edit, zero apart from the three fields above. Change only the positions, `w` and RGB in the original vertices. The edit can also specify these independent operations.

- `w` in each vertex is its distance from the viewer. It is 1 as recorded, and then a texture is stretched flat, as on the console. With the real distances in all three corners, texture and shading follow the perspective. The scale does not matter, only the proportions. A triangle with a corner at or behind the viewer is drawn flat.
- `tile` gives a page-relative rectangle in **texels** for an image uploaded in multiple pieces. The renderer checks the actual decoded texels, dimensions and depth against the active texture pack in command order. A missing or invalid match falls back to the usual upload bounds. Texture windows ignore the hint.
- `split` replaces one face with four. Set `edge[i]` to the projected midpoint of the edge **opposite** corner `i`. Both adjacent faces must agree on that point. The renderer interpolates UVs and RGB at the midpoints and retains the draw state.
- `before` optionally points at one neighboring triangle to insert just before its host. Give it its own positions, UVs, RGB, tile and, when the host is split, edge points. The renderer inherits the host's pipeline, page, palette, texture window and flags. Keep the patch storage alive and unchanged until submission returns. Port-owned storage reused at the next callback is suitable.
- `kept` shows the [kept picture](#a-picture-of-the-picture) instead of the triangle's texture. It says where that picture lies on the texture page, in texels. Only here may the filter change `u` and `v`, and they may leave the page.

The renderer validates contiguous draws and limits filters to 65,536 original triangles per list. It reserves the full subdivision buffer before calling a filter. If extra neighbors do not fit, it drops the additions as a group. The filter cannot remove commands or change their order.

A triangle can cover one whole line or column on the console, because it is one pixel high with a level upper edge, or one wide with an upright left edge ([why](architecture.md#the-picture-measured)). Enlarged it would be a wedge, so the renderer draws the whole line. This happens after the filter, and not if the filter gave the triangle depth, split it or put a neighbor before it. A frame without such triangles has no edit list when the callback stays unset.

## A picture of the picture

Some games read their screen back and show it again: behind a pause menu, or in pieces that fly apart. The game's copy has its own size and 15 bits a pixel, and in widescreen it is a copy of the wrong shape. A wrapper around the game's copying routine can call `psx_render_keep(x, y, w, h)` when the picture is finished. The hardware renderer then keeps that part of the screen at its own resolution, at this point of the drawing order. Triangles whose edit has `kept` show it until the next call replaces it. Without the hardware renderer, or if there is no memory for the copy, the game's own texture is drawn.

## A drawing over the picture

Life bars, names and other flat things can be drawn anew at the window's own resolution. Set `psx_render_overlay`: once a frame, after the filter, it answers with triangles that the hardware renderer lays over the finished picture, in the order given. They have colors and opacity, no textures. The console's video memory never sees them, so each player of an online game can have his own (`psx_picture_option`).

- The units are square on every screen. The picture is 480 of them high and 640 wide, or 853⅓ in the expanded view. `pixel` is the size of one pixel of the window: a rim that wide, fading to nothing, makes a soft edge.
- A corner's opacity `a` takes light from what is behind it, and its color is added. So the colors are already multiplied by the opacity, and with `a = 0` a color shines on top of the picture.
- The overlay belongs to the picture on show. A game with two buffers draws one while the other is on the screen, and `display_x` and `display_y` tell which one that is. Note in the filter what each buffer shows, by the drawing area of its commands.
- What the new drawing replaces must go: the filter can lay all corners of such a triangle on one point.
- `psx_render_keep` asks for the overlay of the part it keeps, and draws it into the kept picture. A pause menu then has it in its background, and it whirls away with the rest of a screen.

Movies in 24 bits have no overlay. The CPU renderer and the headless runner draw none, and `write_ppm` leaves it out: that is the picture as the game has drawn it.

## Flat pictures on a wide screen

The expanded 16:9 view narrows what the geometry engine projects, and the window stretches everything back. What the game draws flat is stretched with it, so on its own the toolkit shows flat screens at 4:3 with bars, and life bars over a fight too wide.

- A filter that puts every flat triangle in place sets `psx_render_fills_wide`. The view then keeps its full width on every screen. Movies in 24 bits still get their bars.
- `psx_projection_unwidened`, set around a game routine, projects its points as on the console. This is for points that only fill the screen, such as a star field.

Both players of an online game need the same view, because the narrowed projection reaches the game's memory. The handshake compares it. Exact corners, depth and the kept picture do not, so they can be an option of each player (`psx_picture_option`).

## Check the result

Run `python -B -m unittest discover tests`. [Runtime tests](../tests/test_runtime.py) cover projection, widescreen, VRAM inspection and native readback. The [offscreen probe](../tests/gpu_hw_probe.c) checks color, a changed silhouette, a recovered triangle, a valid and a missing texture hint, a subsequent draw, a shade in perspective, the given fields, the kept picture at two scales, whole lines, the picture's shape in the window, the port's own drawing there and in a kept picture, restoration and the unmodified guest VRAM hash. [The test driver](../tests/test_gpu_hw.py) needs SDL3 development files and a working graphics backend. A skip means that host has no rendering result.

For a port, compare the same inputs with the option off and on. Check game state separately from the displayed frame. Include two-player views, a partial match, a different costume sharing a mesh, and a scene where nothing should change.
