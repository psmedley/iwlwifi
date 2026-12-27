/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * mem.c - DMA memory, and firmware blob storage (MAC32 build).
 *
 * DMA memory comes from the stack's driver-shell service svc->dma_alloc (resident, physically contiguous, under
 * 4 GB, with its physical address): the rings and receive buffers of the cards, in 64 KB chunks carved by
 * dma_get / dma_get_al, and the large blocks of dma_big_alloc. Firmware blobs are plain resident flat memory
 * (KernVMAlloc), 64 KB blocks, not DMA.
 */
#include "drv.h"
#include "mac32.h"

extern struct mac32 MAC32_CALL mac32_card;
#define SVC (mac32_card.svc)

#define NCHUNK      24                          /* 24 x 64 KB = 1.5 MB of contiguous DMA chunks */
#define CHUNK_SZ    0x10000UL
#define CHUNK_TOP   0xFFF0U

static UCHAR *g_cva[NCHUNK];
static ULONG  g_cphys[NCHUNK];
static USHORT g_cused[NCHUNK];
static USHORT g_nchunk;

BLOB g_fwblob;
BLOB g_pnvmblob;

/* Resident flat memory for a firmware blob block (not DMA). */
static int vmalloc_flat(ULONG size, ULONG extra_flags, void **out_va, ULONG *out_phys)
{
   void *va = NULL;
   short sel = 0;
   ULONG flags = KEE_VMA_FIXED | extra_flags | KEE_VMA_USEHIGHMEM;
   APIRET rc;

   (void)out_phys;
   rc = KernVMAlloc(size, flags, &va, (void **)-1, &sel);
   if (rc == 87 && (flags & KEE_VMA_USEHIGHMEM)) {
      flags &= ~KEE_VMA_USEHIGHMEM;
      rc = KernVMAlloc(size, flags, &va, (void **)-1, &sel);
   }
   if (rc != 0 || !va)
      return -1;
   *out_va = va;
   return 0;
}

USHORT dma_want(void)
{
   return NCHUNK;
}

/* Give the chunks back (mac32_init failed: unregister does not free dma_alloc memory). */
void mem_free_all(void)
{
   USHORT i;

   for (i = 0; i < g_nchunk; i++) {
      SVC->dma_free(&mac32_card, g_cva[i], CHUNK_SZ);
      g_cva[i] = NULL;
   }
   g_nchunk = 0;
}

/* INIT: reserve contiguous DMA chunks. */
int mem_init(void)
{
   USHORT i;

   for (i = 0; i < NCHUNK; i++) {
      uint32_t ph = 0;
      void    *va = SVC->dma_alloc(&mac32_card, CHUNK_SZ, 0, &ph);

      if (!va)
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
      d->size = 0;                              /* a carve of a chunk: never freed */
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

/* Allocate a larger physically contiguous DMA block (page aligned, resident). */
int dma_big_alloc(ULONG size, USHORT align, DMA *d)
{
   ULONG    alloc_sz;
   uint32_t ph = 0;
   void    *va;

   (void)align;                                 /* svc->dma_alloc memory is page aligned */
   alloc_sz = (size + 4095UL) & ~4095UL;
   if (!alloc_sz)
      alloc_sz = 4096UL;
   va = SVC->dma_alloc(&mac32_card, alloc_sz, 0, &ph);
   if (!va) {
      d->va = NULL;
      d->phys = 0;
      d->size = 0;
      return -1;
   }
   {
      ULONG *z = (ULONG *)va, n = alloc_sz >> 2;

      while (n--)                               /* svc->dma_alloc does not promise zeroed memory */
         *z++ = 0;
   }
   d->va   = (UCHAR *)va;
   d->phys = ph;
   d->size = alloc_sz;
   return 0;
}

void dma_big_free(DMA *d)
{
   if (d && d->va) {
      SVC->dma_free(&mac32_card, d->va, d->size);
      d->va = NULL;
      d->phys = 0;
      d->size = 0;
   }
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
