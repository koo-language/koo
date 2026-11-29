/* Frames with cleanups compiled to LLVM IR, their personality renamed koo_personality,
   run on an mmap'd stack of 8 MiB with a guard page, as a task's is. */
typedef unsigned long uptr; typedef long jmp_buf[64];
int setjmp(jmp_buf); _Noreturn void longjmp(jmp_buf,int); _Noreturn void abort(void);
long write(int,const void*,unsigned long);
void *mmap(void*,unsigned long,int,int,int,long); int mprotect(void*,unsigned long,int);
typedef struct { char pad[64]; } attr_t; /* opaque, big enough on both libcs */
int pthread_attr_init(void*); int pthread_attr_setstack(void*,void*,unsigned long);
int pthread_create(void*,const void*,void*(*)(void*),void*); int pthread_join(uptr,void**);
#include <unwind.h>
static jmp_buf boundary; static uptr boundary_cfa; static int drops;
static struct _Unwind_Exception ex;
static void done(_Unwind_Reason_Code r, struct _Unwind_Exception *e){ (void)r;(void)e; }
static void drop(int *p){ drops++; char b[7]="drop x\n"; b[5]=(char)(48+*p); write(1,b,7); }
static _Unwind_Reason_Code stop(int v,_Unwind_Action a,_Unwind_Exception_Class c,struct _Unwind_Exception*e,struct _Unwind_Context*ctx,void*arg){
  (void)v;(void)c;(void)e;(void)arg; uptr cfa = ctx ? _Unwind_GetCFA(ctx) : 0;
  if (cfa == boundary_cfa) longjmp(boundary, 1);
  if (a & _UA_END_OF_STACK) abort(); /* never past the boundary */
  return _URC_NO_REASON; }
__attribute__((noinline)) static void raise_cancel(void){ ex.exception_class=0x4b4f4f00434e434cULL; ex.exception_cleanup=done; _Unwind_ForcedUnwind(&ex, stop, 0); abort(); }
__attribute__((noinline)) static void f3(int n){ int x __attribute__((cleanup(drop))) = 3; for(int i=0;;i++){ if(i==n) raise_cancel(); } }
__attribute__((noinline)) static void f2(int n){ int x __attribute__((cleanup(drop))) = 2; f3(n); }
__attribute__((noinline)) static void f1(int n){ int x __attribute__((cleanup(drop))) = 1; f2(n); }
__attribute__((noinline)) static int with_boundary(int n){ boundary_cfa=(uptr)__builtin_dwarf_cfa(); if (setjmp(boundary)) return -1; f1(n); return 0; }
static int result;
static void *task(void *arg){ (void)arg; result = with_boundary(6); return 0; }
int main(void){
  unsigned long size = 8ul<<20, guard = 1ul<<16;
  int anon = 0x20; /* MAP_ANONYMOUS on Linux */
#ifdef __APPLE__
  anon = 0x1000;
#endif
  char *s = mmap(0, size, 3, 2|anon, -1, 0); if ((long)s == -1) abort();
  mprotect(s, guard, 0);
  long attr[16]; uptr th; pthread_attr_init(attr); pthread_attr_setstack(attr, s, size);
  if (pthread_create(&th, attr, task, 0)) abort(); pthread_join(th, 0);
  char b[]="result ? drops ? on an mmap'd stack\n"; b[7]= result==-1?'B':'X'; b[15]=(char)(48+drops); write(1,b,sizeof b-1);
  return !(result==-1 && drops==3);
}
