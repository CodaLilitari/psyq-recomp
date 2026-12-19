/* Exit codes and file handling shared by the two command-line front ends. */
#ifndef PSX_RUNNER_H
#define PSX_RUNNER_H

#include <stdio.h>
#include "devices.h"

/* Keep setup and output errors distinct from all guest stop codes in runtime.h. */
enum { PSX_RUN_USAGE = 64, PSX_RUN_ERROR = 70 };

static int finish_output(FILE *stream, const char *path) {
    int failed = ferror(stream);
    if (fclose(stream) != 0 || failed) {
        fprintf(stderr, "could not finish writing %s\n", path);
        return PSX_RUN_ERROR;
    }
    return 0;
}

static int transfer_vram(const char *path, int writing) {
    static uint16_t words[1024 * 512];
    FILE *f = fopen(path, writing ? "wb" : "rb");
    if (!f) { perror(path); return PSX_RUN_ERROR; }
    if (writing) {
        psx_gpu_save_vram(words);
        fwrite(words, 1, sizeof words, f);
        return finish_output(f, path);
    }
    size_t n = fread(words, 1, sizeof words, f);
    fclose(f);
    if (n != sizeof words) {
        fprintf(stderr, "%s: incomplete VRAM image\n", path);
        return PSX_RUN_ERROR;
    }
    psx_gpu_load_vram(words);
    return 0;
}

#endif
