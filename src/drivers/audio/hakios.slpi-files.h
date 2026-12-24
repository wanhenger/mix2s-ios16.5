/* SPDX-License-Identifier: MIT
 * Read-only, bounded sensor configuration archive and FastRPC file service.
 * No host filesystem calls, device nodes, writes, or remote-selected pointers.
 */
#ifndef HAKIOS_SLPI_FILES_H
#define HAKIOS_SLPI_FILES_H
#include "hakios.fastrpc-wire.h"
#include "hakios.ssc-wire.h"
#define SRFS_ENTRIES 512
#define SRFS_HANDLES 16
struct srfs_entry {const char *path; const uint8_t *data; uint32_t bytes, mode;};
struct srfs_fd {uint32_t token, entry, position, cursor; bool directory;};
struct srfs {
    struct srfs_entry entries[SRFS_ENTRIES];
    struct srfs_fd fds[SRFS_HANDLES];
    unsigned count; uint32_t sequence;
    char last_path[256];
};
struct srfs_buf {const uint8_t *data; uint32_t bytes;};
struct srfs_writer {uint8_t *data; size_t capacity, used;};

static inline bool srfs_path(const char *path)
{
    size_t length = strlen(path);
    if (!length || length > 255 || path[0] != '/') return false;
    if (length == 1) return true;
    const char *part = path + 1;
    for (const char *p = part;; p++) if (*p == '/' || !*p) {
        size_t n = (size_t)(p - part);
        if (!n || (n == 1 && part[0] == '.') || (n == 2 && part[0] == '.' && part[1] == '.')) return false;
        if (!*p) break;
        part = p + 1;
    }
    return true;
}

static inline bool srfs_init(struct srfs *fs, const void *archive, size_t bytes)
{
    memset(fs, 0, sizeof(*fs));
    const uint8_t *data = archive;
    if (!data || bytes < 16 || bytes > 1048576 || memcmp(data, "SLPIFS1\0", 8) ||
        ssc_u32(data + 8) != bytes) return false;
    unsigned count = ssc_u32(data + 12);
    if (!count || count > SRFS_ENTRIES) return false;
    size_t at = 16;
    for (unsigned k = 0; k < count; k++) {
        if (at > bytes || bytes - at < 16) goto invalid;
        uint32_t path_bytes = ssc_u32(data + at), mode = ssc_u32(data + at + 4), size = ssc_u32(data + at + 8);
        if (ssc_u32(data + at + 12) || path_bytes < 2 || path_bytes > 256 ||
            (mode != 0100444 && mode != 0040555) || (mode == 0040555 && size)) goto invalid;
        at += 16;
        if (path_bytes > bytes - at || data[at + path_bytes - 1] ||
            memchr(data + at, 0, path_bytes - 1)) goto invalid;
        const char *path = (const char *)(data + at);
        if (!srfs_path(path) || (k && strcmp(fs->entries[k - 1].path, path) >= 0)) goto invalid;
        at = (at + path_bytes + 7) & ~(size_t)7;
        if (at > bytes || size > bytes - at) goto invalid;
        fs->entries[k] = (struct srfs_entry){path, data + at, size, mode};
        at = (at + size + 7) & ~(size_t)7;
    }
    if (at != bytes || strcmp(fs->entries[0].path, "/") || fs->entries[0].mode != 0040555) goto invalid;
    fs->count = count; fs->sequence = 100;
    return true;
invalid:
    memset(fs, 0, sizeof(*fs)); return false;
}

static inline bool srfs_decode(const uint8_t *data, size_t bytes, unsigned count, struct srfs_buf out[8])
{
    if (count > 8 || (!data && bytes)) return false;
    size_t at = 0;
    for (unsigned k = 0; k < count; k++) {
        if (at > bytes || bytes - at < 4) return false;
        uint32_t size = ssc_u32(data + at); at += 4;
        if (size) at = (at + 7) & ~(size_t)7;
        if (at > bytes || size > bytes - at) return false;
        out[k] = (struct srfs_buf){data + at, size}; at += size;
    }
    return at == bytes;
}

/* Reverse next2 appends one uint32 capacity for each output after the encoded
 * input buffers. They are not additional input buffers or padding. */
static inline bool srfs_request(const uint8_t *data, size_t bytes, unsigned ins, unsigned outs,
                                struct srfs_buf args[8], uint32_t lengths[8])
{
    if (outs > 8 || bytes < 4 * outs) return false;
    size_t input_bytes = bytes - 4 * outs;
    if (!srfs_decode(data, input_bytes, ins, args)) return false;
    for (unsigned k = 0; k < outs; k++) {
        lengths[k] = ssc_u32(data + input_bytes + 4 * k);
        if (lengths[k] > 8192) return false;
    }
    return true;
}

static inline uint8_t *srfs_output(struct srfs_writer *out, uint32_t bytes)
{
    if (out->used > out->capacity || out->capacity - out->used < 4) return NULL;
    size_t start = out->used + 4;
    if (bytes) start = (start + 7) & ~(size_t)7;
    if (start > out->capacity || bytes > out->capacity - start) return NULL;
    srpc_put32(out->data + out->used, bytes);
    memset(out->data + out->used + 4, 0, start - out->used - 4 + bytes);
    out->used = start + bytes;
    return out->data + start;
}

static inline const char *srfs_string(struct srfs_buf b)
{
    if (!b.bytes || b.bytes > 256 || b.data[b.bytes - 1] || memchr(b.data, 0, b.bytes - 1)) return NULL;
    return (const char *)b.data;
}

static inline int srfs_find(struct srfs *fs, const char *path)
{
    if (!path) return -1;
    char absolute[256];
    if (*path != '/') {
        const char prefix[] = "/vendor/etc/sensors/";
        size_t n = strlen(path);
        if (n > sizeof(absolute) - sizeof(prefix)) return -1;
        memcpy(absolute, prefix, sizeof(prefix) - 1);
        memcpy(absolute + sizeof(prefix) - 1, path, n + 1); path = absolute;
    }
    if (!srfs_path(path)) return -1;
    /* Collapse only known mount aliases; traversal is already rejected. */
    static const struct {const char *from, *to;} aliases[] = {
        {"/mnt/vendor/persist/", "/persist/"}, {"/mnt/persist/", "/persist/"},
        {"/system/vendor/", "/vendor/"},
        {"/mnt/vendor/sns/sensors/", "/persist/sensors/"}, {"/sns/sensors/", "/persist/sensors/"},
        {"/sys/devices/system/soc/soc0/", "/sys/devices/soc0/"}
    };
    char alias[256];
    for (unsigned k = 0; k < sizeof(aliases) / sizeof(aliases[0]); k++) {
        size_t n = strlen(aliases[k].from), prefix = strlen(aliases[k].to);
        if (strncmp(path, aliases[k].from, n)) continue;
        size_t tail = strlen(path + n);
        if (prefix + tail >= sizeof(alias)) return -1;
        memcpy(alias, aliases[k].to, prefix); memcpy(alias + prefix, path + n, tail + 1);
        path = alias; break;
    }
    memcpy(fs->last_path, path, strlen(path) + 1);
    unsigned lo = 0, hi = fs->count;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        int compare = strcmp(path, fs->entries[mid].path);
        if (!compare) return (int)mid;
        if (compare < 0) hi = mid; else lo = mid + 1;
    }
    return -1;
}

static inline struct srfs_fd *srfs_handle(struct srfs *fs, uint64_t token, bool directory)
{
    for (unsigned k = 0; k < SRFS_HANDLES; k++)
        if (fs->fds[k].token && fs->fds[k].token == token && fs->fds[k].directory == directory) return &fs->fds[k];
    return NULL;
}

static inline uint32_t srfs_open(struct srfs *fs, int entry, bool directory)
{
    if (entry < 0 || (fs->entries[entry].mode == 0040555) != directory) return 0;
    for (unsigned k = 0; k < SRFS_HANDLES; k++) if (!fs->fds[k].token) {
        if (++fs->sequence < 100) fs->sequence = 100;
        fs->fds[k] = (struct srfs_fd){fs->sequence, (uint32_t)entry, 0, 0, directory};
        return fs->sequence;
    }
    return 0;
}

/* Returns AEE result codes. Output lengths follow each interface's fixed ABI;
 * sizes and pointers supplied by the DSP never allocate or address host RAM. */
static inline uint32_t srfs_dispatch(struct srfs *fs, uint32_t handle, uint32_t scalars,
                                    const void *input, size_t bytes, void *output, size_t capacity,
                                    size_t *written)
{
    unsigned ins = (scalars >> 16) & 255, outs = (scalars >> 8) & 255;
    unsigned method = (scalars >> 24) & 31;
    struct srfs_buf args[8]; struct srfs_writer reply = {output, capacity, 0};
    uint32_t lengths[8]; uint8_t *returned[8];
    *written = 0; fs->last_path[0] = 0;
    if (!output || (scalars & 0xe00000ff) || !srfs_request(input, bytes, ins, outs, args, lengths)) return 14;
    for (unsigned k = 0; k < outs; k++) {
        returned[k] = srfs_output(&reply, lengths[k]);
        if (!returned[k]) return 14;
    }
    const uint8_t *prim = ins ? args[0].data : NULL;
    size_t prim_bytes = ins ? args[0].bytes : 0;
    if (method == 31) {
        if (prim_bytes < 4) return 14;
        method = ssc_u32(prim); prim += 4; prim_bytes -= 4;
    }
    uint8_t *p, *buffer;
    struct srfs_fd *fd;
    uint32_t result = 0;
    if (handle == 0 && method == 0) {
        if (ins != 2 || outs != 2 || prim_bytes != 8 || ssc_u32(prim) != args[1].bytes ||
            !srfs_string(args[1]) || ssc_u32(prim + 4) > 256 ||
            lengths[0] < 8 || lengths[1] < ssc_u32(prim + 4)) return 14;
        p = returned[0];
        const char *name = srfs_string(args[1]);
        if (!strcmp(name, "apps_std")) srpc_put32(p, 1);
        else {srpc_put32(p + 4, 20); result = 20;}
    } else if (handle == 0 && method == 1) {
        if (ins != 1 || outs != 2 || prim_bytes != 8 || ssc_u32(prim + 4) > 256 ||
            lengths[0] < 4 || lengths[1] < ssc_u32(prim + 4)) return 14;
    } else if (handle != 1) return 20;
    else if (method == 19) {
        if (ins != 5 || outs != 1 || prim_bytes != 16 || lengths[0] < 4) return 14;
        for (unsigned k = 1; k < 5; k++)
            if (ssc_u32(prim + (k - 1) * 4) != args[k].bytes || !srfs_string(args[k])) return 14;
        const char *mode = srfs_string(args[4]);
        if (strcmp(mode, "r") && strcmp(mode, "rb")) return 20;
        p = returned[0];
        uint32_t token = srfs_open(fs, srfs_find(fs, srfs_string(args[3])), false);
        if (!token) result = 1; else srpc_put32(p, token);
    } else if (method == 3 || method == 27) {
        bool directory = method == 27;
        if (ins != 1 || outs || prim_bytes != (directory ? 8 : 4)) return 14;
        fd = srfs_handle(fs, directory ? ssc_u64(prim) : ssc_u32(prim), directory);
        if (!fd) result = 1; else memset(fd, 0, sizeof(*fd));
    } else if (method == 4) {
        if (ins != 1 || outs != 2 || prim_bytes != 8) return 14;
        uint32_t wanted = ssc_u32(prim + 4);
        if (wanted > 8000 || lengths[0] < 8 || lengths[1] < wanted) return 14;
        p = returned[0]; buffer = returned[1];
        fd = srfs_handle(fs, ssc_u32(prim), false);
        if (!fd) result = 1;
        else {
            const struct srfs_entry *entry = &fs->entries[fd->entry];
            uint32_t take = fd->position < entry->bytes ? entry->bytes - fd->position : 0;
            if (take > wanted) take = wanted;
            if (take) memcpy(buffer, entry->data + fd->position, take);
            fd->position += take; srpc_put32(p, take); srpc_put32(p + 4, take < wanted);
        }
    } else if (method == 9) {
        if (ins != 1 || outs || prim_bytes != 12 || ssc_u32(prim + 8) > 2) return 14;
        fd = srfs_handle(fs, ssc_u32(prim), false);
        if (!fd) result = 1;
        else {
            uint32_t whence = ssc_u32(prim + 8);
            int64_t position = (int32_t)ssc_u32(prim + 4);
            position += whence == 1 ? fd->position : whence == 2 ? fs->entries[fd->entry].bytes : 0;
            if (position < 0 || position > UINT32_MAX) result = 14; else fd->position = (uint32_t)position;
        }
    } else if (method == 26 || method == 31) {
        if (ins != 2 || outs != 1 || prim_bytes != 4 || ssc_u32(prim) != args[1].bytes || !srfs_string(args[1])) return 14;
        if (lengths[0] < (method == 26 ? 8u : 96u)) return 14;
        p = returned[0];
        int entry = srfs_find(fs, srfs_string(args[1]));
        if (method == 26) {
            uint32_t token = srfs_open(fs, entry, true);
            if (!token) result = 1; else srpc_put64(p, token);
        } else if (entry < 0) result = 1;
        else {srpc_put64(p + 16, (uint64_t)entry + 1); srpc_put32(p + 24, fs->entries[entry].mode);
              srpc_put32(p + 28, 1); srpc_put64(p + 40, fs->entries[entry].bytes);}
    } else if (method == 28) {
        if (ins != 1 || outs != 1 || prim_bytes != 8 || lengths[0] < 264) return 14;
        p = returned[0];
        fd = srfs_handle(fs, ssc_u64(prim), true);
        if (!fd) result = 1;
        else {
            const char *parent = fs->entries[fd->entry].path;
            size_t n = strlen(parent); bool found = false;
            while (fd->cursor < fs->count) {
                const struct srfs_entry *entry = &fs->entries[fd->cursor++];
                if (strncmp(parent, entry->path, n)) continue;
                const char *child = entry->path + n;
                if (n > 1) {if (*child != '/') continue; child++;}
                if (!*child || strchr(child, '/')) continue;
                memcpy(p + 4, child, strlen(child) + 1); found = true; break;
            }
            srpc_put32(p + 260, !found);
        }
    } else return 20;
    *written = reply.used;
    return result;
}
#endif
