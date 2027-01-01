#ifndef RZ_ENCODE_H
#define RZ_ENCODE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    char *disk;      /* host path to read */
    char *stored;    /* relative path stored in the archive, '/' separators */
    int is_dir;
    uint64_t size;
    uint64_t stamp;
    uint32_t attr;
    int64_t parent;  /* set by the encoder */
} RzAddItem;

typedef struct {
    uint8_t *payload;
    size_t len;
} RzEncBlock;

typedef struct {
    uint32_t window; /* effective window in bytes */
    uint32_t header; /* compressed directory block length */
    uint64_t size;   /* archive file size */
} RzEncResult;

int rz_encode_archive(const char *archive, RzAddItem *items, size_t nitems,
                      uint32_t window, void (*on_file)(const char *stored, void *ctx), void *ctx,
                      RzEncResult *res, char *err, size_t errn);

#endif
