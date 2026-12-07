/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * strat.c - 32-bit strategy routine, Ring-0 INIT, KernVMLock segment locking, and clock.
 *
 * Boot flow (mixed 16/32-bit LX PHYSDEVICE):
 *   1. IWLHLP$ CMD_INIT (Ring 3, startup16.asm) saves DevHelpInit.
 *   2. WRND32$ CMD_INIT (Ring 3, startup16.asm) opens IWLHLP$ -> Ring 0 -> rt_init32().
 *      rt_init32() locks CODE32/DGROUP with KernVMLock, parses switches, runs mem_init()
 *      and pci_find().
 *   3. Back in Ring 3, startup16.asm registers with \DEV\PROTMAN$, reads \IBMCOM\PROTOCOL.INI
 *      in 256-byte chunks fed via IWLHLP$ IOCtl -> ndis_pi_feed(), then closes IWLHLP$ ->
 *      rt_init32_done() builds the /V boot banner in g_init16->msg_buf.
 *   4. Back in Ring 3, startup16.asm prints msg_buf via DosWrite(1, ...) and finishes INIT.
 */
#include "drv.h"
#include "ndis.h"

/* Compile-time guard: INIT16_SHARED in os2dd.h MUST stay byte-for-byte identical to startup16.asm */
typedef char chk_init16_shared[(sizeof(INIT16_SHARED) == 5914) ? 1 : -1];

INIT16_SHARED *g_init16;
USHORT         g_data16_sel;
ULONG          g_cs32_start, g_cs32_len;
ULONG          g_ds32_start, g_ds32_len;

USHORT g_opt_f = 3;                             /* default /F3: boot-time firmware + CMD_INITCOMPLETE bring-up */
USHORT g_boot_fw_open_rc, g_boot_fw_err;
USHORT g_boot_pnvm_open_rc, g_boot_pnvm_err;
USHORT g_boot_up_rc;
USHORT g_boot_defer_irq, g_irq_deferred;
UCHAR  g_boot_mac_set;

static USHORT g_opt_v, g_opt_q, g_opt_w, g_opt_bad, g_opt_b, g_opt_stop;
static KEEVMLock g_lock_code32, g_lock_data32;

void dd_step(USHORT n)
{
   USHORT i;

   tcom_always('['); tcom_always('S'); tcom_always((char)('0' + n / 10)); tcom_always((char)('0' + n % 10));
   tcom_always(']');
   if (!g_opt_b)
      return;
   if (n >= 10) {
      dd_speaker(1);
      for (i = 0; i < 6; i++)
         dd_iodelay(60000);
      dd_speaker(0);
      dd_iodelay(60000);
      n = (USHORT)(n - 10);
   }
   for (i = 0; i < n; i++) {
      dd_speaker(1);
      dd_iodelay(50000);
      dd_speaker(0);
      dd_iodelay(50000);
   }
   for (i = 0; i < 6; i++)
      dd_iodelay(60000);
}

#define STOP_HERE(n)  (g_opt_stop == (n))

static void say(const char *s)
{
   const char *p;

   if (g_opt_q || !s)
      return;
   for (p = s; *p; p++) {
      tcom_always(*p);
      if (g_init16 && g_init16->msg_len < INIT16_MBUF_SZ - 3)
         g_init16->msg_buf[g_init16->msg_len++] = *p;
   }
   tcom_always(13); tcom_always(10);
   if (g_init16 && g_init16->msg_len < INIT16_MBUF_SZ - 2) {
      g_init16->msg_buf[g_init16->msg_len++] = '\r';
      g_init16->msg_buf[g_init16->msg_len++] = '\n';
   }
}

/* ---- Lock 32-bit CODE32 and DGROUP permanently into physical RAM -------------------- */
static int lock_segments32(void)
{
   ULONG b, e, sz;

   b = ((ULONG)_OffBeginDS32) & ~0xFFFUL;
   e = ((ULONG)_OffFinalDS32 + 0xFFFUL) & ~0xFFFUL;
   sz = (e > b) ? (e - b) : 4096UL;
   g_ds32_start = b;
   g_ds32_len   = sz;
   if (KernVMLock(KEE_VML_LONGLOCK, (void *)b, sz, &g_lock_data32, (KEEVMPageList *)-1, NULL))
      return -1;

   b = ((ULONG)_OffBeginCS32) & ~0xFFFUL;
   e = ((ULONG)_OffFinalCS32 + 0xFFFUL) & ~0xFFFUL;
   sz = (e > b) ? (e - b) : 4096UL;
   g_cs32_start = b;
   g_cs32_len   = sz;
   if (KernVMLock(KEE_VML_LONGLOCK, (void *)b, sz, &g_lock_code32, (KEEVMPageList *)-1, NULL))
      return -2;

   return 0;
}

/* ---- clock -------------------------------------------------------------------------- */
ULONG dd_ms(void)
{
   volatile ULONG *sis = (volatile ULONG *)_KernSISData;
   return sis[1];                               /* SIS_MsCount at byte offset +4 in GINFOSEG */
}

#define EVT_SLEEP 0x51434101UL

void dd_msleep(USHORT ms)
{
   KernBlock(EVT_SLEEP, (ULONG)ms, KEE_BLOCK_NOSIGNALS, NULL, NULL);
}

/* ---- switches ----------------------------------------------------------------------- */
static void parse_args(const char *p)
{
   char c;

   if (!p)
      return;
   while (*p) {
      if (*p == '/') {
         c = (char)(p[1] & 0xDF);
         if (c == 'V')      g_opt_v = 1;
         else if (c == 'Q') g_opt_q = 1;
         else if (c == 'W') g_opt_w = 1;
         else if (c == 'B') g_opt_b = 1;
         else if (c == 'S' && p[2] >= '1' && p[2] <= '9') g_opt_stop = (USHORT)(p[2] - '0');
         else if (c == 'A' && (p[2] & 0xDF) == 'A') ;
         else if (c == 'F') {
            if (p[2] >= '0' && p[2] <= '3')
               g_opt_f = (USHORT)(p[2] - '0');
            else if (!p[2] || p[2] == ' ' || p[2] == '\t' || p[2] == '/' || p[2] == '\r' || p[2] == '\n')
               g_opt_f = 3;
            else
               g_opt_bad = 1;
         } else if (c == 'N' && (p[2] & 0xDF) == 'O' && (p[3] & 0xDF) == 'F' && (p[4] & 0xDF) == 'W') {
            g_opt_f = 0;
         } else
            g_opt_bad = 1;
      }
      p++;
   }
}

static void fill_fw_path(char *dst, char *dst_c, const char *fname)
{
   static const char dir[] = "\\IBMCOM\\MACS\\IWLWIFI\\";
   USHORT i = 0, j = 0;

   dst[0] = 0;
   dst_c[0] = 0;
   if (!fname || !fname[0])
      return;
   while (dir[j] && i < INIT16_PATH_SZ - 1)
      dst[i++] = dir[j++];
   j = 0;
   while (fname[j] && i < INIT16_PATH_SZ - 1)
      dst[i++] = fname[j++];
   dst[i] = 0;

   i = 0;
   dst_c[i++] = 'C';
   dst_c[i++] = ':';
   j = 0;
   while (dst[j] && i < INIT16_PATH_SZ - 1)
      dst_c[i++] = dst[j++];
   dst_c[i] = 0;
}

/* ---- Ring-0 firmware chunk feed (called from IWLHLP$ CMD_GENIOCTL func 2 -> FW_FEED32_) */
void __cdecl boot_fw_feed(void)
{
   BLOB *b;
   USHORT len;
   int rc;

   if (!g_init16)
      return;
   b = (g_init16->fw_kind == 2) ? &g_pnvmblob : &g_fwblob;
   len = g_init16->fw_len;
   if (len == 0xFFFFU) {
      blob_reset(b);
      g_init16->fw_rc = 0;
      return;
   }
   if (len == 0) {
      if (b->len > 0) {
         b->done = 1;
         g_init16->fw_rc = 0;
      } else {
         g_init16->fw_rc = 2;
      }
      return;
   }
   if (len > INIT16_FBUF_SZ) {
      g_init16->fw_rc = 3;
      return;
   }
   rc = blob_write_flat(b, g_init16->fw_buf, len);
   g_init16->fw_rc = rc ? (USHORT)(-rc) : 0;
}

void boot_attach_irq(void)
{
   if (!g_irq_deferred || !g_hw_ready)
      return;
   g_irq_deferred = 0;
   hw_attach_irq_deferred();
}

/* ---- Ring-0 INIT phase 1 (called from startup16.asm -> rt32.asm:INIT32_) ------------ */
void __cdecl rt_init32(FARPTR16 rp_fp16, USHORT data16_sel, USHORT off_init16, USHORT off_ndis16)
{
   RP_INIT *rp;
   const char *args = NULL;

   tcom_always('I'); tcom_always('0');
   g_data16_sel = data16_sel;
   g_init16 = (INIT16_SHARED *)rt_virt16_to_lin(MAKE_FP16(data16_sel, off_init16));
   ndis_setup_16(data16_sel, off_ndis16);

   if (lock_segments32()) {
      say(DRV_NAME ": could not be loaded: KernVMLock failed on 32-bit segments.");
      if (g_init16)
         g_init16->init_rc = STDON | STERR | ERROR_I24_GEN_FAILURE;
      return;
   }

   rp = (RP_INIT *)rt_virt16_to_lin(rp_fp16);
   if (rp && FP16_VALID(rp->Args))
      args = (const char *)rt_virt16_to_lin(rp->Args);
   parse_args(args);
   if (rp)
      rp->Data1 = 0;

   dd_step(1);
   if (STOP_HERE(1)) { g_init16->init_stop = 1; return; }

   if (mem_init()) {
      say(DRV_NAME ": could not be loaded: no memory for DMA buffers or selectors.");
      g_init16->init_rc = STDON | STERR | ERROR_I24_GEN_FAILURE;
      return;
   }
   tcom_always('I'); tcom_always('1');
   dd_step(2);
   if (STOP_HERE(2)) { g_init16->init_stop = 2; return; }

   if (pci_find()) {
      say(DRV_NAME ": could not be loaded: no supported Intel wireless adapter found.");
      say(hw_name());
      g_init16->init_rc = STDON | STERR | ERROR_I24_GEN_FAILURE;
      return;
   }
   if (!g_bar0) {
      say(DRV_NAME ": could not be loaded: the adapter's registers are above 4 GB (BAR0).");
      g_init16->init_rc = STDON | STERR | ERROR_I24_GEN_FAILURE;
      return;
   }
   msi_init();
   ndis_set_irq(g_pci_irq);
   g_init16->opt_f = g_opt_f;
   fill_fw_path(g_init16->fw_path, g_init16->fw_path_c, hw_fw_name());
   fill_fw_path(g_init16->fw_alt, g_init16->fw_alt_c, hw_fw_alt_name());
   fill_fw_path(g_init16->pnvm_path, g_init16->pnvm_path_c, hw_pnvm_name());
   dd_step(3);
   if (STOP_HERE(3)) { g_init16->init_stop = 3; return; }

   /* BAR0 is mapped at bring-up (task time), not here */
   tcom_always('I'); tcom_always('2');
   dd_step(4);
   if (STOP_HERE(4)) { g_init16->init_stop = 4; return; }
}

/* ---- Ring-0 INIT phase 2 (called from IWLHLP$ CMD_CLOSE after PROTMAN$/PROTOCOL.INI) - */
void __cdecl rt_init32_done(void)
{
   USHORT nrc;

   if (!g_init16 || g_init16->init_rc || g_init16->init_stop)
      return;

   nrc = g_init16->ndis_reg_rc;
   g_boot_fw_open_rc   = g_init16->fw_open_rc;
   g_boot_fw_err       = g_init16->fw_err;
   g_boot_pnvm_open_rc = g_init16->pnvm_open_rc;
   g_boot_pnvm_err     = g_init16->pnvm_err;
   ndis_set_registered((USHORT)(nrc == 0));
   ndis_pi_flush();
   if (!g_norm)                                        /* PROTOCOL.INI RM = 0 skips the Resource Manager registration */
      rm_register();
   dd_step(5);
   if (STOP_HERE(5))
      return;

   tcom_always('I'); tcom_always('3');
   dd_step(6);
   if (STOP_HERE(6))
      return;

   if (g_opt_bad)
      say(DRV_NAME ": warning - unknown option ignored (valid: /V /Q /W /B /S1../S9 /AA /F0../F3 /NOFW).");
   if (g_opt_v) {
      say(DRV_NAME ": Intel wireless (iwlwifi mixed 16/32) WLAN driver for OS/2.");
      say(hw_name());
      say(DRV_NAME ": Version " DRV_VERSION "  Build " DRV_BUILD "  Date " __DATE__ " " __TIME__ ".");
      say(nrc == 0 ? DRV_NAME ": NDIS MAC registered with the Protocol Manager."
                   : DRV_NAME ": NDIS MAC not registered (no [" DRV_NIF "] in PROTOCOL.INI?).");
      if (g_opt_f && g_fwblob.done && (!hw_pnvm_name() || g_pnvmblob.done)) {
         say(DRV_NAME ": Firmware loaded at boot from \\IBMCOM\\MACS\\IWLWIFI\\.");
      } else {
         say(DRV_NAME ": GenMAC device WRND32$. Copy the firmware file to it at boot:");
         say(hw_fw_name());
         if (hw_pnvm_name())
            say(hw_pnvm_name());
      }
   }
   if (g_opt_w)
      say(DRV_NAME ": the boot pauses 30 seconds after all drivers are loaded.");
   dd_step(7);
}

static void rt_initdone(RPH *rp)
{
   USHORT i;

   dd_step(8);
   if (g_opt_f >= 2 && !g_hw_ready && !g_hw_failed &&
       g_fwblob.done && (!hw_pnvm_name() || g_pnvmblob.done)) {
      nic_lock();
      g_boot_defer_irq = (USHORT)(g_opt_f == 2 ? 1 : 0);
      g_boot_up_rc = (USHORT)hw_up();
      g_boot_defer_irq = 0;
      nic_unlock();
   }
   if (g_opt_w && !g_opt_q)
      for (i = 0; i < 30 * 20; i++)
         dd_msleep(50);
   dd_step(9);
   rp->Status |= STDON;
}

/* ---- 32-bit post-INIT strategy routine (called from startup16.asm -> STRATEGY32_) ---- */
/* Reads/writes the 16:16 request packet directly via copy_from_sel16/copy_to_sel16 so
 * runtime strategy requests (OPEN/CLOSE/READ/WRITE/GENIOCTL) NEVER call 16-bit DevHlp. */
USHORT __cdecl rt_strategy32(FARPTR16 rp_fp16)
{
   USHORT sel = FP16_SEL(rp_fp16);
   USHORT off = FP16_OFF(rp_fp16);
   union {
      RPH          rph;
      RP_OPENCLOSE oc;
      RP_RW        rw;
      RP_GENIOCTL  io;
   } rp;

   if (!FP16_VALID(rp_fp16))
      return STDON | STERR | ERROR_I24_GEN_FAILURE;

   copy_from_sel16(&rp.rph, sel, off, (USHORT)sizeof(RPH));
   rp.rph.Status = 0;

   switch (rp.rph.Cmd) {
   case CMD_INITCOMPLETE:
      rt_initdone(&rp.rph);
      break;
   case CMD_OPEN:
      copy_from_sel16(&rp.oc, sel, off, (USHORT)sizeof(RP_OPENCLOSE));
      rp.rph.Status = 0;
      dd_dev_open(rp.oc.sfn);
      rp.rph.Status |= STDON;
      break;
   case CMD_CLOSE:
      copy_from_sel16(&rp.oc, sel, off, (USHORT)sizeof(RP_OPENCLOSE));
      rp.rph.Status = 0;
      dd_dev_close(rp.oc.sfn);
      rp.rph.Status |= STDON;
      break;
   case CMD_WRITE:
      copy_from_sel16(&rp.rw, sel, off, (USHORT)sizeof(RP_RW));
      rp.rph.Status = 0;
      dd_dev_write(rp.rw.sfn, rp.rw.Xfer, rp.rw.Count);
      rp.rph.Status |= STDON;
      break;
   case CMD_READ: {
      USHORT cnt;

      copy_from_sel16(&rp.rw, sel, off, (USHORT)sizeof(RP_RW));
      rp.rph.Status = 0;
      cnt = dd_dev_read(rp.rw.sfn, rp.rw.Xfer, rp.rw.Count);
      /* Write updated Count back to caller's 16:16 RP_RW (offset 18: after RPH(13)+Media(1)+Xfer(4)) */
      copy_to_sel16(sel, (USHORT)(off + 18), &cnt, (USHORT)sizeof(cnt));
      rp.rph.Status |= STDON;
      break;
   }
   case CMD_GENIOCTL:
      copy_from_sel16(&rp.io, sel, off, (USHORT)sizeof(RP_GENIOCTL));
      rp.rph.Status = 0;
      dd_genmac_ioctl(&rp.io);
      rp.rph.Status |= STDON;
      break;
   case CMD_SHUTDOWN:
      dd_shutdown();
      rp.rph.Status |= STDON;
      break;
   default:
      rp.rph.Status |= STDON;
      break;
   }

   return rp.rph.Status;
}
