#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "image.h"

static int fail(const char *message) {
    fprintf(stderr, "dskutil: %s\n", message);
    return -1;
}

static size_t rx_offset(unsigned block, unsigned part) {
    unsigned l = block * 4 + part, track = l / RX_SECTORS, s = l % RX_SECTORS;
    unsigned sector = (2 * s + (s >= 13) + 6 * track) % RX_SECTORS;
    return ((track + 1) * RX_SECTORS + sector) * RX_SECTOR_SIZE;
}

void image_free(Image *image) {
    free(image->block);
    memset(image, 0, sizeof(*image));
}

int image_load(Image *image, const char *path) {
    FILE *f = fopen(path, "rb");
    long size;
    int error = 0;
    unsigned char *raw = NULL;
    if (!f) { perror(path); return -1; }
    if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0 ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return fail("cannot determine image size");
    }
    if (size == RX_RAW_SIZE) {
        image->kind = IMAGE_RX_PHYSICAL;
        image->nblocks = RX_BLOCKS;
    } else if (size == RX_LOGICAL_SIZE) {
        image->kind = IMAGE_RX_LOGICAL;
        image->nblocks = RX_BLOCKS;
    } else if (size == (long)RL01_BLOCKS * BLOCK_SIZE) {
        image->kind = IMAGE_RL01;
        image->nblocks = RL01_BLOCKS;
    } else if (size == (long)RL02_BLOCKS * BLOCK_SIZE) {
        image->kind = IMAGE_RL02;
        image->nblocks = RL02_BLOCKS;
    } else if (size >= 2 * BLOCK_SIZE && size % BLOCK_SIZE == 0 &&
               size <= (long)RL02_BLOCKS * BLOCK_SIZE) {
        /* Simulator images may omit unused trailing blocks. Never pad them. */
        image->kind = IMAGE_LINEAR;
        image->nblocks = (unsigned)(size / BLOCK_SIZE);
    } else {
        fclose(f);
        return fail("unsupported image size (expected RX01 or whole 512-byte blocks, at most RL02)");
    }
    image->block = calloc(image->nblocks, sizeof(*image->block));
    if (!image->block) { fclose(f); return fail("out of memory"); }
    if (image->kind == IMAGE_RX_PHYSICAL) {
        unsigned b, k;
        raw = malloc(RX_RAW_SIZE);
        if (!raw) { fclose(f); image_free(image); return fail("out of memory"); }
        if (fread(raw, 1, RX_RAW_SIZE, f) != RX_RAW_SIZE) error = 1;
        if (!error) {
            memcpy(image->track0, raw, sizeof(image->track0));
            for (b = 0; b < RX_BLOCKS; ++b)
                for (k = 0; k < 4; ++k)
                    memcpy(image->block[b] + k * RX_SECTOR_SIZE,
                           raw + rx_offset(b, k), RX_SECTOR_SIZE);
        }
    } else if (fread(image->block, BLOCK_SIZE, image->nblocks, f) != image->nblocks) {
        error = 1;
    }
    if (fgetc(f) != EOF || ferror(f)) error = 1;
    if (fclose(f) != 0) error = 1;
    free(raw);
    if (error) { image_free(image); return fail("cannot read image or image changed while reading"); }
    return 0;
}

int image_clone(Image *dest, const Image *source) {
    *dest = *source;
    dest->block = malloc((size_t)source->nblocks * BLOCK_SIZE);
    if (!dest->block) { memset(dest, 0, sizeof(*dest)); return fail("out of memory"); }
    memcpy(dest->block, source->block, (size_t)source->nblocks * BLOCK_SIZE);
    return 0;
}

int image_save(const Image *image, const char *path) {
    size_t size = image->kind == IMAGE_RX_PHYSICAL ? RX_RAW_SIZE : (size_t)image->nblocks * BLOCK_SIZE;
    unsigned char *raw = malloc(size);
    FILE *f;
    int error;
    if (!raw) return fail("out of memory");
    if (image->kind == IMAGE_RX_PHYSICAL) {
        unsigned b, k;
        memcpy(raw, image->track0, sizeof(image->track0));
        for (b = 0; b < RX_BLOCKS; ++b)
            for (k = 0; k < 4; ++k)
                memcpy(raw + rx_offset(b, k), image->block[b] + k * RX_SECTOR_SIZE,
                       RX_SECTOR_SIZE);
    } else memcpy(raw, image->block, size);
    f = fopen(path, "wbx");
    if (!f) { perror(path); free(raw); return -1; }
    error = fwrite(raw, 1, size, f) != size;
    if (fclose(f) != 0) error = 1;
    free(raw);
    if (error) {
        remove(path);
        return fail("cannot write output image (partial output removed)");
    }
    return 0;
}
