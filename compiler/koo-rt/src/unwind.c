/* Cancellation is unwinding (docs/proposals/concurrency.md, 4.3).
 *
 * Compiled code raises a forced unwind from a Koo frame. The unwinder runs the cleanup
 * pads of every Koo frame on the way, which drop what those frames hold, and the stop
 * function below ends it at the innermost guard. The guard is `koo_guarded`, which holds
 * the `setjmp` and nothing else. Its frame is known by the address it goes on at once
 * what it called returns, which is the same in every frame of `koo_guarded`: the
 * unwinder goes from the inside out, so the first such frame it meets is the innermost
 * guard's.
 *
 * Two other ways of knowing the frame do not work. The frame's address as
 * `__builtin_dwarf_cfa` gives it is, on arm64, 16 bytes from the address the unwinder
 * gives the same frame. And the start of the function the unwinder reports is, on
 * macOS, the start of the first of the neighbouring functions whose rules for unwinding
 * are the same, which the linker keeps as one.
 *
 * This file is compiled by the clang that links the program, for the program's target,
 * so that it is the same code on every target. The personality is the one the spike in
 * docs/proposals/unwind-spike ran: it reads LLVM's call-site table and installs cleanup
 * pads, and it never catches. */
/* What it needs of the unwinder, declared here rather than taken from <unwind.h>, which
 * includes the C library's headers, and a program built for another machine has none
 * of that machine's. The values are the Itanium C++ ABI's, which both targets use. */
typedef enum {
  _URC_NO_REASON = 0,
  _URC_INSTALL_CONTEXT = 7,
  _URC_CONTINUE_UNWIND = 8
} _Unwind_Reason_Code;
typedef int _Unwind_Action;
#define _UA_SEARCH_PHASE 1
#define _UA_END_OF_STACK 16
struct _Unwind_Exception;
struct _Unwind_Context;
void *_Unwind_GetLanguageSpecificData(struct _Unwind_Context *);
unsigned long _Unwind_GetRegionStart(struct _Unwind_Context *);
unsigned long _Unwind_GetIP(struct _Unwind_Context *);
void _Unwind_SetGR(struct _Unwind_Context *, int, unsigned long);
void _Unwind_SetIP(struct _Unwind_Context *, unsigned long);

typedef unsigned long uptr;
typedef unsigned char u8;

long write(int, const void *, unsigned long);
_Noreturn void abort(void);
int _setjmp(void *);

/* In the support library (koo-rt/src/actor.rs). */
void *koo_guard_enter_stopping(void);
void koo_guard_done(void);
void koo_guard_done_stopping(void);
int koo_unwind_stops(void);
_Noreturn void koo_unwind_land(void);

static _Noreturn void koo_unwind_fault(const char *message, unsigned long len) {
  write(2, message, len);
  abort();
}

#define FAULT(text) koo_unwind_fault(text, sizeof text - 1)

static uptr uleb(const u8 **p) {
  uptr r = 0;
  int s = 0;
  u8 b;
  do {
    b = *(*p)++;
    r |= (uptr)(b & 0x7f) << s;
    s += 7;
  } while (b & 0x80);
  return r;
}

static uptr enc(const u8 **p, u8 e) {
  uptr v = 0;
  const u8 *q = *p;
  if ((e & 0xf0) != 0x00 && (e & 0xf0) != 0x10)
    FAULT("koo: the unwinder met a pointer encoding it does not read\n");
  switch (e & 0x0f) {
  case 0x01:
    return uleb(p);
  case 0x03:
    v = *(const unsigned int *)q;
    *p += 4;
    break;
  case 0x0b:
    v = (uptr)(long)*(const int *)q;
    *p += 4;
    break;
  case 0x04:
  case 0x0c:
    v = *(const uptr *)q;
    *p += 8;
    break;
  default:
    FAULT("koo: the unwinder met a pointer encoding it does not read\n");
  }
  if ((e & 0x70) == 0x10)
    v += (uptr)q;
  return v;
}

_Unwind_Reason_Code koo_personality(int version, _Unwind_Action actions, unsigned long cls,
                                    struct _Unwind_Exception *ex, struct _Unwind_Context *ctx) {
  (void)version;
  (void)cls;
  if (actions & _UA_SEARCH_PHASE)
    return _URC_CONTINUE_UNWIND;
  const u8 *p = (const u8 *)_Unwind_GetLanguageSpecificData(ctx);
  if (!p)
    return _URC_CONTINUE_UNWIND;
  uptr start = _Unwind_GetRegionStart(ctx), ip = _Unwind_GetIP(ctx) - 1, lpstart = start;
  u8 lpe = *p++;
  if (lpe != 0xff)
    lpstart = enc(&p, lpe);
  u8 tte = *p++;
  if (tte != 0xff)
    (void)uleb(&p);
  u8 cse = *p++;
  uptr len = uleb(&p);
  const u8 *end = p + len;
  while (p < end) {
    uptr s = enc(&p, cse), l = enc(&p, cse), lp = enc(&p, cse);
    (void)uleb(&p);
    if (ip >= start + s && ip < start + s + l) {
      if (!lp)
        return _URC_CONTINUE_UNWIND;
      _Unwind_SetGR(ctx, __builtin_eh_return_data_regno(0), (uptr)ex);
      _Unwind_SetGR(ctx, __builtin_eh_return_data_regno(1), 0);
      _Unwind_SetIP(ctx, lpstart + lp);
      return _URC_INSTALL_CONTEXT;
    }
  }
  return _URC_CONTINUE_UNWIND;
}

/* Lets the unwinder run every pad below the innermost guard, and lands in the guard. */
/* Where a frame of `koo_guarded` goes on when the body it called returns. */
static uptr guard_return;

_Unwind_Reason_Code koo_unwind_stop(int version, _Unwind_Action actions, unsigned long cls,
                                    struct _Unwind_Exception *ex, struct _Unwind_Context *ctx,
                                    void *param) {
  (void)version;
  (void)cls;
  (void)ex;
  (void)param;
  if (_Unwind_GetIP(ctx) == __atomic_load_n(&guard_return, __ATOMIC_RELAXED)) {
    if (!koo_unwind_stops())
      FAULT("koo: a cancellation met a guard that is not the innermost; this is a bug in Koo\n");
    koo_unwind_land();
  }
  if (actions & _UA_END_OF_STACK)
    FAULT("koo: a cancellation found no guard to stop at; this is a bug in Koo\n");
  return _URC_NO_REASON;
}

/* Called when `_Unwind_ForcedUnwind` comes back, which it only does when it fails. */
_Noreturn void koo_unwind_failed(void) {
  FAULT("koo: a cancellation could not unwind; this is a bug in Koo\n");
}

/* Runs the function value `f`, which takes nothing and returns nothing, under a guard.
 * Answers 0 when it returned, 1 when it panicked and 2 when it was cancelled. Nothing of
 * the program's lives in this frame, so the `longjmp` that comes back here skips
 * nothing. */
__attribute__((noinline)) static void guard_call(void **f) {
  __atomic_store_n(&guard_return, (uptr)__builtin_return_address(0), __ATOMIC_RELAXED);
  void (*code)(void **) = (void (*)(void **))f[1];
  code(f);
}

__attribute__((noinline)) long koo_guarded(void **f) {
  void *mark = koo_guard_enter_stopping();
  int came_back = _setjmp(mark);
  if (came_back == 0) {
    guard_call(f);
    koo_guard_done_stopping();
  }
  return came_back;
}
