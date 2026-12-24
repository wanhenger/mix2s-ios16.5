#pragma once
/* Read the same DPU 4.0 source pipe used by MiniIOMobileFramebuffer.
 * Native flips move scanout away from the original firmware framebuffer. */
static void polaris_native_screen(uint64_t *base,uint32_t *width,uint32_t *height,uint32_t *stride) {
    if(PLAT!=&platform_polaris || !run_active) return;
    volatile uint32_t *dpu=(volatile uint32_t *)(uintptr_t)0xae00000;
    if(dpu[0]!=0x40000001u) return;
    volatile uint32_t *pipe=dpu+0x5000/4;
    uint32_t size=pipe[0],address=pipe[0x14/4],row=pipe[0x24/4]&0xffff;
    uint32_t w=size&0xffff,h=size>>16;
    uint64_t bytes=(uint64_t)row*h;
    int reserved=address>=0x9d400000u && (uint64_t)address+bytes<=0x9f800000u;
    int fallback=scanout_fallback[0] && address>=scanout_fallback[0] &&
        (uint64_t)address+bytes<=scanout_fallback[0]+scanout_fallback[1];
    if(w<128 || w>4096 || h<128 || h>4096 || row<w*4 || row>w*4+4096 ||
       bytes>64*1024*1024 || (!reserved && !fallback)) return;
    *base=address;*width=w;*height=h;*stride=row;
}
