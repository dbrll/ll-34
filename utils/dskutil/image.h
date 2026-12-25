/* Disk image layouts, independent of filesystem. */
#ifndef DSK_IMAGE_H
#define DSK_IMAGE_H

#define BLOCK_SIZE   512u
#define RX_BLOCKS    494u
#define RX_TRACKS    77u
#define RX_SECTORS   26u
#define RX_SECTOR_SIZE 128u
#define RX_RAW_SIZE  (RX_TRACKS * RX_SECTORS * RX_SECTOR_SIZE)
#define RX_LOGICAL_SIZE (RX_BLOCKS * BLOCK_SIZE)
#define RL01_BLOCKS  10240u
#define RL02_BLOCKS  20480u

typedef enum {
    IMAGE_RX_PHYSICAL,
    IMAGE_RX_LOGICAL,
    IMAGE_RL01,
    IMAGE_RL02,
    IMAGE_LINEAR
} ImageKind;

typedef struct {
    unsigned char (*block)[BLOCK_SIZE];
    unsigned nblocks;
    ImageKind kind;
    unsigned char track0[RX_SECTORS * RX_SECTOR_SIZE];
} Image;

int image_load(Image *image, const char *path);
int image_clone(Image *dest, const Image *source);
int image_save(const Image *image, const char *path);
void image_free(Image *image);

#endif
