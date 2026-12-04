/*
 * fatimg: a FAT32 SD card image on the host, made with the same FatFs code
 * that NSK's devb-sdmmc uses (so no mtools or dosfstools are needed).
 *
 *   fatimg mkfs image [hostfile /name]...   format (the file must exist, with its
 *                                           final size), then copy files in
 *   fatimg put  image hostfile /name ...    copy files in
 *   fatimg get  image /name hostfile        copy one file out
 *   fatimg ls   image [/dir]
 *
 * Built and run by tools/mksd.sh.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ff.h"
#include "diskio.h"

static FILE *img;
static LBA_t nsect;

DSTATUS disk_initialize(BYTE d) { (void)d; return 0; }
DSTATUS disk_status(BYTE d)     { (void)d; return 0; }

DRESULT disk_read(BYTE d, BYTE *b, LBA_t s, UINT c)
{
    (void)d;
    fseek(img, (long)s * 512, SEEK_SET);
    return fread(b, 512, c, img) == c ? RES_OK : RES_ERROR;
}

DRESULT disk_write(BYTE d, const BYTE *b, LBA_t s, UINT c)
{
    (void)d;
    fseek(img, (long)s * 512, SEEK_SET);
    return fwrite(b, 512, c, img) == c ? RES_OK : RES_ERROR;
}

DRESULT disk_ioctl(BYTE d, BYTE cmd, void *buf)
{
    (void)d;
    switch (cmd) {
    case CTRL_SYNC:        fflush(img); return RES_OK;
    case GET_SECTOR_COUNT: *(LBA_t *)buf = nsect; return RES_OK;
    case GET_SECTOR_SIZE:  *(WORD *)buf = 512; return RES_OK;
    case GET_BLOCK_SIZE:   *(DWORD *)buf = 1; return RES_OK;
    }
    return RES_PARERR;
}

static int put(const char *host, const char *name)
{
    static char buf[65536];
    FIL f;
    UINT n;
    size_t got;
    FILE *in = fopen(host, "rb");
    if (!in) {
        perror(host);
        return 1;
    }
    if (f_open(&f, name, FA_WRITE | FA_CREATE_ALWAYS)) {
        fprintf(stderr, "fatimg: cannot create %s\n", name);
        return 1;
    }
    while ((got = fread(buf, 1, sizeof(buf), in)) > 0)
        if (f_write(&f, buf, (UINT)got, &n) || n != got) {
            fprintf(stderr, "fatimg: %s: image full\n", name);
            return 1;
        }
    fclose(in);
    return f_close(&f) != FR_OK;
}

int main(int argc, char **argv)
{
    static FATFS fs;
    static BYTE work[65536];
    static char buf[65536];
    const char *cmd = argc > 2 ? argv[1] : "";
    int first = 3, r = 0;

    if (strcmp(cmd, "mkfs") && strcmp(cmd, "put") && strcmp(cmd, "get") && strcmp(cmd, "ls")) {
        fprintf(stderr, "usage: fatimg mkfs|put|get|ls image ...\n");
        return 2;
    }
    if (!(img = fopen(argv[2], "r+b"))) {
        perror(argv[2]);
        return 1;
    }
    fseek(img, 0, SEEK_END);
    nsect = (LBA_t)(ftell(img) / 512);

    if (!strcmp(cmd, "mkfs")) {
        MKFS_PARM p = { FM_FAT32, 0, 0, 0, 0 };     /* with a partition table */
        if (f_mkfs("", &p, work, sizeof(work))) {
            fprintf(stderr, "fatimg: cannot format (FAT32 needs about 34 MB or more)\n");
            return 1;
        }
    }
    if (f_mount(&fs, "", 1)) {
        fprintf(stderr, "fatimg: no FAT filesystem in %s\n", argv[2]);
        return 1;
    }
    if (!strcmp(cmd, "ls")) {
        DIR d;
        FILINFO st;
        if (f_opendir(&d, argc > 3 ? argv[3] : "/"))
            return 1;
        while (f_readdir(&d, &st) == FR_OK && st.fname[0])
            printf("%10lu %s%s\n", (unsigned long)st.fsize, st.fname, st.fattrib & AM_DIR ? "/" : "");
    } else if (!strcmp(cmd, "get")) {
        FIL f;
        UINT n;
        FILE *out;
        if (argc < 5 || f_open(&f, argv[3], FA_READ) || !(out = fopen(argv[4], "wb"))) {
            fprintf(stderr, "fatimg: cannot copy %s\n", argc > 3 ? argv[3] : "?");
            return 1;
        }
        while (f_read(&f, buf, sizeof(buf), &n) == FR_OK && n)
            fwrite(buf, 1, n, out);
        fclose(out);
    } else {
        for (int i = first; !r && i + 1 < argc; i += 2)
            r = put(argv[i], argv[i + 1]);
    }
    f_mount(0, "", 0);
    fclose(img);
    return r;
}
