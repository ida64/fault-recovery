#include "fdt.h"

#include <arpa/inet.h>
#include <string.h>

#include "util.h"

enum { BEGIN_NODE = 1, END_NODE = 2, PROP = 3, END = 9 };
enum { HEADER_SIZE = 40, RSVMAP_SIZE = 16 };

static void put(struct fdt *f, const void *data, size_t len)
{
    size_t padded = (len + 3) & ~(size_t)3;
    if (padded > f->size - f->pos)
        die("device tree does not fit");
    memcpy(f->buf + f->pos, data, len);
    memset(f->buf + f->pos + len, 0, padded - len);
    f->pos += padded;
}

static void put32(struct fdt *f, uint32_t v)
{
    v = htonl(v);
    put(f, &v, sizeof v);
}

void fdt_begin(struct fdt *f, void *buf, size_t size)
{
    *f = (struct fdt){.buf = buf, .size = size, .pos = HEADER_SIZE + RSVMAP_SIZE};
    memset(buf, 0, f->pos);
    fdt_node(f, "");
}

void fdt_node(struct fdt *f, const char *name)
{
    put32(f, BEGIN_NODE);
    put(f, name, strlen(name) + 1);
}

void fdt_end_node(struct fdt *f) { put32(f, END_NODE); }

void fdt_prop(struct fdt *f, const char *name, const void *data, size_t len)
{
    size_t n = strlen(name) + 1;
    if (n > sizeof f->strings - f->strings_len)
        die("device tree strings do not fit");
    put32(f, PROP);
    put32(f, len);
    put32(f, f->strings_len);
    memcpy(f->strings + f->strings_len, name, n);
    f->strings_len += n;
    put(f, data, len);
}

void fdt_str(struct fdt *f, const char *name, const char *value)
{
    fdt_prop(f, name, value, strlen(value) + 1);
}

void fdt_cells(struct fdt *f, const char *name, const uint32_t *cells, size_t n)
{
    uint32_t be[16];
    if (n > sizeof be / sizeof be[0])
        die("device tree property %s is too long", name);
    for (size_t i = 0; i < n; i++)
        be[i] = htonl(cells[i]);
    fdt_prop(f, name, be, n * sizeof be[0]);
}

size_t fdt_finish(struct fdt *f)
{
    fdt_end_node(f);
    put32(f, END);
    size_t strings = f->pos;
    put(f, f->strings, f->strings_len);

    uint32_t header[HEADER_SIZE / 4] = {
        0xd00dfeed, f->pos, HEADER_SIZE + RSVMAP_SIZE, strings, HEADER_SIZE,
        17, 16, 0, f->strings_len, strings - (HEADER_SIZE + RSVMAP_SIZE),
    };
    for (size_t i = 0; i < HEADER_SIZE / 4; i++)
        header[i] = htonl(header[i]);
    memcpy(f->buf, header, sizeof header);
    return f->pos;
}
