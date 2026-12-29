/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * ndis.c - 32-bit NDIS 2.0.1 MAC front-end interfacing with 16-bit ndis16.asm.
 *
 * The NDIS 2.0.1 tables (gCCT, gSCT, gSST, gUDT, gMCAL, g_rcb[], g_indicate) live in
 * DATA16 (ndis16.asm) so 16-bit PROTMAN$ and TCPIP can read/write them via 16:16 pointers.
 * 32-bit code accesses the exact same memory via g_ndis16 = KernSelToFlat(ndis16_base).
 */
#include "ndis.h"

/* Compile-time layout assertions guaranteeing byte-for-byte agreement with ndis16.asm and OS/2 ABI */
#define NDIS_SIZE_IS(t, n)  typedef char ndis_chk_##t[(sizeof(t) == (n)) ? 1 : -1]
NDIS_SIZE_IS(RPH, 13);
NDIS_SIZE_IS(RP_INIT, 23);
NDIS_SIZE_IS(RP_GENIOCTL, 29);
NDIS_SIZE_IS(RP_RW, 26);
NDIS_SIZE_IS(RP_OPENCLOSE, 15);
typedef struct CommonChars   _t_cct;
typedef struct MACSpecChars  _t_sct;
typedef struct MACSpecStatus _t_sst;
typedef struct MACUpperDisp  _t_udt;
typedef struct MCAddrList    _t_mcal;
typedef struct ProtLowerDisp _t_ldt;
typedef struct RCBufferD     _t_rcb;
NDIS_SIZE_IS(_t_cct,  64);
NDIS_SIZE_IS(_t_sct,  96);
NDIS_SIZE_IS(_t_sst,  103);
NDIS_SIZE_IS(_t_udt,  28);
NDIS_SIZE_IS(_t_mcal, 260);
NDIS_SIZE_IS(_t_ldt,  32);
NDIS_SIZE_IS(_t_rcb,  8);

static struct ndis16_shared *g_ndis16;
static FARPTR16              g_ndis16_fp16;
static struct CommonChars    gProtCCT;
static struct ProtLowerDisp  gProtLDT;
static USHORT                g_ndis_reg;
static USHORT                g_txsel_lock;

/* NDIS RX pool: 4 x 64 KB fixed flat blocks, each mapped to a 16-bit GDT selector (32 bufs/block) */
static UCHAR   *g_rxp_va[RXP_N];
static FARPTR16 g_rxp_fp16[RXP_N];
static UCHAR    g_rxp_busy[RXP_N];
static UCHAR    g_txbuf[MAX_FRAME_SIZE + 64];
static USHORT   g_bufs_done;

void ndis_setup_16(USHORT data16_sel, USHORT off_ndis16)
{
   USHORT i;

   g_ndis16_fp16 = MAKE_FP16(data16_sel, off_ndis16);
   g_ndis16      = (struct ndis16_shared *)rt_virt16_to_lin(g_ndis16_fp16);
   if (g_ndis16)
      g_ndis16->cct.moduleDS = data16_sel;
   for (i = 0; i < RXP_N; i++)
      g_rxp_busy[i] = 2;                        /* unavailable until ndis_bufs() runs at bind */
}

void ndis_set_irq(UCHAR irq)
{
   if (g_ndis16)
      g_ndis16->sct.irq = irq;
}

void ndis_set_registered(USHORT ok)
{
   g_ndis_reg = ok ? 1 : 0;
}

static void ndis_bufs(void)
{
   USHORT b, j, idx;

   if (g_bufs_done)
      return;
   g_bufs_done = 1;

   for (b = 0; b < 4; b++) {
      void *va = NULL;
      short sel = 0;
      ULONG sz = (ULONG)32 * RXP_SIZE;          /* 48640 = 0xBE00 bytes (< 64 KB) */
      ULONG alloc_sz = (sz + 4095UL) & ~4095UL;
      APIRET rc;

      if (!g_ndis_rx_sel[b])
         continue;
      /* Keep NDIS 16:16 RX pool in low fixed kernel memory (192 KB total) for 16-bit TCPIP/SOCKETS */
      rc = KernVMAlloc(alloc_sz, KEE_VMA_FIXED, &va, (void **)-1, &sel);
      if (rc != 0 || !va)
         continue;
      if (rt_dh_lin_to_gdt(g_ndis_rx_sel[b], (ULONG)va, sz) != 0) {
         KernVMFree(va);
         continue;
      }
      for (j = 0; j < 32; j++) {
         idx = (USHORT)(b * 32 + j);
         g_rxp_va[idx]   = (UCHAR *)va + (ULONG)j * RXP_SIZE;
         g_rxp_fp16[idx] = MAKE_FP16(g_ndis_rx_sel[b], (USHORT)(j * RXP_SIZE));
         g_rxp_busy[idx] = 0;
      }
   }
}

WORD ndis_is_open(void)
{
   return (g_ndis16 && (g_ndis16->sst.status & SSTATUS_OPEN)) ? 1 : 0;
}

int ndis_set_mac(UCHAR *m)
{
   USHORT i;

   if (!g_ndis16)
      return -1;
   if (g_ndis16->sst.status & SSTATUS_BOUND) {
      for (i = 0; i < 6; i++)
         if (g_ndis16->sct.currStnAddr[i] != m[i])
            return -1;
      return 0;
   }
   for (i = 0; i < 6; i++)
      g_ndis16->sct.permStnAddr[i] = g_ndis16->sct.currStnAddr[i] = m[i];
   return 0;
}

/* ---- receive ------------------------------------------------------------------------ */
static USHORT g_ind_off, g_ind_owner;
USHORT        g_ind_drop_busy, g_ind_drop_off, g_ind_tmo, g_ind_reent, g_q_hi, g_hook_n, g_hook_max;
#define IND_WAIT_ROUNDS 16

UCHAR *ndis_rx_get(USHORT *handle)
{
   USHORT i;

   for (i = 0; i < RXP_N; i++)
      if (g_rxp_busy[i] == 0) {
         g_rxp_busy[i] = 1;
         *handle = i;
         return g_rxp_va[i];
      }
   if (g_ndis16)
      g_ndis16->sst.recFrNoBuff++;
   return NULL;
}

void ndis_rx_free(USHORT h)
{
   if (h < RXP_N)
      g_rxp_busy[h] = 0;
}

static UCHAR g_ind_pending;
extern USHORT g_in_hook;

static void deliver(USHORT h, USHORT len)
{
   WORD   rc;
   UCHAR *d = g_rxp_va[h];
   USHORT cid;
   FARPTR16 rcb16, ind16;

   if (!g_ndis16 || !(g_ndis16->sst.status & SSTATUS_BOUND) || g_ndis16->sst.filter == 0) {
      g_rxp_busy[h] = 0;
      return;
   }
   cid = (USHORT)(rt_cpu_id() + 1);
   if (rt_lock_try(&g_ind_owner, cid)) {
      g_ind_drop_busy++;
      g_rxp_busy[h] = 0;
      return;
   }
   if (g_ind_off != 0) {
      rt_lock_release(&g_ind_owner);
      g_ind_drop_off++;
      g_rxp_busy[h] = 0;
      return;
   }
   g_ndis16->sst.recFrames++;
   g_ndis16->sst.recBytes += len;
   if (d[0] & STATION_ADDR_MC) {
      if (d[0] == 0xFF && d[1] == 0xFF && d[2] == 0xFF && d[3] == 0xFF && d[4] == 0xFF && d[5] == 0xFF)
         g_ndis16->sst.recBCFrames++;
      else
         g_ndis16->sst.recMCFrames++;
   }
   g_ndis16->rcb[h].dbCount       = 1;
   g_ndis16->rcb[h].db[0].dataLen = len;
   g_ndis16->rcb[h].db[0].pData   = g_rxp_fp16[h];
   g_ndis16->indicate             = 0xFF;

   rcb16 = g_ndis16_fp16 + (ULONG)((UCHAR *)&g_ndis16->rcb[h] - (UCHAR *)g_ndis16);
   ind16 = g_ndis16_fp16 + (ULONG)((UCHAR *)&g_ndis16->indicate - (UCHAR *)g_ndis16);

   rt_atomic_inc(&g_ind_off);
   rc = ndis16_call_rxchain(gProtLDT.pReceiveChain, g_ndis16->cct.moduleID, len,
                            (WORD)(h + 1), rcb16, ind16, gProtCCT.moduleDS);
   if (g_ndis16->indicate)
      rt_atomic_dec_nz(&g_ind_off);
   if (rc != NDIS_WAIT_FOR_RELEASE)
      g_rxp_busy[h] = 0;
   g_ind_pending = 1;
   rt_lock_release(&g_ind_owner);
}

static void indication_complete(void)
{
   if (!g_ind_pending || !g_ndis16)
      return;
   g_ind_pending = 0;
   if (rt_lock_try(&g_ind_owner, (USHORT)(rt_cpu_id() + 1)))
      return;
   ndis16_call_indcomplete(gProtLDT.pIndicationComplete, g_ndis16->cct.moduleID, gProtCCT.moduleDS);
   rt_lock_release(&g_ind_owner);
}

static UCHAR  g_q_h[RXP_N];
static USHORT g_q_len[RXP_N];
static USHORT g_q_head, g_q_tail;

void ndis_hook_deliver(void)
{
   USHORT depth = (USHORT)(g_q_head - g_q_tail);

   g_hook_n++;
   if (depth > g_q_hi)
      g_q_hi = depth;
   while (g_q_tail != g_q_head) {
      USHORT i = (USHORT)(g_q_tail % RXP_N);

      if (g_ind_off != 0)
         break;
      g_q_tail++;
      deliver(g_q_h[i], g_q_len[i]);
   }
   indication_complete();
}

void ndis_rx_put(USHORT h, USHORT len)
{
   if (!g_ndis16 || !(g_ndis16->sst.status & SSTATUS_BOUND) || g_ndis16->sst.filter == 0) {
      g_rxp_busy[h] = 0;
      return;
   }
   g_q_h[g_q_head % RXP_N]   = (UCHAR)h;
   g_q_len[g_q_head % RXP_N] = len;
   rt_atomic_inc(&g_q_head);
   if (!g_in_hook)
      hook_arm();
}

/* ---- NDIS 2.0.1 entry points (called from rt32.asm 16->32 thunks) ------------------- */
WORD __cdecl ndis_c_sysreq(DWORD param1, DWORD param2, WORD param3, WORD opcode)
{
   if (!g_ndis_reg || !g_ndis16)
      return NDIS_DRIVER_NOT_INIT;
   if (opcode != SYSTEM_REQUEST_BIND)
      return NDIS_INVALID_FUNCTION;
   if (!FP16_VALID(param1) || !FP16_VALID(param2) || param3 != 0)
      return NDIS_INVALID_PARAMETER;
   if (g_ndis16->sst.status & SSTATUS_BOUND)
      return NDIS_ALREADY_STARTED;

   ndis_bufs();
   copy_from_sel16(&gProtCCT, FP16_SEL(param1), FP16_OFF(param1), (USHORT)sizeof(gProtCCT));
   if (!FP16_VALID(gProtCCT.pLowDisp))
      return NDIS_INVALID_PARAMETER;
   copy_from_sel16(&gProtLDT, FP16_SEL(gProtCCT.pLowDisp), FP16_OFF(gProtCCT.pLowDisp), (USHORT)sizeof(gProtLDT));
   copy_to_sel16(FP16_SEL(param2), FP16_OFF(param2), &g_ndis16_fp16, (USHORT)sizeof(g_ndis16_fp16));
   g_ndis16->sst.status |= SSTATUS_BOUND | SSTATUS_HW_OK | SSTATUS_OPEN;
   return NDIS_SUCCESS;
}

WORD __cdecl ndis_c_genreq(WORD protID, WORD reqHandle, WORD param1, DWORD param2, WORD opcode)
{
   WORD   rc = NDIS_SUCCESS;
   USHORT i;

   (void)protID; (void)reqHandle;
   if (!g_ndis16)
      return NDIS_DRIVER_NOT_INIT;

   switch (opcode) {
   case OPEN_ADAPTER:
      g_ndis16->sst.status |= SSTATUS_OPEN | SSTATUS_HW_OK;
      break;
   case CLOSE_ADAPTER:
      g_ndis16->sst.status &= ~SSTATUS_OPEN;
      break;
   case SET_PACKET_FILTER:
      if (param2 != 0 || (param1 & PACK_FILTER_RESERVED))
         rc = NDIS_INVALID_PARAMETER;
      else
         g_ndis16->sst.filter = param1;
      break;
   case SET_STATION_ADDRESS: {
      UCHAR mac[STATION_ADDR_LEN];

      if (param1 != 0 || !FP16_VALID(param2)) {
         rc = NDIS_INVALID_PARAMETER;
         break;
      }
      copy_from_sel16(mac, FP16_SEL(param2), FP16_OFF(param2), STATION_ADDR_LEN);
      if (mac[0] & STATION_ADDR_MC)
         rc = NDIS_INVALID_PARAMETER;
      else
         for (i = 0; i < STATION_ADDR_LEN; i++)
            g_ndis16->sct.currStnAddr[i] = mac[i];
      break;
   }
   case ADD_MULTICAST_ADDRESS:
   case DELETE_MULTICAST_ADDRESS:
   case UPDATE_STATISTICS:
   case SET_LOOK_AHEAD:
   case RESET_MAC:
      break;
   case CLEAR_STATISTICS:
      g_ndis16->sst.recFrames = g_ndis16->sst.recBCFrames = g_ndis16->sst.recMCFrames = 0;
      g_ndis16->sst.recFrCRC = g_ndis16->sst.recFrNoBuff = 0;
      g_ndis16->sst.trFrames = g_ndis16->sst.trBCFrames = g_ndis16->sst.trMCFrames = 0;
      g_ndis16->sst.trFrHW = 0;
      break;
   default:
      rc = NDIS_NOT_SUPPORTED;
   }
   return rc;
}

USHORT g_tx_calls, g_tx_why[8], g_tx_last_len, g_tx_last_et;
int    g_tx_last_rc;

WORD __cdecl ndis_c_transmit(WORD protID, WORD reqHandle, FARPTR16 pTCBufferD_fp16)
{
   struct TCBufferD tcb;
   USHORT n = 0, i, k, fl;
   int    r;

   (void)protID; (void)reqHandle;
   g_tx_calls++;
   if (!g_ndis16 || !(g_ndis16->sst.status & SSTATUS_OPEN)) {
      g_tx_why[0]++;
      return NDIS_INVALID_FUNCTION;
   }
   if (!g_joined) {
      g_tx_why[1]++;
      g_ndis16->sst.trFrHW++;
      return NDIS_SUCCESS;
   }
   if (!FP16_VALID(pTCBufferD_fp16)) {
      g_tx_why[3]++;
      g_ndis16->sst.trFrHW++;
      return NDIS_INVALID_PARAMETER;
   }
   /* Interrupt-safe read of the 16:16 transmit chain descriptor */
   copy_from_sel16(&tcb, FP16_SEL(pTCBufferD_fp16), FP16_OFF(pTCBufferD_fp16), (USHORT)sizeof(tcb));

   if (tcb.immedLen) {
      if (tcb.immedLen > MAX_FRAME_SIZE || !FP16_VALID(tcb.pImmed)) {
         g_tx_why[3]++; g_ndis16->sst.trFrHW++; return NDIS_SUCCESS;
      }
      copy_from_sel16(g_txbuf, FP16_SEL(tcb.pImmed), FP16_OFF(tcb.pImmed), tcb.immedLen);
      n = tcb.immedLen;
   }
   for (i = 0; i < tcb.dbCount && i < MAX_DATA_BLOCK_COUNT; i++) {
      k = tcb.db[i].dataLen;
      if ((USHORT)(n + k) > MAX_FRAME_SIZE || (USHORT)(n + k) < n) {
         g_tx_why[3]++; g_ndis16->sst.trFrHW++; return NDIS_SUCCESS;
      }
      if (tcb.db[i].ptrType == 0) {             /* 32-bit physical address (interrupt-safe path) */
         ULONG ph = tcb.db[i].pData;

         fl = rt_irq_save();
         if (rt_lock_acquire(&g_txsel_lock, (USHORT)(rt_cpu_id() + 1))) {
            rt_irq_restore(fl);
            g_tx_why[4]++;
            g_ndis16->sst.trFrHW++;
            return NDIS_SUCCESS;
         }
         if (g_scr_tx_sel && rt_dh_phys_to_gdt(ph, k ? k : 1, g_scr_tx_sel) == 0)
            copy_from_sel16(g_txbuf + n, g_scr_tx_sel, 0, k);
         rt_lock_release(&g_txsel_lock);
         rt_irq_restore(fl);
      } else {                                  /* 16:16 GDT selector:offset */
         copy_from_sel16(g_txbuf + n, FP16_SEL(tcb.db[i].pData), FP16_OFF(tcb.db[i].pData), k);
      }
      n = (USHORT)(n + k);
   }
   r = sta_tx(g_txbuf, n);
   if (!g_irq_count && !g_in_hook)                      /* no interrupts: reap received frames / transmit results now, not at the next timer tick */
      hook_arm();
   g_tx_last_rc  = r;
   g_tx_last_len = n;
   g_tx_last_et  = (USHORT)((g_txbuf[12] << 8) | g_txbuf[13]);
   if (r == 0) {
      g_tx_why[7]++;
      g_ndis16->sst.trFrames++;
      g_ndis16->sst.trBytes += n;
      if (g_txbuf[0] & STATION_ADDR_MC)
         g_ndis16->sst.trBCFrames++;
      return NDIS_SUCCESS;
   }
   if (r == -2) {
      g_tx_why[6]++;
      return NDIS_OUT_OF_RESOURCE;
   }
   g_tx_why[5]++;
   g_ndis16->sst.trFrHW++;
   return NDIS_SUCCESS;
}

WORD __cdecl ndis_c_transfer(FARPTR16 pBytesCopied, WORD frameOffset, FARPTR16 pTDBufferD)
{
   USHORT zero = 0;

   (void)frameOffset; (void)pTDBufferD;
   if (FP16_VALID(pBytesCopied))
      copy_to_sel16(FP16_SEL(pBytesCopied), FP16_OFF(pBytesCopied), &zero, 2);
   return NDIS_INVALID_FUNCTION;
}

WORD __cdecl ndis_c_release(WORD reqHandle)
{
   if (reqHandle >= 1 && reqHandle <= RXP_N) {
      g_rxp_busy[reqHandle - 1] = 0;
      return NDIS_SUCCESS;
   }
   return NDIS_INVALID_PARAMETER;
}

/* NDIS 2.0.1: both return with interrupts disabled (also enforced in ndis16.asm before retf). */
WORD __cdecl ndis_c_indoff(void)
{
   USHORT own;

   rt_cli();
   rt_atomic_inc(&g_ind_off);
   own = g_ind_owner;
   if (own != 0) {
      if (own == (USHORT)(rt_cpu_id() + 1))
         g_ind_reent++;
      else if (rt_wait_zero(&g_ind_owner, IND_WAIT_ROUNDS))
         g_ind_tmo++;
   }
   return NDIS_SUCCESS;
}

WORD __cdecl ndis_c_indon(void)
{
   rt_atomic_dec_nz(&g_ind_off);
   if (g_ind_off == 0 && g_q_tail != g_q_head)
      hook_arm();
   rt_cli();
   return NDIS_SUCCESS;
}

/* ===== PROTOCOL.INI parser (fed in 256-byte chunks from startup16.asm during INIT) ===== */
USHORT g_lannum = 1;

#define PL_MAX 600
static char   g_pl[PL_MAX + 1];
static USHORT g_pln;
static UCHAR  g_in_tcpip, g_in_nif;
UCHAR         g_cfgmac;

static char lc(char c) { return (char)((c >= 'A' && c <= 'Z') ? c + 32 : c); }

static int eqn(const char *s, USHORT n, const char *t)
{
   USHORT i;

   for (i = 0; i < n; i++)
      if (t[i] == 0 || lc(s[i]) != t[i])
         return 0;
   return t[n] == 0;
}

static void pi_line(char *l)
{
   char  *e, *k, *p, *v;
   USHORT idx;

   while (*l == ' ' || *l == '\t') l++;
   if (*l == 0 || *l == ';')
      return;
   if (*l == '[') {
      l++;
      e = l;
      while (*e && *e != ']') e++;
      while (e > l && (e[-1] == ' ' || e[-1] == '\t')) e--;
      g_in_tcpip = (UCHAR)eqn(l, (USHORT)(e - l), "tcpip_nif");
      g_in_nif   = (UCHAR)eqn(l, (USHORT)(e - l), DRV_NIF_LC);
      return;
   }
   if (!g_in_tcpip && !g_in_nif)
      return;
   k = l;
   p = l;
   while (*p && *p != '=') p++;
   if (*p != '=')
      return;
   e = p;
   while (e > k && (e[-1] == ' ' || e[-1] == '\t')) e--;
   if (g_in_nif) {
      UCHAR  m[6];
      USHORT n = 0;
      char   c;

      if (eqn(k, (USHORT)(e - k), "maxwidth")) {
         USHORT w = 0;

         for (v = p + 1; *v; v++)
            if (*v >= '0' && *v <= '9')
               w = (USHORT)(w * 10 + (*v - '0'));
         g_maxw = (UCHAR)(w >= 80 ? 2 : (w >= 40 ? 1 : 0));
         return;
      }
      if (eqn(k, (USHORT)(e - k), "ampdu")) {
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_ampdu = (UCHAR)(*v == '0' ? 0 : 1);
         return;
      }
      if (eqn(k, (USHORT)(e - k), "aggtx")) {
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_aggtx = (UCHAR)(*v == '0' ? 0 : 1);
         return;
      }
      if (eqn(k, (USHORT)(e - k), "powersave")) {
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_powersave = (UCHAR)(*v == '1' ? 1 : 0);
         return;
      }
      if (eqn(k, (USHORT)(e - k), "rateadapt")) {
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_rateadapt = (UCHAR)(*v == '0' ? 0 : 1);
         return;
      }
      if (eqn(k, (USHORT)(e - k), "ax200gtk")) {
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_ax_gtk = (UCHAR)(*v == '0' ? 0 : (*v == '1' ? 1 : (*v == '3' ? 3 : 2)));
         return;
      }
      if (eqn(k, (USHORT)(e - k), "ax200ba")) {
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_ax_ba = (UCHAR)(*v == '1' ? 1 : (*v == '2' ? 2 : 0));
         return;
      }
      if (eqn(k, (USHORT)(e - k), "ax200qos")) {
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_ax_qos = (UCHAR)(*v == '0' ? 0 : 1);
         return;
      }
      if (eqn(k, (USHORT)(e - k), "mqbufs")) {
         USHORT q = 0;

         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         while (*v >= '0' && *v <= '9')
            q = (USHORT)(q * 10 + (*v++ - '0'));
         if (q < 64) q = 64;
         if (q > 480) q = 480;
         g_cfg_mqbufs = (USHORT)(q & ~15);
         return;
      }
      if (eqn(k, (USHORT)(e - k), "intcoal")) {
         USHORT q = 0;

         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         while (*v >= '0' && *v <= '9')
            q = (USHORT)(q * 10 + (*v++ - '0'));
         if (q > 255) q = 255;
         g_int_coal = (UCHAR)q;
         return;
      }
      if (eqn(k, (USHORT)(e - k), "ax200mgmt")) {
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_ax_mgmt = (UCHAR)(*v == '1' ? 1 : 0);
         return;
      }
      if (eqn(k, (USHORT)(e - k), "ax200tlc")) {
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_ax_tlc = (UCHAR)(*v == '0' ? 0 : 1);
         return;
      }
      if (eqn(k, (USHORT)(e - k), "streams")) {
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_maxnss = (UCHAR)(*v == '1' ? 1 : 2);
         return;
      }
      if (eqn(k, (USHORT)(e - k), "rm")) {
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_norm = (UCHAR)(*v == '0' ? 1 : 0);
         return;
      }
      if (eqn(k, (USHORT)(e - k), "msi")) {
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_nomsi = (UCHAR)(*v == '0' ? 1 : 0);
         return;
      }
      if (eqn(k, (USHORT)(e - k), "promisc")) {
         extern UCHAR g_promisc;
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_promisc = (UCHAR)(*v == '1');
         return;
      }
      if (eqn(k, (USHORT)(e - k), "probetest")) {
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_probetest = (UCHAR)(*v - '0');
         return;
      }
      if (eqn(k, (USHORT)(e - k), "scancck")) {
         extern UCHAR g_scancck;
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_scancck = (UCHAR)(*v == '1');
         return;
      }
      if (eqn(k, (USHORT)(e - k), "addbawin")) {
         extern UCHAR g_addbawin;
         USHORT w = 0;
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         for (; *v >= '0' && *v <= '9'; v++) w = (USHORT)(w * 10 + (*v - '0'));
         g_addbawin = (UCHAR)(w > 64 ? 64 : w);
         return;
      }
      if (eqn(k, (USHORT)(e - k), "rxch")) {
         extern UCHAR g_rxch;
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_rxch = (UCHAR)(*v - '0');
         return;
      }
      if (eqn(k, (USHORT)(e - k), "dvmjoin")) {          /* 6000/5000 series: variants of the associating RXON (diagnostic) */
         extern UCHAR g_dvmjoin;
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_dvmjoin = 0;
         while (*v >= '0' && *v <= '9')
            g_dvmjoin = (UCHAR)(g_dvmjoin * 10 + (*v++ - '0'));
         return;
      }
      if (eqn(k, (USHORT)(e - k), "wpigkey")) {          /* 3945: group key placement variants (diagnostic) */
         extern UCHAR g_wpigkey;
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_wpigkey = (UCHAR)(*v - '0');
         return;
      }
      if (eqn(k, (USHORT)(e - k), "teoff")) {
         extern UCHAR g_teoff;
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_teoff = (UCHAR)(*v == '1');
         return;
      }
      if (eqn(k, (USHORT)(e - k), "phyre")) {
         extern UCHAR g_phyre;
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_phyre = (UCHAR)(*v - '0');
         return;
      }
      if (eqn(k, (USHORT)(e - k), "btcoex")) {
         extern UCHAR g_btmode;
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_btmode = (UCHAR)(*v - '0');
         return;
      }
      if (eqn(k, (USHORT)(e - k), "mgmt24")) {
         extern UCHAR g_mgmt24;
         for (v = p + 1; *v && (*v < '0' || *v > '9'); v++) ;
         g_mgmt24 = (UCHAR)(*v - '0');
         return;
      }
      if (eqn(k, (USHORT)(e - k), "irq")) {
         USHORT w = 0;

         for (v = p + 1; *v; v++)
            if (*v >= '0' && *v <= '9')
               w = (USHORT)(w * 10 + (*v - '0'));
         g_irq_force = (UCHAR)(w > 0 && w < 24 ? w : 0);
         return;
      }
      if (eqn(k, (USHORT)(e - k), "channel")) {
         USHORT w = 0;

         for (v = p + 1; *v; v++)
            if (*v >= '0' && *v <= '9')
               w = (USHORT)(w * 10 + (*v - '0'));
         g_forcech = (UCHAR)(w < 255 ? w : 0);
         return;
      }
      if (eqn(k, (USHORT)(e - k), "band")) {            /* BAND = 5: 5 GHz only; BAND = 2: 2.4 GHz only */
         USHORT w = 0;

         for (v = p + 1; *v; v++)
            if (*v >= '0' && *v <= '9')
               w = (USHORT)(w * 10 + (*v - '0'));
         g_forceband = (UCHAR)(w == 5 ? 5 : w == 2 ? 2 : 0);
         return;
      }
      if (!eqn(k, (USHORT)(e - k), "netaddress"))
         return;
      for (v = p + 1; *v && n < 12; v++) {
         c = *v;
         if (c >= '0' && c <= '9') c = (char)(c - '0');
         else if (c >= 'a' && c <= 'f') c = (char)(c - 'a' + 10);
         else if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 10);
         else continue;
         if (n & 1) m[n >> 1] = (UCHAR)((m[n >> 1] << 4) | c);
         else       m[n >> 1] = (UCHAR)c;
         n++;
      }
      if (n == 12) {
         for (n = 0; n < 6; n++) g_mymac[n] = m[n];
         ndis_set_mac(g_mymac);
         g_cfgmac = 1;
      }
      return;
   }
   if (!g_in_tcpip)
      return;
   if (!eqn(k, (USHORT)(e - k), "bindings"))
      return;
   v = p + 1;
   idx = 0;
   for (;;) {
      char *a, *b;

      while (*v == ' ' || *v == '\t') v++;
      a = v;
      while (*v && *v != ',') v++;
      b = v;
      while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
      if (eqn(a, (USHORT)(b - a), DRV_NIF_LC)) {
         g_lannum = idx;
         return;
      }
      if (*v == 0)
         return;
      v++;
      idx++;
   }
}

/* Called from startup16.asm -> rt32.asm:PI_FEED32_ for each 256-byte chunk of PROTOCOL.INI */
void __cdecl ndis_pi_feed(void)
{
   USHORT i, n;
   char   c;

   if (!g_init16)
      return;
   n = g_init16->proto_len;
   if (n > INIT16_PBUF_SZ)
      n = INIT16_PBUF_SZ;
   for (i = 0; i < n; i++) {
      c = g_init16->proto_buf[i];
      if (c == '\n') {
         g_pl[g_pln] = 0;
         pi_line(g_pl);
         g_pln = 0;
      } else if (c != '\r' && c != 0x1A && g_pln < PL_MAX) {
         g_pl[g_pln++] = c;
      }
   }
}

void ndis_pi_flush(void)
{
   if (g_pln) {
      g_pl[g_pln] = 0;
      pi_line(g_pl);
      g_pln = 0;
   }
}

/* For the status text */
USHORT ndis_state(USHORT what)
{
   USHORT i, n = 0;

   if (!g_ndis16)
      return 0;
   switch (what) {
   case 0:  return (USHORT)g_ndis16->sst.status;
   case 1:  return g_ndis16->sst.filter;
   case 2:  return (USHORT)g_ndis16->sst.trFrames;
   case 3:  return (USHORT)g_ndis16->sst.trFrHW;
   case 4:  return (USHORT)g_ndis16->sst.recFrames;
   case 5:  return (USHORT)g_ndis16->sst.recFrNoBuff;
   case 6:  for (i = 0; i < RXP_N; i++) if (g_rxp_busy[i] != 2) n++;
            return n;
   case 7:  return 1;                           /* g_txbuf is always resident in DATA32 */
   case 8:  return g_ndis_reg;
   case 9:  return g_q_hi;
   case 10: return g_hook_n;
   case 11: return g_ind_drop_busy;
   case 12: return g_ind_drop_off;
   }
   return 0;
}
