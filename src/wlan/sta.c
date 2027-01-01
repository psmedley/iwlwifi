/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * sta.c - the chip-independent station: scan table, join (authentication, association), leave, keys, the EAPOL
 * queue for wpa_supplicant and the conversion between Ethernet frames (NDIS) and 802.11 data frames.
 *
 * Derived from ath_sta.c of the QCA6174 driver (github.com/psmedley/qca6174). On Linux this is mac80211's job; the chip
 * back end (hw.h) only provides the firmware side: being on the AP's channel with a station entry for it
 * (hw_join_prepare), sending frames, and the post-association setup (hw_join_complete).
 *
 * All of it runs in the GenMAC request path (task time, under nic_lock) and may block in hw_wait(), except
 * sta_rx_frame()/sta_beacon(), which run in the service path (task time, never blocking).
 */
#include "drv.h"

net_t  g_net[NET_MAX];
USHORT g_nnet;
USHORT g_joined, g_authorized, g_ptk_on, g_open_net;
UCHAR  g_jbssid[6], g_jssid[32], g_jslen, g_jch;
USHORT g_jfail;
ULONG  g_jt[10];                                          /* join timing, ms since the join began: auth tries 1..6 (end of each wait), then the tx_auth return of try 1 */
USHORT g_jt_ret[10];                                      /* hw_wait's result per try: 0 = flag set, else timeout/error */
USHORT g_lost_reason = 0xFFFF;
ULONG  g_lost_ms, g_dlog_ms[8];
UCHAR  g_dlog_fc[8];
USHORT g_dlog_rs[8], g_dlog_n;
UCHAR  g_lost_fc;
UCHAR  g_jreq[200], g_jres[160];
USHORT g_jreqlen, g_jreslen, g_jcaps, g_jaid, g_jbcn, g_jdtim;
UCHAR  g_jht, g_jht_mcs[2], g_jrates[12];
UCHAR  g_j40, g_jsco, g_jnss = 1;
UCHAR  g_j80, g_jcf0, g_jvrx[2], g_jvsgi80, g_jvexp;
USHORT g_jnrates;
UCHAR  g_forceband, g_forcech, g_maxw = 2, g_maxnss = 2;      /* MAXWIDTH: 0 = 20, 1 = 40, 2 = 80 MHz (VHT)                  */
USHORT g_link_lost, g_ap_dropped;               /* g_ap_dropped: the AP sent a deauthentication / disassociation (a beacon must not clear it) */
net_t *g_jnet;
USHORT g_rx_mgmt[16];
UCHAR  g_jcap[8][20];                                   /* frames seen while a join is in progress: fc0 fc1 chan rssi len(2) a1(6) a2(6) (not beacons / probe responses) */
UCHAR g_probetest;
USHORT g_joff, g_juni, g_pjoin, g_jcap_n, g_jcap_bcn, g_jcap_all, g_jcap_ctl, g_jcap_tous, g_prsp24, g_prsp5;
USHORT g_rx_8023, g_tx_8023;
USHORT g_rx_eapol, g_rx_ndis, g_rx_nobuf, g_rx_data, g_rx_drop[8], g_tx_data, g_tx_busy;
USHORT g_rx_swdec, g_rx_swdecfail;
static UCHAR  g_sw_gtk[4][16], g_sw_gtk_ok[4];
static UCHAR  g_sw_ptk[16], g_sw_ptk_ok;

static USHORT g_auth_rx, g_auth_status, g_assoc_rx, g_assoc_status, g_assoc_aid, g_assoc_caps, g_assoc_reslen;
static UCHAR  g_assoc_res[192];
static UCHAR  g_want_ssid[33];
static UCHAR  g_want_len;
static USHORT g_want_open;
static UCHAR  g_target[6];
static USHORT g_joining, g_prepared, g_seq;
static UCHAR  g_frame[300];
static UCHAR  g_hdr[26];


static int mac_eq(UCHAR FAR *a, UCHAR FAR *b)
{
   return fmemeq(a, b, 6);
}

/* The element with this id in a block of information elements, or NULL. */
static UCHAR FAR *find_ie(UCHAR FAR *b, USHORT len, UCHAR id)
{
   USHORT pos = 0;

   while ((USHORT)(pos + 2) <= len) {
      if ((USHORT)(pos + 2 + b[pos + 1]) > len)
         break;
      if (b[pos] == id)
         return b + pos;
      pos = (USHORT)(pos + 2 + b[pos + 1]);
   }
   return 0;
}

/* The WMM element (vendor specific, OUI 00:50:F2, type 2) */
static UCHAR FAR *find_wmm(UCHAR FAR *b, USHORT len)
{
   USHORT pos = 0;

   while ((USHORT)(pos + 2) <= len) {
      UCHAR l = b[pos + 1];

      if ((USHORT)(pos + 2 + l) > len)
         break;
      if (b[pos] == 221 && l >= 7 && b[pos + 2] == 0x00 && b[pos + 3] == 0x50 && b[pos + 4] == 0xF2 &&
          b[pos + 5] == 2)
         return b + pos;
      pos = (USHORT)(pos + 2 + l);
   }
   return 0;
}

/* ---- scan table ------------------------------------------------------------------------------------- */
void sta_scan_clear(void)
{
   g_nnet = 0;
}

/* Drop entries not heard for 30 s (the table is not cleared at a scan: the joined AP must stay in it). */
void sta_age(void)
{
   USHORT k = 0, i;
   ULONG  now = dd_ms();

   for (i = 0; i < g_nnet; i++) {
      if ((long)(now - g_net[i].seen) > 30000L && !(g_joined && mac_eq(g_net[i].bssid, g_jbssid)))
         continue;
      if (k != i)
         g_net[k] = g_net[i];
      k++;
   }
   g_nnet = k;
   if (g_jnet && !g_joined && !g_joining)
      g_jnet = 0;
}

/* f: beacon or probe response (24-byte header); chan: the channel the frame was received on */
void sta_beacon(UCHAR FAR *f, USHORT len, USHORT chan, short rssi, ULONG rxtime)
{
   UCHAR FAR *bssid = f + 16;
   UCHAR FAR *body = f + 24;
   UCHAR FAR *e;
   USHORT blen, k, i, slot;
   net_t *n;

   if (len < 24 + 12)
      return;
   blen = (USHORT)(len - 24);
   e = find_ie(body + 12, (USHORT)(blen - 12), 3);       /* DS parameter set: more reliable than the rx channel */
   if (e && e[1] == 1)
      chan = e[2];
   slot = 0xFFFF;
   for (k = 0; k < g_nnet; k++)
      if (mac_eq(bssid, g_net[k].bssid)) { slot = k; break; }
   if (slot == 0xFFFF) {
      if (g_nnet < NET_MAX)
         slot = g_nnet++;
      else {
         slot = 0;
         for (k = 1; k < NET_MAX; k++)
            if (g_net[k].rssi < g_net[slot].rssi)
               slot = k;
         if (g_net[slot].rssi > rssi)
            return;
      }
   }
   n = &g_net[slot];
   if (n == g_jnet && (g_joining || g_joined) && !mac_eq(n->bssid, bssid))
      return;
   fmemcpy(n->bssid, bssid, 6);
   n->ch = (UCHAR)chan;
   n->rssi = (signed char)(rssi < -127 ? -127 : (rssi > 0 ? 0 : rssi));
   n->sec = (UCHAR)((body[10] & 0x10) ? 1 : 0);
   n->tsf_lo = get32(body);
   n->tsf_hi = get32(body + 4);
   n->rx_time = rxtime;
   e = find_ie(body + 12, (USHORT)(blen - 12), 45);       /* HT capabilities                                 */
   n->htc = (UCHAR)(e && e[1] >= 26);
   n->ht_mcs[0] = n->htc ? e[2 + 3] : 0;
   n->ht_mcs[1] = n->htc ? e[2 + 4] : 0;
   n->ht40 = (UCHAR)(n->htc ? ((e[2] >> 1) & 1) : 0);
   e = find_ie(body + 12, (USHORT)(blen - 12), 61);       /* HT operation                                    */
   n->htw = n->sco = 0;
   if (e && e[1] >= 22) {
      n->sco = (UCHAR)(e[3] & 3);
      n->htw = (UCHAR)((e[3] >> 2) & 1);
   }
   e = find_ie(body + 12, (USHORT)(blen - 12), 191);      /* VHT capabilities                                */
   n->vht = (UCHAR)(e && e[1] >= 12);
   n->vhtw = n->vcf0 = 0;
   e = find_ie(body + 12, (USHORT)(blen - 12), 192);      /* VHT operation: width 1 = 80 MHz, centre channel */
   if (n->vht && e && e[1] >= 5 && e[2] == 1) {
      n->vhtw = 1;
      n->vcf0 = e[3];
   }
   n->wmm = (UCHAR)(find_wmm(body + 12, (USHORT)(blen - 12)) != 0);
   n->len = 0;
   e = find_ie(body + 12, (USHORT)(blen - 12), 0);
   if (e && e[1] <= 32) {
      n->len = e[1];
      for (i = 0; i < n->len; i++)
         n->ssid[i] = (char)e[2 + i];
   }
   n->ielen = (blen > NET_IE_MAX) ? NET_IE_MAX : blen;
   fmemcpy((UCHAR FAR *)n->ie, body, n->ielen);
   n->seen = dd_ms();
}

/* Security elements in the stored beacon of net i: bit 0 RSN (48), bit 1 WPA vendor element (221, 00:50:F2 type 1), bit 2 truncated. */
USHORT sta_net_sec(USHORT i)
{
   net_t *n = &g_net[i];
   USHORT pos, r = 0;

   if (n->ielen >= NET_IE_MAX)
      r |= 4;
   for (pos = 12; (USHORT)(pos + 2) <= n->ielen; pos = (USHORT)(pos + 2 + n->ie[pos + 1])) {
      if ((USHORT)(pos + 2 + n->ie[pos + 1]) > n->ielen)
         break;
      if (n->ie[pos] == 48)
         r |= 1;
      if (n->ie[pos] == 221 && n->ie[pos + 1] >= 4 && n->ie[pos + 2] == 0x00 && n->ie[pos + 3] == 0x50 &&
          n->ie[pos + 4] == 0xF2 && n->ie[pos + 5] == 1)
         r |= 2;
   }
   return r;
}

short sta_rssi(void)
{
   USHORT k;

   for (k = 0; k < g_nnet; k++)
      if (mac_eq(g_net[k].bssid, g_jbssid))
         return g_net[k].rssi;
   return -70;
}

/* ---- what to join ---------------------------------------------------------------------------------- */
void sta_set_want(UCHAR FAR *ssid, UCHAR len, USHORT open)
{
   if (len > 32)
      len = 32;
   fmemcpy((UCHAR FAR *)g_want_ssid, ssid, len);
   g_want_ssid[len] = 0;
   g_want_len = len;
   g_want_open = open;
}

static int ssid_match(net_t *n)
{
   if (!g_want_len || n->len != g_want_len)
      return 0;
   return fmemeq((UCHAR FAR *)n->ssid, (UCHAR FAR *)g_want_ssid, g_want_len);
}

/* ---- management frames ------------------------------------------------------------------------------ */
static const UCHAR g_rates24[12] = { 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24, 0x30, 0x48, 0x60, 0x6C };
static const UCHAR g_rates5[8]   = { 0x8C, 0x12, 0x98, 0x24, 0xB0, 0x48, 0x60, 0x6C };
/* RSN element: version 1, group CCMP, 1 pairwise CCMP, 1 AKM PSK, no capabilities (WPA2-PSK / CCMP only) */
static const UCHAR g_rsn[22] = { 0x30, 0x14, 0x01, 0x00, 0x00, 0x0F, 0xAC, 0x04, 0x01, 0x00, 0x00, 0x0F,
                                 0xAC, 0x04, 0x01, 0x00, 0x00, 0x0F, 0xAC, 0x02, 0x00, 0x00 };
/* WMM information element: version 1, QoS info 0 (no U-APSD) */
static const UCHAR g_wmm_ie[9] = { 221, 7, 0x00, 0x50, 0xF2, 0x02, 0x00, 0x01, 0x00 };
/* HT capabilities: 20 MHz only, short GI 20, SM power save disabled; A-MPDU 64 KB, no density limit;
 * rx MCS 0-7 (byte 1 = MCS 8-15 is set for a two-stream radio) */
static const UCHAR g_htcap[28] = { 45, 26, 0x2C, 0x00, 0x03,
                                   0xFF, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                   0, 0, 0, 0, 0, 0, 0 };

static void seq_put(UCHAR FAR *h)
{
   USHORT fl = rt_irq_save(), q;

   g_seq = (USHORT)((g_seq + 1) & 0x0FFF);
   q = g_seq;
   rt_irq_restore(fl);
   h[22] = (UCHAR)(q << 4);                            /* sequence control: number << 4                      */
   h[23] = (UCHAR)(q >> 4);
}

static void mgmt_hdr(UCHAR fc0)
{
   rt_setmem((PVOID)g_frame, 0, 24);
   g_frame[0] = fc0;
   fmemcpy((UCHAR FAR *)g_frame + 4, (UCHAR FAR *)g_target, 6);   /* DA = AP                                    */
   fmemcpy((UCHAR FAR *)g_frame + 10, (UCHAR FAR *)g_mymac, 6);   /* SA = us                                    */
   fmemcpy((UCHAR FAR *)g_frame + 16, (UCHAR FAR *)g_target, 6);  /* BSSID                                      */
   seq_put((UCHAR FAR *)g_frame);
}

static int tx_auth(void)
{
   mgmt_hdr(0xB0);
   g_frame[24] = g_frame[25] = 0;                      /* algorithm: open system                            */
   g_frame[26] = 1; g_frame[27] = 0;                   /* transaction sequence 1                            */
   g_frame[28] = g_frame[29] = 0;                      /* status                                            */
   return hw_mgmt_tx((UCHAR FAR *)g_frame, 30);
}

/* PROBETEST = 1 diagnostic: a unicast probe request to the AP sent by the host transmit path (the way the authentication goes out):
 * does the AP answer a host-sent frame? Answers are counted in g_pjoin. */
static int tx_probe(net_t *n)
{
   USHORT i, k = 24;
   UCHAR  hi = (UCHAR)(n->ch > 14);

   mgmt_hdr(0x40);
   g_frame[k++] = 0;  g_frame[k++] = n->len;
   for (i = 0; i < n->len; i++)
      g_frame[k++] = (UCHAR)n->ssid[i];
   g_frame[k++] = 1;  g_frame[k++] = 8;
   for (i = 0; i < 8; i++)
      g_frame[k++] = hi ? g_rates5[i] : g_rates24[i];
   return hw_mgmt_tx((UCHAR FAR *)g_frame, k);
}

static int tx_deauth(void)
{
   mgmt_hdr(0xC0);
   g_frame[24] = 3;                                    /* reason 3: leaving                                 */
   g_frame[25] = 0;
   return hw_mgmt_tx((UCHAR FAR *)g_frame, 26);
}

/* ---- receive aggregation (A-MPDU, block-ack sessions) ---------------------------------------------------------
 * The AP asks for a session with an ADDBA request (action frame, category 3). We accept it: the firmware is told
 * (hw_ba_start) so that it answers the AP's aggregates with block acks, and the frames of that TID are put back in
 * sequence-number order here, in a reorder buffer (mac80211 ieee80211_sta_manage_reorder_buf, which iwm also leaves
 * to net80211 for this firmware). A frame that is missing for BA_HOLD_MS is skipped. Frames are held as Ethernet
 * frames in DMA memory (allocated at join time: the receive path must not allocate). */
#define BA_N        2                                   /* sessions at once                                   */
#define BA_WIN      64                                  /* window: a power of two (the slot of a number is sn % win) */
#define BA_SLOT     1520
#define BA_HOLD_MS  100

typedef struct {
   UCHAR  active, tid;
   USHORT win, head, stored;                            /* head: the next sequence number to hand on          */
   USHORT len[BA_WIN];                                  /* 0 = slot free                                      */
   ULONG  stamp[BA_WIN];
} ba_t;

static void atx_tick(void);                             /* transmit aggregation, below                         */
static ba_t   g_ba[BA_N];
static DMA    g_ba_buf[BA_N];
static UCHAR  g_ba_buf_ok[BA_N];
UCHAR  g_ampdu = 1;
USHORT g_ba_why_nobuf, g_ba_why_hw;                     /* why ADDBA requests were refused: no session or buffer / the back end said no */
USHORT g_ba_started, g_ba_refused, g_ba_stopped, g_ba_rel, g_ba_old, g_ba_dup, g_ba_to, g_ba_max, g_ba_direct;

static void rx_eth(UCHAR FAR *eth, USHORT len);

static USHORT sn_sub(USHORT a, USHORT b)  { return (USHORT)((a - b) & 0x0FFF); }
static int    sn_less(USHORT a, USHORT b) { return sn_sub(a, b) > 2048; }

static UCHAR FAR *ba_slot(USHORT bi, USHORT idx)
{
   return DPTR(g_ba_buf[bi]) + (ULONG)idx * BA_SLOT;
}

/* Buffers for the sessions: called at the end of a join (request path). */
static void ba_alloc(void)
{
   USHORT i;

   for (i = 0; i < BA_N; i++)
      if (!g_ba_buf_ok[i] && dma_big_alloc((ULONG)BA_WIN * BA_SLOT, 4096, &g_ba_buf[i]) == 0)
         g_ba_buf_ok[i] = 1;
}

static void ba_out(USHORT bi, ba_t *b, USHORT idx)      /* hand a held frame to the stack                      */
{
   USHORT l = b->len[idx];

   b->len[idx] = 0;
   b->stored--;
   g_ba_rel++;
   rx_eth(ba_slot(bi, idx), l);
}

static void ba_release_to(USHORT bi, ba_t *b, USHORT newhead)   /* everything below newhead, in order            */
{
   while (b->head != newhead) {
      USHORT idx = (USHORT)(b->head % b->win);

      if (b->len[idx])
         ba_out(bi, b, idx);
      b->head = (USHORT)((b->head + 1) & 0x0FFF);
   }
}

static void ba_release_consec(USHORT bi, ba_t *b)       /* the frames that are now in sequence                  */
{
   while (b->stored) {
      USHORT idx = (USHORT)(b->head % b->win);

      if (!b->len[idx])
         break;
      ba_out(bi, b, idx);
      b->head = (USHORT)((b->head + 1) & 0x0FFF);
   }
}

static void ba_input(USHORT bi, ba_t *b, USHORT sn, UCHAR FAR *eth, USHORT len)
{
   USHORT idx;

   if (sn_less(sn, b->head)) {                          /* behind the window: a duplicate                      */
      g_ba_old++;
      return;
   }
   if (!sn_less(sn, (USHORT)((b->head + b->win) & 0x0FFF)))   /* beyond the window: move it, handing on what falls off */
      ba_release_to(bi, b, (USHORT)((sn - b->win + 1) & 0x0FFF));
   idx = (USHORT)(sn % b->win);
   if (b->len[idx]) {
      g_ba_dup++;
      return;
   }
   if (sn == b->head && !b->stored) {                   /* in order and nothing held: no need to keep it       */
      b->head = (USHORT)((b->head + 1) & 0x0FFF);
      g_ba_direct++;
      rx_eth(eth, len);
      return;
   }
   fmemcpy(ba_slot(bi, idx), eth, len);
   b->len[idx] = len;
   b->stamp[idx] = dd_ms();
   b->stored++;
   if (b->stored > g_ba_max)
      g_ba_max = b->stored;
   ba_release_consec(bi, b);
}

/* Service path, after every run: a frame that has waited too long for the ones before it is handed on anyway
 * (with everything before it), until what is still held has not waited long enough. */
void sta_rx_tick(void)
{
   USHORT i, k, idx;
   ULONG  now = 0;

   atx_tick();

   for (i = 0; i < BA_N; i++) {
      ba_t *b = &g_ba[i];

      while (b->active && b->stored) {
         if (!now)
            now = dd_ms();
         for (k = 0; k < b->win; k++) {                 /* the held frame with the lowest sequence number       */
            idx = (USHORT)(((b->head + k) & 0x0FFF) % b->win);
            if (b->len[idx])
               break;
         }
         if (k == b->win || (long)(now - b->stamp[idx]) <= (long)BA_HOLD_MS)
            break;
         ba_release_to(i, b, (USHORT)((b->head + k + 1) & 0x0FFF));
         ba_release_consec(i, b);
         g_ba_to++;
      }
   }
}

static void ba_flush(USHORT bi, ba_t *b)                /* hand on everything held, in order, and close         */
{
   if (b->stored)
      ba_release_to(bi, b, (USHORT)((b->head + b->win) & 0x0FFF));
   b->active = 0;
}

static void ba_reset_all(void)                          /* the link is gone: nothing to hand on                */
{
   USHORT i, k;

   for (i = 0; i < BA_N; i++) {
      g_ba[i].active = 0;
      g_ba[i].stored = 0;
      for (k = 0; k < BA_WIN; k++)
         g_ba[i].len[k] = 0;
   }
}

static int ba_find(UCHAR tid)
{
   USHORT i;

   for (i = 0; i < BA_N; i++)
      if (g_ba[i].active && g_ba[i].tid == tid)
         return (int)i;
   return -1;
}

/* Firmware BAR_FRAME_RELEASE (0xC2): advance the RX reorder window to nssn immediately (avoid 100 ms stall). */
void sta_ba_release(UCHAR tid, USHORT nssn)
{
   int bi = ba_find(tid);

   if (bi < 0)
      return;
   if (!sn_less(nssn, g_ba[bi].head)) {
      ba_release_to((USHORT)bi, &g_ba[bi], nssn);
      ba_release_consec((USHORT)bi, &g_ba[bi]);
   }
}

/* ADDBA response (action 1): body = dialog token, status, BA parameters, timeout (the request's, as mac80211 does) */
static void tx_addba_resp(UCHAR FAR *req, USHORT status, USHORT params)
{
   static UCHAR f[33];                                 /* service path: not g_frame (the request path's)     */

   rt_setmem((PVOID)f, 0, sizeof(f));
   f[0] = 0xD0;
   fmemcpy((UCHAR FAR *)f + 4, (UCHAR FAR *)g_target, 6);
   fmemcpy((UCHAR FAR *)f + 10, (UCHAR FAR *)g_mymac, 6);
   fmemcpy((UCHAR FAR *)f + 16, (UCHAR FAR *)g_target, 6);
   seq_put((UCHAR FAR *)f);
   f[24] = 3;                                          /* category: block ack                               */
   f[25] = 1;                                          /* ADDBA response                                    */
   f[26] = req[24 + 2];                                /* dialog token                                      */
   put16((UCHAR FAR *)f + 27, status);
   put16((UCHAR FAR *)f + 29, params);
   f[31] = req[24 + 5]; f[32] = req[24 + 6];           /* timeout                                           */
   hw_mgmt_tx((UCHAR FAR *)f, 33);
}

static void ba_addba_request(UCHAR FAR *f, USHORT len)
{
   USHORT params, ssn, win, req;
   UCHAR  tid;
   int    bi;
   ba_t  *b;

   if (len < 24 + 9 || g_ax_ba == 2)                    /* AX200BA = 2: no answer at all (diagnostic)          */
      return;
   params = get16(f + 27);                              /* A-MSDU 0, policy 1, TID 5..2, buffer size 15..6     */
   tid = (UCHAR)((params >> 2) & 0x0F);
   req = (USHORT)((params >> 6) & 0x03FF);
   ssn = (USHORT)(get16(f + 31) >> 4);
   bi = -1;
   if (g_ampdu && g_joined && g_jht && (params & 0x0002) && tid < 8) {
      bi = ba_find(tid);
      if (bi >= 0) {                                    /* the AP starts the session again                     */
         ba_flush((USHORT)bi, &g_ba[bi]);
         hw_ba_stop(tid);
      } else {
         USHORT i;

         for (i = 0; i < BA_N; i++)
            if (!g_ba[i].active && g_ba_buf_ok[i]) { bi = (int)i; break; }
      }
   }
   if (bi < 0) {                                        /* no (more) sessions: refuse, the AP sends single MPDUs */
      g_ba_refused++;
      g_ba_why_nobuf++;
      tx_addba_resp(f, 37, params);                     /* status 37: request declined                         */
      return;
   }
   win = req ? req : BA_WIN;
   if (win > BA_WIN)
      win = BA_WIN;
   while (win & (win - 1))                              /* a power of two                                      */
      win &= (USHORT)(win - 1);
   b = &g_ba[bi];
   if (hw_ba_start(tid, ssn, win)) {
      g_ba_refused++;
      g_ba_why_hw++;
      tx_addba_resp(f, 37, params);
      return;
   }
   b->tid = tid;
   b->win = win;
   b->head = ssn;
   b->stored = 0;
   rt_setmem((PVOID)b->len, 0, sizeof(b->len));
   b->active = 1;
   g_ba_started++;
   tx_addba_resp(f, 0, (USHORT)(0x0002 | (tid << 2) | (win << 6)));   /* immediate, no A-MSDU, our window     */
}

/* ---- transmit aggregation: the ADDBA request side (TID 0) -----------------------------------------------------
 * After a few dozen QoS data frames (a bulk transfer, not a ping) one ADDBA request goes out; an accepting response
 * hands TID 0 to the back end (hw_txagg_offer). A refusal or silence is retried much later. Built on the service
 * path (sta_rx_tick), not in the transmit path. */
#define ATX_IDLE   0
#define ATX_WAIT   1                                    /* request sent, waiting for the response               */
#define ATX_ON     2
UCHAR  g_aggtx = 1;
UCHAR  g_addbawin = 64;                                 /* PROTOCOL.INI ADDBAWIN: buffer size offered in our ADDBA request */
UCHAR  g_actlog[8][4];                                  /* the last action frames from the AP: category, action, token/first body byte, length */
USHORT g_actlog_n;
UCHAR  g_powersave;                                      /* PROTOCOL.INI POWERSAVE = 1                           */
UCHAR  g_ax_gtk = 2;
UCHAR  g_ax_ba = 1;
UCHAR  g_ax_qos = 1;
UCHAR  g_ax_mgmt = 1;                                   /* PROTOCOL.INI AX200MGMT: management frames keep an explicit legacy rate after association (Linux/OpenBSD) */
UCHAR  g_ax_tlc = 1;                                   /* PROTOCOL.INI AX200TLC                                */
UCHAR  g_rateadapt = 1;                                 /* PROTOCOL.INI RATEADAPT                               */
static UCHAR  g_atx, g_atx_pend, g_atx_tok;
static USHORT g_atx_cnt;
static ULONG  g_atx_t, g_atx_next;
UCHAR  g_ampdu_par;                                     /* the AP's HT capabilities A-MPDU parameters byte      */
USHORT g_atx_txfail, g_atx_req, g_atx_ok, g_atx_refused, g_atx_timeout, g_atx_delba, g_tx_qos;

static void atx_reset(void)
{
   g_atx = ATX_IDLE;
   g_atx_pend = 0;
   g_atx_cnt = 0;
   g_atx_next = 0;
}

static void atx_backoff(ULONG ms)
{
   g_atx = ATX_IDLE;
   g_atx_cnt = 0;
   g_atx_next = dd_ms() + ms;
   if (!g_atx_next)
      g_atx_next = 1;
}

UCHAR g_addba_dump[33];                                /* the last ADDBA request as handed to the back end (status text ADDBAREQ) */

static void tx_addba_req(void)
{
   static UCHAR f[33];

   rt_setmem((PVOID)f, 0, sizeof(f));
   f[0] = 0xD0;
   fmemcpy((UCHAR FAR *)f + 4, (UCHAR FAR *)g_target, 6);
   fmemcpy((UCHAR FAR *)f + 10, (UCHAR FAR *)g_mymac, 6);
   fmemcpy((UCHAR FAR *)f + 16, (UCHAR FAR *)g_target, 6);
   seq_put((UCHAR FAR *)f);
   f[24] = 3;                                          /* category: block ack                               */
   f[25] = 0;                                          /* ADDBA request                                     */
   g_atx_tok++;
   if (!g_atx_tok)
      g_atx_tok = 1;
   f[26] = g_atx_tok;
   put16((UCHAR FAR *)f + 27, (USHORT)(0x0002 | (0 << 2) | ((USHORT)(g_addbawin ? g_addbawin : 64) << 6)));   /* immediate BA, TID 0, 64 buffers   */
   put16((UCHAR FAR *)f + 31, (USHORT)(hw_qos_sn() << 4));                /* starting sequence number          */
   fmemcpy((UCHAR FAR *)g_addba_dump, (UCHAR FAR *)f, 33);
   if (hw_mgmt_tx((UCHAR FAR *)f, 33)) {                /* no free slot (the data queue is saturated during an upload): try again at the next tick */
      g_atx_txfail++;
      g_atx_pend = 1;
      return;
   }
   g_atx = ATX_WAIT;
   g_atx_t = dd_ms();
   g_atx_req++;
}

/* Service path, after every run. */
static void atx_tick(void)
{
   ULONG now;

   if (!g_joined || !g_jht || !g_aggtx) {
      return;
   }
   if (g_atx == ATX_ON && !hw_txagg_active()) {            /* the back end gave up (the normal queue never emptied) or failed: ask again later */
      atx_backoff(3000UL);
      return;
   }
   if (g_atx == ATX_WAIT) {
      if ((long)(dd_ms() - g_atx_t) > 1000L) {
         g_atx_timeout++;
         atx_backoff(10000UL);
      }
      return;
   }
   if (g_atx == ATX_IDLE && g_atx_pend) {
      g_atx_pend = 0;
      now = dd_ms();
      if (g_atx_next && (long)(now - g_atx_next) < 0)
         return;
      if (hw_txagg_ok()) {
         if (hw_txagg_in_hw()) {                        /* AX200/AX210 fw 77+: FW runs TX BA manager itself (TX_AMPDU_SETUP_IN_HW) */
            g_atx = ATX_ON;
            g_atx_ok++;
            hw_txagg_offer(0, (USHORT)(g_addbawin ? g_addbawin : 64));
         } else
            tx_addba_req();
      }
   }
}

static void atx_response(UCHAR FAR *f, USHORT len)   /* ADDBA response: token, status[2], params[2], timeout[2] */
{
   USHORT status, params;

   if (len < 24 + 9 || g_atx != ATX_WAIT || f[26] != g_atx_tok)
      return;
   status = get16(f + 27);
   params = get16(f + 29);
   if (status != 0 || ((params >> 2) & 0x0F) != 0) {
      g_atx_refused++;
      atx_backoff(60000UL);
      return;
   }
   g_atx = ATX_ON;
   g_atx_ok++;
   hw_txagg_offer(0, (USHORT)((params >> 6) & 0x03FF));
}

static void atx_delba(UCHAR FAR *f, USHORT len)
{
   USHORT params;

   if (len < 24 + 6)
      return;
   params = get16(f + 26);
   if ((params & 0x0800) || ((params >> 12) & 0x0F) != 0)   /* ours: initiator bit clear, TID 0                */
      return;
   if (g_atx == ATX_ON) {
      hw_txagg_stop(0);
      g_atx_delba++;
      atx_backoff(10000UL);
   }
}

static void ba_delba(UCHAR FAR *f, USHORT len)
{
   USHORT params;
   UCHAR  tid;
   int    bi;

   if (len < 24 + 6)
      return;
   params = get16(f + 26);                              /* initiator 11, TID 15..12                            */
   tid = (UCHAR)((params >> 12) & 0x0F);
   if (!(params & 0x0800))                              /* the AP deletes a session of ours as recipient: not ours */
      return;
   bi = ba_find(tid);
   if (bi >= 0) {
      ba_flush((USHORT)bi, &g_ba[bi]);
      hw_ba_stop(tid);
      g_ba_stopped++;
   }
}

static int tx_assoc(net_t *n)
{
   USHORT i, k = 24, cap;
   UCHAR  hi = (UCHAR)(n->ch > 14);

   mgmt_hdr(0x00);
   cap = (USHORT)(g_want_open ? 0x0021 : 0x0031);      /* ESS, [privacy], short preamble                    */
   if (!hi)
      cap |= 0x0400;                                   /* short slot time                                   */
   g_frame[k++] = (UCHAR)cap;
   g_frame[k++] = (UCHAR)(cap >> 8);
   g_frame[k++] = 10; g_frame[k++] = 0;                /* listen interval                                   */
   g_frame[k++] = 0;  g_frame[k++] = n->len;           /* SSID                                              */
   for (i = 0; i < n->len; i++)
      g_frame[k++] = (UCHAR)n->ssid[i];
   g_frame[k++] = 1;  g_frame[k++] = 8;                /* supported rates                                   */
   for (i = 0; i < 8; i++)
      g_frame[k++] = hi ? g_rates5[i] : g_rates24[i];
   if (!hi) {
      g_frame[k++] = 50; g_frame[k++] = 4;             /* extended supported rates                          */
      for (i = 8; i < 12; i++)
         g_frame[k++] = g_rates24[i];
   }
   if (!g_want_open)
      for (i = 0; i < 22; i++)
         g_frame[k++] = g_rsn[i];
   if (g_jht) {                                        /* after the RSN element, as mac80211 orders them     */
      for (i = 0; i < 28; i++)
         g_frame[k++] = g_htcap[i];
      if (g_hw_nss >= 2 && g_maxnss >= 2)
         g_frame[k - 28 + 6] = 0xFF;                   /* rx MCS 8-15                                        */
      if (g_j40)
         g_frame[k - 28 + 2] |= 0x42;                  /* supports 40 MHz, short GI 40                       */
      if (g_j80)
         g_frame[k - 28 + 2] |= 0x01;                  /* HT_CAP_LDPC_CODING (VHT-capable cards)             */
   }
   if (g_j80) {                                        /* VHT capabilities: 80 MHz, RX LDPC, SGI80, RX STBC 1SS, A-MPDU 1024 KB */
      UCHAR nss2 = (UCHAR)(g_hw_nss >= 2 && g_maxnss >= 2);

      g_frame[k++] = 191; g_frame[k++] = 12;
      g_frame[k++] = 0x30; g_frame[k++] = 0x01; g_frame[k++] = 0x80; g_frame[k++] = 0x03;   /* 3895, RXLDPC, SGI80, RXSTBC1, A-MPDU exp 7 */
      g_frame[k++] = (UCHAR)(nss2 ? 0xFA : 0xFE); g_frame[k++] = 0xFF;                 /* rx MCS 0-9 for 1 (2) streams */
      g_frame[k++] = 0; g_frame[k++] = 0;
      g_frame[k++] = (UCHAR)(nss2 ? 0xFA : 0xFE); g_frame[k++] = 0xFF;                 /* tx MCS map                    */
      g_frame[k++] = 0; g_frame[k++] = 0;
   }
   if (n->wmm)
      for (i = 0; i < 9; i++)
         g_frame[k++] = g_wmm_ie[i];
   g_jreqlen = (USHORT)(k - 28);                       /* what the supplicant reads back as request IEs     */
   if (g_jreqlen > sizeof(g_jreq))
      g_jreqlen = sizeof(g_jreq);
   fmemcpy((UCHAR FAR *)g_jreq, (UCHAR FAR *)g_frame + 28, g_jreqlen);
   return hw_mgmt_tx((UCHAR FAR *)g_frame, k);
}

/* A management frame that is not a beacon or probe response. Service path. */
static void sta_mgmt_rx(UCHAR FAR *f, USHORT len)
{
   UCHAR fc0 = f[0];
   USHORT n;

   if (!g_joining && !g_joined)
      return;
   if (!mac_eq(f + 10, (UCHAR FAR *)g_target))          /* sender must be the AP we talk to                  */
      return;
   g_rx_mgmt[(fc0 >> 4) & 15]++;
   if (fc0 == 0xB0 && len >= 30) {                       /* authentication                                    */
      if (f[26] == 2 && f[27] == 0) {                    /* transaction sequence 2                            */
         g_auth_status = get16(f + 28);
         g_auth_rx = 1;
      }
   } else if ((fc0 == 0x10 || fc0 == 0x30) && len >= 30) {   /* association / reassociation response          */
      g_assoc_caps   = get16(f + 24);
      g_assoc_status = get16(f + 26);
      g_assoc_aid    = (USHORT)(get16(f + 28) & 0x3FFF);
      n = (USHORT)(len - 30);
      if (n > sizeof(g_assoc_res))
         n = sizeof(g_assoc_res);
      fmemcpy((UCHAR FAR *)g_assoc_res, f + 30, n);
      g_assoc_reslen = n;
      g_assoc_rx = 1;
   } else if (fc0 == 0xC0 || fc0 == 0xA0) {              /* deauthentication / disassociation                 */
      g_lost_fc = fc0;
      g_lost_ms = dd_ms();
      g_dlog_ms[g_dlog_n & 7] = g_lost_ms;
      g_dlog_fc[g_dlog_n & 7] = fc0;
      g_dlog_rs[g_dlog_n & 7] = (USHORT)(len >= 26 ? get16(f + 24) : 0xFFFF);
      g_dlog_n++;
      g_lost_reason = (USHORT)(len >= 26 ? get16(f + 24) : 0xFFFF);   /* the AP's reason code (status text LOST) */
      g_link_lost = 1;
      if (g_joined && mac_eq(f + 10, (UCHAR FAR *)g_jbssid)) {
         g_ap_dropped = 1;
      }
   } else if (fc0 == 0xD0 && len >= 26 && g_joined) {    /* action                                            */
      g_actlog[g_actlog_n & 7][0] = f[24]; g_actlog[g_actlog_n & 7][1] = f[25]; g_actlog[g_actlog_n & 7][2] = f[26]; g_actlog[g_actlog_n & 7][3] = (UCHAR)len;
      g_actlog_n++;
      if (f[24] == 3 && f[25] == 0)                      /* block ack: ADDBA request                          */
         ba_addba_request(f, len);
      else if (f[24] == 3 && f[25] == 2)                 /* block ack: DELBA                                  */
         ba_delba(f, len);
      if (f[24] == 3 && f[25] == 1)                      /* block ack: ADDBA response (to our request)        */
         atx_response(f, len);
      if (f[24] == 3 && f[25] == 2)
         atx_delba(f, len);
   }
}

void sta_lost(void)
{
   if (g_joined)
      g_link_lost = 1;
}

/* ---- Ethernet <-> 802.11 payload conversion (RFC 1042 / IEEE 802.1H, as mac80211 does it) ---------------------
 * An Ethernet II frame (type >= 0600h) travels with a SNAP header AA AA 03 00 00 00 + type; AppleTalk ARP (80F3h) and
 * IPX (8137h) use the bridge-tunnel variant (OUI 00 00 F8) so that the receiver does not mistake them for
 * RFC 1042. An IEEE 802.3 frame (the "type" is the length of what follows: NetBEUI, NetBIOS over LLC, bridge BPDUs)
 * travels with its own LLC header, unchanged. */
/* LLC_BEGIN */
/* The LLC part of an 802.11 data frame -> an Ethernet frame in eth (after the 12 address bytes): returns the
 * number of bytes written after the addresses, or 0 when the LLC header is unusable. */
static USHORT llc_to_eth(UCHAR FAR *llc, USHORT plen, UCHAR FAR *eth, USHORT FAR *is8023)
{
   USHORT et;

   *is8023 = 0;
   if (plen < 3)
      return 0;
   if (plen >= 8 && llc[0] == 0xAA && llc[1] == 0xAA && llc[2] == 0x03 && llc[3] == 0 && llc[4] == 0) {
      et = (USHORT)((llc[6] << 8) | llc[7]);
      if ((llc[5] == 0x00 && et != 0x80F3 && et != 0x8137) || llc[5] == 0xF8) {
         fmemcpy(eth + 12, llc + 6, (USHORT)(plen - 6));      /* type + payload                                */
         return (USHORT)(plen - 6);
      }
   }
   if (plen > 1500)
      return 0;
   eth[12] = (UCHAR)(plen >> 8);                       /* IEEE 802.3: the length, then the LLC header as it is */
   eth[13] = (UCHAR)plen;
   fmemcpy(eth + 14, llc, plen);
   *is8023 = 1;
   return (USHORT)(plen + 2);
}

/* An Ethernet frame -> the LLC part of an 802.11 data frame without modifying eth (read-only).
 * Writes an optional 6-byte SNAP prefix into snap[0..5] (*slen = 6 for Ethernet II, 0 for IEEE 802.3)
 * and returns the start of the remaining payload inside eth (length *blen). */
static const UCHAR FAR *eth_to_llc(const UCHAR FAR *eth, USHORT len, UCHAR FAR *snap, USHORT FAR *slen,
                                   USHORT FAR *blen, USHORT FAR *is8023)
{
   USHORT et = (USHORT)((eth[12] << 8) | eth[13]);

   *is8023 = 0;
   if (et < 0x0600) {                                  /* IEEE 802.3: already has its LLC header              */
      *is8023 = 1;
      *slen = 0;
      *blen = (USHORT)(len - 14);
      return eth + 14;
   }
   snap[0] = 0xAA; snap[1] = 0xAA; snap[2] = 0x03; snap[3] = 0; snap[4] = 0;
   snap[5] = (UCHAR)((et == 0x80F3 || et == 0x8137) ? 0xF8 : 0x00);
   *slen = 6;
   *blen = (USHORT)(len - 12);
   return eth + 12;
}
/* LLC_END */

/* ---- receive ----------------------------------------------------------------------------------------- */
#define EQ_N   4
#define EQ_SZ  512
static UCHAR  g_eq[EQ_N][EQ_SZ];
static USHORT g_eql[EQ_N], g_eqh, g_eqt, g_eqn, g_eq_drop;
static UCHAR  g_eth[1600];                          /* Ethernet frame built from an 802.11 one (the LLC header shrinks it) */

USHORT sta_eapol_count(void)
{
   return g_eqn;
}

USHORT sta_eapol_get(UCHAR FAR *dst, USHORT max)
{
   USHORT n;

   if (!g_eqn)
      return 0;
   n = g_eql[g_eqt];
   if (n > max)
      n = max;
   fmemcpy(dst, (UCHAR FAR *)g_eq[g_eqt], n);
   g_eqt = (USHORT)((g_eqt + 1) % EQ_N);
   g_eqn--;
   return n;
}

static void rx_eth(UCHAR FAR *eth, USHORT len)
{
   void *h;
   UCHAR FAR *d;

   if (len < 14 || len > 1514) {                       /* MAC32 max_frame is 1514: never overrun stack buffer */
      g_rx_drop[6]++;
      return;
   }
   if (eth[12] == 0x88 && eth[13] == 0x8E) {           /* EAPOL: to the supplicant, never to the stack      */
      g_rx_eapol++;
      if (g_eqn >= EQ_N || len > EQ_SZ) {
         g_eq_drop++;
         return;
      }
      fmemcpy((UCHAR FAR *)g_eq[g_eqh], eth, len);
      g_eql[g_eqh] = len;
      g_eqh = (USHORT)((g_eqh + 1) % EQ_N);
      g_eqn++;
      return;
   }
   if (!g_open_net && !g_ptk_on) {                     /* secure network, no keys yet: nothing else passes  */
      g_rx_drop[5]++;
      return;
   }
   d = ndis_rx_get(&h);
   if (!d) {
      g_rx_nobuf++;
      return;
   }
   fmemcpy(d, eth, len);
   g_rx_ndis++;
   ndis_rx_put(h, len);
}

/* ---- Software AES-128-CCMP RX decryptor (fallback for 3945/5100/any card without HW GTK decrypt) ------- */
/* CCMP_PURE_BEGIN */
static const UCHAR g_aes_sbox[256] = {
   0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
   0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
   0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
   0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
   0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
   0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
   0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
   0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
   0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
   0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
   0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
   0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
   0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
   0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
   0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
   0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static UCHAR aes_xtime(UCHAR x)
{
   return (UCHAR)((x << 1) ^ ((x & 0x80) ? 0x1B : 0));
}

static void aes128_expand(const UCHAR *key, UCHAR *rk)
{
   static const UCHAR rcon[10] = { 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1B, 0x36 };
   USHORT i;

   for (i = 0; i < 16; i++)
      rk[i] = key[i];
   for (i = 16; i < 176; i += 4) {
      UCHAR t0 = rk[i - 4], t1 = rk[i - 3], t2 = rk[i - 2], t3 = rk[i - 1];

      if ((i & 15) == 0) {
         UCHAR tmp = t0;
         t0 = (UCHAR)(g_aes_sbox[t1] ^ rcon[(i >> 4) - 1]);
         t1 = g_aes_sbox[t2];
         t2 = g_aes_sbox[t3];
         t3 = g_aes_sbox[tmp];
      }
      rk[i + 0] = (UCHAR)(rk[i - 16] ^ t0);
      rk[i + 1] = (UCHAR)(rk[i - 15] ^ t1);
      rk[i + 2] = (UCHAR)(rk[i - 14] ^ t2);
      rk[i + 3] = (UCHAR)(rk[i - 13] ^ t3);
   }
}

static void aes128_enc(const UCHAR *rk, const UCHAR *in, UCHAR *out)
{
   UCHAR s[16], t;
   USHORT r, i;

   for (i = 0; i < 16; i++)
      s[i] = (UCHAR)(in[i] ^ rk[i]);

   for (r = 1; r <= 10; r++) {
      const UCHAR *k = rk + (r << 4);

      for (i = 0; i < 16; i++)
         s[i] = g_aes_sbox[s[i]];
      /* ShiftRows */
      t = s[1];  s[1] = s[5];   s[5] = s[9];   s[9] = s[13]; s[13] = t;
      t = s[2];  s[2] = s[10];  s[10] = t;
      t = s[6];  s[6] = s[14];  s[14] = t;
      t = s[15]; s[15] = s[11]; s[11] = s[7];  s[7] = s[3];  s[3] = t;

      if (r < 10) {                               /* MixColumns */
         for (i = 0; i < 16; i += 4) {
            UCHAR a = s[i], b = s[i + 1], c = s[i + 2], d = s[i + 3];
            UCHAR e = (UCHAR)(a ^ b ^ c ^ d);

            s[i + 0] = (UCHAR)(a ^ e ^ aes_xtime((UCHAR)(a ^ b)));
            s[i + 1] = (UCHAR)(b ^ e ^ aes_xtime((UCHAR)(b ^ c)));
            s[i + 2] = (UCHAR)(c ^ e ^ aes_xtime((UCHAR)(c ^ d)));
            s[i + 3] = (UCHAR)(d ^ e ^ aes_xtime((UCHAR)(d ^ a)));
         }
      }
      for (i = 0; i < 16; i++)
         s[i] ^= k[i];
   }
   for (i = 0; i < 16; i++)
      out[i] = s[i];
}

/* IEEE 802.11i CCMP (AES-128-CCM, M=8, L=2) in-place decryption + MIC verification.
 * f[0..len-1]: full 802.11 data frame (hl bytes header, 8 bytes CCMP IV, plen bytes payload, 8 bytes MIC).
 * Returns 0 on valid MIC (payload decrypted in-place at f + hl + 8), -1 on error. */
static int ccmp_decrypt_frame(const UCHAR *key, UCHAR *f, USHORT hl, USHORT len)
{
   static UCHAR rk[176];
   UCHAR  aad[32], nonce[13], blk[16], x[16], s0[16], tag[8];
   UCHAR  fc0, fc1, tid = 0, diff = 0;
   USHORT a4, qos, aad_len, plen, off, i, ctr, n;
   UCHAR *iv, *p;

   if (len < (USHORT)(hl + 16))
      return -1;
   iv = f + hl;
   if (!(iv[3] & 0x20))                           /* ExtIV must be set for CCMP */
      return -1;

   a4  = (USHORT)((f[1] & 3) == 3);
   qos = (USHORT)((f[0] & 0x8C) == 0x88);
   fc0 = (UCHAR)(f[0] & 0x8F);                    /* Data: mask subtype bits 4..6 */
   fc1 = (UCHAR)((f[1] & 0xC7) | 0x40);           /* mask Retry/PM/MoreData, set Protected */
   if (qos)
      fc1 &= (UCHAR)~0x80;                        /* mask Order bit on QoS Data */

   for (i = 0; i < 32; i++)
      aad[i] = 0;
   aad_len = (USHORT)(22 + (a4 ? 6 : 0) + (qos ? 2 : 0));
   aad[0] = (UCHAR)(aad_len >> 8);
   aad[1] = (UCHAR)aad_len;
   aad[2] = fc0;
   aad[3] = fc1;
   for (i = 0; i < 18; i++)
      aad[4 + i] = f[4 + i];                      /* A1, A2, A3 */
   aad[22] = (UCHAR)(f[22] & 0x0F);               /* fragment # only */
   aad[23] = 0;
   off = 24;
   if (a4) {
      for (i = 0; i < 6; i++)
         aad[off + i] = f[24 + i];
      off = 30;
   }
   if (qos) {
      tid = (UCHAR)(f[a4 ? 30 : 24] & 0x0F);
      aad[off] = tid;
   }

   nonce[0] = tid;
   for (i = 0; i < 6; i++)
      nonce[1 + i] = f[10 + i];                   /* A2 */
   nonce[7]  = iv[7];
   nonce[8]  = iv[6];
   nonce[9]  = iv[5];
   nonce[10] = iv[4];
   nonce[11] = iv[1];
   nonce[12] = iv[0];

   plen = (USHORT)(len - hl - 16);
   aes128_expand(key, rk);

   /* S_0 decrypts the 8-byte MIC at f + len - 8 */
   blk[0] = 0x01;
   for (i = 0; i < 13; i++)
      blk[1 + i] = nonce[i];
   blk[14] = 0;
   blk[15] = 0;
   aes128_enc(rk, blk, s0);
   for (i = 0; i < 8; i++)
      tag[i] = (UCHAR)(f[len - 8 + i] ^ s0[i]);

   /* CTR decrypt payload in-place */
   p = f + hl + 8;
   ctr = 1;
   for (off = 0; off < plen; off = (USHORT)(off + 16)) {
      blk[14] = (UCHAR)(ctr >> 8);
      blk[15] = (UCHAR)ctr;
      aes128_enc(rk, blk, s0);
      n = (USHORT)((plen - off < 16) ? (plen - off) : 16);
      for (i = 0; i < n; i++)
         p[off + i] ^= s0[i];
      ctr++;
   }

   /* CBC-MAC over B_0, AAD (2 blocks = 32 bytes), and decrypted plaintext */
   blk[0] = 0x59;                                 /* Adata=1, M'=3 (8B MIC), L'=1 (2B len) */
   for (i = 0; i < 13; i++)
      blk[1 + i] = nonce[i];
   blk[14] = (UCHAR)(plen >> 8);
   blk[15] = (UCHAR)plen;
   aes128_enc(rk, blk, x);

   for (i = 0; i < 16; i++)
      x[i] ^= aad[i];
   aes128_enc(rk, x, x);
   for (i = 0; i < 16; i++)
      x[i] ^= aad[16 + i];
   aes128_enc(rk, x, x);

   for (off = 0; off < plen; off = (USHORT)(off + 16)) {
      n = (USHORT)((plen - off < 16) ? (plen - off) : 16);
      for (i = 0; i < n; i++)
         x[i] ^= p[off + i];
      aes128_enc(rk, x, x);
   }

   for (i = 0; i < 8; i++)
      diff |= (UCHAR)(x[i] ^ tag[i]);
   return diff ? -1 : 0;
}
/* CCMP_PURE_END */

/* An 802.11 frame from the air (FCS removed). Service path: must not block. */
void sta_rx_frame(UCHAR FAR *f, USHORT len, UCHAR chan, short rssi, USHORT rxflags, ULONG rxtime)
{
   UCHAR  fc0, fc1, type, tid;
   USHORT hl, elen;
   int    bi;

   if (len >= 24 && f[0] == 0x50 && mac_eq(f + 4, (UCHAR FAR *)g_mymac)) {   /* a probe response addressed to us: our probe request was heard */
      if (chan <= 14) g_prsp24++; else g_prsp5++;
      if (g_prepared && !g_joined) g_pjoin++;
   }
   if (g_prepared && !g_joined) {                       /* diagnostics: what arrives while we wait for the auth / assoc reply */
      g_jcap_all++;
      if (chan != g_jch) g_joff++;                      /* frames from another channel while we should be parked on the AP's */
      if (len >= 16 && !(f[4] & 1) && !mac_eq(f + 4, (UCHAR FAR *)g_mymac)) g_juni++;   /* unicast to somebody else */
      if (len >= 10 && (f[0] & 0x0C) == 0x04 && mac_eq(f + 4, (UCHAR FAR *)g_mymac))
         g_jcap_ctl++;                                  /* a control frame (an ACK) addressed to us        */
      if (len >= 16 && (f[0] == 0x80 || f[0] == 0x50))
         g_jcap_bcn++;
      else if (len >= 16 && mac_eq(f + 4, (UCHAR FAR *)g_mymac)) {   /* frames addressed to us */
         UCHAR FAR *c = (UCHAR FAR *)g_jcap[g_jcap_n & 7];

         g_jcap_tous++;

         c[0] = f[0]; c[1] = f[1]; c[2] = chan; c[3] = (UCHAR)rssi;
         c[4] = (UCHAR)len; c[5] = (UCHAR)(len >> 8);
         fmemcpy(c + 6, f + 4, 6);
         fmemcpy(c + 12, f + 10, 6);
         g_jcap_n++;
      }
   }
   if (len < 24)
      return;
   fc0 = f[0];
   fc1 = f[1];
   type = (UCHAR)((fc0 >> 2) & 3);
   if (type == 0) {
      if (fc0 == 0x80 || fc0 == 0x50) {                /* beacon, probe response                            */
         sta_beacon(f, len, chan, rssi, rxtime);
         if (g_joined && mac_eq(f + 16, (UCHAR FAR *)g_jbssid))
            g_link_lost = 0;
      } else
         sta_mgmt_rx(f, len);
      return;
   }
   if (type != 2)
      return;
   g_rx_data++;
   if (!g_joined || (fc1 & 0x03) != 0x02 || !mac_eq(f + 10, (UCHAR FAR *)g_jbssid)) {
      g_rx_drop[0]++;                                  /* not From-DS from our AP                           */
      return;
   }
   if (fc0 & 0x40) {                                   /* null data / QoS null                              */
      g_rx_drop[1]++;
      return;
   }
   hl = 24;
   tid = 0xFF;
   if (fc0 & 0x80) {                                   /* QoS data                                          */
      tid = (UCHAR)(f[24] & 0x0F);
      if (f[24] & 0x80) {                              /* A-MSDU: not negotiated, not handled               */
         g_rx_drop[2]++;
         return;
      }
      hl += 2;
      if (fc1 & 0x80)
         hl += 4;                                      /* HT control                                        */
   }
   if (fc1 & 0x40) {                                   /* protected                                         */
      if (!(rxflags & RXF_DECRYPTED)) {
         const UCHAR *swk = (const UCHAR *)0;

         if (len >= (USHORT)(hl + 16) && (f[hl + 3] & 0x20)) {
            if (f[4] & 1) {
               UCHAR kid = (UCHAR)((f[hl + 3] >> 6) & 3);

               if (g_sw_gtk_ok[kid])
                  swk = g_sw_gtk[kid];
            } else if (g_sw_ptk_ok) {
               swk = g_sw_ptk;
            }
         }
         if (swk && ccmp_decrypt_frame(swk, f, hl, len) == 0) {
            g_rx_swdec++;
            rxflags |= RXF_DECRYPTED;
         } else {
            if (swk)
               g_rx_swdecfail++;
            g_rx_drop[3]++;
            return;
         }
      }
      hl += 8;                                         /* CCMP header; the 8-byte MIC is at the end         */
      if (!(rxflags & RXF_MIC_STRIPPED)) {
         if (len < hl + 8) { g_rx_drop[4]++; return; }
         len = (USHORT)(len - 8);
      }
   }
   if (len < hl + 3 || (USHORT)(len - hl + 14) > sizeof(g_eth)) {
      g_rx_drop[4]++;
      return;
   }
   bi = (tid < 8 && !(f[4] & 1)) ? ba_find(tid) : -1;   /* unicast QoS data of a block-ack session: in order   */
   {
      USHORT plen = (USHORT)(len - hl);
      UCHAR FAR *llc = f + hl;
      USHORT is_eapol = (USHORT)(plen >= 8 && llc[0] == 0xAA && llc[1] == 0xAA && llc[2] == 0x03 &&
                                 llc[3] == 0 && llc[4] == 0 && llc[5] == 0 && llc[6] == 0x88 && llc[7] == 0x8E);
      USHORT sn = (USHORT)(get16(f + 22) >> 4);

      /* Fast path: write in-order data frames directly into the stack's RX buffer (skip g_eth[] copy).
       * MAC32 guarantees at least max_frame (1514) bytes: SNAP strips 6 (+6 net), 802.3 adds 2 (+14 net). */
      if (!is_eapol && (g_open_net || g_ptk_on) &&
          plen <= 1508 && (plen <= 1500 || (llc[0] == 0xAA && llc[1] == 0xAA && llc[2] == 0x03)) &&
          (bi < 0 || (sn == g_ba[bi].head && !g_ba[bi].stored))) {
         void *dh;
         UCHAR FAR *d = ndis_rx_get(&dh);

         if (!d) {
            if (bi >= 0) {
               g_ba[bi].head = (USHORT)((g_ba[bi].head + 1) & 0x0FFF);
               g_ba_direct++;
            }
            g_rx_nobuf++;
            return;
         }
         fmemcpy(d, f + 4, 6);
         fmemcpy(d + 6, f + 16, 6);
         {
            USHORT n8023, n = llc_to_eth(llc, plen, d, &n8023);

            if (!n) {
               ndis_rx_free(dh);
               g_rx_drop[6]++;
               return;
            }
            g_rx_8023 += n8023;
            elen = (USHORT)(n + 12);
         }
         if (bi >= 0) {
            g_ba[bi].head = (USHORT)((g_ba[bi].head + 1) & 0x0FFF);
            g_ba_direct++;
         }
         g_rx_ndis++;
         ndis_rx_put(dh, elen);
         (void)rssi;
         return;
      }
   }
   fmemcpy((UCHAR FAR *)g_eth, f + 4, 6);              /* destination = address 1                           */
   fmemcpy((UCHAR FAR *)g_eth + 6, f + 16, 6);         /* source = address 3 (From-DS)                      */
   {
      USHORT n8023, n = llc_to_eth(f + hl, (USHORT)(len - hl), (UCHAR FAR *)g_eth, &n8023);

      if (!n) {
         g_rx_drop[6]++;                               /* no usable LLC header                              */
         return;
      }
      g_rx_8023 += n8023;
      elen = (USHORT)(n + 12);
   }
   if (bi >= 0)
      ba_input((USHORT)bi, &g_ba[bi], (USHORT)(get16(f + 22) >> 4), (UCHAR FAR *)g_eth, elen);
   else
      rx_eth((UCHAR FAR *)g_eth, elen);
   (void)rssi;
}

/* ---- transmit ---------------------------------------------------------------------------------------- */
/* eth: an Ethernet frame the caller lets us modify (bytes 6..11 become the LLC/SNAP header). */
static USHORT g_txlk;                                  /* NDIS TransmitChain may run at interrupt time, on any CPU */

static int tx_eth(const UCHAR FAR *eth, USHORT len, USHORT flags)
{
   int    rc;
   USHORT fl, hl;

   if (len < 14)
      return -1;
   fl = rt_irq_save();
   if (rt_lock_acquire(&g_txlk, (USHORT)(rt_cpu_id() + 1))) {
      rt_irq_restore(fl);                              /* re-entered on this CPU: busy                       */
      g_tx_busy++;
      return -2;
   }
   g_hdr[0] = 0x08;                                    /* data                                              */
   g_hdr[1] = (UCHAR)(0x01 | ((flags & HWTX_PROTECT) ? 0x40 : 0));   /* To-DS, [protected]                    */
   g_hdr[2] = g_hdr[3] = 0;
   fmemcpy((UCHAR FAR *)g_hdr + 4, (UCHAR FAR *)g_jbssid, 6);      /* receiver = AP                        */
   fmemcpy((UCHAR FAR *)g_hdr + 10, eth + 6, 6);                    /* transmitter = source                 */
   fmemcpy((UCHAR FAR *)g_hdr + 16, eth, 6);                        /* destination                          */
   hl = 24;
   if (g_aggtx && g_jht && !(flags & HWTX_EAPOL)) {   /* QoS data, TID 0 (best effort): the aggregation candidate */
      g_hdr[0] = 0x88;
      g_hdr[22] = g_hdr[23] = 0;                       /* back end assigns the TID 0 QoS sequence number    */
      g_hdr[24] = g_hdr[25] = 0;
      hl = 26;
      g_tx_qos++;
      if (g_atx == ATX_IDLE && !g_atx_pend && ++g_atx_cnt >= 24)
         g_atx_pend = 1;
   } else
      seq_put((UCHAR FAR *)g_hdr);
   {
      USHORT slen, blen, totblen, n8023;
      UCHAR  snap[6];
      const UCHAR FAR *body;

      body = eth_to_llc(eth, len, (UCHAR FAR *)snap, &slen, &blen, &n8023);
      g_tx_8023 += n8023;
      totblen = (USHORT)(slen + blen);
      if (totblen < 3 || totblen > 1536) {             /* an 802.3 frame without an LLC header, or too long    */
         rt_lock_release(&g_txlk);
         rt_irq_restore(fl);
         return -1;
      }
      rc = hw_data_tx((UCHAR FAR *)g_hdr, hl, (const UCHAR FAR *)snap, slen, body, blen, flags);
   }
   rt_lock_release(&g_txlk);
   rt_irq_restore(fl);
   if (rc == 0)
      g_tx_data++;
   else
      g_tx_busy++;
   return rc;
}

int sta_tx(const UCHAR FAR *eth, USHORT len)
{
   if (!g_joined)
      return -1;
   if (!g_open_net && !g_ptk_on)
      return -1;                                       /* never send data in the clear on a secure network */
   return tx_eth(eth, len, (USHORT)(g_open_net ? 0 : HWTX_PROTECT));
}

int sta_eapol_tx(UCHAR FAR *eth, USHORT len)
{
   static UCHAR buf[EQ_SZ];

   if (!g_joined || len > sizeof(buf))
      return -1;
   fmemcpy((UCHAR FAR *)buf, eth, len);
   /* Unprotected while the pairwise key is not installed (4-way handshake messages 2 and 4); afterwards the
    * group-key handshake and re-keying must be encrypted, or the access point ignores them. */
   return tx_eth((UCHAR FAR *)buf, len, (USHORT)(HWTX_EAPOL | (g_ptk_on ? HWTX_PROTECT : 0)));
}

/* ---- join --------------------------------------------------------------------------------------------- */
static void abort_join(void)
{
   if (g_prepared) {
      hw_leave();
      g_prepared = 0;
   }
   g_joining = 0;
}

/* The legacy rates of the AP's association response (supported + extended rates), at most 12. */
static void ap_rates(void)
{
   USHORT pos = 0, i;

   g_jnrates = 0;
   while (pos + 2 <= g_assoc_reslen) {
      UCHAR id = g_assoc_res[pos], l = g_assoc_res[pos + 1];

      if ((USHORT)(pos + 2 + l) > g_assoc_reslen)
         break;
      if (id == 1 || id == 50)
         for (i = 0; i < l && g_jnrates < 12; i++)
            g_jrates[g_jnrates++] = g_assoc_res[pos + 2 + i];
      pos = (USHORT)(pos + 2 + l);
   }
}

int sta_join(UCHAR FAR *want_bssid, USHORT any)
{
   USHORT k, best = 0xFFFF, att, pos;
   int    bestr = -1000, rv;
   net_t *n;
   UCHAR FAR *h;

   g_jfail = 0;
   if (!g_hw_ready) { g_jfail = 8; return -1; }
   if (g_joined)
      sta_leave();
   g_link_lost = 0;
   for (k = 0; k < g_nnet; k++) {
      if (!ssid_match(&g_net[k]))
         continue;
      if (!any && !mac_eq(g_net[k].bssid, want_bssid))
         continue;
      if (g_forcech && g_net[k].ch != g_forcech)
         continue;
      if (!BAND_OK(g_net[k].ch))
         continue;
      rv = g_net[k].rssi ? (int)g_net[k].rssi : -120;
      if (best == 0xFFFF || rv > bestr) {
         best = k;
         bestr = rv;
      }
   }
   if (best == 0xFFFF) {
      g_jfail = 1;                                      /* no network with that SSID in the scan table       */
      return -1;
   }
   n = &g_net[best];
   g_jnet = n;
   fmemcpy((UCHAR FAR *)g_target, (UCHAR FAR *)n->bssid, 6);
   fmemcpy((UCHAR FAR *)g_jbssid, (UCHAR FAR *)n->bssid, 6);
   g_jch = n->ch;
   g_joining = 1;
   g_auth_status = g_assoc_status = 0xFFFF;

   g_jbcn = get16((UCHAR FAR *)n->ie + 8);
   if (g_jbcn < 10 || g_jbcn > 2000)
      g_jbcn = 100;
   g_jdtim = 1;
   h = (n->ielen > 12) ? find_ie((UCHAR FAR *)n->ie + 12, (USHORT)(n->ielen - 12), 5) : 0;
   if (h && h[1] >= 2 && h[3] >= 1)
      g_jdtim = h[3];                                   /* TIM element: DTIM period                          */
   g_jht = (UCHAR)(n->htc && hw_can_ht());
   g_j40 = g_jsco = 0;
   if (g_jht && g_maxw >= 1 && n->ht40 && n->htw && (n->sco == 1 || n->sco == 3) && hw_chan_ht40(n->ch)) {
      g_j40 = 1;                                        /* the AP runs a 40 MHz channel and may use it here: so do we */
      g_jsco = n->sco;
   }
   g_j80 = 0;                                           /* 80 MHz: the AP's VHT operation, our regulatory data, consistent offsets */
   if (g_j40 && g_maxw >= 2 && n->vht && n->vhtw && n->ch > 14 && hw_chan_vht80(n->ch)) {
      int d = (int)n->ch - (int)n->vcf0;

      /* the 20 MHz channels of an 80 MHz block are at -6, -2, +2, +6 from its centre; the 40 MHz pairs are (-6, -2) and (+2, +6):
       * the first of a pair has its secondary above (sco 1), the second below (sco 3) */
      if ((d == -6 || d == 2) ? g_jsco == 1 : ((d == -2 || d == 6) ? g_jsco == 3 : 0)) {
         g_j80 = 1;
         g_jcf0 = n->vcf0;
      }
   }
   g_jaid = 0;

   if (hw_join_prepare(n)) { g_jfail = 9; abort_join(); return -1; }
   g_prepared = 1;

   if (g_probetest == 2) {                                /* PROBETEST = 2 diagnostic: three authentications to an address nobody has: are they reported as acknowledged? */
      static USHORT never2;
      UCHAR k2;

      g_target[5] ^= 0xFF;
      for (k2 = 0; k2 < 3; k2++) {
         tx_auth();
         never2 = 0;
         hw_wait(&never2, 100);
      }
      g_target[5] ^= 0xFF;
   } else if (g_probetest) {
      static USHORT never;

      never = 0;
      tx_probe(n);
      hw_wait(&never, 200);
   }
   {
      ULONG jt0 = dd_ms();

      for (att = 1; att <= 10; att++) {                   /* open-system authentication (10 x 150 ms fits inside the 2000 TU time event; seen: APs that ignore the first 5 frames) */
         int wr;

         g_auth_rx = 0;
         if (tx_auth()) { g_jfail = 10; abort_join(); return -1; }
         wr = hw_wait(&g_auth_rx, 150);
         g_jt[att - 1] = dd_ms() - jt0;
         g_jt_ret[att - 1] = (USHORT)wr;
         if (!wr)
            break;
      }
   }
   if (!g_auth_rx)               { g_jfail = 2; abort_join(); return -1; }   /* no reply                            */
   if (g_auth_status != 0)       { g_jfail = 3; abort_join(); return -1; }   /* refused                             */

   for (att = 1; att <= 3; att++) {                       /* association                                       */
      g_assoc_rx = 0;
      if (tx_assoc(n)) { g_jfail = 10; abort_join(); return -1; }
      if (!hw_wait(&g_assoc_rx, 600))
         break;
   }
   if (!g_assoc_rx)              { g_jfail = 4; abort_join(); return -1; }   /* no reply                            */
   if (g_assoc_status != 0)      { g_jfail = 5; abort_join(); return -1; }   /* refused                             */

   ap_rates();
   h = g_jht ? find_ie((UCHAR FAR *)g_assoc_res, g_assoc_reslen, 45) : 0;
   if (h && h[1] < 26)
      h = 0;
   g_jht = (UCHAR)(h != 0);                              /* the AP confirmed HT in its response               */
   if (!g_jht)
      g_j40 = 0;
   g_jht_mcs[0] = h ? h[2 + 3] : 0;
   g_jht_mcs[1] = h ? h[2 + 4] : 0;
   g_ampdu_par = h ? h[2 + 2] : 0;
   if (g_j80) {                                          /* the AP must confirm VHT in its response           */
      UCHAR FAR *v = find_ie((UCHAR FAR *)g_assoc_res, g_assoc_reslen, 191);

      if (!g_jht || !v || v[1] < 12)
         g_j80 = 0;
      else {
         g_jvrx[0] = v[2 + 4];
         g_jvrx[1] = v[2 + 5];
         g_jvsgi80 = (UCHAR)((v[2] & 0x20) != 0);
         g_jvexp = (UCHAR)(((v[2 + 2] >> 7) & 1) | ((v[2 + 3] & 3) << 1));   /* maximum A-MPDU length exponent */
      }
   }
   g_jaid = g_assoc_aid;
   g_jcaps = g_assoc_caps;
   for (pos = 0; pos < 32; pos++)
      g_jssid[pos] = (UCHAR)n->ssid[pos];
   g_jslen = n->len;
   g_jreslen = (g_assoc_reslen > sizeof(g_jres)) ? (USHORT)sizeof(g_jres) : g_assoc_reslen;
   fmemcpy((UCHAR FAR *)g_jres, (UCHAR FAR *)g_assoc_res, g_jreslen);

   if (hw_join_complete()) {
      g_jfail = 11;
      tx_deauth();
      abort_join();
      return -1;
   }
   g_open_net = g_want_open;
   g_ptk_on = 0;
   g_authorized = 0;
   g_link_lost = 0;                                        /* a deauthentication seen during the join (the AP's old state) is history */
   g_ap_dropped = 0;
   g_joined = 1;
   g_joining = 0;
   if (g_want_open)
      g_authorized = 1;                                   /* nothing to wait for on an open network            */
   ba_alloc();                                             /* the reorder buffers (not in the receive path)     */
   tstr("[joined aid "); th16(g_jaid); tstr("]"); tnl();
   return 0;
}

void sta_leave(void)
{
   if (!g_joined && !g_joining && !g_prepared)
      return;
   if (g_joined)
      tx_deauth();
   g_joined = g_authorized = g_ptk_on = 0;
   g_sw_ptk_ok = 0;
   fmemset((UCHAR FAR *)g_sw_gtk_ok, 0, sizeof(g_sw_gtk_ok));
   ba_reset_all();
   atx_reset();
   g_jht = 0;
   g_j40 = g_jsco = g_j80 = 0;
   g_jnss = 1;
   abort_join();
   g_link_lost = 0;
   g_ap_dropped = 0;
}

/* Request path: notice that the AP is gone (deauthentication, disassociation, missed beacons). */
void sta_poll(void)
{
   if ((g_link_lost || g_ap_dropped || hw_fw_dead()) && g_joined) {
      tstr("[link lost]"); tnl();
      sta_leave();
   } else
      hw_recover();
   g_link_lost = 0;
   g_ap_dropped = 0;
}

/* ---- keys ------------------------------------------------------------------------------------------- */
int sta_key_add(UCHAR FAR *key, USHORT klen, USHORT pairwise, UCHAR idx)
{
   if (!g_joined)
      return -1;
   if (klen != 16)
      return -2;                                          /* CCMP only                                         */
   if (hw_key_set(key, 16, pairwise, idx))
      return -3;
   if (pairwise) {
      fmemcpy((UCHAR FAR *)g_sw_ptk, key, 16);
      g_sw_ptk_ok = 1;
      g_ptk_on = 1;
      g_authorized = 1;
   } else {
      UCHAR kid = (UCHAR)(idx & 3);

      fmemcpy((UCHAR FAR *)g_sw_gtk[kid], key, 16);
      g_sw_gtk_ok[kid] = 1;
   }
   return 0;
}

int sta_key_remove(USHORT pairwise, UCHAR idx)
{
   if (!g_joined || !pairwise)
      return 0;                                           /* group keys are replaced, not removed              */
   g_ptk_on = 0;
   g_sw_ptk_ok = 0;
   return hw_key_clear(1, idx);
}
