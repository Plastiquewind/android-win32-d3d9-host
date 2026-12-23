/* Real own-PID API sessions: verify the actual duration passed to Android. */
#include "../host/adpf.c"
#include <assert.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>

void void_log(const char *format, ...)
{
    va_list args;va_start(args,format);vfprintf(stderr,format,args);fputc('\n',stderr);va_end(args);
}
static APerformanceHintSession *(*real_create)(APerformanceHintManager *,const int32_t *,size_t,int64_t);
static int (*real_report)(APerformanceHintSession *,int64_t);
static int64_t expected_target;
static unsigned creates,reports;
static APerformanceHintSession *capture_create(APerformanceHintManager *manager,const int32_t *tids,size_t count,int64_t target)
{
    assert(count==1&&tids[0]==syscall(SYS_gettid)&&target==expected_target);
    APerformanceHintSession *session=real_create(manager,tids,count,target);
    printf("native create target_ns=%lld tid=%d session=%p\n",(long long)target,tids[0],(void *)session);
    ++creates;return session;
}
static int capture_report(APerformanceHintSession *session,int64_t actual)
{
    assert(actual>0);int result=real_report(session,actual);assert(!result);++reports;return result;
}
static void work(void)
{
    volatile uint32_t sum=0;for(uint32_t i=0;i<5000;++i)sum+=i;assert(sum==12497500);
}
static int session(int64_t target)
{
    expected_target=target;errno=1234;
    void_adpf_cancel(0);void_adpf_work_begin();
    if(!adpf_tls.session) {
        fprintf(stderr,"UNAVAILABLE native session target_ns=%lld pid=%d uid=%d\n",(long long)target,getpid(),getuid());return 0;
    }
    assert(!adpf_tls.failed&&errno==1234);
    unsigned before=reports;void_adpf_work_begin();work();void_adpf_work_end();
    assert(reports==before+1&&errno==1234);
    void_adpf_work_begin();work();void_adpf_cancel(1);void_adpf_work_end();assert(reports==before+1);
    void_adpf_thread_close();assert(!adpf_tls.session&&errno==1234);
    return 1;
}
static void *owner_session(void *target)
{
    return (void *)(uintptr_t)session(*(int64_t *)target);
}
/* The target changes while a thread has a session: stand-ins for the API, so it runs where Android grants none. */
static int64_t made[8];
static unsigned made_count,open_count,sent;
static APerformanceHintSession *fake_create(APerformanceHintManager *manager,const int32_t *tids,size_t count,int64_t target)
{
    (void)manager;(void)tids;assert(count==1&&!open_count&&made_count<8);
    made[made_count++]=target;++open_count;return (APerformanceHintSession *)&made[made_count-1];
}
static int fake_report(APerformanceHintSession *session,int64_t actual)
{
    assert(actual>0&&(int64_t *)session==&made[made_count-1]);++sent;return 0;
}
static void fake_close(APerformanceHintSession *session)
{
    assert((int64_t *)session==&made[made_count-1]&&open_count==1);--open_count;
}
static void interval(void) { void_adpf_work_begin();work();void_adpf_work_end(); }
static void *live_target(void *unused)
{
    interval();assert(made_count==1&&made[0]==16666666&&!sent);     /* the interval that makes a session is no sample */
    interval();interval();assert(made_count==1&&sent==2);
    void_adpf_set_target(30);
    interval();assert(made_count==2&&made[1]==33333333&&open_count==1&&sent==2);
    interval();assert(made_count==2&&sent==3);
    void_adpf_set_target(30);interval();assert(made_count==2&&sent==4);    /* the same target keeps the session */
    void_adpf_set_target(45);void_adpf_set_target(60);
    interval();interval();assert(made_count==3&&made[2]==16666666&&sent==5);    /* only the last of two changes counts */
    void_adpf_thread_close();assert(!open_count);return unused;
}
static void live(void)
{
    pthread_once(&adpf_once,adpf_load);__typeof__(adpf_api) real=adpf_api;
    if(!real.ready)assert(!pthread_key_create(&adpf_key,adpf_destroy));
    adpf_api.create=fake_create;adpf_api.report=fake_report;adpf_api.close=fake_close;adpf_api.ready=1;
    void_adpf_cancel(0);
    pthread_t thread;assert(!pthread_create(&thread,NULL,live_target,NULL));assert(!pthread_join(thread,NULL));
    adpf_api=real;puts("PASS live target: one session at a time, made anew only for another target");
}
int main(void)
{
    setvbuf(stdout,NULL,_IONBF,0);alarm(10);assert(adpf_target_ns==16666666);
    live();
    const int invalid[]={0,-1,1001,INT_MIN,INT_MAX};
    for(unsigned i=0;i<sizeof invalid/sizeof *invalid;++i){void_adpf_set_target(invalid[i]);assert(adpf_target_ns==16666666);}
    pthread_once(&adpf_once,adpf_load);
    if(!adpf_api.ready){fprintf(stderr,"UNAVAILABLE real ADPF manager pid=%d uid=%d\n",getpid(),getuid());return 2;}
    real_create=adpf_api.create;real_report=adpf_api.report;
    adpf_api.create=capture_create;adpf_api.report=capture_report;
    int64_t targets[]={16666666,22222222,8333333};const int fps[]={60,45,120};unsigned accepted=0;
    for(unsigned i=0;i<3;++i) {
        if(i)void_adpf_set_target(fps[i]);
        assert(adpf_target_ns==targets[i]);
        pthread_t thread;assert(!pthread_create(&thread,NULL,owner_session,&targets[i]));
        void *result;assert(!pthread_join(thread,&result));accepted+=(unsigned)(uintptr_t)result;
    }
    void_adpf_set_target(0);assert(adpf_target_ns==8333333);
    assert(creates==3&&reports==accepted);
    if(accepted!=3) {
        fprintf(stderr,"UNAVAILABLE framework accepted %u/3 sessions; all 3 real native target arguments verified\n",accepted);return 2;
    }
    puts("PASS real Android ADPF targets: default60=16666666ns,45=22222222ns,120=8333333ns; invalid unchanged, 3 native owner sessions/reports, epoch cancellation, errno and close");
    return 0;
}
