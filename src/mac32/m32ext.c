/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * m32ext.c - MSI through ACPI.PSD and Resource Manager registration for the MAC32 build.
 *
 * MAC32 v1 offers neither (specification question 6), and both are IDC calls into 16-bit drivers, so the template
 * (mac32hdr.asm, MAC32_EXT) makes the calls at INITCOMPLETE and this file decides what to call:
 *   mac32_extpre   finds the ACPICA$ and RESMGR$ drivers (a walk of the driver chain, like Drv32's Dev32Help_FindDD).
 *                  The template then fetches the PSD function table (ext->psd_tbl).
 *   mac32_extnext  the next script of Resource Manager calls (0 entries = none): RMCreateDriver, RMCreateAdapter, and,
 *                  once the interrupt is hooked, RMAllocResource and RMModifyResources for it.
 *   msi_alloc      (from irq_hook) one MSI vector for our bus/device/function from the PSD, a flat 32-bit call.
 * All of it is best effort: any failure leaves the legacy shared interrupt (and no RM entry) as before.
 */
#include "drv.h"
#include "mac32.h"
#include "kee.h"

extern struct mac32 MAC32_CALL mac32_card;
extern void load_ini(void);
extern UCHAR g_nomsi, g_norm;
extern ULONG g_pci_loc;

UCHAR  g_msi, g_msi_irq;
USHORT g_msi_stage, g_rm_stage;
long   g_msi_rc, g_rm_rc = -1, g_rm_irq_rc = -1;

struct scr {
   USHORT fn, nbytes;
   long   rc;
   UCHAR  args[20];
};

struct m32ext {
   ULONG  far16;                        /* 16:16 address of this block (offset in the low word) */
   USHORT psd_att[6], rm_att[6];
   ULONG  psd_tbl;
   USHORT nscript, pad;
   struct scr sc[6];
   UCHAR  blk[384];
};

static struct m32ext *g_ext;
static USHORT g_stage;                  /* RM scripts handed out so far */

/* ---- a driver's IDC entry from the driver chain ------------------------------------------------------ */
/* The access rights (LAR) and the limit (LSL) of a selector, 0 when it is not valid: a far call through a bad IDC selector traps. */
extern ULONG sel_rights(USHORT sel);
#pragma aux sel_rights = "movzx edx,dx" "xor eax,eax" "lar eax,edx" parm [dx] value [eax] modify [edx];
extern ULONG sel_limit(USHORT sel);
#pragma aux sel_limit = "movzx edx,dx" "xor eax,eax" "lsl eax,edx" parm [dx] value [eax] modify [edx];

static int idc_valid(USHORT sel, USHORT ofs, USHORT dsel)
{
   if (!sel || !(sel & 0xFFF8U) || (sel & 7))
      return 0;
   if ((sel_rights(sel) & 0xF800UL) != 0x9800UL)
      return 0;
   if (ofs > sel_limit(sel))
      return 0;
   if (dsel && ((sel_rights(dsel) & 0x9000UL) != 0x9000UL))
      return 0;
   return 1;
}

static int drv_find(const char *name8, USHORT *att)
{
   UCHAR *base, *h;
   ULONG  nx;
   USHORT n, i;

   base = (UCHAR *)KernSelToFlat(0x700000UL);
   if (!base)
      return -1;
   h = base + *(USHORT *)(base + *(USHORT *)(base + 0x0A));
   for (n = 0; n < 64 && h; n++) {
      for (i = 0; i < 8 && h[0x0A + i] == (UCHAR)name8[i]; i++) ;
      if (i == 8) {
         att[0] = *(USHORT *)(h + 6);
         att[1] = *(USHORT *)(h + 0x12);
         att[2] = *(USHORT *)(h + 8);
         att[3] = *(USHORT *)(h + 0x12);
         att[4] = 0;
         att[5] = *(USHORT *)(h + 0x14);
         if (!idc_valid(att[3], att[2], att[5])) {
            att[2] = att[3] = 0;                        /* no usable IDC entry: never call it */
            return -3;
         }
         return 0;
      }
      nx = *(ULONG *)h;
      if (nx == 0xFFFFFFFFUL)
         break;
      h = (UCHAR *)KernSelToFlat(nx);
   }
   return -2;
}

int MAC32_CALL mac32_extpre(struct mac32 *m, void *ctl)
{
   struct m32ext *e = (struct m32ext *)ctl;
   USHORT i;

   (void)m;
   g_ext = e;
   g_stage = 0;
   for (i = 0; i < 6; i++)
      e->psd_att[i] = e->rm_att[i] = 0;
   e->psd_tbl = 0;
   e->nscript = 0;
   load_ini();                                          /* MSI = 0, RM = 0 */
   if (!g_nomsi)
      g_msi_stage = (USHORT)(drv_find("ACPICA$ ", e->psd_att) ? 0x100 : 0);
   if (!g_norm) {
      g_rm_stage = (USHORT)(drv_find("RESMGR$ ", e->rm_att) ? 0x100 : 1);
   }
   return 0;
}

/* ---- Resource Manager: the same calls Drv32's Rm1* wrappers make ------------------------------------------ */
#define RB_HDRV     0x000     /* ULONG driver handle                    */
#define RB_HADP     0x004     /* ULONG adapter handle                   */
#define RB_AHRES    0x008     /* AHRESOURCE: ULONG count, handles       */
#define RB_DRV      0x020     /* DRIVERSTRUCT (28 bytes)                */
#define RB_ADS      0x040     /* ADAPTERSTRUCT (24 bytes)               */
#define RB_ADJ      0x058     /* ADJUNCT (10 bytes)                     */
#define RB_RES      0x068     /* RESOURCESTRUCT (20 bytes)              */
#define RB_HRES     0x080     /* ULONG resource handle (out)            */
#define RB_NAME     0x090     /* 16 bytes                               */
#define RB_DESC     0x0A0     /* 32 bytes                               */
#define RB_VEND     0x0C0     /* 16 bytes                               */
#define RB_ADESC    0x0D0     /* 176 bytes                              */
#define RB_END      384

static UCHAR *rb;
static ULONG  rb_far;

static void rb_str(USHORT off, USHORT max, const char *s)
{
   UCHAR *d = rb + off;
   USHORT n = 0;

   while (n + 1 < max && s[n]) {
      d[n] = (UCHAR)s[n];
      n++;
   }
   d[n] = 0;
}
static ULONG rb_rd(USHORT off) { return *(ULONG *)(rb + off); }
static void  rb_wr16(USHORT off, USHORT v) { *(USHORT *)(rb + off) = v; }
static void  rb_wr32(USHORT off, ULONG v) { *(ULONG *)(rb + off) = v; }

static struct scr *sc_new(USHORT fn, USHORT nbytes)
{
   struct scr *s = &g_ext->sc[g_ext->nscript++];
   USHORT i;

   s->fn = fn;
   s->nbytes = nbytes;
   s->rc = 0x7FFFFFFFL;
   for (i = 0; i < 20; i++)
      s->args[i] = 0;
   return s;
}

static void sc_arg(struct scr *s, USHORT idx, ULONG v)
{
   USHORT k;

   for (k = 0; k < 4; k++)
      s->args[idx * 4 + k] = (UCHAR)(v >> (8 * k));
}

/* The next script of RM calls, or none (nscript = 0). The template runs it and stops at the first failing call;
 * the result of the last script is in sc[0].rc (the first entry) when the next one is asked for. */
int MAC32_CALL mac32_extnext(struct mac32 *m, void *ctl)
{
   struct m32ext *e = (struct m32ext *)ctl;
   struct scr *s;
   long prc = e->sc[0].rc;

   (void)m;
   g_ext = e;
   e->nscript = 0;
   if (g_norm || !e->rm_att[3])
      return 0;
   rb = e->blk;
   rb_far = e->far16 + (ULONG)((UCHAR *)e->blk - (UCHAR *)e);
   switch (g_stage) {
   case 0: {                                            /* RMCreateDriver( pDriver, &hDriver ) */
      USHORT i;

      for (i = 0; i < RB_END; i++)
         rb[i] = 0;
      rb_str(RB_NAME, RB_DESC - RB_NAME, "IWLWIFI.OS2");
      rb_str(RB_DESC, RB_VEND - RB_DESC, "Intel WiFi MAC32 driver");
      rb_str(RB_VEND, RB_ADESC - RB_VEND, "psmedley");
      rb_str(RB_ADESC, RB_END - RB_ADESC, hw_name());
      rb_wr32(RB_DRV + 0, rb_far + RB_NAME);
      rb_wr32(RB_DRV + 4, rb_far + RB_DESC);
      rb_wr32(RB_DRV + 8, rb_far + RB_VEND);
      rb[RB_DRV + 12] = 1;                              /* MajorVer */
      rb[RB_DRV + 13] = 0;
      rb_wr16(RB_DRV + 14, 2026);                       /* date: year, month, day */
      rb[RB_DRV + 16] = 12;
      rb[RB_DRV + 17] = 1;
      rb_wr16(RB_DRV + 18, 0);                          /* DRF_STATIC  */
      rb_wr16(RB_DRV + 20, 4);                          /* DRT_NETWORK */
      rb_wr16(RB_DRV + 22, 0);
      rb_wr32(RB_DRV + 24, 0);
      s = sc_new(2, 8);
      sc_arg(s, 0, rb_far + RB_DRV);
      sc_arg(s, 1, rb_far + RB_HDRV);
      g_stage = 1;
      break;
   }
   case 1:                                              /* RMCreateAdapter( hDriver, &hAdapter, pAdapter, 0, pAhResources ) */
      g_rm_rc = prc;
      if (prc)
         return g_stage = 9, 0;
      rb_wr32(RB_ADJ + 0, 0);                           /* ADJUNCT */
      rb_wr16(RB_ADJ + 4, 10);
      rb_wr16(RB_ADJ + 6, 2);                           /* ADJ_ADAPTER_NUMBER */
      rb_wr16(RB_ADJ + 8, 0);
      rb_wr32(RB_ADS + 0, rb_far + RB_ADESC);
      rb_wr16(RB_ADS + 4, 0);
      rb_wr16(RB_ADS + 6, 2);                           /* AS_BASE_NETWORK */
      rb_wr16(RB_ADS + 8, 0x80);                        /* AS_SUB_OTHER */
      rb_wr16(RB_ADS + 10, 0);
      rb_wr16(RB_ADS + 12, 4);                          /* AS_HOSTBUS_PCI */
      rb_wr16(RB_ADS + 14, 0x30);
      rb_wr32(RB_ADS + 16, rb_far + RB_ADJ);
      rb_wr32(RB_ADS + 20, 0);
      rb_wr32(RB_AHRES, 0);
      s = sc_new(4, 20);
      sc_arg(s, 0, rb_rd(RB_HDRV));
      sc_arg(s, 1, rb_far + RB_HADP);
      sc_arg(s, 2, rb_far + RB_ADS);
      sc_arg(s, 3, 0);
      sc_arg(s, 4, rb_far + RB_AHRES);
      g_stage = 2;
      break;
   case 2:                                              /* the interrupt, once hooked: RMAllocResource( hDriver, &hRes, pRes ) */
      g_rm_rc = prc;
      if (prc)
         return g_stage = 9, 0;
      g_rm_stage = 4;
      if (!g_irq_hooked)
         return 0;                                      /* asked again after the card's init */
      {
         USHORT i;

         for (i = 0; i < 20; i += 4)
            rb_wr32(RB_RES + i, 0);
      }
      rb_wr32(RB_RES + 0, 2);                           /* RS_TYPE_IRQ */
      rb_wr16(RB_RES + 4, g_pci_irq);
      rb_wr16(RB_RES + 6, g_msi ? 0 : g_pci_pin);       /* PCIIrqPin, 0 for MSI */
      rb_wr16(RB_RES + 8, g_msi ? 1 : 4);               /* RS_IRQ_EXCLUSIVE / RS_IRQ_SHARED */
      rb_wr32(RB_HRES, 0);
      s = sc_new(8, 12);
      sc_arg(s, 0, rb_rd(RB_HDRV));
      sc_arg(s, 1, rb_far + RB_HRES);
      sc_arg(s, 2, rb_far + RB_RES);
      g_stage = 3;
      break;
   case 3:                                              /* RMModifyResources( hDriver, hAdapter, RM_MODIFY_ADD, hRes ) */
      g_rm_irq_rc = prc;
      if (prc)
         return g_stage = 9, 0;
      s = sc_new(0x1B, 14);
      sc_arg(s, 0, rb_rd(RB_HDRV));
      sc_arg(s, 1, rb_rd(RB_HADP));
      sc_arg(s, 2, 0);                                  /* RM_MODIFY_ADD (word at +8) */
      s->args[10] = (UCHAR)rb_rd(RB_HRES);
      s->args[11] = (UCHAR)(rb_rd(RB_HRES) >> 8);
      s->args[12] = (UCHAR)(rb_rd(RB_HRES) >> 16);
      s->args[13] = (UCHAR)(rb_rd(RB_HRES) >> 24);
      g_stage = 4;
      break;
   case 4:
      g_rm_irq_rc = prc;
      g_stage = 9;
      break;
   default:
      break;
   }
   return 0;
}

/* ---- MSI through ACPI.PSD ---------------------------------------------------------------------------------- */
/* The PSD is cdecl but does not preserve ebx/esi/edi (and its stack handling is not trusted): every register and the stack
 * pointer are saved in globals around the call. */
static ULONG g_psd_esp, g_psd_ret, g_msi_cnt, g_psd_req[2];
static USHORT g_msi_addr[4];
static UCHAR  g_msi_v;
extern int psd_call3(ULONG fn, void *a, void *b, void *c);
#pragma aux psd_call3 = "pushad" "mov g_psd_esp,esp" "push ecx" "push ebx" "push edx" "call eax" "mov esp,g_psd_esp" "mov g_psd_ret,eax" "popad" "mov eax,g_psd_ret" parm [eax] [edx] [ebx] [ecx] value [eax] modify [eax ebx ecx edx esi edi];
extern int psd_call1(ULONG fn, void *a);
#pragma aux psd_call1 = "pushad" "mov g_psd_esp,esp" "push edx" "call eax" "mov esp,g_psd_esp" "mov g_psd_ret,eax" "popad" "mov eax,g_psd_ret" parm [eax] [edx] value [eax] modify [eax ebx ecx edx esi edi];
static UCHAR g_psd_ver[0x24];
static UCHAR g_psd_neg;

/* One MSI vector for our PCI function. 0 = *irq has it; else: none (legacy). */
int msi_alloc(UCHAR *irq)
{
   ULONG tbl;
   int   rc;

   if (g_nomsi || !g_ext || !g_ext->psd_tbl)
      return -1;
   tbl = g_ext->psd_tbl;
   g_msi_cnt = 1; g_msi_v = 0;
   g_msi_stage = 2;
   if (*(ULONG *)tbl != 0x8CUL)
      return -2;
   if (!g_psd_neg) {
      g_psd_req[0] = 0x8DUL;
      g_psd_req[1] = (ULONG)(void *)g_psd_ver;
      psd_call1(*(ULONG *)(tbl + 0x84), g_psd_req);
      g_psd_neg = 1;
   }
   g_msi_stage = 3;
   g_msi_addr[0] = 0;
   g_msi_addr[1] = (USHORT)(g_pci_bdf >> 8);
   g_msi_addr[2] = (USHORT)((g_pci_bdf >> 3) & 0x1F);
   g_msi_addr[3] = (USHORT)(g_pci_bdf & 7);
   rc = psd_call3(*(ULONG *)(tbl + 4), g_msi_addr, &g_msi_cnt, &g_msi_v);
   g_msi_rc = rc;
   if (rc || !g_msi_v)
      return -3;
   *irq = g_msi_v;
   g_msi_stage = 4;
   return 0;
}

/* The vector was allocated but the stack would not hook it: turn the card's MSI off again (the PSD enabled it), so that
 * the legacy line works. The capability list through svc->pci_read / pci_write. */
void msi_disable(void)
{
   uint32_t v;
   UCHAR p;
   USHORT n;

   if (mac32_card.svc->pci_read(&mac32_card, g_pci_loc, 0x34, 1, &v))
      return;
   p = (UCHAR)v;
   for (n = 0; p >= 0x40 && n < 48; n++) {
      if (mac32_card.svc->pci_read(&mac32_card, g_pci_loc, p, 2, &v))
         return;
      if ((UCHAR)v == 0x05) {                           /* MSI capability: clear the enable bit of its control word */
         uint32_t c;

         if (!mac32_card.svc->pci_read(&mac32_card, g_pci_loc, (unsigned)p + 2, 2, &c))
            mac32_card.svc->pci_write(&mac32_card, g_pci_loc, (unsigned)p + 2, 2, c & ~1UL);
         return;
      }
      p = (UCHAR)(v >> 8);
   }
}
