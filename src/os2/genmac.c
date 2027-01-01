/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * genmac.c - 32-bit GenMAC-compatible OID device (\DEV\WRND32$).
 *
 * Uses KernSelToFlat + KernCopyIn / KernCopyOut with a flat DATA32 bounce buffer so
 * Ring-0 OID handlers never directly touch Ring-3 user pages.
 */
#include "drv.h"

#define GENMAC_CATEGORY     0x99
#define GENMAC_OID_GET      0x40
#define GENMAC_OID_SET      0x41
#define GENMAC_VERSION      0x00020000UL

#define NDIS_STATUS_SUCCESS            0x00000000UL
#define NDIS_STATUS_NOT_SUPPORTED      0xC00000BBUL
#define NDIS_STATUS_FAILURE            0xC0000001UL
#define NDIS_STATUS_ADAPTER_NOT_READY  0xC0010011UL
#define NDIS_STATUS_BUFFER_TOO_SHORT   0xC0010016UL

#define OID_GEN_CURRENT_PACKET_FILTER   0x0001010EUL
#define OID_802_3_PERMANENT_ADDRESS     0x01010101UL
#define OID_802_3_CURRENT_ADDRESS       0x01010102UL
#define OID_802_3_MULTICAST_LIST        0x01010103UL
#define OID_802_11_BSSID                0x0D010101UL
#define OID_802_11_SSID                 0x0D010102UL
#define OID_802_11_RSSI                 0x0D010206UL
#define OID_GEN_HARDWARE_STATUS         0x00010102UL
#define OID_GEN_MEDIA_SUPPORTED         0x00010103UL
#define OID_GEN_MEDIA_IN_USE            0x00010104UL
#define OID_GEN_MAXIMUM_FRAME_SIZE      0x00010106UL
#define OID_GEN_LINK_SPEED              0x00010107UL
#define OID_GEN_VENDOR_ID               0x0001010CUL
#define OID_GEN_VENDOR_DESCRIPTION      0x0001010DUL
#define OID_GEN_DRIVER_VERSION          0x00010110UL
#define OID_GEN_MEDIA_CONNECT_STATUS    0x00010114UL
#define OID_802_11_NETWORK_TYPE_IN_USE  0x0D010203UL
#define OID_802_11_CONFIGURATION        0x0D010211UL
#define OID_802_11_POWER_MODE           0x0D010216UL
#define OID_802_11_INFRASTRUCTURE_MODE  0x0D010108UL
#define OID_802_11_DISASSOCIATE         0x0D010115UL
#define OID_802_11_AUTHENTICATION_MODE  0x0D010118UL
#define OID_802_11_PRIVACY_FILTER       0x0D010119UL
#define OID_802_11_BSSID_LIST_SCAN      0x0D01011AUL
#define OID_802_11_ENCRYPTION_STATUS    0x0D01011BUL
#define OID_802_11_ADD_KEY              0x0D01011DUL
#define OID_802_11_REMOVE_KEY           0x0D01011EUL
#define OID_802_11_ASSOCIATION_INFORMATION 0x0D01011FUL
#define OID_802_11_PMKID                0x0D010123UL
#define OID_802_11_BSSID_LIST           0x0D010217UL

/* ---- one request at a time ---------------------------------------------------------- */
static UCHAR  g_nic_busy;
static USHORT g_scanning;
static ULONG  g_scan_end;
#define NIC_EVENT  ((ULONG)&g_nic_busy)

void nic_lock(void)
{
   while (rt_tas(&g_nic_busy))
      KernBlock(NIC_EVENT, 50UL, KEE_BLOCK_NOSIGNALS, NULL, NULL);
}

void nic_unlock(void)
{
   g_nic_busy = 0;
   KernWakeup(NIC_EVENT, 0UL, NULL, 0UL);
}

static void wr32(UCHAR *p, ULONG v)
{
   put32(p, v);
}

static ULONG rd32(UCHAR *p)
{
   return get32(p);
}

static ULONG g_infra = 1;
ULONG  g_authmode, g_encstat;
ULONG  g_seclog[12];
USHORT g_seclog_n;
static void seclog(ULONG o, ULONG v)
{
   g_seclog[g_seclog_n % 12] = (o << 24) | (v & 0xFFFFFFUL);
   g_seclog_n++;
}
static UCHAR g_wbssid[6];
static UCHAR g_wany = 1;
static UCHAR g_pj;
static ULONG g_pj_due;

static ULONG ch_khz(UCHAR c)
{
   if (c == 14) return 2484000UL;
   if (c >= 1 && c <= 13) return 2407000UL + (ULONG)c * 5000UL;
   return 5000000UL + (ULONG)c * 5000UL;
}

static ULONG ch_nettype(UCHAR c) { return (c > 14) ? 2UL : 3UL; }

static USHORT build_bssid_list(UCHAR *out, USHORT room)
{
   USHORT pos = 4, k, i, elen, items = 0, bi;
   UCHAR *e;
   net_t *n;

   for (k = 0; k < g_nnet; k++) {
      n = &g_net[k];
      elen = (USHORT)((116 + n->ielen + 3) & ~3);
      if ((USHORT)(pos + elen) > room || (USHORT)(pos + elen) < pos)
         break;
      e = out + pos;
      rt_setmem(e, 0, elen);
      wr32(e + 0, elen);
      for (i = 0; i < 6; i++)
         e[4 + i] = n->bssid[i];
      wr32(e + 12, n->len);
      for (i = 0; i < n->len; i++)
         e[16 + i] = (UCHAR)n->ssid[i];
      wr32(e + 48, n->sec ? 1UL : 0UL);
      wr32(e + 52, (ULONG)(long)n->rssi);
      wr32(e + 56, ch_nettype(n->ch));
      wr32(e + 60, 32UL);
      bi = (USHORT)(n->ie[8] | (n->ie[9] << 8));
      wr32(e + 64, (ULONG)bi);
      wr32(e + 72, ch_khz(n->ch));
      wr32(e + 76, 16UL);
      wr32(e + 92, 1UL);
      wr32(e + 112, (ULONG)n->ielen);
      for (i = 0; i < n->ielen; i++)
         e[116 + i] = n->ie[i];
      pos = (USHORT)(pos + elen);
      items++;
   }
   wr32(out, (ULONG)items);
   return pos;
}

#define OIDLOG_N 16
ULONG  g_oidlog[OIDLOG_N], g_oidlog_st[OIDLOG_N];
UCHAR  g_oidlog_set[OIDLOG_N];
USHORT g_oidlog_n, g_ioctl_n, g_bad_n, g_bad_cf;
static ULONG  g_seen[32];
static USHORT g_nseen;
static char   g_desc[] = "Intel Wireless (iwlwifi 16/32) PCIe WLAN (OS/2 native)";
static char   g_title[] = DRV_NIF_FILE;
UCHAR         g_mymac[6];

static UCHAR  g_ioctl_buf[9000];                /* bounce buffer protected by nic_lock() */

static void note_unsupp(int is_set, ULONG oid)
{
   USHORT i;

   for (i = 0; i < g_nseen; i++)
      if (g_seen[i] == oid)
         return;
   if (g_nseen < 32)
      g_seen[g_nseen++] = oid;
   tcom('['); tcom('?'); tcom(is_set ? 's' : 'g'); th32(oid); tcom(']');
}

static void oid_request(int is_set, ULONG oid, UCHAR *dat, USHORT dlen, ULONG *out_st, ULONG *out_len)
{
   ULONG  val, st = NDIS_STATUS_SUCCESS, olen = 0;
   USHORT i;
   U32    k;

   k.l = oid;

   if (k.w[1] == 0xFFFF) {
      switch (k.w[0] & 0x00FF) {
      case 0x00: if (is_set) goto unsupp; val = (ULONG)g_lannum; goto put4;
      case 0x01: if (is_set) goto unsupp; val = 1UL; goto put4;
      case 0x02: if (is_set) goto unsupp; val = g_joined ? 2UL : 0UL; goto put4;
      case 0x08:
         if (is_set) goto unsupp;
         olen = 32;
         if (dlen < 32) { st = NDIS_STATUS_BUFFER_TOO_SHORT; goto out; }
         rt_setmem(dat, 0, 32);
         for (i = 0; i < 31 && g_title[i]; i++)
            dat[i] = (UCHAR)g_title[i];
         goto out;
      case 0x09: if (is_set) goto unsupp; val = GENMAC_VERSION; goto put4;
      case 0x0B: if (!is_set) goto unsupp; goto out;
      case 0x0C: if (is_set) goto unsupp; val = (ULONG)sta_eapol_count(); goto put4;
      case 0x0D: if (is_set) goto unsupp; olen = sta_eapol_get(dat, dlen); goto out;
      case 0x0E:
         if (!is_set) goto unsupp;
         if (sta_eapol_tx(dat, dlen)) st = NDIS_STATUS_FAILURE;
         goto out;
      default:   goto unsupp;
      }
   }

   if (!is_set) {
      if (oid == OID_802_11_INFRASTRUCTURE_MODE) { val = g_infra; goto put4; }
      if (oid == OID_802_11_AUTHENTICATION_MODE) { val = g_authmode; goto put4; }
      if (oid == OID_802_11_ENCRYPTION_STATUS) {
         val = g_encstat;
         if (val == 0UL) val = 2UL;
         else if ((val == 4UL || val == 6UL) && !(g_joined && g_ptk_on)) val += 1UL;
         goto put4;
      }
      if (oid == OID_802_3_CURRENT_ADDRESS || oid == OID_802_3_PERMANENT_ADDRESS) {
         olen = 6;
         if (dlen < 6) { st = NDIS_STATUS_BUFFER_TOO_SHORT; goto out; }
         for (i = 0; i < 6; i++)
            dat[i] = g_mymac[i];
         goto out;
      }
      if (oid == OID_802_11_BSSID_LIST) {
         if (!g_hw_ready) { st = NDIS_STATUS_ADAPTER_NOT_READY; goto out; }
         if (dlen < 8) { st = NDIS_STATUS_BUFFER_TOO_SHORT; olen = 8; goto out; }
         olen = build_bssid_list(dat, dlen);
         goto out;
      }
      if (oid == OID_802_11_RSSI) {
         if (!g_joined) { st = NDIS_STATUS_ADAPTER_NOT_READY; goto out; }
         val = (ULONG)(long)sta_rssi();
         goto put4;
      }
      if (oid == OID_802_11_BSSID) {
         if (!g_joined) { st = NDIS_STATUS_ADAPTER_NOT_READY; goto out; }
         olen = 6;
         if (dlen < 6) { st = NDIS_STATUS_BUFFER_TOO_SHORT; goto out; }
         for (i = 0; i < 6; i++)
            dat[i] = g_jbssid[i];
         goto out;
      }
      if (oid == OID_802_11_SSID) {
         olen = 36;
         if (dlen < 36) { st = NDIS_STATUS_BUFFER_TOO_SHORT; goto out; }
         rt_setmem(dat, 0, 36);
         if (g_joined) {
            wr32(dat, (ULONG)g_jslen);
            for (i = 0; i < g_jslen; i++)
               dat[4 + i] = g_jssid[i];
         }
         goto out;
      }
      if (oid == OID_802_11_ASSOCIATION_INFORMATION) {
         USHORT rq = g_joined ? g_jreqlen : 0;
         USHORT rs = g_joined ? g_jreslen : 0;
         USHORT tot = (USHORT)(40 + rq + rs);

         olen = tot;
         if (dlen < tot) { st = NDIS_STATUS_BUFFER_TOO_SHORT; goto out; }
         rt_setmem(dat, 0, tot);
         wr32(dat + 0, (ULONG)tot);
         wr32(dat + 16, (ULONG)rq);
         wr32(dat + 20, 40UL);
         wr32(dat + 32, (ULONG)rs);
         wr32(dat + 36, (ULONG)(40 + rq));
         if (g_joined) {
            dat[4] = 7;
            dat[6] = 0x31; dat[7] = 0x04;
            dat[8] = 10;
            for (i = 0; i < 6; i++)
               dat[10 + i] = g_jbssid[i];
            dat[24] = 7;
            dat[26] = (UCHAR)(g_jcaps & 0xFF); dat[27] = (UCHAR)(g_jcaps >> 8);
            dat[30] = (UCHAR)(g_jaid & 0xFF);  dat[31] = (UCHAR)(g_jaid >> 8);
            for (i = 0; i < rq; i++)
               dat[40 + i] = g_jreq[i];
            for (i = 0; i < rs; i++)
               dat[40 + rq + i] = g_jres[i];
         }
         goto out;
      }
      if (oid == OID_802_11_POWER_MODE)        { val = 0UL; goto put4; }
      if (oid == OID_GEN_HARDWARE_STATUS)      { val = g_hw_ready ? 0UL : 1UL; goto put4; }
      if (oid == OID_GEN_MEDIA_SUPPORTED || oid == OID_GEN_MEDIA_IN_USE) { val = 0UL; goto put4; }
      if (oid == OID_GEN_MAXIMUM_FRAME_SIZE)   { val = 1500UL; goto put4; }
      if (oid == OID_GEN_LINK_SPEED) {
         val = g_jht ? (g_j80 ? 4333000UL : (g_j40 ? 1500000UL : 722000UL)) : 540000UL;
         if (g_jht && g_jnss >= 2)
            val += val;
         goto put4;
      }
      if (oid == OID_GEN_MEDIA_CONNECT_STATUS)   { val = g_joined ? 0UL : 1UL; goto put4; }
      if (oid == OID_802_11_NETWORK_TYPE_IN_USE) { val = ch_nettype(g_jch); goto put4; }
      if (oid == OID_GEN_VENDOR_ID) {
         olen = 4;
         if (dlen < 4) { st = NDIS_STATUS_BUFFER_TOO_SHORT; goto out; }
         dat[0] = hw_vendor_oui(0); dat[1] = hw_vendor_oui(1); dat[2] = hw_vendor_oui(2); dat[3] = 0x00;
         goto out;
      }
      if (oid == OID_GEN_DRIVER_VERSION) {
         olen = 2;
         if (dlen < 2) { st = NDIS_STATUS_BUFFER_TOO_SHORT; goto out; }
         dat[0] = 0x01; dat[1] = 0x00;
         goto out;
      }
      if (oid == OID_GEN_VENDOR_DESCRIPTION) {
         olen = sizeof(g_desc);
         if (dlen < sizeof(g_desc)) { st = NDIS_STATUS_BUFFER_TOO_SHORT; goto out; }
         for (i = 0; i < sizeof(g_desc); i++)
            dat[i] = (UCHAR)g_desc[i];
         goto out;
      }
      if (oid == OID_802_11_CONFIGURATION) {
         olen = 32;
         if (dlen < 32) { st = NDIS_STATUS_BUFFER_TOO_SHORT; goto out; }
         rt_setmem(dat, 0, 32);
         wr32(dat + 0, 32UL);
         wr32(dat + 4, 100UL);
         wr32(dat + 12, ch_khz(g_jch ? g_jch : 1));
         wr32(dat + 16, 16UL);
         goto out;
      }
      note_unsupp(0, oid);
      st = NDIS_STATUS_NOT_SUPPORTED;
      goto out;
   }

   /* SET */
   if (oid == OID_802_11_BSSID_LIST_SCAN) {
      if (!g_hw_ready) { st = NDIS_STATUS_ADAPTER_NOT_READY; goto out; }
      if (!g_joined && !(g_nnet && g_scan_end && (long)(dd_ms() - g_scan_end) < 4000L)) {
         g_scanning = 1;
         sta_age();
         if (hw_scan() != 0)
            tstr("[scan failed]");
         g_scan_end = dd_ms();
         g_scanning = 0;
      }
      goto out;
   }
   if (oid == OID_802_11_INFRASTRUCTURE_MODE) { if (dlen >= 4) g_infra = rd32(dat); goto out; }
   if (oid == OID_802_11_AUTHENTICATION_MODE) { if (dlen >= 4) { g_authmode = rd32(dat); seclog(0x18UL, g_authmode); } goto out; }
   if (oid == OID_802_11_ENCRYPTION_STATUS)   { if (dlen >= 4) { g_encstat = rd32(dat); seclog(0x05UL, g_encstat); } goto out; }
   if (oid == OID_802_11_BSSID) {
      if (dlen >= 6) {
         g_wany = 1;
         for (i = 0; i < 6; i++) {
            g_wbssid[i] = dat[i];
            if (dat[i] != 0xFF) g_wany = 0;
         }
      }
      goto out;
   }
   if (oid == OID_802_11_POWER_MODE || oid == OID_802_11_PRIVACY_FILTER ||
       oid == OID_802_11_PMKID || oid == OID_GEN_CURRENT_PACKET_FILTER || oid == OID_802_3_MULTICAST_LIST)
      goto out;
   if (oid == OID_802_11_DISASSOCIATE) {
      g_pj = 0;
      sta_leave();
      goto out;
   }
   if (oid == OID_802_11_SSID) {
      ULONG sl = (dlen >= 4) ? rd32(dat) : 0UL;
      USHORT open;

      if (sl == 0UL) { g_pj = 0; sta_leave(); goto out; }
      if (dlen < 36 || sl > 32UL) { sta_leave(); st = NDIS_STATUS_FAILURE; goto out; }
      for (i = 0; i < (USHORT)sl; i++)
         if (dat[4 + i] < 0x20)
            break;
      if (i < (USHORT)sl) {
         g_pj = 0;
         sta_leave();
         goto out;
      }
      open = (USHORT)((g_authmode == 0UL || g_authmode == 2UL) && g_encstat == 1UL);
      if (!open && ((g_authmode != 7UL && g_authmode != 4UL) || (g_encstat != 6UL && g_encstat != 4UL))) {
         g_jfail = 6;
         st = NDIS_STATUS_FAILURE;
         goto out;
      }
      sta_set_want(dat + 4, (UCHAR)sl, open);
      if (g_joined) {
         sta_leave();
         g_pj_due = dd_ms() + 1500UL;
         g_pj = 1;
         goto out;
      }
      g_pj = 0;
      if (sta_join(g_wany ? NULL : g_wbssid, g_wany))
         st = NDIS_STATUS_FAILURE;
      goto out;
   }
   if (oid == OID_802_11_ADD_KEY) {
      ULONG ki, kl;

      if (dlen < 48) { st = NDIS_STATUS_BUFFER_TOO_SHORT; goto out; }
      ki = rd32(dat + 4);
      kl = rd32(dat + 8);
      if (kl != 16UL) { st = NDIS_STATUS_NOT_SUPPORTED; goto out; }
      if (sta_key_add(dat + 32, 16, (USHORT)((ki & 0x40000000UL) ? 1 : 0), (UCHAR)(ki & 0xFFUL)))
         st = NDIS_STATUS_FAILURE;
      goto out;
   }
   if (oid == OID_802_11_REMOVE_KEY) {
      ULONG ki;

      if (dlen < 8) { st = NDIS_STATUS_BUFFER_TOO_SHORT; goto out; }
      ki = rd32(dat + 4);
      sta_key_remove((USHORT)((ki & 0x40000000UL) ? 1 : 0), (UCHAR)(ki & 0xFFUL));
      goto out;
   }

unsupp:
   note_unsupp(is_set, oid);
   st = NDIS_STATUS_NOT_SUPPORTED;
   goto out;

put4:
   olen = 4;
   if (dlen < 4) { st = NDIS_STATUS_BUFFER_TOO_SHORT; goto out; }
   wr32(dat, val);

out:
   *out_st  = st;
   *out_len = olen;
}

/* The reads while a scan runs (no nic_lock): one buffer, a spinlock of its own. Not on the stack: MAC32 ops run on a 4 KB kernel stack. */
static UCHAR  g_fast_buf[512];
static USHORT g_fast_lk;

void dd_genmac_ioctl(RP_GENIOCTL *rp)
{
   ULONG  par[4];
   void  *par_flat, *dat_flat = NULL;
   ULONG  oid, st = NDIS_STATUS_SUCCESS, olen = 0;
   USHORT dlen, par_sz;
   UCHAR *kbuf;
   int    fast, is_set;

   g_ioctl_n++;
   if (rp->Category != GENMAC_CATEGORY ||
       (rp->Function != GENMAC_OID_GET && rp->Function != GENMAC_OID_SET)) {
      g_bad_n++;
      g_bad_cf = (USHORT)((rp->Category << 8) | rp->Function);
      rp->rph.Status |= STDON | STERR | ERROR_I24_BAD_COMMAND;
      return;
   }
   if (!FP16_VALID(rp->ParmPacket) || rp->ParmLen < 12) {
      rp->rph.Status |= STDON | STERR | ERROR_I24_GEN_FAILURE;
      return;
   }
   par_flat = (void *)KernSelToFlat(rp->ParmPacket);
   par_sz   = (rp->ParmLen >= 16) ? 16 : 12;
   if (!par_flat || KernCopyIn(par, par_flat, par_sz) != 0) {
      rp->rph.Status |= STDON | STERR | ERROR_I24_GEN_FAILURE;
      return;
   }

   dlen = rp->DataLen;
   if (!FP16_VALID(rp->DataPacket)) {
      dlen = 0;
   } else {
      dat_flat = (void *)KernSelToFlat(rp->DataPacket);
      if (!dat_flat) {
         rp->rph.Status |= STDON | STERR | ERROR_I24_GEN_FAILURE;
         return;
      }
      if (par[1] > (ULONG)dlen && par[1] <= sizeof(g_ioctl_buf))
         dlen = (USHORT)par[1];
      if (dlen > sizeof(g_ioctl_buf))
         dlen = (USHORT)sizeof(g_ioctl_buf);
   }

   oid    = par[0];
   is_set = (rp->Function == GENMAC_OID_SET);
   fast   = (g_scanning && g_hw_ready && !is_set && oid != OID_802_11_BSSID_LIST);

   if (fast) {
      if (dlen > sizeof(g_fast_buf))
         dlen = (USHORT)sizeof(g_fast_buf);
      rt_lock_acquire(&g_fast_lk, 6);
      kbuf = g_fast_buf;
   } else {
      nic_lock();
      kbuf = g_ioctl_buf;
      if (is_set && dlen && KernCopyIn(kbuf, dat_flat, dlen) != 0) {
         nic_unlock();
         rp->rph.Status |= STDON | STERR | ERROR_I24_GEN_FAILURE;
         return;
      }
      if (!g_hw_ready && !g_hw_failed && g_fwblob.done && (!hw_pnvm_name() || g_pnvmblob.done))
         hw_up();
      if (g_hw_ready) {
         boot_attach_irq();
         hw_service();
         sta_poll();
         if (g_pj && !g_scanning && (long)(dd_ms() - g_pj_due) >= 0L) {
            g_pj = 0;
            if (!g_joined)
               sta_join(g_wany ? NULL : g_wbssid, g_wany);
         }
      }
   }

   oid_request(is_set, oid, kbuf, dlen, &st, &olen);

   {
      USHORT k = (USHORT)(g_oidlog_n % OIDLOG_N);

      g_oidlog[k]     = oid;
      g_oidlog_st[k]  = st;
      g_oidlog_set[k] = (UCHAR)is_set;
      g_oidlog_n++;
   }

   if (!is_set && dat_flat && olen > 0 && st == NDIS_STATUS_SUCCESS) {
      USHORT copy_n = (olen < (ULONG)dlen) ? (USHORT)olen : dlen;

      if (copy_n && KernCopyOut(dat_flat, kbuf, copy_n) != 0) {
         if (!fast)
            nic_unlock();
         else
            rt_lock_release(&g_fast_lk);
         rp->rph.Status |= STDON | STERR | ERROR_I24_GEN_FAILURE;
         return;
      }
   }

   if (!fast)
      nic_unlock();
   else
      rt_lock_release(&g_fast_lk);

   par[1] = st;
   par[2] = olen;
   if (par_sz >= 16)
      par[3] = st;
   if (KernCopyOut(par_flat, par, par_sz) != 0) {
      rp->rph.Status |= STDON | STERR | ERROR_I24_GEN_FAILURE;
      return;
   }
   rp->rph.Status |= STDON;
}

void dd_shutdown(void)
{
   if (g_hw_ready || g_hw_state) {
      nic_lock();
      hw_down();
      nic_unlock();
   }
   irq_unhook();
}
