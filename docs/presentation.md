# Editing the displayed frame

A port can observe the geometry engine and refine a triangle before the hardware renderer draws it. The operations are optional. The console still sees its own integer coordinates, order of commands, texture transfers, frame timing and video memory.

[OpenEhrgeiz](https://github.com/CodaLilitari/OpenEhrgeiz) uses this separation for local fighter lighting, subpixel positions and rounded joints. The toolkit has no character names, game addresses, palettes or model formats. See [presentation.h](../runtime/presentation.h) for the C11 contract.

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

## Describe the edits

Each triple of vertices has one zero-initialized edit. Change only the positions and RGB in the original vertices. The edit can also specify these independent operations.

- `tile` gives a page-relative rectangle in **texels** for an image uploaded in multiple pieces. The renderer checks the actual decoded texels, dimensions and depth against the active texture pack in command order. A missing or invalid match falls back to the usual upload bounds. Texture windows ignore the hint.
- `split` replaces one face with four. Set `edge[i]` to the projected midpoint of the edge **opposite** corner `i`. Both adjacent faces must agree on that point. The renderer interpolates UVs and RGB at the midpoints and retains the draw state.
- `before` optionally points at one neighboring triangle to insert just before its host. Give it its own positions, UVs, RGB, tile and, when the host is split, edge points. The renderer inherits the host's pipeline, page, palette, texture window and flags. Keep the patch storage alive and unchanged until submission returns. Port-owned storage reused at the next callback is suitable.

The renderer validates contiguous draws and limits filters to 65,536 original triangles per list. It reserves the full subdivision buffer before calling a filter. If extra neighbors do not fit, it drops the additions as a group. The filter cannot remove commands or change their order. The normal renderer path has no edit allocation when the callback stays unset.

## Check the result

Run `python -B -m unittest discover tests`. [Runtime tests](../tests/test_runtime.py) cover projection, widescreen, VRAM inspection and native readback. The [offscreen probe](../tests/gpu_hw_probe.c) checks color, a changed silhouette, a recovered triangle, a valid and a missing texture hint, a subsequent draw, restoration and the unmodified guest VRAM hash. [The test driver](../tests/test_gpu_hw.py) needs SDL3 development files and a working graphics backend. A skip means that host has no rendering result.

For a port, compare the same inputs with the option off and on. Check game state separately from the displayed frame. Include two-player views, a partial match, a different costume sharing a mesh, and a scene where nothing should change.
