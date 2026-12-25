/* Software screen-lock state; this does not encrypt the data volume or replace
 * Secure Enclave key protection. Callers serialize all operations. Storage and
 * cryptography adapters must report failures; never turn a damaged record into
 * a device without a passcode.
 */
#define PC_MAX_SECRET 256
#define PC_ITERATIONS 100000
enum { PC_OK, PC_ARGUMENT, PC_STORAGE, PC_WRONG, PC_WAIT };
struct PCRecord {
    uint64_t magic, generation;
    uint32_t version, enabled, iterations, failures;
    uint8_t salt[16], verifier[32], checksum[32];
};
enum { PC_INPUT_UNKNOWN, PC_INPUT_FOUR, PC_INPUT_SIX, PC_INPUT_NUMERIC, PC_INPUT_TEXT };
struct PCInputRecord {
    uint64_t magic;
    uint32_t version, type;
    uint8_t binding[32], checksum[32];
};
struct PCState {
    struct PCRecord record;
    bool loaded, locked, first_unlocked;
    unsigned slot;
    uint32_t input_type;
    uint64_t retry_at;
};
/* Adapters: read returns 0, 1 for absent, or -1 for an I/O/access error. */
static int pc_read(unsigned, struct PCRecord *);
static int pc_write(unsigned, const struct PCRecord *);
static void pc_random(uint8_t *, size_t);
static void pc_digest(const void *, size_t, uint8_t *);
static void pc_derive(const uint8_t *, size_t, const uint8_t *, uint8_t *);
static uint64_t pc_seconds(void);
static uint32_t pc_input_read(const struct PCRecord *);
static void pc_input_write(const struct PCRecord *, uint32_t);

static void pc_clear(void *p, size_t n)
{
    volatile uint8_t *b = (volatile uint8_t *)p;
    while (n--) *b++ = 0;
}
static bool pc_equal(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    uint8_t different = 0;
    for (size_t i = 0; i < n; i++) different |= x[i] ^ y[i];
    return different == 0;
}
static void pc_sign(struct PCRecord *r)
{
    pc_digest(r, sizeof(*r) - sizeof(r->checksum), r->checksum);
}
static bool pc_valid(const struct PCRecord *r)
{
    uint8_t digest[32];
    if (r->magic != 0x31434f4c534b4148ULL || r->version != 1 ||
        r->enabled > 1 || r->iterations != PC_ITERATIONS || !r->generation) return false;
    pc_digest(r, sizeof(*r) - sizeof(r->checksum), digest);
    return pc_equal(digest, r->checksum, sizeof(digest));
}
/* Metadata describes the native input view only. It is never authentication. */
static uint32_t pc_input_type(const uint8_t *secret, size_t n)
{
    if (!secret || !n) return PC_INPUT_UNKNOWN;
    for (size_t i = 0; i < n; i++)
        if (secret[i] < '0' || secret[i] > '9') return PC_INPUT_TEXT;
    return n == 4 ? PC_INPUT_FOUR : n == 6 ? PC_INPUT_SIX : PC_INPUT_NUMERIC;
}
static void pc_input_make(const struct PCRecord *password, uint32_t type, struct PCInputRecord *out)
{
    memset(out, 0, sizeof(*out));
    out->magic = 0x315455504e494350ULL;
    out->version = 1;
    out->type = type;
    pc_digest(password->salt, sizeof(password->salt) + sizeof(password->verifier), out->binding);
    pc_digest(out, sizeof(*out) - sizeof(out->checksum), out->checksum);
}
static uint32_t pc_input_validate(const struct PCRecord *password, const struct PCInputRecord *input)
{
    struct PCInputRecord expected;
    pc_input_make(password, input->type, &expected);
    bool valid = input->type >= PC_INPUT_FOUR && input->type <= PC_INPUT_TEXT &&
        pc_equal(input, &expected, sizeof(expected));
    pc_clear(&expected, sizeof(expected));
    return valid ? input->type : PC_INPUT_UNKNOWN;
}
static unsigned pc_delay(uint32_t failures)
{
    if (!failures) return 0;
    unsigned shift = failures > 9 ? 8 : failures - 1;
    return 1u << shift;
}
static int pc_load(struct PCState *s)
{
    if (s->loaded) return PC_OK;
    struct PCRecord r[2];
    int status[2] = { pc_read(0, &r[0]), pc_read(1, &r[1]) };
    if (status[0] < 0 || status[1] < 0) return PC_STORAGE;
    bool valid[2] = { status[0] == 0 && pc_valid(&r[0]), status[1] == 0 && pc_valid(&r[1]) };
    if (valid[0] || valid[1]) {
        s->slot = valid[1] && (!valid[0] || r[1].generation > r[0].generation) ? 1 : 0;
        s->record = r[s->slot];
    } else if (status[0] == 1 && status[1] == 1) {
        memset(&s->record, 0, sizeof(s->record));
        s->record.magic = 0x31434f4c534b4148ULL;
        s->record.version = 1;
        s->record.iterations = PC_ITERATIONS;
        s->slot = 1;
    } else {
        pc_clear(r, sizeof(r));
        return PC_STORAGE;
    }
    s->locked = s->record.enabled != 0;
    s->first_unlocked = !s->locked;
    s->retry_at = pc_seconds() + pc_delay(s->record.failures);
    s->input_type = s->record.enabled ? pc_input_read(&s->record) : PC_INPUT_UNKNOWN;
    if (s->input_type > PC_INPUT_TEXT) s->input_type = PC_INPUT_UNKNOWN;
    s->loaded = true;
    pc_clear(r, sizeof(r));
    return PC_OK;
}
static int pc_commit(struct PCState *s, struct PCRecord *record)
{
    if (s->record.generation == UINT64_MAX) return PC_STORAGE;
    record->generation = s->record.generation + 1;
    pc_sign(record);
    unsigned slot = s->slot ^ 1;
    if (pc_write(slot, record)) return PC_STORAGE;
    s->record = *record;
    s->slot = slot;
    return PC_OK;
}
static int pc_authenticate(struct PCState *s, const uint8_t *secret, size_t n)
{
    if (n > PC_MAX_SECRET || (n && !secret)) return PC_ARGUMENT;
    int error = pc_load(s);
    if (error) return error;
    if (!s->record.enabled) return n ? PC_WRONG : PC_OK;
    /* Native authentication probes with nil before presenting its keypad.
     * This cannot unlock a configured bag and is not a user failure attempt. */
    if (!n) return PC_WRONG;
    if (pc_seconds() < s->retry_at) return PC_WAIT;
    uint8_t verifier[32];
    pc_derive(secret, n, s->record.salt, verifier);
    bool matches = pc_equal(verifier, s->record.verifier, sizeof(verifier));
    pc_clear(verifier, sizeof(verifier));
    struct PCRecord updated = s->record;
    if (!matches) {
        if (updated.failures != UINT32_MAX) updated.failures++;
        s->retry_at = pc_seconds() + pc_delay(updated.failures);
        error = pc_commit(s, &updated);
        pc_clear(&updated, sizeof(updated));
        return error ? error : PC_WRONG;
    }
    if (updated.failures) {
        updated.failures = 0;
        error = pc_commit(s, &updated);
    }
    pc_clear(&updated, sizeof(updated));
    if (!error && s->input_type == PC_INPUT_UNKNOWN) {
        s->input_type = pc_input_type(secret, n);
        pc_input_write(&s->record, s->input_type);
    }
    if (!error) s->retry_at = 0;
    return error;
}
static int pc_change(struct PCState *s, const uint8_t *old, size_t old_n,
                     const uint8_t *next, size_t next_n)
{
    if (next_n > PC_MAX_SECRET || (next_n && !next)) return PC_ARGUMENT;
    int error = pc_authenticate(s, old, old_n);
    if (error) return error;
    struct PCRecord updated = s->record;
    updated.enabled = next_n != 0;
    updated.failures = 0;
    pc_clear(updated.salt, sizeof(updated.salt));
    pc_clear(updated.verifier, sizeof(updated.verifier));
    if (next_n) {
        pc_random(updated.salt, sizeof(updated.salt));
        pc_derive(next, next_n, updated.salt, updated.verifier);
    }
    error = pc_commit(s, &updated);
    pc_clear(&updated, sizeof(updated));
    if (!error) {
        s->input_type = pc_input_type(next, next_n);
        pc_input_write(&s->record, s->input_type);
    }
    if (!error && !next_n) { s->locked = false; s->first_unlocked = true; }
    return error;
}
static int pc_unlock(struct PCState *s, const uint8_t *secret, size_t n)
{
    int error = pc_authenticate(s, secret, n);
    if (!error) { s->locked = false; s->first_unlocked = true; }
    return error;
}
