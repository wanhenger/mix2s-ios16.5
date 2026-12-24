/* SPDX-License-Identifier: MIT
 * FastRPC argument table builder. The caller owns a contiguous shared buffer.
 * Only plain input/output buffers are supported; no handles or mappings.
 */
#ifndef HAKIOS_FASTRPC_WIRE_H
#define HAKIOS_FASTRPC_WIRE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
struct srpc_arg {const void *input; void *output; uint32_t bytes;};
static inline void srpc_put32(uint8_t *p,uint32_t n){for(unsigned k=0;k<4;k++)p[k]=(uint8_t)(n>>(8*k));}
static inline void srpc_put64(uint8_t *p,uint64_t n){for(unsigned k=0;k<8;k++)p[k]=(uint8_t)(n>>(8*k));}
static inline size_t srpc_pack(uint8_t *memory,size_t capacity,uint64_t physical,unsigned inputs,unsigned outputs,
                               const struct srpc_arg *args,uint32_t offsets[8])
{
    unsigned count=inputs+outputs;
    if(inputs>8||outputs>8||count>8||(!args&&count)||!memory||!offsets||
        (physical&4095)||capacity>65536||physical>UINT64_MAX-capacity) return 0;
    size_t at=(40*count+388+127)&~(size_t)127;
    if(at>capacity) return 0;
    /* Validate first; malformed arguments never leave a partial request. */
    for(unsigned k=0;k<count;k++){
        uint32_t bytes=args[k].bytes;
        at=(at+127)&~(size_t)127;
        if(at>capacity||bytes>8192||bytes>capacity-at||(bytes&&k<inputs&&!args[k].input)||
            (bytes&&k>=inputs&&!args[k].output)) return 0;
        offsets[k]=(uint32_t)at;at+=bytes;
    }
    memset(memory,0,capacity);
    for(unsigned k=0;k<count;k++){
        uint64_t pointer=physical+offsets[k],size=args[k].bytes;
        srpc_put64(memory+16*k,size?pointer:0);srpc_put64(memory+16*k+8,size);
        srpc_put32(memory+16*count+8*k,size?1:0);srpc_put32(memory+16*count+8*k+4,k);
        srpc_put64(memory+24*count+16*k,size?pointer&~4095ull:0);
        srpc_put64(memory+24*count+16*k+8,size?((pointer&4095)+size+4095)&~4095ull:0);
        if(k<inputs&&size)memcpy(memory+offsets[k],args[k].input,(size_t)size);
    }
    return at;
}
#endif
