#ifndef QXL_QLCONFIG_H
#define QXL_QLCONFIG_H

#include <stdint.h>
#include <stdio.h>

struct qcfx_extent {
    uint64_t offset;
    size_t length;
};

typedef int (*qcfx_io)(void *, uint64_t, unsigned char *, size_t);
typedef int (*qcfx_sync)(void *);

int qcfx_configure(void *disk, const struct qcfx_extent *extents, size_t count,
                   int swapped, qcfx_io read_data, qcfx_io write_data,
                   qcfx_sync sync_data, char **settings, FILE *out);

#endif
