/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * os2dd.h - OS/2 mixed 16/32-bit physical device driver definitions (wcc386 flat model).
 *
 * In 32-bit flat mode:
 *   - FAR expands to empty (all driver/WLAN/IWL pointers are flat 0:32 pointers).
 *   - 16:16 selector:offset pointers inside OS/2 request packets and NDIS 2.0.1 wire
 *     structures are typed explicitly as FARPTR16 (ULONG) so the compiler prevents
 *     accidental direct dereferencing without KernSelToFlat() or copy_from_sel16().
 */
#ifndef RT_OS2DD_H
#define RT_OS2DD_H

#include "kee.h"

typedef unsigned char   UCHAR;
typedef unsigned short  USHORT;
typedef unsigned long   ULONG;
typedef char            CHAR;
typedef short           SHORT;
typedef long            LONG;

/* 32-bit flat model: FAR is empty for internal pointers; FARPTR16 marks 16:16 wire pointers */
#define FAR
#define NULL            0

typedef ULONG           FARPTR16;
typedef void           *PVOID;
typedef PVOID          *PPVOID;
typedef char           *PSZ;
typedef UCHAR          *PUCHAR;
typedef USHORT         *PUSHORT;
typedef ULONG          *PULONG;

/* 16:16 pointer helpers (operate on FARPTR16 values, never flat pointers) */
#define FP16_SEL(p)     ((USHORT)(((ULONG)(p)) >> 16))
#define FP16_OFF(p)     ((USHORT)(((ULONG)(p)) & 0xFFFFUL))
#define MAKE_FP16(s, o) ((((ULONG)(USHORT)(s)) << 16) | (USHORT)(o))
#define FP16_VALID(p)   ((((ULONG)(p)) & 0xFFFCFFFFUL) != 0UL)

#pragma pack(push, 1)

/* Request packet header, 13 bytes (PDD "Request Packets"). */
typedef struct {
   UCHAR  Len;
   UCHAR  Unit;
   UCHAR  Cmd;
   USHORT Status;
   ULONG  Reserved;
   ULONG  Link;
} RPH;

/* INIT (command 00h): PDD "INIT - 0h". */
typedef struct {
   RPH      rph;
   UCHAR    Data1;
   union {
      FARPTR16 DevHlp;
      struct {
         USHORT CodeEnd;
         USHORT DataEnd;
      } End;
   } p1;
   FARPTR16 Args;               /* 16:16 far pointer to DEVICE= arguments               */
   UCHAR    Data2;
} RP_INIT;

/* Generic IOCtl (command 10h), attribute level 3. */
typedef struct {
   RPH      rph;
   UCHAR    Category;
   UCHAR    Function;
   FARPTR16 ParmPacket;         /* 16:16 Ring-3 user pointer                            */
   FARPTR16 DataPacket;         /* 16:16 Ring-3 user pointer                            */
   USHORT   sfn;
   USHORT   ParmLen;
   USHORT   DataLen;
} RP_GENIOCTL;

/* READ (04h) / WRITE (08h), character device: Xfer is a locked 32-bit physical address. */
typedef struct {
   RPH    rph;
   UCHAR  Media;
   ULONG  Xfer;
   USHORT Count;
   ULONG  StartSector;
   USHORT sfn;
} RP_RW;

/* OPEN (0Dh) / CLOSE (0Eh). */
typedef struct {
   RPH    rph;
   USHORT sfn;
} RP_OPENCLOSE;

/* Strategy command codes */
#define CMD_INIT          0x00
#define CMD_READ          0x04
#define CMD_WRITE         0x08
#define CMD_OPEN          0x0D
#define CMD_CLOSE         0x0E
#define CMD_GENIOCTL      0x10
#define CMD_SHUTDOWN      0x1C
#define CMD_INITCOMPLETE  0x1F

/* Status word bits */
#define STDON             0x0100
#define STERR             0x8000
#define ERROR_I24_BAD_COMMAND  0x0003
#define ERROR_I24_GEN_FAILURE  0x000C

/* ---- m32rt.c: flat 32-bit runtime (memory, atomics, locks, port I/O) ---------------------- */
extern void   __cdecl rt_setmem(void *p, UCHAR c, USHORT n);
extern void   __cdecl rt_movmem(void *dst, const void *src, USHORT n);
extern UCHAR  __cdecl rt_tas(UCHAR *p);
extern void   __cdecl rt_atomic_inc(USHORT *p);
extern void   __cdecl rt_atomic_dec(USHORT *p);
extern USHORT __cdecl rt_atomic_dec_nz(USHORT *p);
extern void   __cdecl tcom_always(char c);
extern void   __cdecl rt_cli(void);
extern void   __cdecl rt_sti(void);
extern USHORT __cdecl rt_getif(void);
extern USHORT __cdecl rt_cpu_id(void);
extern USHORT __cdecl rt_irq_save(void);
extern void   __cdecl rt_irq_restore(USHORT flags);
extern USHORT __cdecl rt_lock_try(USHORT *p, USHORT id);
extern USHORT __cdecl rt_lock_acquire(USHORT *p, USHORT id);
extern void   __cdecl rt_lock_release(USHORT *p);
extern USHORT __cdecl rt_wait_zero(USHORT *p, USHORT rounds);

extern ULONG  __cdecl dd_inpd(USHORT port);
extern void   __cdecl dd_outpd(USHORT port, ULONG v);
extern void   __cdecl dd_iodelay(USHORT us);

/* Native 32-bit arithmetic compatibility helper (was 16-bit asm) */
#define rt_imul16(a, b) ((long)((short)(a)) * (long)((short)(b)))

#endif
