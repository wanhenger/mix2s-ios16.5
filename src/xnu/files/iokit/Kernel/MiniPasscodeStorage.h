/* Kernel adapters for MiniPasscodeState.h. Two checksummed slots retain the
 * previous committed record during an interrupted write. Root-owned 0600 files
 * contain a salted PBKDF2-HMAC-SHA256 verifier, never a plaintext passcode.
 */
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/kauth.h>
#include <sys/uio.h>
extern "C" {
#include <corecrypto/ccdigest.h>
#include <corecrypto/cchmac.h>
#include <corecrypto/ccsha2.h>
}
#include <kern/clock.h>
#include <libkern/crypto/rand.h>
extern "C" void read_random(void *, u_int);

#include "MiniPasscodeState.h"

static IOLock *gPCLock;
static struct PCState gPC;
static const char *const kPCFiles[2] = {
    "/private/var/db/hakios-passcode.0", "/private/var/db/hakios-passcode.1"
};

static uint64_t pc_seconds(void)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / NSEC_PER_SEC;
}
static void pc_random(uint8_t *out, size_t n) { read_random(out, (u_int)n); }
static void pc_digest(const void *data, size_t n, uint8_t *out)
{
    const struct ccdigest_info *di = ccsha256_di();
    ccdigest_ctx_decl(32, 64, context);
    ccdigest_init(di, context);
    ccdigest_update(di, context, n, data);
    di->final(di, context, out);
    pc_clear(context, ccdigest_ctx_size(32, 64));
}
static void pc_derive(const uint8_t *secret, size_t n, const uint8_t *salt, uint8_t *out)
{
    uint8_t input[20], u[32];
    memcpy(input, salt, 16);
    input[16] = input[17] = input[18] = 0; input[19] = 1;
    const struct ccdigest_info *di = ccsha256_di();
    cchmac(di, n, secret, sizeof(input), input, u);
    memcpy(out, u, sizeof(u));
    for (unsigned round = 1; round < PC_ITERATIONS; round++) {
        uint8_t next[32];
        cchmac(di, n, secret, sizeof(u), u, next);
        memcpy(u, next, sizeof(u));
        for (unsigned i = 0; i < sizeof(u); i++) out[i] ^= u[i];
        pc_clear(next, sizeof(next));
    }
    pc_clear(input, sizeof(input)); pc_clear(u, sizeof(u));
}
static bool pc_file_attributes(vnode_t file, vfs_context_t context, bool reading, size_t size, bool *complete)
{
    struct vnode_attr attr;
    VATTR_INIT(&attr);
    VATTR_WANTED(&attr, va_uid); VATTR_WANTED(&attr, va_mode);
    VATTR_WANTED(&attr, va_data_size);
    if (vnode_vtype(file) != VREG || vnode_getattr(file, &attr, context) ||
        attr.va_uid != 0 || (attr.va_mode & 0777) != 0600) return false;
    *complete = !reading || attr.va_data_size == size;
    return true;
}
static int pc_read_file(const char *path, void *record, size_t size)
{
    vfs_context_t context = vfs_context_kernel();
    vnode_t file = NULL;
    int error = vnode_open(path, FREAD | O_NOFOLLOW, 0, 0, &file, context);
    if (error) return error == ENOENT ? 1 : -1;
    bool complete = false;
    memset(record, 0, size);
    bool safe = pc_file_attributes(file, context, true, size, &complete);
    int residual = (int)size;
    if (safe && complete)
        error = vn_rdwr(UIO_READ, file, (caddr_t)record, (int)size, 0,
                        UIO_SYSSPACE, 0, vfs_context_ucred(context), &residual, vfs_context_proc(context));
    int close_error = vnode_close(file, FREAD | O_NOFOLLOW, context);
    if (!safe || error || close_error) return -1;
    if (residual) memset(record, 0, size);
    return 0;
}
static int pc_read(unsigned slot, struct PCRecord *record)
{
    return pc_read_file(kPCFiles[slot], record, sizeof(*record));
}
static int pc_write_file(const char *path, const void *record, size_t size)
{
    vfs_context_t context = vfs_context_kernel();
    vnode_t file = NULL;
    int flags = FWRITE | O_CREAT | O_NOFOLLOW;
    int error = vnode_open(path, flags, 0600, 0, &file, context);
    if (error) return -1;
    bool complete;
    if (!pc_file_attributes(file, context, false, size, &complete)) error = EACCES;
    if (!error) {
        struct vnode_attr attr;
        VATTR_INIT(&attr); VATTR_SET(&attr, va_data_size, size);
        error = vnode_setattr(file, &attr, context);
    }
    int residual = (int)size;
    if (!error)
        error = vn_rdwr(UIO_WRITE, file, (caddr_t)record, (int)size, 0,
                        UIO_SYSSPACE, IO_SYNC, vfs_context_ucred(context), &residual, vfs_context_proc(context));
    if (!error && !residual) error = VNOP_FSYNC(file, MNT_WAIT, context);
    int close_error = vnode_close(file, flags, context);
    if (error || residual || close_error) return -1;
    uint8_t back[sizeof(struct PCRecord)];
    if (size > sizeof(back)) return -1;
    bool verified = pc_read_file(path, back, size) == 0 && pc_equal(record, back, size);
    pc_clear(&back, sizeof(back));
    return verified ? 0 : -1;
}
static int pc_write(unsigned slot, const struct PCRecord *record)
{
    return pc_write_file(kPCFiles[slot], record, sizeof(*record));
}
/* Optional presentation data is bound to the committed verifier. Missing,
 * stale, torn, or inaccessible metadata falls back to the full keyboard and
 * cannot affect password verification, lock state, or the existing file format. */
static const char kPCInputFile[] = "/private/var/db/hakios-passcode-input";
static uint32_t pc_input_read(const struct PCRecord *password)
{
    struct PCInputRecord input;
    uint32_t type = PC_INPUT_UNKNOWN;
    if (pc_read_file(kPCInputFile, &input, sizeof(input)) == 0)
        type = pc_input_validate(password, &input);
    pc_clear(&input, sizeof(input));
    return type;
}
static void pc_input_write(const struct PCRecord *password, uint32_t type)
{
    struct PCInputRecord input;
    pc_input_make(password, type, &input);
    (void)pc_write_file(kPCInputFile, &input, sizeof(input));
    pc_clear(&input, sizeof(input));
}
static IOReturn pc_result(int error)
{
    switch (error) {
    case PC_OK: return kIOReturnSuccess;
    case PC_ARGUMENT: return kIOReturnBadArgument;
    case PC_WRONG: return kIOReturnNotPermitted;
    case PC_WAIT: return kIOReturnNotReady;
    default: return kIOReturnIOError;
    }
}
/* libaks's packed byte-array format: count, then length/data/padding for each
 * byte array. Validate lengths and padding bounds before returning any pointer.
 */
static bool pc_arrays(const void *bytes, size_t length, const uint8_t **fields,
                      size_t *sizes, unsigned expected)
{
    if (!bytes || length < 4) return false;
    const uint8_t *b = (const uint8_t *)bytes;
    uint32_t count; memcpy(&count, b, 4);
    if (count != expected) return false;
    size_t at = 4;
    for (unsigned i = 0; i < expected; i++) {
        uint32_t n;
        if (at > length || length - at < 4) return false;
        memcpy(&n, b + at, 4); at += 4;
        if (n > PC_MAX_SECRET || n > length - at) return false;
        fields[i] = b + at; sizes[i] = n;
        size_t padded = (n + 3u) & ~3u;
        if (padded > length - at) return false;
        at += padded;
    }
    return at == length;
}
