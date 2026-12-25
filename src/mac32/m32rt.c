/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * m32rt.c - flat 32-bit runtime primitives for the MAC32 build: memory, interrupt flag, atomics, locks, port I/O
 * and the clock. These are the helpers the 16/32-bit build had in rt32.asm, now plain C with inline assembler.
 * Nothing here needs a 16-bit entry: DS = ES = SS = flat in every call.
 */
#include "drv.h"

/* ---- inline assembler ----------------------------------------------------------------------------- */
extern ULONG a_getfl(void);
#pragma aux a_getfl = "pushfd" "pop eax" value [eax] modify exact [eax];
extern void a_cli(void);
#pragma aux a_cli = "cli";
extern void a_sti(void);
#pragma aux a_sti = "sti";
extern USHORT a_cas16(USHORT *p, USHORT old, USHORT nw);
#pragma aux a_cas16 = "lock cmpxchg [ecx],dx" parm [ecx] [ax] [dx] value [ax] modify exact [ax];
extern UCHAR a_xchg8(UCHAR *p, UCHAR v);
#pragma aux a_xchg8 = "xchg [edx],al" parm [edx] [al] value [al] modify exact [al];
extern USHORT a_xchg16(USHORT *p, USHORT v);
#pragma aux a_xchg16 = "xchg [edx],ax" parm [edx] [ax] value [ax] modify exact [ax];
extern void a_inc16(USHORT *p);
#pragma aux a_inc16 = "lock inc word ptr [edx]" parm [edx];
extern void a_dec16(USHORT *p);
#pragma aux a_dec16 = "lock dec word ptr [edx]" parm [edx];
extern void a_pause(void);
#pragma aux a_pause = "db 0F3h, 090h";
extern UCHAR a_apicid(void);
#pragma aux a_apicid = "mov eax,1" "push ebx" "cpuid" "shr ebx,24" "mov al,bl" "pop ebx" value [al] modify exact [eax ecx edx];
extern UCHAR a_inb(USHORT port);
#pragma aux a_inb = "in al,dx" parm [dx] value [al];
extern void a_outb(USHORT port, UCHAR v);
#pragma aux a_outb = "out dx,al" parm [dx] [al];
extern ULONG a_ind(USHORT port);
#pragma aux a_ind = "in eax,dx" parm [dx] value [eax];
extern void a_outd(USHORT port, ULONG v);
#pragma aux a_outd = "out dx,eax" parm [dx] [eax];
extern void a_delay1(void);
#pragma aux a_delay1 = "out 80h,al";

/* ---- memory --------------------------------------------------------------------------------------- */
void __cdecl rt_setmem(void *p, UCHAR c, USHORT n)
{
   UCHAR *d = (UCHAR *)p;

   while (n--)
      *d++ = c;
}

void __cdecl rt_movmem(void *dst, const void *src, USHORT n)
{
   UCHAR       *d = (UCHAR *)dst;
   const UCHAR *s = (const UCHAR *)src;

   if (d <= s || d >= s + n) {
      while (n--)
         *d++ = *s++;
   } else {
      d += n;
      s += n;
      while (n--)
         *--d = *--s;
   }
}

/* ---- interrupt flag, atomics, locks --------------------------------------------------------------- */
UCHAR  __cdecl rt_tas(UCHAR *p)               { return a_xchg8(p, 1); }
void   __cdecl rt_atomic_inc(USHORT *p)       { a_inc16(p); }
void   __cdecl rt_atomic_dec(USHORT *p)       { a_dec16(p); }
void   __cdecl rt_cli(void)                   { a_cli(); }
void   __cdecl rt_sti(void)                   { a_sti(); }
USHORT __cdecl rt_getif(void)                 { return (USHORT)((a_getfl() >> 9) & 1UL); }
USHORT __cdecl rt_cpu_id(void)                { return a_apicid(); }

USHORT __cdecl rt_atomic_dec_nz(USHORT *p)
{
   USHORT v;

   for (;;) {
      v = *p;
      if (v == 0)
         return 0;
      if (a_cas16(p, v, (USHORT)(v - 1)) == v)
         return 1;
   }
}

USHORT __cdecl rt_irq_save(void)
{
   USHORT fl = (USHORT)(a_getfl() & 0xFFFFUL);

   a_cli();
   return fl;
}

void __cdecl rt_irq_restore(USHORT flags)
{
   if (flags & 0x0200)
      a_sti();
   else
      a_cli();
}

/* 0 = taken, 1 = held (by anyone) */
USHORT __cdecl rt_lock_try(USHORT *p, USHORT id)
{
   return (USHORT)(a_cas16(p, 0, id) != 0);
}

/* 0 = taken, 1 = already held by this id (re-entry) */
USHORT __cdecl rt_lock_acquire(USHORT *p, USHORT id)
{
   USHORT old;

   for (;;) {
      old = a_cas16(p, 0, id);
      if (old == 0)
         return 0;
      if (old == id)
         return 1;
      a_pause();
   }
}

void __cdecl rt_lock_release(USHORT *p)
{
   a_xchg16(p, 0);
}

USHORT __cdecl rt_wait_zero(USHORT *p, USHORT rounds)
{
   while (rounds--) {
      ULONG i;

      for (i = 0; i < 65536UL; i++) {
         if (*p == 0)
            return 0;
         a_pause();
      }
   }
   return 1;
}

/* ---- port I/O, delay, debug serial ---------------------------------------------------------------- */
ULONG __cdecl dd_inpd(USHORT port)            { return a_ind(port); }
void  __cdecl dd_outpd(USHORT port, ULONG v)  { a_outd(port, v); }

void __cdecl dd_iodelay(USHORT us)
{
   while (us--)
      a_delay1();
}

void __cdecl tcom_always(char c)
{
   ULONG t = 0xFFFFUL;

   while (!(a_inb(0x3FD) & 0x20) && --t)
      ;
   a_outb(0x3F8, (UCHAR)c);
}

/* ---- clock ---------------------------------------------------------------------------------------- */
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

/* ---- little helpers from the old strat.c / ndis.c -------------------------------------------------- */
void dd_step(USHORT n)
{
   tcom_always('['); tcom_always('S'); tcom_always((char)('0' + n / 10)); tcom_always((char)('0' + n % 10));
   tcom_always(']');
}
