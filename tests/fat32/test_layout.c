/* SPDX-License-Identifier: MIT */
/* Host test for fat32_mount() against the card layouts a user can have.
 * argv: <image> <expect>  (expect 0 = mount, 1 = refuse). */
#include <stdio.h>
#include <stdint.h>

#include "fat32.h"

static FILE *img;

static int dev_read(void *ctx, uint32_t lba, void *buf)
{
    (void)ctx;
    return fseek(img, (long)lba * 512L, SEEK_SET) == 0 &&
           fread(buf, 1, 512, img) == 512 ? 0 : -1;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s <image> <expect 0|1>\n", argv[0]);
        return 2;
    }
    img = fopen(argv[1], "rb");
    if (img == NULL) {
        perror(argv[1]);
        return 2;
    }
    fat32_dev_t dev = { .read = dev_read };
    fat32_t fs;
    int rc = fat32_mount(&fs, &dev);
    fclose(img);

    int want = argv[2][0] == '0' ? 0 : -1;
    if ((want == 0 && rc != 0) || (want != 0 && rc == 0)) {
        printf("FAIL %s: mount rc=%d want %s\n", argv[1], rc,
               want == 0 ? "success" : "refusal");
        return 1;
    }
    printf("ok   %s: mount rc=%d\n", argv[1], rc);
    return 0;
}
