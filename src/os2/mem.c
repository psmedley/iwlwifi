/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * mem.c - Flat 32-bit DMA memory, physical MMIO mapping, and firmware blob storage (OS/2 KEE).
 *
 * Uses KernVMAlloc + KernLinToPageList so DMA rings, RX buffers, BAR0 and firmware blobs all
 * live in flat 32-bit kernel address space with zero per-packet GDT selector remapping.
 * Only 5 GDT selectors are allocated at INIT: 4 for 16-bit NDIS ReceiveChain buffers and
 * 1 interrupt-safe scratch selector (g_scr_tx_sel) for NDIS TransmitChain physical blocks.
 */
#include "drv.h"

#define NCHUNK      24                          /* 24 x 64 KB = 1.5 MB of contiguous DMA chunks */
#define CHUNK_SZ    0x10000UL
#define CHUNK_TOP   0xFFF0U

static UCHAR *g_cva[NCHUNK];
static ULONG  g_cphys[NCHUNK];
static USHORT g_cused[NCHUNK];
static USHORT g_nchunk;

USHORT g_ndis_rx_sel[4];
USHORT g_scr_tx_sel;

BLOB g_fwblob;
BLOB g_pnvmblob;

/* Allocate fixed (optionally physically contiguous) 32-bit flat memory with EARLYMEMINIT fallback */
static int vmalloc_flat(ULONG size, ULONG extra_flags, void **out_va, ULONG *out_phys)
{
   void *va = NULL;
   short sel = 0;
   ULONG flags = KEE_VMA_FIXED | extra_flags | KEE_VMA_USEHIGHMEM;
   APIRET rc;

   rc = KernVMAlloc(size, flags, &va, (void **)-1, &sel);
   if (rc == 87 && (flags & KEE_VMA_USEHIGHMEM)) {
      flags &= ~KEE_VMA_USEHIGHMEM;
      rc = KernVMAlloc(size, flags, &va, (void **)-1, &sel);
   }
   if (rc != 0 || !va)
      return -1;
   if (out_phys) {
      KEEVMPageList pl;
      ULONG nrpages = 0;

      if (KernLinToPageList(va, 4096UL, &pl, &nrpages) != 0) {
         KernVMFree(va);
         return -2;
      }
      *out_phys = pl.addr;
   }
   *out_va = va;
   return 0;
}

/* INIT: reserve the 5 GDT selectors for NDIS 16-bit interop and allocate contiguous DMA chunks. */
int mem_init(void)
{
   USHORT i;

   if (!g_init16 || rt_dh_alloc_gdt16(5))
      return -1;
   for (i = 0; i < 4; i++)
      g_ndis_rx_sel[i] = g_init16->gdt_sels[i];
   g_scr_tx_sel = g_init16->gdt_sels[4];

   for (i = 0; i < NCHUNK; i++) {
      void *va = NULL;
      ULONG ph = 0;

      if (vmalloc_flat(CHUNK_SZ, KEE_VMA_CONTIG, &va, &ph))
         break;
      g_cva[i]   = (UCHAR *)va;
      g_cphys[i] = ph;
      g_cused[i] = 0;
   }
   g_nchunk = i;
   return g_nchunk ? 0 : -2;
}

/* Carve a buffer whose PHYSICAL address is aligned to align (power of 2, <= 4096). */
int dma_get_al(USHORT size, USHORT align, DMA *d)
{
   USHORT c, pad, m;

   if (align < 8)
      align = 8;
   m = (USHORT)(align - 1);
   size = (USHORT)((size + 7) & ~7);
   for (c = 0; c < g_nchunk; c++) {
      ULONG ph = g_cphys[c] + g_cused[c];

      pad = (USHORT)((align - ((USHORT)ph & m)) & m);
      if ((ULONG)g_cused[c] + pad + size > CHUNK_TOP)
         continue;
      g_cused[c] = (USHORT)(g_cused[c] + pad);
      d->va   = g_cva[c] + g_cused[c];
      d->phys = g_cphys[c] + g_cused[c];
      g_cused[c] = (USHORT)(g_cused[c] + size);
      rt_setmem(d->va, 0, size);
      return 0;
   }
   return -1;
}

int dma_get(USHORT size, DMA *d)
{
   return dma_get_al(size, 8, d);
}

USHORT dma_free_bytes(void)
{
   USHORT c, best = 0;

   for (c = 0; c < g_nchunk; c++)
      if ((USHORT)(CHUNK_TOP - g_cused[c]) > best)
         best = (USHORT)(CHUNK_TOP - g_cused[c]);
   return best;
}

USHORT dma_nchunks(void) { return g_nchunk; }
USHORT dma_chunk_free(USHORT c) { return (USHORT)(CHUNK_TOP - g_cused[c]); }

/* Allocate a larger physically contiguous, page-aligned DMA block with permanent flat va. */
int dma_big_alloc(ULONG size, USHORT align, DMA *d)
{
   ULONG alloc_sz;
   void *va = NULL;
   ULONG ph = 0;

   (void)align;                                 /* KernVMAlloc is always 4096-byte page aligned */
   alloc_sz = (size + 4095UL) & ~4095UL;
   if (!alloc_sz)
      alloc_sz = 4096UL;
   if (vmalloc_flat(alloc_sz, KEE_VMA_CONTIG, &va, &ph)) {
      d->va = NULL;
      d->phys = 0;
      return -1;
   }
   d->va   = (UCHAR *)va;
   d->phys = ph;
   return 0;
}

void dma_big_free(DMA *d)
{
   if (d && d->va) {
      KernVMFree(d->va);
      d->va = NULL;
      d->phys = 0;
   }
}

/* Task-time physical-to-linear mapping (same algorithm as uniaud32 __ioremap / iounmap). */
void *phys_ioremap(ULONG phys, ULONG size)
{
   ULONG off  = phys & 0xFFFUL;
   ULONG base = phys & ~0xFFFUL;
   ULONG len  = (size + off + 0xFFFUL) & ~0xFFFUL;
   void *va   = NULL;
   short sel  = 0;

   if (!len)
      len = 4096UL;
   if (KernVMAlloc(len, KEE_VMA_PHYS, &va, (void **)&base, &sel) != 0 || !va)
      return NULL;
   return (void *)((UCHAR *)va + off);
}

void phys_iounmap(void *va)
{
   if (va)
      KernVMFree((void *)(((ULONG)va) & ~0xFFFUL));
}

/* ---- firmware blobs (flat 64 KB blocks, zero scratch selectors) --------------------- */
void blob_reset(BLOB *b)
{
   b->len  = 0;
   b->done = 0;
}

int blob_write_flat(BLOB *b, const UCHAR *src, USHORT n)
{
   ULONG pos_off = 0;

   if (!n)
      return 0;
   while (n) {
      ULONG  bi   = b->len >> 16;
      USHORT boff = (USHORT)(b->len & 0xFFFFUL);
      ULONG  room;
      USHORT k;

      if (bi >= BLOB_MAXBLK)
         return -1;
      if (bi >= b->nblk) {
         void *va = NULL;

         if (vmalloc_flat(CHUNK_SZ, 0UL, &va, NULL))
            return -2;
         b->blk[b->nblk++] = (UCHAR *)va;
      }
      room = CHUNK_SZ - boff;
      k = (room < (ULONG)n) ? (USHORT)room : n;
      rt_movmem(b->blk[bi] + boff, src + pos_off, k);
      b->len  += k;
      pos_off += k;
      n = (USHORT)(n - k);
   }
   return 0;
}

int blob_write(BLOB *b, ULONG src_phys, USHORT n)
{
   UCHAR *src_va;
   int rc;

   if (!n)
      return 0;
   src_va = (UCHAR *)phys_ioremap(src_phys, (ULONG)n);
   if (!src_va)
      return -3;
   rc = blob_write_flat(b, src_va, n);
   phys_iounmap(src_va);
   return rc;
}

int blob_read(BLOB *b, ULONG off, UCHAR *dst, USHORT n)
{
   if (off + n > b->len || off + n < off)
      return -1;
   while (n) {
      ULONG  bi   = off >> 16;
      USHORT boff = (USHORT)(off & 0xFFFFUL);
      ULONG  room = CHUNK_SZ - boff;
      USHORT k    = (room < (ULONG)n) ? (USHORT)room : n;

      rt_movmem(dst, b->blk[bi] + boff, k);
      dst += k;
      off += k;
      n = (USHORT)(n - k);
   }
   return 0;
}

ULONG blob_rd32(BLOB *b, ULONG off)
{
   U32 v;

   v.l = 0;
   blob_read(b, off, v.b, 4);
   return v.l;
}
