#pragma once
/* CSID-lite170 and VFE-lite170 registers verified against this board's
 * MiCode dipper-p-oss driver. SMMU stream IDs come from its running DT.
 * Real sensor capture uses the board's 320/384 MHz IFE/CSID clocks. */
#include <vm/vm_kern.h>
static bool path_broken;
static void give_up(const char *why) { path_broken=true; say("camera-polaris: path stopped: %s\n",why); }
static void wait_ms(unsigned ms) { delay_for_interval(ms,NSEC_PER_MSEC); }
#define SMMU_PHYS 0x15000000UL
#define SMMU_SCR0 0x000
#define SMMU_IDR0 0x020
#define SMMU_IDR1 0x024
#define SMMU_SMR(n) (0x800+4*(n))
#define SMMU_S2CR(n) (0xc00+4*(n))
#define IFE_STREAM 0x808
#define IFE_STREAM_MASK 0x418
static vm_offset_t smmu;
#define FRAME_ADDRESSES         0x40000000ull           /* the IFE's addresses for it (in dt's iova pool 0x100000-0xfff00000) */
#define CAM_HEADER_BYTES        4096
#define CAM_FRAMES              2
#define SMMU_CBAR(n)            (4 * (n))
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (0x800 + 4 * (n))
#define SMMU_CB_SCTLR           0x00
#define SMMU_CB_TCR2            0x10
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TTBR1           0x28
#define SMMU_CB_TCR             0x30
#define SMMU_CB_MAIR0           0x38
#define SMMU_CB_MAIR1           0x3c
#define SMMU_CB_FSR             0x58
#define SMMU_CB_FAR             0x60
#define SMMU_CB_FSYNR0          0x68
#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4
#define SMMU_SGFSR              0x048
#define SMMU_SGFSYNR1           0x054
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44
#define SMMU_FSR_ALL            0xc00001fe
#define CAM_PTE                 (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)       /* as hakios.sound.c's */

/* What the loader hands to the host (tools/camraw.py reads it). */
struct cam_header {
	char            magic[8];       /* "RWCAM001" */
	uint32_t        width, height;  /* pixels */
	uint32_t        stride;         /* bytes from one line to the next */
	uint32_t        format;         /* 1: MIPI RAW10, packed (four pixels in five bytes) */
	uint32_t        bayer;          /* 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR */
	uint32_t        frames;         /* how many were written whole */
	uint32_t        frame_bytes;    /* each, from CAM_HEADER_BYTES on */
	uint32_t        source;         /* 0: the CSID's test pattern, 1: the sensor */
	char            sensor[16];
	uint32_t        last;           /* which of the frames' places holds the last one written */
};

extern uint64_t loader_recording[3];
extern uint64_t kvtophys(vm_offset_t va);
extern lck_mtx_t hakios_smmu_lock;

static vm_offset_t frames, smmu_second, smmu_context, page_tables;
static uint64_t frames_bytes, frames_capacity;
static uint32_t smmu_match = ~0u, smmu_context_n, smmu_old_smr, smmu_old_s2cr, smmu_pages_size, smmu_pages;
static bool smmu_on;
static const uint32_t camera_streams[4][2]={{0x808,0},{0x810,8},{0xc08,0},{0xc10,8}};
static uint32_t camera_matches[4], camera_old_smr[4], camera_old_s2cr[4], camera_match_count;
static const uint32_t saved_context_offsets[]={0,0x10,0x20,0x24,0x28,0x2c,0x30,0x38,0x3c};
static uint32_t saved_context[9],saved_cbar,saved_cba2r;
static bool context_saved;

static bool
frames_alloc(uint32_t width, uint32_t height, uint32_t stride, uint32_t source)
{
	struct cam_header *h;
	uint32_t frame_bytes = stride * height;

    frames_bytes=round_page(CAM_HEADER_BYTES+(uint64_t)CAM_FRAMES*frame_bytes);
    if(!frames || frames_capacity<frames_bytes) {
        /* Reserve >= 33 MiB once on first open so IMX363 (29.8 MiB), S5K3M3 (32.1 MiB),
         * and OV5675 (12.4 MiB) all reuse one contiguous DMA buffer without ever hitting
         * physical memory fragmentation during mid-session lens switches. */
        uint64_t want=MAX(frames_bytes,round_page(33ULL*1024*1024));
        vm_offset_t next=0;
        if(kmem_alloc_contig(kernel_map,&next,want,PAGE_MASK,0,0,KMA_KOBJECT|KMA_ZERO|KMA_DATA,VM_KERN_MEMORY_IOKIT)!=KERN_SUCCESS) {
            want=frames_bytes;
            if(kmem_alloc_contig(kernel_map,&next,want,PAGE_MASK,0,0,KMA_KOBJECT|KMA_ZERO|KMA_DATA,VM_KERN_MEMORY_IOKIT)!=KERN_SUCCESS) {
                say("camera-polaris: frame allocation failed (need %llu KB)\n",frames_bytes>>10); return false;
            }
        }
        if(frames) kmem_free(kernel_map,frames,frames_capacity);
        frames=next;frames_capacity=want;
    }
    bzero((void *)frames,frames_bytes);
	h = (struct cam_header *)frames;
	memcpy(h->magic, "RWCAM001", 8);
	h->width = width;
	h->height = height;
	h->stride = stride;
	h->format = 1;
	h->bayer = 0;                   /* (RGGB: the CSID's test pattern; a sensor's picture: capture_sensor()) */
	h->frame_bytes = frame_bytes;
	h->source = source;
	strlcpy(h->sensor, !source ? "CSID TPG" : "Polaris", sizeof(h->sensor));
	/* (what the processor wrote out of its caches; the IFE writes past them) */
	for (vm_offset_t line = frames; line < frames + frames_bytes; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	loader_recording[0] = kvtophys(frames);
	loader_recording[1] = frames_bytes;
	loader_recording[2] = (uint64_t)frames;
	say("camera-polaris: path: %llu KB of memory for %u frames at %#llx, handed to the loader for the host\n", frames_bytes >> 10, CAM_FRAMES,
	    loader_recording[0]);
	return true;
}

static bool
smmu_find(void)
{
	bool used[256] = { false };
	uint32_t idr0 = rd(smmu + SMMU_IDR0), idr1 = rd(smmu + SMMU_IDR1);

	smmu_pages_size = idr1 >> 31 ? 0x10000 : 0x1000;
	smmu_pages = 2u << (idr1 >> 28 & 7);
	if ((2 * smmu_pages * smmu_pages_size != 0x80000 && 2 * smmu_pages * smmu_pages_size != 0x100000)) {
		say("camera-polaris: path: the SMMU's layout is not the one known here\n");
		return false;
	}
	for (uint32_t n = 0; n < (idr0 & 0xff) && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(smmu + SMMU_SMR(n)), s2cr = rd(smmu + SMMU_S2CR(n));

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
			if ((((smr & 0x7fff) ^ IFE_STREAM) & ~((smr >> 16 & 0x7fff) | IFE_STREAM_MASK)) == 0) {
				say("camera-polaris: path: SMMU match register %u (%#x) is somebody's for the IFEs' streams: left alone\n", n, smr);
				return false;
			}
		} else if (camera_match_count<4) {
            unsigned k=camera_match_count++;
            camera_matches[k]=n; camera_old_smr[k]=smr; camera_old_s2cr[k]=s2cr;
            if(!k) { smmu_match=n; smmu_old_smr=smr; smmu_old_s2cr=s2cr; }
        }
	}
	for (smmu_context_n = 0; smmu_context_n < (idr1 & 0xff) && used[smmu_context_n]; smmu_context_n++) {
	}
	if (camera_match_count != 4 || smmu_context_n >= (idr1 & 0xff)) {
		say("camera-polaris: path: the SMMU has no match register or context left\n");
		return false;
	}
	smmu_second = map_block("SMMU GR1", SMMU_PHYS + smmu_pages_size, 0x1000);
	smmu_context = map_block("SMMU context", SMMU_PHYS + (uint64_t)(smmu_pages + smmu_context_n) * smmu_pages_size, 0x1000);
	if(!smmu_second || !smmu_context) return false;
	if (rd(smmu_context + SMMU_CB_SCTLR) & 1) {
		say("camera-polaris: path: SMMU context %u is switched on although no stream uses it: somebody's\n", smmu_context_n);
		return false;
	}
    for(unsigned k=0;k<9;k++) saved_context[k]=rd(smmu_context+saved_context_offsets[k]);
    saved_cbar=rd(smmu_second+SMMU_CBAR(smmu_context_n));
    saved_cba2r=rd(smmu_second+SMMU_CBA2R(smmu_context_n)); context_saved=true;
    return true;
}

static bool
smmu_put(vm_offset_t base, uint32_t offset, uint32_t value, uint32_t check)
{
	wr(base + offset, value);
	if ((rd(base + offset) & check) != (value & check)) {
		say("camera-polaris: path: SMMU %#x <- %#x, but it reads %#x\n", offset, value, rd(base + offset));
		give_up("an SMMU register that did not read back");
		return false;
	}
	return true;
}

/* The frames' memory behind FRAME_ADDRESSES for the IFEs' streams, through a free context with tables of ours. */
static bool
smmu_up(void)
{
	uint64_t *root, *second, table_root;
	uint32_t thirds = (uint32_t)((frames_bytes + 0x1fffff) >> 21), pages = (uint32_t)(frames_bytes >> 12);

	lck_mtx_lock(&hakios_smmu_lock);
	if (!smmu_find()) {
		lck_mtx_unlock(&hakios_smmu_lock);
		give_up("no place in the SMMU");
		return false;
	}
	if (kmem_alloc(kernel_map, &page_tables, (2 + thirds) * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		lck_mtx_unlock(&hakios_smmu_lock);
		give_up("no memory for page tables");
		return false;
	}
	root = (uint64_t *)page_tables;
	second = (uint64_t *)(page_tables + 4096);
	root[FRAME_ADDRESSES >> 30 & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
	for (uint32_t t = 0; t < thirds; t++) {
		uint64_t *third = (uint64_t *)(page_tables + (2 + t) * 4096);

		second[(FRAME_ADDRESSES >> 21 & 0x1ff) + t] = kvtophys((vm_offset_t)third) | 3;
		for (uint32_t p = 0; p < 512 && t * 512 + p < pages; p++) {
			third[p] = kvtophys(frames + 4096ull * (t * 512 + p)) | CAM_PTE;
		}
	}
	for (vm_offset_t line = page_tables; line < page_tables + (2 + thirds) * 4096; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	table_root = kvtophys(page_tables) | (uint64_t)smmu_context_n << 48;
	say("camera-polaris: path: SMMU: context %u gets %llu KB at %#llx; %u exact DT stream groups, starting at register %u\n",
	    smmu_context_n, frames_bytes >> 10, FRAME_ADDRESSES, 4u, smmu_match);
	if (!smmu_put(smmu_context, SMMU_CB_SCTLR, 0, ~0u) || !smmu_put(smmu_second, SMMU_CBA2R(smmu_context_n), 1, 1) ||
	    !smmu_put(smmu_second, SMMU_CBAR(smmu_context_n), SMMU_CBAR_STAGE_1, 0x30000) ||
	    !smmu_put(smmu_context, SMMU_CB_TCR2, SMMU_TCR2, 0) || !smmu_put(smmu_context, SMMU_CB_TCR, SMMU_TCR_39_BITS, ~0u) ||
	    !smmu_put(smmu_context, SMMU_CB_TTBR0, (uint32_t)table_root, ~0u) ||
	    !smmu_put(smmu_context, SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32), ~0u) ||
	    !smmu_put(smmu_context, SMMU_CB_TTBR1, 0, ~0u) || !smmu_put(smmu_context, SMMU_CB_TTBR1 + 4, 0, ~0u) ||
	    !smmu_put(smmu_context, SMMU_CB_MAIR0, SMMU_MAIR0, ~0u) || !smmu_put(smmu_context, SMMU_CB_MAIR1, 0, ~0u)) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	wr(smmu_context + SMMU_CB_FSR, SMMU_FSR_ALL);
	wr(smmu_context + SMMU_CB_TLBIASID, smmu_context_n);
	wr(smmu_context + SMMU_CB_TLBSYNC, 1);
	for (unsigned waited = 0; rd(smmu_context + SMMU_CB_TLBSTATUS) & 1; waited++) {
		if (waited > 1000) {
			lck_mtx_unlock(&hakios_smmu_lock);
			give_up("the SMMU does not finish forgetting");
			return false;
		}
		spin_us(10);
	}
	if (!smmu_put(smmu_context, SMMU_CB_SCTLR, SMMU_SCTLR_ON, 1)) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	smmu_on = true;
    for(unsigned k=0;k<4;k++) {
        uint32_t n=camera_matches[k],stream=camera_streams[k][0],mask=camera_streams[k][1];
        if(!smmu_put(smmu,SMMU_S2CR(n),smmu_context_n,0x300ff) ||
           !smmu_put(smmu,SMMU_SMR(n),1u<<31|mask<<16|stream,~0u)) {
            lck_mtx_unlock(&hakios_smmu_lock); return false;
        }
    }
	lck_mtx_unlock(&hakios_smmu_lock);
	return true;
}

static void
smmu_faults(void)
{
	uint32_t status, global;

	if (!smmu_on) {
		return;
	}
	status = rd(smmu_context + SMMU_CB_FSR);
	global = rd(smmu + SMMU_SGFSR);
	if ((status & SMMU_FSR_ALL) == 0 && global == 0) {
		say("camera-polaris: path: the SMMU has refused the IFE nothing (context %u)\n", smmu_context_n);
		return;
	}
	say("camera-polaris: path: THE SMMU HAS REFUSED A REQUEST: context %u status %#x, address %#llx, syndrome %#x; global status %#x, stream %#x\n",
	    smmu_context_n, status, (uint64_t)rd(smmu_context + SMMU_CB_FAR + 4) << 32 | rd(smmu_context + SMMU_CB_FAR),
	    rd(smmu_context + SMMU_CB_FSYNR0), global, rd(smmu + SMMU_SGFSYNR1));
}

static void
smmu_down(void)
{
	if (!smmu_on && smmu_match == ~0u) {
		return;
	}
	smmu_faults();
	if (!stopping) {
		lck_mtx_lock(&hakios_smmu_lock);
	}
    for(unsigned k=0;k<camera_match_count;k++) {
        wr(smmu+SMMU_SMR(camera_matches[k]),camera_old_smr[k]);
        wr(smmu+SMMU_S2CR(camera_matches[k]),camera_old_s2cr[k]);
    }
	if (smmu_on) {
		wr(smmu_context + SMMU_CB_SCTLR, 0);
		wr(smmu_context + SMMU_CB_TLBIASID, smmu_context_n);
		wr(smmu_context + SMMU_CB_TLBSYNC, 1);
	}
    if(context_saved) {
        for(unsigned k=1;k<9;k++) wr(smmu_context+saved_context_offsets[k],saved_context[k]);
        wr(smmu_second+SMMU_CBAR(smmu_context_n),saved_cbar);
        wr(smmu_second+SMMU_CBA2R(smmu_context_n),saved_cba2r);
        wr(smmu_context,saved_context[0]); context_saved=false;
    }
	if (!stopping) {
		lck_mtx_unlock(&hakios_smmu_lock);
	}
    camera_match_count=0;
    smmu_on = false;
    smmu_match = ~0u;
	say("camera-polaris: path: the SMMU's match register and context put back as they were found\n");
}

#define CSID_PHYS               0x0acc8000UL
#define IFE_PHYS                0x0acc4000UL
#define CSIPHY_PHYS(n)          (0x0ace0000UL + 0x2000UL * (n))

#define CSID_HW_VERSION         0x000
#define CSID_RST_STROBES        0x010
#define CSID_CSI2_RX_IRQ_STATUS 0x020
#define CSID_CSI2_RX_IRQ_MASK   0x024
#define CSID_CSI2_RX_IRQ_CLEAR  0x028
#define CSID_RDI0_IRQ_STATUS    0x030
#define CSID_RDI0_IRQ_MASK      0x034
#define CSID_RDI0_IRQ_CLEAR     0x038
#define CSID_TOP_IRQ_STATUS     0x070
#define CSID_TOP_IRQ_MASK       0x074
#define CSID_TOP_IRQ_CLEAR      0x078
#define CSID_IRQ_CMD            0x080
#define CSID_CSI2_RX_CFG0       0x100
#define CSID_CSI2_RX_CFG1       0x104
#define CSID_CSI2_RX_PKTS       0x160
#define CSID_CSI2_RX_ECC        0x164
#define CSID_CSI2_RX_CRC        0x168
#define CSID_RDI0_CFG0          0x200
#define CSID_RDI0_CFG1          0x204
#define CSID_RDI0_CTRL          0x208
#define CSID_RDI0_FRM_DROP_PATTERN 0x20c
#define CSID_RDI0_FRM_DROP_PERIOD  0x210
#define CSID_RDI0_IRQ_SUB_PATTERN  0x214
#define CSID_RDI0_IRQ_SUB_PERIOD   0x218
#define CSID_RDI0_PIX_DROP_PATTERN 0x224
#define CSID_RDI0_PIX_DROP_PERIOD  0x228
#define CSID_RDI0_LINE_DROP_PATTERN 0x22c
#define CSID_RDI0_LINE_DROP_PERIOD  0x230
#define CSID_RDI0_STATUS        0x250
#define CSID_RDI0_BYTES_PING    0x2e0
#define CSID_RDI0_BYTES_PONG    0x2e4
#define CSID_TPG_CTRL           0x600
#define CSID_TPG_VC_CFG0        0x604
#define CSID_TPG_VC_CFG1        0x608
#define CSID_TPG_LFSR_SEED      0x60c
#define CSID_TPG_DT0_CFG0       0x610
#define CSID_TPG_DT0_CFG1       0x614
#define CSID_TPG_DT0_CFG2       0x618
#define CSID_TPG_COLOR_BARS_CFG 0x640
#define CSID_TPG_COMMON_GEN_CFG 0x648
#define TPG_VC                  0xa
#define RAW10_DT                0x2b
/*
 * A line's bytes as the write master lays them out: RAW10 (four pixels in five bytes), the line
 * rounded up to 16 bytes, the bus's width (a 4000-pixel line takes 5008, not 5000).
 */
#define RAW10_STRIDE(width)     (((width) * 10 / 8 + 15) & ~15u)

#define IFE_HW_VERSION          0x0000
#define IFE_GLOBAL_RESET        0x0018
#define IFE_IRQ_MASK0           0x005c
#define IFE_IRQ_MASK1           0x0060
#define IFE_IRQ_CLEAR0          0x0064
#define IFE_IRQ_CLEAR1          0x0068
#define IFE_IRQ_STATUS0         0x006c
#define IFE_IRQ_STATUS1         0x0070
#define IFE_IRQ_GLOBAL_CLEAR    0x0058
#define IFE_VIOLATION_STATUS    0x007c
#define IFE_REG_UPDATE          0x04ac
#define BUS_HW_VERSION          0x2000
#define BUS_CGC_OVD             0x200c
#define BUS_IRQ_MASK1           0x2048
#define BUS_IRQ_CLEAR0          0x2050
#define BUS_IRQ_CLEAR1          0x2054
#define BUS_IRQ_CLEAR2          0x2058
#define BUS_IRQ_STATUS0         0x205c
#define BUS_IRQ_STATUS1         0x2060
#define BUS_IRQ_STATUS2         0x2064
#define BUS_IRQ_GLOBAL_CLEAR    0x2068
#define BUS_COMP_ERROR          0x206c
#define BUS_ADDR_SYNC_FRAME_HDR 0x2080
#define BUS_ADDR_SYNC_NO_SYNC   0x2084
#define BUS_TEST_CTRL           0x211c
#define WM0_STATUS0             0x2200
#define WM0_STATUS1             0x2204
#define WM0_CFG                 0x2208
#define WM0_IMAGE_ADDR          0x2214
#define WM0_IMAGE_ADDR_OFFSET   0x2218
#define WM0_WIDTH               0x221c
#define WM0_HEIGHT              0x2220
#define WM0_PACKER              0x2224
#define WM0_STRIDE              0x2228
#define WM0_IRQ_SUB_PERIOD      0x2248
#define WM0_IRQ_SUB_PATTERN     0x224c
#define WM0_FRAMEDROP_PERIOD    0x2250
#define WM0_FRAMEDROP_PATTERN   0x2254
#define WM0_FRAME_INC           0x2258
#define WM0_BURST_LIMIT         0x225c

static vm_offset_t csid, ife;
static bool csid_running, ife_running, tpg_running;

/* A register of the three camera blocks: written, and read back where it is one that keeps what it is given. */
static bool
blk_put(vm_offset_t base, const char *what, uint32_t offset, uint32_t value, bool check)
{
	wr(base + offset, value);
	__asm__ volatile ("dsb sy");
	if (check && rd(base + offset) != value) {
		say("camera-polaris: path: %s %#x <- %#x, but it reads %#x\n", what, offset, value, rd(base + offset));
		give_up("a camera register that did not read back");
		return false;
	}
	return true;
}

static bool
wait_reg(vm_offset_t base, uint32_t offset, uint32_t mask, uint32_t want, uint32_t us)
{
	for (uint32_t waited = 0; waited <= us; waited += 10) {
		if ((rd(base + offset) & mask) == want) {
			return true;
		}
		spin_us(10);
	}
	return false;
}

/* cam_ife_csid_global_reset() and reset_regs(): interrupts masked and cleared, then the registers, then the hardware. */
static bool
csid_reset(void)
{
	blk_put(csid, "CSID", CSID_CSI2_RX_IRQ_MASK, 0, false);
	for (unsigned r = 0; r < 4; r++) {
		blk_put(csid, "CSID", CSID_RDI0_IRQ_MASK + 0x10 * r, 0, false);
	}
	blk_put(csid, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
	blk_put(csid, "CSID", CSID_CSI2_RX_IRQ_CLEAR, 0xfffffff, false);
	for (unsigned r = 0; r < 4; r++) {
		blk_put(csid, "CSID", CSID_RDI0_IRQ_CLEAR + 0x10 * r, 0x7fff, false);
	}
	blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
	blk_put(csid, "CSID", CSID_CSI2_RX_CFG1, 0x80, false);
	for (unsigned r = 0; r < 4; r++) {
		blk_put(csid, "CSID", CSID_RDI0_CFG0 + 0x100 * r, 2, false);
	}
	for (unsigned hw = 0; hw < 2; hw++) {
		blk_put(csid, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
		blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
		if (hw) {
			blk_put(csid, "CSID", CSID_TOP_IRQ_MASK, 1, false);
			blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
		}
		blk_put(csid, "CSID", CSID_RST_STROBES, hw ? 0x1e : 0x1, false);
		if (!hw) {
			blk_put(csid, "CSID", CSID_TOP_IRQ_MASK, 1, false);
			blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
		}
		if (!wait_reg(csid, CSID_TOP_IRQ_STATUS, 1, 1, 100000)) {
			say("camera-polaris: path: the CSID's %s reset does not finish (top irq %#x)\n", hw ? "hardware" : "registers'",
			    rd(csid + CSID_TOP_IRQ_STATUS));
			give_up("a CSID that does not reset");
			return false;
		}
		blk_put(csid, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
		blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
	}
	say("camera-polaris: path: CSID-lite 0 reset (version %#x)\n", rd(csid + CSID_HW_VERSION));
	return true;
}

/* The RX (from a PHY, or the test pattern generator: `phy' -1) and RDI 0, for RAW10 of vc/dt, written as it comes (packed). */
static bool
csid_config(int phy, unsigned lanes, uint32_t lane_cfg, uint32_t vc, uint32_t width, uint32_t height, bool cphy)
{
	uint32_t cfg0 = vc << 22 | RAW10_DT << 16 | 0u << 27 | 0xfu << 12 | 0u << 10 | 1u << 2 | 3u;

	if (!blk_put(csid, "CSID", CSID_CSI2_RX_CFG0, (lanes - 1) | lane_cfg << 4 | (uint32_t)cphy << 24 |
	    (uint32_t)(phy < 0 ? 0 : phy & 3) << 20,
	    true) || !blk_put(csid, "CSID", CSID_CSI2_RX_CFG1, 1u << 6 | 1u, true)) {
		return false;
	}
	if (phy < 0) {
		/* cam_ife_csid_config_tpg(): one data type, frames without end, blanking 0x3ff lines and 0x740 pixels, RAW10, colour bars */
		if (!blk_put(csid, "CSID", CSID_TPG_VC_CFG0, 0u << 16 | 1u << 10 | vc, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_VC_CFG1, 0x3ffu << 12 | 0x740, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_LFSR_SEED, 0x12345678, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_DT0_CFG0, width << 16 | height, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_DT0_CFG1, RAW10_DT, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_DT0_CFG2, (3u - 1) << 16 | 0x8, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_COLOR_BARS_CFG, 1u << 5, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_COMMON_GEN_CFG, 0, true)) {
			return false;
		}
	}
	/* cam_ife_csid_init_config_rdi_path() */
	if (!blk_put(csid, "CSID", CSID_RDI0_CFG0, cfg0, true) || !blk_put(csid, "CSID", CSID_RDI0_CFG1, 2, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_FRM_DROP_PERIOD, 1, true) || !blk_put(csid, "CSID", CSID_RDI0_FRM_DROP_PATTERN, 0, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_IRQ_SUB_PERIOD, 1, true) || !blk_put(csid, "CSID", CSID_RDI0_IRQ_SUB_PATTERN, 0, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_PIX_DROP_PATTERN, 0, true) || !blk_put(csid, "CSID", CSID_RDI0_PIX_DROP_PERIOD, 1, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_LINE_DROP_PATTERN, 0, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_LINE_DROP_PERIOD, 1, true) || !blk_put(csid, "CSID", CSID_RDI0_CTRL, 0, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_CFG0, cfg0 | 1u << 31, true)) {
		return false;
	}
	csid_running = true;
	/* cam_ife_csid_enable_rdi_path(): resume at the frame's boundary; the reset, overflow and count errors seen */
	return blk_put(csid, "CSID", CSID_RDI0_CTRL, 1, true) &&
	       blk_put(csid, "CSID", CSID_RDI0_IRQ_MASK, 1u << 1 | 1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 6, true);
}

static bool
tpg_start(void)
{
	/* cam_ife_csid_tpg_start(): four lanes' worth */
	if (!blk_put(csid, "CSID", CSID_TPG_CTRL, 4u << 20 | 0x80u << 8 | 3u << 4 | 7u, true)) {
		return false;
	}
	tpg_running = true;
	return true;
}

/* cam_vfe_top_reset(), cam_vfe_bus_init_hw(), cam_vfe_bus_start_wm() and update_wm() for RDI 0 in frame mode. */
static bool
ife_config(uint64_t address, uint32_t frame_bytes, uint32_t frame_inc)
{
	blk_put(ife, "IFE", IFE_IRQ_MASK0, 1u << 31, false);
	blk_put(ife, "IFE", IFE_GLOBAL_RESET, 0x3f9f, false);
	if (!wait_reg(ife, IFE_IRQ_STATUS0, 1u << 31, 1u << 31, 100000)) {
		say("camera-polaris: path: the IFE does not reset (irq %#x)\n", rd(ife + IFE_IRQ_STATUS0));
		give_up("an IFE that does not reset");
		return false;
	}
	blk_put(ife, "IFE", IFE_IRQ_CLEAR0, 0xffffffff, false);
	blk_put(ife, "IFE", IFE_IRQ_CLEAR1, 0xffffffff, false);
	blk_put(ife, "IFE", IFE_IRQ_GLOBAL_CLEAR, 1, false);
	say("camera-polaris: path: IFE-lite 0 reset (version %#x, bus %#x)\n", rd(ife + IFE_HW_VERSION), rd(ife + BUS_HW_VERSION));
	if (!blk_put(ife, "IFE", BUS_ADDR_SYNC_FRAME_HDR, 0, true) || !blk_put(ife, "IFE", BUS_CGC_OVD, 0xfffff, false) ||
	    !blk_put(ife, "IFE", BUS_TEST_CTRL, 0, false) || !blk_put(ife, "IFE", BUS_ADDR_SYNC_NO_SYNC, 0xffffff, false) ||
	    !blk_put(ife, "IFE", WM0_BURST_LIMIT, 0xf, true) || !blk_put(ife, "IFE", WM0_WIDTH, 0xff01, true) ||
	    !blk_put(ife, "IFE", WM0_HEIGHT, 0, true) || !blk_put(ife, "IFE", WM0_PACKER, 0, true) ||
	    !blk_put(ife, "IFE", WM0_STRIDE, 0xff01, true) || !blk_put(ife, "IFE", WM0_FRAMEDROP_PERIOD, 0, true) ||
	    !blk_put(ife, "IFE", WM0_FRAMEDROP_PATTERN, 1, true) || !blk_put(ife, "IFE", WM0_IRQ_SUB_PERIOD, 0, true) ||
	    !blk_put(ife, "IFE", WM0_IRQ_SUB_PATTERN, 1, true) || !blk_put(ife, "IFE", BUS_IRQ_MASK1, 1, false) ||
	    !blk_put(ife, "IFE", WM0_IMAGE_ADDR, (uint32_t)address, false) || !blk_put(ife, "IFE", WM0_FRAME_INC, frame_inc, true) ||
	    !blk_put(ife, "IFE", WM0_CFG, 3, true)) {
		return false;
	}
	ife_running = true;
	/* the RDI 0 resource's start: its register update */
	return blk_put(ife, "IFE", IFE_REG_UPDATE, 0x2, false);
}

static void
show_paths(const char *when)
{
	say("camera-polaris: path: %s: CSID rx irq %#x, packets %u, ecc %#x, crc %u; RDI0 irq %#x status %#x, bytes %u/%u; IFE irq %#x %#x, "
	    "violation %#x; bus irq %#x %#x %#x, comp error %#x; WM0 status %#x %#x\n", when, rd(csid + CSID_CSI2_RX_IRQ_STATUS),
	    rd(csid + CSID_CSI2_RX_PKTS), rd(csid + CSID_CSI2_RX_ECC), rd(csid + CSID_CSI2_RX_CRC), rd(csid + CSID_RDI0_IRQ_STATUS),
	    rd(csid + CSID_RDI0_STATUS), rd(csid + CSID_RDI0_BYTES_PING), rd(csid + CSID_RDI0_BYTES_PONG), rd(ife + IFE_IRQ_STATUS0),
	    rd(ife + IFE_IRQ_STATUS1), rd(ife + IFE_VIOLATION_STATUS), rd(ife + BUS_IRQ_STATUS0), rd(ife + BUS_IRQ_STATUS1),
	    rd(ife + BUS_IRQ_STATUS2), rd(ife + BUS_COMP_ERROR), rd(ife + WM0_STATUS0), rd(ife + WM0_STATUS1));
}

static void
paths_down(void)
{
	if (tpg_running) {
		wr(csid + CSID_TPG_CTRL, 0);
		tpg_running = false;
	}
	if (csid_running) {
		/* cam_ife_csid_disable_rdi_path(): halted at once, then the path off */
		wr(csid + CSID_RDI0_IRQ_MASK, 0);
		wr(csid + CSID_RDI0_CTRL, (rd(csid + CSID_RDI0_CTRL) & ~3u) | 2);
		wr(csid + CSID_RDI0_CFG0, rd(csid + CSID_RDI0_CFG0) & ~(1u << 31));
		wr(csid + CSID_CSI2_RX_CFG0, 0);
		csid_running = false;
	}
	if (ife_running) {
		wr(ife + WM0_CFG, 0);
		wr(ife + IFE_REG_UPDATE, 0x2);
		spin_us(1000);
		ife_running = false;
	}
}


/* Save every branch/RCG touched; leave pre-existing shared clocks running. */
struct path_clock { uint32_t offset, before; bool changed; };
static struct path_clock path_roots[] = {{0x6054,0,false},{0xb004,0,false},{0xb024,0,false},{0x9060,0,false},{0x504c,0,false}};
static struct path_clock path_branches[] = {{0xb13c,0,false},{0xb11c,0,false},{0xb124,0,false},{0xb01c,0,false},{0xb03c,0,false},{0xb044,0,false},{0x5064,0,false},{0x5068,0,false}};
static uint32_t path_axi_before;
static bool path_axi_saved;
static struct sensor_session path_domain;
static bool path_sensor_mode;
static unsigned path_phy_index=2;
struct path_pll { unsigned offset,l,user,frac; bool changed; };
static struct path_pll path_plls[2]={{0x2000,0,0,0,false},{0x3000,0,0,0,false}};
static bool path_plls_up(void) {
    for(unsigned i=0;i<2;i++) {
        struct path_pll *p=&path_plls[i]; vm_offset_t a=camcc+p->offset;
        unsigned l=i?20:50,div=i?0:0x100;
        if(rd(a)) {
            if((rd(a)&0x80000005u)!=0x80000005u || rd(a+4)!=l || rd(a+0x38) || (rd(a+0xc)&0xf07)!=(div|7)) return false;
            continue;
        }
        if(rd(a+0x2c)) return false;
        p->l=rd(a+4);p->user=rd(a+0xc);p->frac=rd(a+0x38);p->changed=true;
        wr(a+4,l);wr(a+0x38,0);wr(a+0xc,(p->user&~0xf00u)|div);
        wr(a,0x800004);wr(a+0x2c,1);
        if(!await_bits(a,0x80000000u,0x80000000u,2000)) return false;
        wr(a+0xc,rd(a+0xc)|7);wr(a,rd(a)|1);
    }
    say("camera-polaris: PLL2=960 MHz /2, PLL3=384 MHz clocks ready\n");
    return true;
}
static void path_plls_down(void) {
    for(unsigned i=2;i>0;i--) {
        struct path_pll *p=&path_plls[i-1];vm_offset_t a=camcc+p->offset;
        if(!p->changed) continue;
        wr(a,rd(a)&~1u);wr(a+0x2c,0);wr(a,0);
        wr(a+0xc,p->user);wr(a+4,p->l);wr(a+0x38,p->frac);p->changed=false;
    }
}
static bool path_clocks_up(void) {
    path_domain=(struct sensor_session){.sensor=&rear};
    if(!power_domain(&path_domain)) return false;
    path_axi_before=rd(gcc+0xb020); path_axi_saved=true;
    wr(gcc+0xb020,path_axi_before|1);
    if(!await_bits(gcc+0xb020,0x80000001u,1,2000)) return false;
    if(path_sensor_mode && !path_plls_up()) return false;
    /* CSIPHY0=0x5004/0x501c/0x5020, CSIPHY1=0x5028/0x5040/0x5044, CSIPHY2=0x504c/0x5064/0x5068 */
    path_roots[4].offset=0x5004 + path_phy_index * 0x24;
    path_branches[6].offset=0x501c + path_phy_index * 0x24;
    path_branches[7].offset=0x5020 + path_phy_index * 0x24;
    for(unsigned i=0;i<(path_sensor_mode?5u:4u);i++) {
        struct path_clock *c=&path_roots[i];
        c->before=rd(camcc+c->offset+4);
        c->changed=true;
        unsigned cfg=1;
        if(path_sensor_mode && i) cfg=i==1?0x102:i==4?0x103:0x501;
        wr(camcc+c->offset+4,(c->before&~0x371fu)|cfg);
        wr(camcc+c->offset,rd(camcc+c->offset)|1);
        if(!await_bits(camcc+c->offset,1,0,2000)) return false;
    }
    for(unsigned i=0;i<(path_sensor_mode?8u:6u);i++) {
        struct path_clock *c=&path_branches[i];
        c->before=rd(camcc+c->offset); c->changed=true;
        wr(camcc+c->offset,c->before|1);
        if(!await_bits(camcc+c->offset,0x80000001u,1,2000)) return false;
    }
    return true;
}
static void path_clocks_down(void) {
    for(unsigned i=sizeof(path_branches)/sizeof(path_branches[0]);i>0;i--) {
        struct path_clock *c=&path_branches[i-1];
        if(c->changed) { wr(camcc+c->offset,c->before); c->changed=false; }
    }
    for(unsigned i=sizeof(path_roots)/sizeof(path_roots[0]);i>0;i--) {
        struct path_clock *c=&path_roots[i-1];
        if(c->changed) {
            wr(camcc+c->offset+4,c->before);
            wr(camcc+c->offset,rd(camcc+c->offset)|1);
            (void)await_bits(camcc+c->offset,1,0,2000); c->changed=false;
        }
    }
    if(path_axi_saved) { wr(gcc+0xb020,path_axi_before); path_axi_saved=false; }
    path_plls_down();
    (void)sensor_down(&path_domain);
}
static void path_down(void) {
    paths_down(); smmu_down(); path_clocks_down();
}
static void test_capture_path(void) {
    say("camera-polaris: internal RAW10 path test pending\n");
    wait_ms(2000);
    bool ready=frames_alloc(320,240,400,0) && path_clocks_up();
    say("camera-polaris: path clocks ready=%d\n",ready);
    if(!ready) { path_down(); return; }
    csid=map_block("CSID lite170",CSID_PHYS,0x1000);
    ife=map_block("IFE lite170",IFE_PHYS,0x4000);
    smmu=map_block("apps SMMU",SMMU_PHYS,0x1000);
    if(!csid || !ife || !smmu) { path_down(); return; }
    say("camera-polaris: CSID version=%#x IFE version=%#x SMMU IDR1=%#x\n",rd(csid),rd(ife),rd(smmu+SMMU_IDR1));
    ready=smmu_up() && csid_reset() && csid_config(-1,4,0x3210,TPG_VC,320,240,false) &&
        ife_config(FRAME_ADDRESSES+CAM_HEADER_BYTES,96000,96000);
    say("camera-polaris: path configured=%d\n",ready);
    unsigned done=0;
    if(ready && tpg_start()) {
        for(unsigned ms=0;ms<2500 && !stopping;ms+=20) {
            wait_ms(20);
            if(rd(ife+BUS_IRQ_STATUS1)&1) { done=1; break; }
        }
        show_paths("TPG result");
    }
    path_down();
    for(vm_offset_t p=frames;p<frames+frames_bytes;p+=64) __asm__ volatile("dc civac, %0"::"r"(p));
    __asm__ volatile("dsb sy");
    struct cam_header *h=(struct cam_header *)frames;
    h->frames=done;
    const uint8_t *p=(const uint8_t *)(frames+CAM_HEADER_BYTES);
    unsigned changed=0; for(unsigned i=0;i<96000;i++) changed+=p[i]!=0;
    say("camera-polaris: RAW10 DMA completed=%u nonzero=%u first=%02x/%02x/%02x/%02x\n",done,changed,p[0],p[1],p[2],p[3]);
    for(vm_offset_t p=frames;p<frames+CAM_HEADER_BYTES;p+=64) __asm__ volatile("dc cvac, %0"::"r"(p));
    __asm__ volatile("dsb sy");
}
