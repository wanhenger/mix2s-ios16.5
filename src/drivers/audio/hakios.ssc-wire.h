/* SPDX-License-Identifier: MIT
 * Bounded SSC QMI/Protobuf wire helpers. No packed-struct or aligned loads.
 * Protocol reference: libssc's documented SSC schemas (data formats only).
 */
#ifndef HAKIOS_SSC_WIRE_H
#define HAKIOS_SSC_WIRE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct ssc_slice { const uint8_t *data; size_t size; };
struct ssc_field { unsigned number, wire; struct ssc_slice bytes; uint64_t value; };
static inline uint16_t ssc_u16(const uint8_t *p) { return (uint16_t)(p[0] | (uint16_t)p[1] << 8); }
static inline uint32_t ssc_u32(const uint8_t *p) { return (uint32_t)ssc_u16(p) | (uint32_t)ssc_u16(p + 2) << 16; }
static inline uint64_t ssc_u64(const uint8_t *p) { return (uint64_t)ssc_u32(p) | (uint64_t)ssc_u32(p + 4) << 32; }
static inline void ssc_put16(uint8_t *p, unsigned value) { p[0]=(uint8_t)value; p[1]=(uint8_t)(value >> 8); }

static inline bool ssc_varint(struct ssc_slice *input, uint64_t *value)
{
    uint64_t result = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
        if (!input->size) return false;
        unsigned byte = *input->data++; input->size--;
        if (shift == 63 && byte > 1) return false;
        result |= (uint64_t)(byte & 127) << shift;
        if (!(byte & 128)) { *value = result; return true; }
    }
    return false;
}

static inline bool ssc_next(struct ssc_slice *input, struct ssc_field *field)
{
    uint64_t tag = 0, size = 0;
    memset(field, 0, sizeof(*field));
    if (!ssc_varint(input, &tag) || tag >> 3 == 0 || tag >> 3 > 0x1fffffff) return false;
    field->number = (unsigned)(tag >> 3); field->wire = (unsigned)(tag & 7);
    if (field->wire == 0) return ssc_varint(input, &field->value);
    if (field->wire == 1) size = 8;
    else if (field->wire == 5) size = 4;
    else if (field->wire != 2 || !ssc_varint(input, &size)) return false;
    if (size > input->size) return false;
    field->bytes.data = input->data; field->bytes.size = (size_t)size;
    input->data += size; input->size -= size;
    return true;
}

static inline bool ssc_uid(struct ssc_slice input, uint64_t *low, uint64_t *high)
{
    unsigned seen = 0;
    while (input.size) {
        struct ssc_field field;
        if (!ssc_next(&input, &field)) return false;
        if (field.number == 1 || field.number == 2) {
            unsigned bit = 1u << (field.number - 1);
            if (field.wire != 1 || seen & bit) return false;
            if (field.number == 1) *low = ssc_u64(field.bytes.data);
            else *high = ssc_u64(field.bytes.data);
            seen |= bit;
        }
    }
    return seen == 3;
}

typedef void (*ssc_event_fn)(void *, uint64_t, uint64_t, uint32_t, uint64_t, struct ssc_slice);
static inline bool ssc_events(struct ssc_slice input, ssc_event_fn callback, void *ctx)
{
    struct ssc_slice saved = input;
    uint64_t low = 0, high = 0;
    bool have_uid = false;
    /* Validate the entire message before invoking any callback. */
    while (input.size) {
        struct ssc_field field;
        if (!ssc_next(&input, &field)) return false;
        if (field.number == 1) {
            if (have_uid || field.wire != 2 || !ssc_uid(field.bytes, &low, &high)) return false;
            have_uid = true;
        } else if (field.number == 2) {
            if (field.wire != 2) return false;
            struct ssc_slice event = field.bytes;
            unsigned seen = 0;
            while (event.size) {
                struct ssc_field item;
                if (!ssc_next(&event, &item)) return false;
                if (item.number <= 3) {
                    unsigned bit = 1u << (item.number - 1);
                    unsigned wire = item.number == 1 ? 5 : item.number == 2 ? 1 : 2;
                    if (seen & bit || item.wire != wire) return false;
                    seen |= bit;
                }
            }
            if (seen != 7) return false;
        }
    }
    if (!have_uid) return false;
    while (saved.size) {
        struct ssc_field field;
        if (!ssc_next(&saved, &field)) return false;
        if (field.number != 2) continue;
        struct ssc_slice event = field.bytes, data = {0};
        uint32_t id = 0; uint64_t ticks = 0;
        while (event.size) {
            struct ssc_field item;
            if (!ssc_next(&event, &item)) return false;
            if (item.number == 1) id = ssc_u32(item.bytes.data);
            if (item.number == 2) ticks = ssc_u64(item.bytes.data);
            if (item.number == 3) data = item.bytes;
        }
        callback(ctx, low, high, id, ticks, data);
    }
    return true;
}

/* One QMI control request to the well-known all-AB SUID lookup sensor.
 * Small reports suffice for one default UID per data type. */
static inline size_t ssc_discover(uint8_t *output, size_t capacity, uint16_t transaction, const char *type)
{
    size_t length = strlen(type);
    if (!transaction || length > 31 || capacity < 57 + length) return 0;
    uint8_t protobuf[96]; size_t n = 0;
    protobuf[n++] = 0x0a; protobuf[n++] = 18; protobuf[n++] = 9;
    memset(protobuf + n, 0xab, 8); n += 8; protobuf[n++] = 17;
    memset(protobuf + n, 0xab, 8); n += 8;
    protobuf[n++] = 0x15; protobuf[n++] = 0; protobuf[n++] = 2;
    protobuf[n++] = 0; protobuf[n++] = 0; /* fixed32 message 512 */
    const uint8_t config[] = {0x1a, 4, 8, 1, 16, 0};
    memcpy(protobuf + n, config, sizeof(config)); n += sizeof(config);
    protobuf[n++] = 0x22; protobuf[n++] = (uint8_t)(8 + length);
    protobuf[n++] = 0x12; protobuf[n++] = (uint8_t)(6 + length);
    protobuf[n++] = 0x0a; protobuf[n++] = (uint8_t)length;
    memcpy(protobuf + n, type, length); n += length;
    protobuf[n++] = 0x10; protobuf[n++] = 1; protobuf[n++] = 0x18; protobuf[n++] = 1;
    size_t total = 16 + n;
    if (total > capacity) return 0;
    memset(output, 0, total);
    output[0] = 0; ssc_put16(output + 1, transaction);
    ssc_put16(output + 3, 0x20); ssc_put16(output + 5, (unsigned)total - 7);
    output[7] = 1; ssc_put16(output + 8, (unsigned)n + 2);
    ssc_put16(output + 10, (unsigned)n); memcpy(output + 12, protobuf, n);
    output[12 + n] = 0x10; ssc_put16(output + 13 + n, 1); /* uint8 report type SMALL = 0 */
    return total;
}

/* Enable continuous 20 Hz vectors, SSC standard sensor config message 513. */
static inline size_t ssc_stream_mode(uint8_t *out, size_t capacity, uint16_t transaction, uint64_t low, uint64_t high, bool on_change)
{
    unsigned n = on_change ? 35 : 40, total = n + 16;
    if (!out || capacity < total || !transaction || !(low | high)) return 0;
    uint8_t protobuf[40] = {0x0a,18,9};
    for (unsigned k = 0; k < 8; k++) {protobuf[3+k]=(uint8_t)(low>>(8*k));protobuf[12+k]=(uint8_t)(high>>(8*k));}
    protobuf[11]=17;
    const uint8_t tail[] = {0x15,1,2,0,0, 0x1a,4,8,1,16,0, 0x22,7,0x12,5,0x0d,0,0,0xa0,0x41};
    memcpy(protobuf+20,tail,sizeof(tail));
    if (on_change) {
        protobuf[21] = 2; /* message 514, sns_std_on_change_config, empty payload */
        const uint8_t empty[] = {0x22,2,0x12,0};
        memcpy(protobuf+31,empty,sizeof(empty));
    }
    memset(out,0,total);ssc_put16(out+1,transaction);ssc_put16(out+3,0x20);ssc_put16(out+5,total-7);
    out[7]=1;ssc_put16(out+8,n+2);ssc_put16(out+10,n);memcpy(out+12,protobuf,n);
    out[12+n]=0x10;ssc_put16(out+13+n,1);return total;
}
static inline size_t ssc_stream(uint8_t *out, size_t capacity, uint16_t transaction, uint64_t low, uint64_t high)
{ return ssc_stream_mode(out,capacity,transaction,low,high,false); }

/* Preserve IEEE754 bits in kernel space. No floating-point arithmetic or
 * untrusted counts are used. Accept packed and unpacked repeated float fields. */
static inline bool ssc_values(struct ssc_slice input, uint32_t *vector, unsigned minimum, unsigned maximum, uint32_t *accuracy)
{
    uint32_t values[3] = {0}, quality = 0; unsigned count = 0; bool have_quality = false;
    while (input.size) {
        struct ssc_field field;
        if (!ssc_next(&input,&field)) return false;
        if (field.number == 1) {
            if (field.wire != 5 && field.wire != 2) return false;
            if (!field.bytes.size || field.bytes.size % 4) return false;
            for (size_t at = 0; at < field.bytes.size; at += 4) {
                if (count == maximum || count == 3) return false;
                uint32_t bits = ssc_u32(field.bytes.data + at);
                if ((bits & 0x7f800000) == 0x7f800000) return false;
                values[count++] = bits;
            }
        } else if (field.number == 2) {
            if (field.wire || have_quality || field.value > 3) return false;
            quality = (uint32_t)field.value; have_quality = true;
        }
    }
    if (count < minimum || !have_quality) return false;
    memcpy(vector,values,count * sizeof(values[0])); *accuracy = quality; return true;
}

static inline bool ssc_vector(struct ssc_slice input, uint32_t vector[3], uint32_t *accuracy)
{ return ssc_values(input, vector, 3, 3, accuracy); }

/* sns_std_sensor_event for ambient_light: lux followed by optional raw ADC. */
static inline bool ssc_light(struct ssc_slice input, uint32_t *lux, uint32_t *accuracy)
{
    uint32_t values[3] = {0}, quality;
    if (!ssc_values(input, values, 1, 2, &quality) ||
        (values[0] & 0x80000000u) || values[0] > 0x49742400u) return false; /* 1e6 lux */
    *lux = values[0]; *accuracy = quality; return true;
}

static inline bool ssc_report(const void *data, size_t size, ssc_event_fn callback, void *ctx,
                              unsigned *qmi_error)
{
    const uint8_t *bytes = data;
    if (size < 7 || ssc_u16(bytes + 5) != size - 7) return false;
    unsigned message = ssc_u16(bytes + 3);
    bool have_data = false, have_result = false;
    struct ssc_slice protobuf = {0};
    for (size_t at = 7; at < size;) {
        if (size - at < 3) return false;
        unsigned type = bytes[at], count = ssc_u16(bytes + at + 1);
        at += 3;
        if (count > size - at) return false;
        if (bytes[0] == 2 && message == 0x20 && type == 2) {
            if (count != 4 || have_result) return false;
            *qmi_error = ssc_u16(bytes + at) ? ssc_u16(bytes + at + 2) : 0;
            have_result = true;
        } else if (bytes[0] == 4 && (message == 0x21 || message == 0x22) && type == 2) {
            unsigned prefix = 2; /* Both Report Small and Report Large use uint16 length. */
            if (count < prefix || have_data) return false;
            uint32_t length = prefix == 2 ? ssc_u16(bytes + at) : ssc_u32(bytes + at);
            if (length != count - prefix) return false;
            protobuf.data = bytes + at + prefix; protobuf.size = length;
            have_data = true;
        }
        at += count;
    }
    if (bytes[0] == 2) return have_result;
    return have_data && ssc_events(protobuf, callback, ctx);
}
#endif
