/* Minimal flattened device tree writer. */
#ifndef FDT_H
#define FDT_H

#include <stddef.h>
#include <stdint.h>

struct fdt {
    uint8_t *buf;
    size_t size, pos;
    char strings[512];
    size_t strings_len;
};

void fdt_begin(struct fdt *f, void *buf, size_t size);
void fdt_node(struct fdt *f, const char *name);
void fdt_end_node(struct fdt *f);
void fdt_prop(struct fdt *f, const char *name, const void *data, size_t len);
void fdt_str(struct fdt *f, const char *name, const char *value);
void fdt_cells(struct fdt *f, const char *name, const uint32_t *cells, size_t n);
size_t fdt_finish(struct fdt *f); /* total size */

#define FDT_CELLS(f, name, ...)                                         \
    fdt_cells(f, name, (const uint32_t[]){__VA_ARGS__},                 \
              sizeof((const uint32_t[]){__VA_ARGS__}) / sizeof(uint32_t))
/* A 64-bit value as two cells. */
#define FDT_U64(v) (uint32_t)((uint64_t)(v) >> 32), (uint32_t)(v)

#endif
