#include <unwind.h>
typedef unsigned long uptr; typedef unsigned char u8;
long write(int,const void*,unsigned long); _Noreturn void abort(void);
static uptr uleb(const u8 **p){ uptr r=0; int s=0; u8 b; do { b=*(*p)++; r|=(uptr)(b&0x7f)<<s; s+=7; } while(b&0x80); return r; }
static uptr enc(const u8 **p, u8 e){
  uptr v=0; const u8 *q=*p;
  if ((e & 0xf0) != 0x00 && (e & 0xf0) != 0x10) { static const char m[]="koo_personality: an encoding it does not read\n"; write(2,m,sizeof m-1); abort(); }
  switch(e&0x0f){
    case 0x01: return uleb(p);
    case 0x03: v=*(const unsigned int*)q; *p+=4; break;
    case 0x0b: v=(uptr)(long)*(const int*)q; *p+=4; break;
    case 0x04: case 0x0c: v=*(const uptr*)q; *p+=8; break;
    default: { static const char m[]="koo_personality: an encoding it does not read\n"; write(2,m,sizeof m-1); abort(); }
  }
  if((e&0x70)==0x10) v+=(uptr)q;
  return v;
}
_Unwind_Reason_Code koo_personality(int version, _Unwind_Action actions, unsigned long cls,
    struct _Unwind_Exception *ex, struct _Unwind_Context *ctx){
  (void)version;(void)cls;
  if(actions & _UA_SEARCH_PHASE) return _URC_CONTINUE_UNWIND;
  const u8 *p=(const u8*)_Unwind_GetLanguageSpecificData(ctx);
  if(!p) return _URC_CONTINUE_UNWIND;
  uptr start=_Unwind_GetRegionStart(ctx), ip=_Unwind_GetIP(ctx)-1, lpstart=start;
  u8 lpe=*p++; if(lpe!=0xff) lpstart=enc(&p,lpe);
  u8 tte=*p++; if(tte!=0xff) (void)uleb(&p);
  u8 cse=*p++; uptr len=uleb(&p); const u8 *end=p+len;
  while(p<end){
    uptr s=enc(&p,cse), l=enc(&p,cse), lp=enc(&p,cse); (void)uleb(&p);
    if(ip>=start+s && ip<start+s+l){
      if(!lp) return _URC_CONTINUE_UNWIND;
      _Unwind_SetGR(ctx,__builtin_eh_return_data_regno(0),(uptr)ex);
      _Unwind_SetGR(ctx,__builtin_eh_return_data_regno(1),0);
      _Unwind_SetIP(ctx,lpstart+lp);
      return _URC_INSTALL_CONTEXT;
    }
  }
  return _URC_CONTINUE_UNWIND;
}
