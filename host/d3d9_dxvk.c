/* x86 COM/guest memory boundary for native ARM64 DXVK. */
#include "com.h"
#include "input.h"
#include <errno.h>
#include <time.h>
#include "query_wait.inc"          /* android-port-native-libs: dxvk/ */
#include "dxvk_query_stall.inc"

/* query_type, issue_flags, issue_ns: an IDirect3DQuery9's type and last Issue, for the stuck-query log. */
typedef struct dxvk_object {void_com_object com;void *native;unsigned kind;struct dxvk_object *next;
    uint32_t query_type,issue_flags;uint64_t issue_ns;} dxvk_object;
#define DXVK_OBJECT_BUCKETS 1024u
static dxvk_object *dxvk_objects[DXVK_OBJECT_BUCKETS];
static unsigned dxvk_object_bucket(unsigned kind,void *native)
{
    uintptr_t key=(uintptr_t)native>>4;
    return (unsigned)(key^(key>>11)^((uintptr_t)kind*0x9E3779B1u))&(DXVK_OBJECT_BUCKETS-1u);
}
extern uint32_t void_dxvk_native_call(unsigned,void *,unsigned,const uint32_t *);
extern uint32_t void_dxvk_native_create9(uint32_t);
extern uint32_t void_dxvk_native_addref(void *);
extern uint32_t void_dxvk_native_release(void *);
static uint32_t dxvk_guest_call(uint32_t,unsigned,unsigned,const uint32_t *);
static uint64_t dxvk_now_ns(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000000000u+(uint64_t)t.tv_nsec;}
/* Direct3D runs outside the host lock (core.c skips the gate of DXVK:: methods): the render thread makes some
 * 15,000 calls a frame and waited ~11 ms a frame for that lock. The bridge's tables and DXVK (not created
 * MULTITHREADED) take this lock instead; host state (guest heap, COM table, postfx, frame hooks) still takes
 * the host lock, always inside this one. Host code reaches Direct3D only through void_call_guest, which drops
 * the host lock first, so the order never inverts. */
/* Recursive, nearly always uncontended (UE3 calls Direct3D from its rendering thread): the owner's thread
 * pointer and a depth, a futex only when another thread waits. Cheaper than a recursive pthread mutex, which
 * cost the render thread 2% in trylock/unlock. */
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
static uint32_t dxvk_lock_word;            /* 0 free, 1 held, 2 held with waiters */
static void *dxvk_lock_owner;
static unsigned dxvk_lock_depth;            /* the owner's */
static inline void *dxvk_self(void){return __builtin_thread_pointer();}
static __attribute__((noinline)) void dxvk_lock_slow(void)
{
    uint32_t c=__atomic_exchange_n(&dxvk_lock_word,2,__ATOMIC_ACQUIRE);
    while(c){syscall(SYS_futex,&dxvk_lock_word,FUTEX_WAIT|FUTEX_PRIVATE_FLAG,2,NULL,NULL,0);
             c=__atomic_exchange_n(&dxvk_lock_word,2,__ATOMIC_ACQUIRE);}
}
/* Returns 0 if it had to wait. */
static inline int dxvk_lock_enter(void)
{
    void *self=dxvk_self();
    if(__atomic_load_n(&dxvk_lock_owner,__ATOMIC_RELAXED)==self){++dxvk_lock_depth;return 1;}
    uint32_t c=0;int fast=__atomic_compare_exchange_n(&dxvk_lock_word,&c,1,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED);
    if(!fast)dxvk_lock_slow();
    __atomic_store_n(&dxvk_lock_owner,self,__ATOMIC_RELAXED);dxvk_lock_depth=1;
    return fast;
}
static inline void dxvk_lock_leave(void)
{
    if(--dxvk_lock_depth)return;
    __atomic_store_n(&dxvk_lock_owner,NULL,__ATOMIC_RELAXED);
    if(__atomic_exchange_n(&dxvk_lock_word,0,__ATOMIC_RELEASE)==2)
        syscall(SYS_futex,&dxvk_lock_word,FUTEX_WAKE|FUTEX_PRIVATE_FLAG,1,NULL,NULL,0);
}
static void dxvk_return_float(uint32_t bits)
{
    float value;memcpy(&value,&bits,4);
#ifdef RECOMP_X87_WINDOW
    fp_window_push(value);
#else
    fp_push_impl(g_st,&g_fp_top,value);
#endif
}
#include "guest_methods.inc"   /* android-port-native-libs: build/dxvk/, made by tools/generate_dxvk_bridge.py */

void *void_dxvk_guest_memory(uint32_t va,uint32_t bytes,int write)
{
    if(!va||!(write?void_vm_writable(va,bytes):void_vm_readable(va,bytes)))
        void_lift_trap(g_cur_func,"DXVK invalid guest memory span");
    return GPTR(va);
}
uint32_t void_dxvk_guest_alloc(uint32_t bytes){int t=void_host_gate_enter();uint32_t va=void_galloc(bytes);void_host_gate_leave(t);return va;}
void void_dxvk_guest_free(uint32_t va){int t=void_host_gate_enter();void_gfree(va);void_host_gate_leave(t);}
void void_dxvk_host_log(const char *text){void_log("[dxvk] %s",text);}
void *void_dxvk_unwrap_guest(uint32_t guest)
{
    if(!guest)return NULL;
    void_com_object *base=void_com_host(guest);
    for(unsigned kind=0;kind<sizeof(dxvk_classes)/sizeof(*dxvk_classes);++kind)
        if(base->cls==&dxvk_classes[kind]){
            dxvk_object *object=(dxvk_object*)base;
            if(object->kind!=kind)void_lift_trap(g_cur_func,"DXVK object kind mismatch");
            return object->native;
        }
    void_lift_trap(g_cur_func,"DXVK object has another COM owner");
    return NULL;
}
static void dxvk_destroy(void_com_object *base)
{
    dxvk_object *object=(dxvk_object*)base,**at=&dxvk_objects[dxvk_object_bucket(object->kind,object->native)];
    while(*at&&*at!=object)at=&(*at)->next;
    if(*at)*at=object->next;
    free(object);
}
/* Each incoming native pointer already owns one reference. */
static uint32_t dxvk_wrap_native(unsigned,void *);
uint32_t void_dxvk_wrap_native(unsigned kind,void *native)
{
    int t=void_host_gate_enter();uint32_t guest=dxvk_wrap_native(kind,native);void_host_gate_leave(t);return guest;
}
static uint32_t dxvk_wrap_native(unsigned kind,void *native)
{
    if(!native)return 0;
    if(kind>=sizeof(dxvk_classes)/sizeof(*dxvk_classes))void_lift_trap(g_cur_func,"DXVK unknown COM interface");
    unsigned bucket=dxvk_object_bucket(kind,native);
    for(dxvk_object *object=dxvk_objects[bucket];object;object=object->next)
        if(object->native==native&&object->kind==kind){void_com_addref(&object->com);return object->com.guest;}
    dxvk_object *object=calloc(1,sizeof(*object));
    if(!object)void_fatal("DXVK object allocation failed");
    object->native=native;object->kind=kind;object->com.destroy=dxvk_destroy;
    uint32_t guest=void_com_wrap(&object->com,&dxvk_classes[kind],0);
    object->next=dxvk_objects[bucket];dxvk_objects[bucket]=object;
    return guest;
}
static uint32_t dxvk_guest_call_locked(uint32_t,unsigned,unsigned,const uint32_t *,int *);
static uint32_t dxvk_guest_call(uint32_t guest,unsigned kind,unsigned slot,const uint32_t *args)
{
    if(!dxvk_lock_enter()){
        /* Lock order is Direct3D, then host: a caller holding the host lock here could deadlock. */
        static int said;
        if(void_host_gate_owned()&&!__atomic_exchange_n(&said,1,__ATOMIC_RELAXED))
            void_log("[dxvk] Direct3D call kind %u slot %u waited with the host lock held",kind,slot);
    }
    /* IDirect3D9 (device creation), Present, Reset and the device's Release run whole under the host lock: they
     * are rare and reach the frame hooks, the guest heap and postfx. Other Releases (shaders, every draw) take it
     * only for the last reference (void_com_release). */
    int whole=kind==1u||(kind==2u&&(slot==2u||slot==16u||slot==17u))||(kind==17u&&slot==3u);
    int gate=whole?void_host_gate_enter():0;
    uint32_t result=dxvk_guest_call_locked(guest,kind,slot,args,&gate);
    void_host_gate_leave(gate);
    dxvk_lock_leave();
    if((kind==2u&&slot==17u)||(kind==17u&&slot==3u))void_game_hold_wait(0);
    return result;
}
/* IDirect3D9 GetAdapterModeCount 6 / EnumAdapterModes 7: DXVK lists one mode, the Android display, and a game
 * may snap its fullscreen resolution to the listed modes. List the 16:9 sizes up to the display as well, so
 * the game's own resolution setting applies; the surface scales the
 * frame to the screen. On a wider display each of those heights is also listed in the display's own shape (width
 * rounded up to a multiple of 8, like the render size), so a frame that fills the screen is a listed mode too. The display
 * itself comes last, as the largest. At most 13 modes. */
#define DXVK_MODE_MAX 13u
static unsigned dxvk_modes(uint32_t *w,uint32_t *h)
{
    static const uint32_t sizes[][2]={{854,480},{960,540},{1024,576},{1280,720},{1366,768},{1600,900}};
    const char *dw=getenv("VOID_RENDER_WIDTH"),*dh=getenv("VOID_RENDER_HEIGHT");
    uint32_t width=dw?(uint32_t)atoi(dw):0,height=dh?(uint32_t)atoi(dh):0;
    unsigned n=0;
    for(unsigned i=0;i<sizeof sizes/sizeof*sizes;++i){
        if(!(sizes[i][0]<width&&sizes[i][1]<height))continue;
        if(w){w[n]=sizes[i][0];h[n]=sizes[i][1];}++n;
        uint32_t shaped=(uint32_t)((((uint64_t)sizes[i][1]*width+height/2)/height+7)/8*8);
        if(shaped>sizes[i][0]+8u&&shaped<width){   /* a 16:9 display only rounds: list nothing new */if(w){w[n]=shaped;h[n]=sizes[i][1];}++n;}
    }
    if(width&&height){if(w){w[n]=width;h[n]=height;}++n;}
    return n;
}
static uint32_t dxvk_guest_call_locked(uint32_t guest,unsigned kind,unsigned slot,const uint32_t *args,int *gate)
{
    /* Present(src, dst, hDestWindowOverride, dirty): the native side has the Android surface, so a guest
     * window handle means nothing here and the bridge refuses an override. The 64-bit host already drops
     * it; do the same here instead of failing the call. */
    uint32_t present_args[5];
    if((kind==2u&&slot==17u)||(kind==17u&&slot==3u)){
        unsigned n=kind==2u?4u:5u;
        for(unsigned i=0;i<n;++i)present_args[i]=args[i];
        present_args[2]=0;
        args=present_args;
    }
    if(kind==1u&&(slot==6u||slot==7u)){
        dxvk_object *d3d=void_com_host(guest);
        uint32_t native_count=void_dxvk_native_call(1u,d3d->native,6u,args);
        uint32_t w[DXVK_MODE_MAX],h[DXVK_MODE_MAX];unsigned n=dxvk_modes(w,h);
        if(!native_count||!n)return slot==6u?native_count:void_dxvk_native_call(1u,d3d->native,7u,args);
        if(slot==6u)return n;
        if(args[2]>=n||!args[3]||!void_vm_writable(args[3],16))return 0x8876086Cu;   /* D3DERR_INVALIDCALL */
        MEM32(args[3])=w[args[2]];MEM32(args[3]+4u)=h[args[2]];MEM32(args[3]+8u)=60u;MEM32(args[3]+12u)=args[1];
        return 0;
    }
    dxvk_object *object=void_com_host(guest);
    if(object->kind!=kind||object->com.cls!=&dxvk_classes[kind])void_lift_trap(g_cur_func,"DXVK vtable/interface mismatch");
    /* Verified guest_methods.inc: Device9 kind 2/Present 17; SwapChain9 kind 17/Present 3. */
    if((kind==2u&&slot==17u)||(kind==17u&&slot==3u)) {
        extern void void_adpf_work_end(void);
        extern void void_postfx_present(uint32_t);
        void_postfx_present(kind==2u?guest:0);
        void_adpf_work_end();
    }
    if(slot==1){void_dxvk_native_addref(object->native);return void_com_addref(&object->com);}
    if(slot==2){
        if(kind==2u&&object->com.refs==1){extern void void_postfx_reset(uint32_t);void_postfx_reset(guest);}
        void_dxvk_native_release(object->native);return void_com_release(&object->com);
    }
    extern int void_postfx_draw(uint32_t,unsigned,const uint32_t*,uint32_t*);
    extern void void_postfx_reset(uint32_t);
    if(kind==2u&&slot==16u)void_postfx_reset(guest);
    uint32_t result;
    /* DrawPrimitiveUP 83 / DrawIndexedPrimitiveUP 84: postfx allocates guest memory. */
    if(kind==2u&&(slot==83u||slot==84u)&&!void_host_gate_owned())*gate=void_host_gate_enter();
    if(!(kind==2u&&(slot==83u||slot==84u)&&void_postfx_draw(guest,slot,args,&result)))
        result=void_dxvk_native_call(kind,object->native,slot,args);
    /* Verified guest_methods.inc: Query9 kind 16/GetData slot 7. No native
     * query or guest output pointer remains live across the machine unlock. */
    if(kind==16u&&slot==7u)dxvk_query_wait(result,args[2]);
    /* Verified guest_methods.inc: Device9 CreateQuery 118 (type, out query); Query9 Issue 6 (flags). */
    if(kind==2u&&slot==118u&&!result&&args[1]&&void_vm_writable(args[1],4)&&MEM32(args[1])){
        dxvk_object *query=void_com_host(MEM32(args[1]));
        if(query&&query->kind==16u)query->query_type=args[0];
    }
    if(kind==16u&&slot==6u){object->issue_flags=args[0];object->issue_ns=dxvk_now_ns();}
    /* The mouse works in the back buffer's size, as on the OpenGL ES renderer (d3d9_device.c): a touch is mapped
     * into the presented image, and a game whose back buffer is not the default 1280x720 (or not the display's
     * shape) otherwise gets the cursor away from the finger. IDirect3D9::CreateDevice 16 (parameters in args[4]),
     * IDirect3DDevice9::Reset 16 (args[0]); D3DPRESENT_PARAMETERS starts with BackBufferWidth and Height. */
    if(!result&&slot==16u&&(kind==1u||kind==2u)){
        uint32_t pp=kind==1u?args[4]:args[0];
        if(pp&&void_vm_readable(pp,8)&&MEM32(pp)&&MEM32(pp+4u))void_input_set_screen_size((int)MEM32(pp),(int)MEM32(pp+4u));
    }
    /* A FLUSH poll DXVK has answered S_FALSE for too long (dxvk_query_stall.inc): log it, answer "done". */
    if(kind==16u&&slot==7u){
        static _Thread_local dxvk_query_stall stall;
        static uint64_t limit_ns=~0ull;
        if(limit_ns==~0ull)limit_ns=dxvk_query_stall_limit_ns(getenv("VOID_DXVK_QUERY_TIMEOUT_MS"));
        uint32_t polls;uint64_t stuck_ns;
        if(dxvk_query_stall_note(&stall,guest,result,args[2],object->issue_ns,dxvk_now_ns(),limit_ns,&polls,&stuck_ns)){
            static unsigned said;
            if(said++<64||stuck_ns>=limit_ns)void_log("[dxvk] query %08X type %u stuck: S_FALSE to %u FLUSH polls over %llu ms; last Issue %s "
                "%llu ms ago; answered done (VOID_DXVK_QUERY_TIMEOUT_MS)",guest,object->query_type,polls,
                (unsigned long long)(stuck_ns/1000000u),object->issue_flags==2u?"BEGIN":object->issue_flags==1u?"END":
                object->issue_ns?"other":"never",(unsigned long long)(object->issue_ns?(dxvk_now_ns()-object->issue_ns)/1000000u:0u));
            result=0x8876086Cu;   /* answered below as a query DXVK rejects */
        }
    }
    /* Games may ask GetData of queries DXVK holds unanswerable (begun, not ended, or never issued) and treat
     * D3DERR_INVALIDCALL as fatal (e.g. UE3's D3D9Query.cpp), where Windows drivers answer. Answer "done, visible": an
     * occlusion count that culls nothing, TRUE for an event query. */
    if(kind==16u&&slot==7u&&result==0x8876086Cu){
        if(args[0]&&args[1]>=4u&&void_vm_writable(args[0],4))MEM32(args[0])=args[1]==4u?100000u:1u;
        if(args[0]&&args[1]==8u&&void_vm_writable(args[0],8)){MEM32(args[0])=100000u;MEM32(args[0]+4u)=0;}
        result=0;
    }
    /* Bring-up diagnostics: a failing query call (Query9, or Device9 CreateQuery 118) and its arguments. */
    if((int32_t)result<0&&(kind==16u||(kind==2u&&slot==118u))){
        static int said;
        if(said++<32)void_log("[dxvk] call kind %u slot %u failed %08X (args %08X %08X %08X)",kind,slot,result,args[0],args[1],args[2]);
    }
    return result;
}
uint32_t void_dxvk_create9(uint32_t sdk){return void_dxvk_native_create9(sdk);}
