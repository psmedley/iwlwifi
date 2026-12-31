/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * iwl_gen2.c - the 22000 family (Intel Wi-Fi 6 AX200): the "gen2" transport's firmware boot through the context-info structure
 * (version 1: Linux 5.4 pcie/ctxt-info.c, pcie/trans-gen2.c iwl_trans_pcie_gen2_start_fw). Stage 1 only: boot to ALIVE.
 *
 * The firmware sections are copied into DRAM (one contiguous block each), the context information holds their addresses, the
 * addresses of the receive rings and of the command queue (a ring of 32 TFH descriptors of 256 bytes), its address goes to CSR
 * 0x40 and CPU_INIT_RUN is set; the boot ROM loads the image and the firmware sends the ALIVE notification.
 */
#include "iwl.h"

#define CTX_SIZE    1792                        /* sizeof(struct iwl_context_info)                          */
#define CSR_CTXT_INFO_BA        0x040
#define UREG_CPU_INIT_RUN       0xA05C44UL
#define CQ_N        32                          /* command queue entries (IWL_CMD_QUEUE_SIZE)               */
#define TFH_SIZE    256

static DMA    g_ctx, g_cring;
static DMA    g_pscr, g_pinfo;                  /* AX210 gen3: prph_scratch (1660 B) and prph_info (4096 B) */
static DMA    g_iml;                            /* AX210 gen3: image loader (TLV 52), freed after ALIVE     */
static DMA    g_pnvm;                           /* AX210 gen3: PNVM payload (or fragmented ptr table)       */
static DMA    g_pnvm_seg[UCODE_SECT_MAX];
static USHORT g_pnvm_segs;
ULONG         g_pnvm_ver, g_pnvm_size;
USHORT        g_pnvm_fail;
static DMA    g_img[UCODE_SECT_MAX];            /* firmware sections in DRAM: freed after ALIVE             */
static USHORT g_img_n;
static DMA    g_pg[UCODE_SECT_MAX];             /* paging sections: until the device is stopped             */
static USHORT g_pg_n;
USHORT g_ctx_lm, g_ctx_um, g_ctx_pg, g_ctx_fail;
ULONG  g_ctx_bytes;

/* CTX_PURE_BEGIN */
/* the number of sections from start up to a separator (iwl_pcie_get_num_sections) */
static USHORT sec_count(ULONG FAR *devoff, USHORT nsec, USHORT start)
{
   USHORT n = 0;

   while (start < nsec && devoff[start] != 0xFFFFCCCCUL && devoff[start] != 0xAAAABBBBUL) {
      start++;
      n++;
   }
   return n;
}
/* CTX_PURE_END */

static void put64(UCHAR FAR *p, ULONG v)
{
   put32(p, v);
   put32(p + 4, 0UL);                           /* all DMA memory is below 4 GB                             */
}

static DMA g_dring, g_dbc;                      /* the data queue's descriptor ring (32/64 TFDs) and byte-count table */
USHORT g_dq_n = 32;                             /* the ring size: 32/64                                    */
USHORT g_aq_n;                                  /* TID 0 aggregation queue ring size (256 TFDs when pre-allocated, else g_dq_n) */
static USHORT g_dq_ok, g_dq_qid;
static DMA g_aring, g_abc;                      /* the aggregation queue's ring (256 TFDs = 64 KB) and byte-count table */
static USHORT g_aq_ok;

int iwl22_alloc(void)
{
   USHORT csz = (USHORT)(IWL_IS_AX210(g_cfg->family) ? sizeof(context_info_gen3_t) : CTX_SIZE);
   USHORT bc_sz = (USHORT)(IWL_IS_AX210(g_cfg->family) ? 2048U : 640U);
   USHORT bc_al = (USHORT)(IWL_IS_AX210(g_cfg->family) ? 128U : 64U);

   if (dma_get_al(csz, 4096, &g_ctx) || dma_get_al(CQ_N * TFH_SIZE, 256, &g_cring))
      return -1;
   if (IWL_IS_AX210(g_cfg->family)) {
      if (dma_get_al((USHORT)sizeof(prph_scratch_t), 4096, &g_pscr) ||
          dma_get_al(4096, 4096, &g_pinfo))
         return -1;
   }
   /* Pre-allocate 256-TFD (64 KB) TID 0 aggregation ring at task time (Linux IWL_DEFAULT_QUEUE_SIZE = 256,
    * OpenBSD IWX_TX_RING_COUNT = 256, cb_size = 5) so FW TX BA manager has a full-size ring. */
   if (g_cmdver[CV_SCD] && !g_aq_ok) {
      if (dma_big_alloc(256UL * TFH_SIZE, 4096, &g_aring) == 0) {
         if (dma_get_al(bc_sz, bc_al, &g_abc) == 0) {
            g_aq_n = 256;
            g_aq_ok = 1;
         } else
            dma_big_free(&g_aring);
      }
   }
   return 0;
}

static void set_ltr_boot(void)
{
   if (!g_cfg->integrated)
      iwl_wr(CSR_LTR_LONG_VAL_AD, 0x82FA82FAUL);  /* 250 us snoop + no-snoop (OpenBSD iwx_set_ltr)         */
   else if (g_cfg->family == IWL_FAM_22000) {     /* integrated AX201 CNVi: HPM LTR registers              */
      iwl_prph_wr(PRPH_HPM_MAC_LTR_CSR, 0x0000000FUL);
      iwl_prph_wr(PRPH_HPM_UMAC_LTR, 0x82FA82FAUL);
   }
}

void iwl22_free_pnvm(void)
{
   while (g_pnvm_segs)
      dma_big_free(&g_pnvm_seg[--g_pnvm_segs]);
   dma_big_free(&g_pnvm);
   g_pnvm_size = 0UL;
}

/* One firmware section into DRAM (a contiguous block of its own); 0 = ok */
static int sec_alloc(fwsect_t *s, DMA *d)
{
   ULONG  size = s->len ? s->len : 4UL, done = 0UL;
   USHORT n;

   if (dma_big_alloc(size, 4096, d) != 0)
      return -1;
   while (done < s->len) {
      n = (s->len - done > 32768UL) ? 32768U : (USHORT)(s->len - done);
      if (blob_read(&g_fwblob, s->off + done, d->va + done, n)) {
         dma_big_free(d);
         return -2;
      }
      done += n;
   }
   g_ctx_bytes += size;
   return 0;
}

void iwl22_free_images(void)                    /* after ALIVE: the device has taken its copy                */
{
   dma_big_free(&g_iml);
   while (g_img_n)
      dma_big_free(&g_img[--g_img_n]);
}

void iwl22_free_all(void)                       /* the device is stopped                                      */
{
   iwl22_free_images();
   iwl22_free_pnvm();
   while (g_pg_n)
      dma_big_free(&g_pg[--g_pg_n]);
}

/* AX210 (gen3): context_info_gen3 + prph_scratch + prph_info + IML (OpenBSD iwx_ctxt_info_gen3_init). */
static int iwl22_boot_gen3(fwimg_t *im, USHORT lm, USHORT um, USHORT pg)
{
   prph_scratch_t *ps;
   context_info_gen3_t *ci;
   ULONG fl, done = 0UL;
   USHORT i, k, n;
   DMA blk;

   if (!g_fw.iml_len) {
      g_ctx_fail = 2;
      return -1;
   }
   if (dma_big_alloc(g_fw.iml_len, 4096, &g_iml) != 0) {
      g_ctx_fail = 3;
      return -2;
   }
   while (done < g_fw.iml_len) {
      n = (g_fw.iml_len - done > 32768UL) ? 32768U : (USHORT)(g_fw.iml_len - done);
      if (blob_read(&g_fwblob, g_fw.iml_off + done, g_iml.va + done, n)) {
         g_ctx_fail = 4;
         iwl22_free_all();
         return -2;
      }
      done += n;
   }
   fmemset(DPTR(g_cring), 0, CQ_N * TFH_SIZE);
   fmemset(DPTR(g_pscr), 0, (USHORT)sizeof(prph_scratch_t));
   fmemset(DPTR(g_pinfo), 0, 4096);
   fmemset(DPTR(g_ctx), 0, (USHORT)sizeof(context_info_gen3_t));

   ps = (prph_scratch_t *)DPTR(g_pscr);
   ps->mac_id = (USHORT)iwl_rd(CSR_HW_REV);
   ps->version = 0;
   ps->size = (USHORT)(sizeof(prph_scratch_t) / 4);
   fl = (1UL << 16) | (1UL << 17) | 0x000C0000UL; /* RB_SIZE_4K | MTR_MODE | MTR_FORMAT_256B              */
   if (g_cfg->imr)
      fl |= (1UL << 1);                            /* IMR_DEBUG_EN                                         */
   ps->control_flags = fl;
   ps->free_rbd_lo = iwl9_fbd_phys();
   ps->free_rbd_hi = 0UL;

   for (i = 0; i < lm; i++) {
      if (sec_alloc(&im->sec[i], &blk)) { g_ctx_fail = (USHORT)(0x100 + i); iwl22_free_all(); return -2; }
      g_img[g_img_n++] = blk;
      ps->lmac_img[i * 2] = blk.phys;
      ps->lmac_img[i * 2 + 1] = 0UL;
   }
   for (i = 0; i < um; i++) {
      k = (USHORT)(lm + 1 + i);
      if (sec_alloc(&im->sec[k], &blk)) { g_ctx_fail = (USHORT)(0x200 + i); iwl22_free_all(); return -3; }
      g_img[g_img_n++] = blk;
      ps->umac_img[i * 2] = blk.phys;
      ps->umac_img[i * 2 + 1] = 0UL;
   }
   for (i = 0; i < pg; i++) {
      k = (USHORT)(lm + um + 2 + i);
      if (sec_alloc(&im->sec[k], &blk)) { g_ctx_fail = (USHORT)(0x300 + i); iwl22_free_all(); return -4; }
      g_pg[g_pg_n++] = blk;
      ps->virtual_img[i * 2] = blk.phys;
      ps->virtual_img[i * 2 + 1] = 0UL;
   }

   ci = (context_info_gen3_t *)DPTR(g_ctx);
   ci->prph_info_lo = g_pinfo.phys;
   ci->prph_scratch_lo = g_pscr.phys;
   ci->prph_scratch_size = (ULONG)sizeof(prph_scratch_t);
   ci->cr_head_lo = iwl_rbstat_phys();
   ci->tr_tail_lo = g_pinfo.phys + 2048UL;         /* dummy TR/CR tail arrays in second half of prph_info   */
   ci->cr_tail_lo = g_pinfo.phys + 3072UL;
   ci->mtr_base_lo = g_cring.phys;
   ci->mcr_base_lo = iwl9_ubd_phys();
   ci->mtr_size = 2;                               /* TFD_QUEUE_CB_SIZE(32) = log2(32) - 3                  */
   ci->mcr_size = 9;                               /* RX_QUEUE_CB_SIZE(512) = log2(512)                     */

   iwl_set_mask(CSR_INT_BIT_ALIVE | CSR_INT_BIT_FH_RX);
   iwl_wr(CSR_INT, 0xFFFFFFFFUL);
   iwl_wr(CSR_CTXT_INFO_ADDR, g_ctx.phys);
   iwl_wr(CSR_CTXT_INFO_ADDR + 4, 0UL);
   iwl_wr(CSR_IML_DATA_ADDR, g_iml.phys);
   iwl_wr(CSR_IML_DATA_ADDR + 4, 0UL);
   iwl_wr(CSR_IML_SIZE_ADDR, g_fw.iml_len);
   iwl_set(CSR_HW_IF_CONFIG_REG, CSR_AUTO_FUNC_BOOT_ENA);

   if (!iwl_nic_lock()) {
      g_ctx_fail = 5;
      iwl22_free_all();
      return -5;
   }
   set_ltr_boot();
   iwl_umac_prph_wr(UREG_CPU_INIT_RUN, 1UL);
   iwl_nic_unlock();
   return 0;
}

/* AX210 PNVM loader (OpenBSD iwx_load_pnvm / iwx_pnvm_parse / iwx_pnvm_handle_section):
 * match g_sku_id[0..2] + HW_TYPE (mac_type, rf_id), copy sections into DMA, update prph_scratch,
 * ring UREG_DOORBELL_TO_ISR6_PNVM, and wait for PNVM_INIT_COMPLETE (0x0C / 0xFE). */
static int pnvm_copy_blob(BLOB *src, ULONG off, UCHAR *dst, ULONG len)
{
   ULONG done = 0UL;

   while (done < len) {
      USHORT n = (len - done > 32768UL) ? 32768U : (USHORT)(len - done);

      if (blob_read(src, off + done, dst + done, n))
         return -1;
      done += n;
   }
   return 0;
}

static int pnvm_load_from_blob(BLOB *src, ULONG base, ULONG len)
{
   ULONG pos = 0UL, end = len;
   ULONG want_mac = (g_hw_rev & 0x0000FFF0UL) >> 4;
   ULONG want_rf  = (g_hw_rf_id & 0x00FFF000UL) >> 12;

   while (pos + 8UL <= end) {
      ULONG ttype = blob_rd32(src, base + pos);
      ULONG tlen  = blob_rd32(src, base + pos + 4UL);
      ULONG pad   = (tlen + 3UL) & ~3UL;

      pos += 8UL;
      if (tlen > end - pos || pad > end - pos)
         return -1;
      if (ttype == UCODE_TLV_PNVM_SKU && tlen >= 12UL) {
         ULONG s0 = blob_rd32(src, base + pos);
         ULONG s1 = blob_rd32(src, base + pos + 4UL);
         ULONG s2 = blob_rd32(src, base + pos + 8UL);

         pos += pad;
         if (s0 == g_sku_id[0] && s1 == g_sku_id[1] && s2 == g_sku_id[2]) {
            static ULONG seg_off[UCODE_SECT_MAX], seg_len[UCODE_SECT_MAX];   /* not on the stack (4 KB under MAC32); the bring-up is serialised */
            USHORT nseg = 0, hw_match = 0, i;
            ULONG sha1 = 0UL, tot = 0UL, p2 = pos;

            while (p2 + 8UL <= end) {
               ULONG st = blob_rd32(src, base + p2);
               ULONG sl = blob_rd32(src, base + p2 + 4UL);
               ULONG sp = (sl + 3UL) & ~3UL;

               p2 += 8UL;
               if (sl > end - p2)
                  break;
               if (st == UCODE_TLV_PNVM_SKU)
                  break;
               if (st == UCODE_TLV_PNVM_VERSION && sl >= 4UL) {
                  sha1 = blob_rd32(src, base + p2);
               } else if (st == UCODE_TLV_HW_TYPE && sl >= 4UL && !hw_match) {
                  ULONG hw = blob_rd32(src, base + p2);
                  ULONG mt = hw & 0xFFFFUL;
                  ULONG rf = (hw >> 16) & 0xFFFFUL;

                  if (mt == want_mac && rf == want_rf)
                     hw_match = 1;
               } else if (st == UCODE_TLV_SEC_RT && sl > 4UL) {
                  ULONG off_w = blob_rd32(src, base + p2);

                  if (off_w != 0xDDDDEEEEUL && nseg < UCODE_SECT_MAX) {
                     seg_off[nseg] = base + p2 + 4UL;
                     seg_len[nseg] = sl - 4UL;
                     tot += sl - 4UL;
                     nseg++;
                  }
               }
               if (sp > end - p2)
                  break;
               p2 += sp;
            }
            if (hw_match && tot > 0UL && nseg > 0) {
               prph_scratch_t *ps = (prph_scratch_t *)DPTR(g_pscr);

               iwl22_free_pnvm();
               if (FW_CAPA(CAPA_FRAGMENTED_PNVM_IMG)) {
                  if (dma_big_alloc(UCODE_SECT_MAX * 8UL, 4096, &g_pnvm) != 0)
                     return -2;
                  fmemset(g_pnvm.va, 0, UCODE_SECT_MAX * 8);
                  for (i = 0; i < nseg; i++) {
                     if (dma_big_alloc(seg_len[i], 4096, &g_pnvm_seg[i]) != 0 ||
                         pnvm_copy_blob(src, seg_off[i], g_pnvm_seg[i].va, seg_len[i])) {
                        g_pnvm_segs = (USHORT)(i + (g_pnvm_seg[i].va ? 1 : 0));
                        iwl22_free_pnvm();
                        return -3;
                     }
                     put64(g_pnvm.va + i * 8, g_pnvm_seg[i].phys);
                     g_pnvm_segs++;
                  }
               } else {
                  ULONG dst_off = 0UL;

                  if (dma_big_alloc(tot, 4096, &g_pnvm) != 0)
                     return -2;
                  for (i = 0; i < nseg; i++) {
                     if (pnvm_copy_blob(src, seg_off[i], g_pnvm.va + dst_off, seg_len[i])) {
                        iwl22_free_pnvm();
                        return -3;
                     }
                     dst_off += seg_len[i];
                  }
               }
               g_pnvm_size = tot;
               g_pnvm_ver = sha1;
               ps->pnvm_addr_lo = g_pnvm.phys;
               ps->pnvm_addr_hi = 0UL;
               ps->pnvm_size = tot;
               return 0;
            }
         }
      } else {
         pos += pad;
      }
   }
   return 1;                                       /* SKU not found in PNVM (non-fatal: let FW proceed)     */
}

int iwl22_load_pnvm(void)
{
   int rc = 1;

   g_pnvm_fail = 0;
   if (g_sku_id[0] == 0UL && g_sku_id[1] == 0UL && g_sku_id[2] == 0UL)
      return 0;
   if (g_fw.pnvm_len)
      rc = pnvm_load_from_blob(&g_fwblob, g_fw.pnvm_off, g_fw.pnvm_len);
   else if (g_pnvmblob.done && g_pnvmblob.len)
      rc = pnvm_load_from_blob(&g_pnvmblob, 0UL, g_pnvmblob.len);
   if (rc < 0) {
      g_pnvm_fail = (USHORT)(-rc);
      return rc;
   }
   if (rc > 0 && g_cfg->pnvm)
      g_pnvm_fail = 0x10;                          /* no matching SKU/HW_TYPE found; still ringing doorbell */
   g_pnvm_complete = 0;
   if (!iwl_nic_lock()) {
      g_pnvm_fail = 0x20;
      return -4;
   }
   iwl_umac_prph_wr(UREG_DOORBELL_TO_ISR6, UREG_DOORBELL_TO_ISR6_PNVM);
   rc = hw_wait(&g_pnvm_complete, 2000);
   iwl_nic_unlock();
   if (rc) {
      g_pnvm_fail = 0x30;
      return -5;
   }
   return 0;
}

/* iwl_pcie_ctxt_info_init: build the structure, tell the device, set the CPU running */
int iwl22_boot(USHORT type)
{
   fwimg_t *im = &g_fw.img[type];
   static ULONG offs[UCODE_SECT_MAX];
   UCHAR FAR *c;
   USHORT lm, um, pg, i, k;
   DMA    blk;

   iwl22_free_all();
   g_ctx_bytes = 0UL;
   g_ctx_fail = 0;
   for (i = 0; i < im->nsec; i++)
      offs[i] = im->sec[i].devoff;
   lm = sec_count((ULONG FAR *)offs, im->nsec, 0);
   um = sec_count((ULONG FAR *)offs, im->nsec, (USHORT)(lm + 1));
   pg = sec_count((ULONG FAR *)offs, im->nsec, (USHORT)(lm + um + 2));
   g_ctx_lm = lm;
   g_ctx_um = um;
   g_ctx_pg = pg;
   if (lm > 64 || um > 64 || pg > 64 || lm == 0) {
      g_ctx_fail = 1;
      return -1;
   }
   if (IWL_IS_AX210(g_cfg->family))
      return iwl22_boot_gen3(im, lm, um, pg);
   fmemset(DPTR(g_cring), 0, CQ_N * TFH_SIZE);
   c = DPTR(g_ctx);
   fmemset(c, 0, CTX_SIZE);
   put16(c + 0, (USHORT)iwl_rd(CSR_HW_REV));                /* version.mac_id                                      */
   put16(c + 2, 0);
   put16(c + 4, CTX_SIZE / 4);                             /* size in dwords                                       */
   /* control: TFD format long (bit 8), receive ring size log2(512) = 9 at bit 4, buffer size 4 KB (4) at bit 9 */
   put32(c + 8, 0x00000100UL | (9UL << 4) | (4UL << 9));
   put64(c + 24, iwl9_fbd_phys());                          /* rbd_cfg: free, used, status                          */
   put64(c + 32, iwl9_ubd_phys());
   put64(c + 40, iwl_rbstat_phys());
   put64(c + 48, g_cring.phys);                             /* hcmd_cfg: the command queue                          */
   c[56] = 2;                                              /* TFD_QUEUE_CB_SIZE(32) = log2(32) - 3                  */
   for (i = 0; i < lm; i++) {
      if (sec_alloc(&im->sec[i], &blk)) { g_ctx_fail = (USHORT)(0x100 + i); iwl22_free_all(); return -2; }
      g_img[g_img_n++] = blk;
      put64(c + 704 + i * 8, blk.phys);                     /* dram.lmac_img[i]                                     */
   }
   for (i = 0; i < um; i++) {
      k = (USHORT)(lm + 1 + i);
      if (sec_alloc(&im->sec[k], &blk)) { g_ctx_fail = (USHORT)(0x200 + i); iwl22_free_all(); return -3; }
      g_img[g_img_n++] = blk;
      put64(c + 192 + i * 8, blk.phys);                     /* dram.umac_img[i]                                     */
   }
   for (i = 0; i < pg; i++) {
      k = (USHORT)(lm + um + 2 + i);
      if (sec_alloc(&im->sec[k], &blk)) { g_ctx_fail = (USHORT)(0x300 + i); iwl22_free_all(); return -4; }
      g_pg[g_pg_n++] = blk;
      put64(c + 1216 + i * 8, blk.phys);                    /* dram.virtual_img[i]                                  */
   }
   iwl_set_mask(CSR_INT_BIT_ALIVE | CSR_INT_BIT_FH_RX);     /* only the ALIVE interrupt and receive                 */
   iwl_wr(CSR_INT, 0xFFFFFFFFUL);
   iwl_wr(CSR_CTXT_INFO_BA, g_ctx.phys);
   iwl_wr(CSR_CTXT_INFO_BA + 4, 0UL);
   if (iwl_nic_lock()) {
      set_ltr_boot();
      iwl_prph_wr(UREG_CPU_INIT_RUN, 1UL);                  /* the ROM now loads the images and starts the firmware */
      iwl_nic_unlock();
   } else
      iwl_prph_wr(UREG_CPU_INIT_RUN, 1UL);
   return 0;
}

/* Command queue entry idx: a TFH descriptor of 256 bytes (num_tbs at 0, then up to 25 transfer buffers of 10 bytes: length at +0, 64-bit
 * address at +2). The first buffer holds the first 20 bytes of the command (the header), the second the rest (Linux
 * iwl_pcie_gen2_enqueue_hcmd). */
void iwl22_post(USHORT idx, ULONG phys, USHORT len)
{
   UCHAR FAR *t = DPTR(g_cring) + (idx & (CQ_N - 1)) * TFH_SIZE;
   USHORT l0 = len < 20 ? len : 20;

   fmemset(t, 0, TFH_SIZE);
   put16(t + 2, l0);
   put64(t + 4, phys);
   if (len > l0) {
      put16(t + 12, (USHORT)(len - l0));
      put64(t + 14, phys + (ULONG)l0);
      put16(t, 2);
   } else
      put16(t, 1);
}

/* A transmit queue, created by the firmware on request (Linux iwl_trans_pcie_dyn_txq_alloc, SCD_QUEUE_CFG in the data-path group): the host
 * supplies a ring of TFH descriptors and a byte-count table; the answer is the queue number and its first write pointer. */
USHORT g_q22_last, g_q22_wptr, g_q22_fail;
ULONG  g_q22_ring, g_q22_bc;

int iwl22_txq_alloc(UCHAR sta_id, UCHAR tid, USHORT size, USHORT FAR *qid)
{
   static UCHAR cfg[36];
   int    rc;
   ULONG  cb;

   USHORT bc_sz = (USHORT)(IWL_IS_AX210(g_cfg->family) ? 2048U : 640U);
   USHORT bc_al = (USHORT)(IWL_IS_AX210(g_cfg->family) ? 128U : 64U);

   if (!g_dq_ok) {
      while (dma_get_al((USHORT)(size * TFH_SIZE), 256, &g_dring)) {      /* the ring: 128, else 64, else 32 entries */
         if (size <= 32) {
            g_q22_fail = 1;
            return -1;
         }
         size = (USHORT)(size >> 1);
      }
      if (dma_get_al(bc_sz, bc_al, &g_dbc)) {
         g_q22_fail = 1;
         return -1;
      }
      g_dq_n = size;
      if (g_txs > g_dq_n)
         g_txs = g_dq_n;
      g_dq_ok = 1;
   }
   size = g_dq_n;
   fmemset(DPTR(g_dring), 0, (USHORT)(size * TFH_SIZE));     /* physical memory is not cleared */
   fmemset(DPTR(g_dbc), 0, bc_sz);
   g_q22_ring = g_dring.phys;
   g_q22_bc = g_dbc.phys;
   fmemset((UCHAR FAR *)cfg, 0, sizeof(cfg));
   cb = (ULONG)(size == 16 ? 1 : (size == 32 ? 2 : (size == 64 ? 3 : (size == 128 ? 4 : 5))));   /* log2(size) - 3 */
   if (g_cmdver[CV_SCD]) {                                  /* firmware 77: SCD_QUEUE_CONFIG_CMD v3 (DATA_PATH_GROUP 0x17), operation ADD */
      put32((UCHAR FAR *)cfg + 4, 1UL << sta_id);           /* sta_mask                                               */
      cfg[8] = 15;                                           /* TID 15: the management queue iwx puts all frames on    */
      put32((UCHAR FAR *)cfg + 16, cb);
      put64((UCHAR FAR *)cfg + 20, g_q22_bc);
      put64((UCHAR FAR *)cfg + 28, g_q22_ring);
      rc = iwl_cmd(WIDE_ID(DATA_PATH_GROUP, 0x17), (UCHAR FAR *)cfg, 36, (UCHAR FAR *)0, 0, CMDF_WANT_RESP);
   } else {
      cfg[0] = sta_id;
      cfg[1] = tid;
      put16((UCHAR FAR *)cfg + 2, 1);                       /* flags: TX_QUEUE_CFG_ENABLE_QUEUE                       */
      put32((UCHAR FAR *)cfg + 4, cb);
      put64((UCHAR FAR *)cfg + 8, g_q22_bc);                /* byte_cnt_addr                                          */
      put64((UCHAR FAR *)cfg + 16, g_q22_ring);             /* tfdq_addr                                              */
      rc = iwl_cmd(0x1D, (UCHAR FAR *)cfg, 24, (UCHAR FAR *)0, 0, CMDF_WANT_RESP);
   }
   if (rc || g_resp_len < 8) {
      g_q22_fail = 3;
      return -3;
   }
   g_q22_last = get16(g_resp);                              /* queue_number                                           */
   g_q22_wptr = get16(g_resp + 4);                          /* write_pointer                                          */
   g_dq_qid = g_q22_last;
   *qid = g_q22_last;
   return 0;
}

/* The aggregation queue of TID 0 (iwx_sta_tx_agg_start: the firmware runs the block-ack session, the host only adds a queue for the TID):
 * SCD_QUEUE_CONFIG v3 ADD, asynchronous (the answer, with the queue number, arrives through the receive path). 0 = sent. */
int iwl22_aggq_cfg(void)
{
   static UCHAR cfg[36];
   USHORT size, i;
   ULONG  cb;
   USHORT bc_sz = (USHORT)(IWL_IS_AX210(g_cfg->family) ? 2048U : 640U);
   USHORT bc_al = (USHORT)(IWL_IS_AX210(g_cfg->family) ? 128U : 64U);

   if (!g_cmdver[CV_SCD])
      return -1;
   if (!g_aq_ok) {
      size = g_dq_n;
      if (dma_get_al((USHORT)(size * TFH_SIZE), 256, &g_aring) || dma_get_al(bc_sz, bc_al, &g_abc))
         return -1;
      g_aq_n = size;
      g_aq_ok = 1;
   }
   size = g_aq_n;
   for (i = 0; i < size; i++)                   /* avoid 16-bit USHORT overflow when size == 256 (65536 bytes) */
      fmemset(DPTR(g_aring) + (ULONG)i * TFH_SIZE, 0, TFH_SIZE);
   fmemset(DPTR(g_abc), 0, bc_sz);
   fmemset((UCHAR FAR *)cfg, 0, sizeof(cfg));
   cb = (ULONG)(size == 256 ? 5 : (size == 128 ? 4 : (size == 64 ? 3 : 2)));   /* log2(size) - 3 */
   put32((UCHAR FAR *)cfg + 4, 1UL << STATION_ID);          /* sta_mask                                               */
   cfg[8] = 0;                                               /* TID 0                                                  */
   put32((UCHAR FAR *)cfg + 16, cb);
   put64((UCHAR FAR *)cfg + 20, g_abc.phys);
   put64((UCHAR FAR *)cfg + 28, g_aring.phys);
   return iwl_cmd_async(WIDE_ID(DATA_PATH_GROUP, 0x17), (UCHAR FAR *)cfg, 36);
}

/* Remove the data queue again (SCD_QUEUE_CFG with the enable flag clear), when the station goes away. */
void iwl22_txq_free(UCHAR sta_id, UCHAR tid)
{
   static UCHAR cfg[24];

   fmemset((UCHAR FAR *)cfg, 0, sizeof(cfg));
   cfg[0] = sta_id;
   cfg[1] = tid;
   iwl_cmd(0x1D, (UCHAR FAR *)cfg, 24, (UCHAR FAR *)0, 0, CMDF_WANT_RESP);
}

/* A data frame in the data queue's ring: three transfer buffers (the first 20 bytes of the command, the rest of the command
 * and the 802.11 header, the payload at ph + 256), and its entry in the byte-count table (frame length in dwords, indexed
 * by ring slot idx & (qn - 1), matching Linux iwl_pcie_gen2_update_byte_tbl + iwl_txq_get_cmd_index). */
void iwl22_data_tfd(USHORT agg, USHORT idx, USHORT wp, ULONG ph, USHORT cmdlen, USHORT paylen, USHORT totlen)
{
   USHORT qn = (USHORT)((agg && g_aq_n) ? g_aq_n : DQ_N);
   USHORT ridx = (USHORT)(idx & (qn - 1));
   UCHAR FAR *t = DPTR(agg ? g_aring : g_dring) + (ULONG)ridx * TFH_SIZE;
   UCHAR FAR *bc = DPTR(agg ? g_abc : g_dbc);
   USHORT dw = (USHORT)(((totlen + 3) >> 2) & 0x0FFFU);

   (void)wp;
   fmemset(t, 0, TFH_SIZE);
   put16(t + 2, 20);
   put64(t + 4, ph);
   put16(t + 12, (USHORT)(cmdlen - 20));
   put64(t + 14, ph + 20UL);
   if (paylen) {
      put16(t + 22, paylen);
      put64(t + 24, ph + 256UL);
      put16(t, 3);
   } else
      put16(t, 2);
   if (IWL_IS_AX210(g_cfg->family)) {
      /* AX210 gen3: byte count in BYTES (bits 13:0) + fetch chunks (0 for <= 3 TBs) at index ridx */
      put16(bc + (ULONG)ridx * 2, (USHORT)(totlen & 0x3FFFU));
   } else {
      put16(bc + (ULONG)ridx * 2, dw);
      if (qn == TFD_QUEUE_SIZE_MAX && ridx < TFD_QUEUE_SIZE_BC_DUP)
         put16(bc + (ULONG)(ridx + TFD_QUEUE_SIZE_MAX) * 2, dw);
   }
}

void iwl22_status(void (*ps)(const char *), void (*ph)(ULONG v, USHORT digits), void (*nl)(void))
{
   ps("CTXINFO lmac="); ph(g_ctx_lm, 2); ps(" umac="); ph(g_ctx_um, 2); ps(" paging="); ph(g_ctx_pg, 2);
   ps(" dram="); ph(g_ctx_bytes, 8); ps(" fail="); ph(g_ctx_fail, 4); nl();
   if (IWL_IS_AX210(g_cfg->family)) {
      ps("AX210 rfid="); ph(g_hw_rf_id, 8); ps(" sku="); ph(g_sku_id[0], 8); ps(","); ph(g_sku_id[1], 8);
      ps(","); ph(g_sku_id[2], 8); ps(" pnvm="); ph(g_pnvm_ver, 8); ps(" sz="); ph(g_pnvm_size, 6);
      ps(" fail="); ph(g_pnvm_fail, 2); ps(" iml="); ph(g_fw.iml_len, 4); nl();
   }
   ps("TXQ22 last="); ph(g_q22_last, 2); ps(" wptr="); ph(g_q22_wptr, 4); ps(" ring="); ph(g_q22_ring, 8); ps(" entries="); ph(g_dq_n, 3); ps(" aq="); ph(g_aq_n, 3); ps(" fail="); ph(g_q22_fail, 2); nl();
}
