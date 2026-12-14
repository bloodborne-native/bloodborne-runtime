/* libkernel/libScePosix process services: clocks, sleeping, errno mapping,
 * pthread once/keys, signal bookkeeping and a narrow sysctl. Guest values
 * use FreeBSD numbering; host errno values never reach the guest directly. */
#define _GNU_SOURCE
#include "runtime.h"
#include "cpu/bbcpu.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#include <dlfcn.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/time.h>
#ifdef __x86_64__
#include <x86intrin.h>
#endif
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
#define PAGE 16384

typedef struct { int64_t sec, nsec; } GuestTimespec;
typedef struct { int64_t sec, usec; } GuestTimeval;

int32_t runtime_guest_errno(int e) {
    switch (e) {
    case 0: return 0;
    case EPERM: return 1; case ENOENT: return 2; case ESRCH: return 3; case EINTR: return 4;
    case EIO: return 5; case ENXIO: return 6; case E2BIG: return 7; case ENOEXEC: return 8;
    case EBADF: return 9; case ECHILD: return 10; case EDEADLK: return 11; case ENOMEM: return 12;
    case EACCES: return 13; case EFAULT: return 14; case EBUSY: return 16; case EEXIST: return 17;
    case EXDEV: return 18; case ENODEV: return 19; case ENOTDIR: return 20; case EISDIR: return 21;
    case EINVAL: return 22; case ENFILE: return 23; case EMFILE: return 24; case ENOTTY: return 25;
    case EFBIG: return 27; case ENOSPC: return 28; case ESPIPE: return 29; case EROFS: return 30;
    case EMLINK: return 31; case EPIPE: return 32; case ERANGE: return 34; case EAGAIN: return 35;
    case ENAMETOOLONG: return 63; case ENOTEMPTY: return 66; case ETIMEDOUT: return 60;
    case ELOOP: return 62; case ENOSYS: return 78; case EOVERFLOW: return 84; case ECANCELED: return 85;
    default: return 5; /* EIO: unmapped host error */
    }
}
static int32_t fail_posix(int e) { *runtime_errno()=runtime_guest_errno(e); return -1; }

/* ---- clocks and sleeping ---- */
static struct timespec process_start;
__attribute__((constructor)) static void remember_start(void) { clock_gettime(CLOCK_MONOTONIC,&process_start); }
static int host_clock(uint32_t id,clockid_t *out) {
    switch (id) {
    case 0: case 9: case 10: *out=CLOCK_REALTIME; return 1;            /* REALTIME(_PRECISE/_FAST) */
    case 4: case 11: case 12: case 5: case 7: case 8: *out=CLOCK_MONOTONIC; return 1; /* MONOTONIC/UPTIME */
    case 13: *out=CLOCK_REALTIME_COARSE; return 1;                    /* SECOND */
    case 14: *out=CLOCK_THREAD_CPUTIME_ID; return 1;
    case 2: case 15: *out=CLOCK_PROCESS_CPUTIME_ID; return 1;         /* PROF/PROCTIME */
    case 16: case 17: case 18: case 19: *out=CLOCK_MONOTONIC; return 1; /* PS4 network clocks */
    default: return 0;
    }
}
static int clock_read(uint32_t id,GuestTimespec *ts) {
    clockid_t host;
    if (!ts || !host_clock(id,&host)) return EINVAL;
    struct timespec t;
    if (clock_gettime(host,&t)) return errno;
    if (id==13) t.tv_nsec=0;
    ts->sec=t.tv_sec; ts->nsec=t.tv_nsec; return 0;
}
static ABI int32_t kernel_clock_gettime(uint32_t id,GuestTimespec *ts) {
    int e=clock_read(id,ts); return e ? ERR(runtime_guest_errno(e)) : 0;
}
static ABI int32_t posix_clock_gettime(uint32_t id,GuestTimespec *ts) {
    int e=clock_read(id,ts); return e ? fail_posix(e) : 0;
}
static ABI int32_t posix_clock_getres(uint32_t id,GuestTimespec *ts) {
    clockid_t host; struct timespec t;
    if (!host_clock(id,&host)) return fail_posix(EINVAL);
    if (clock_getres(host,&t)) return fail_posix(errno);
    if (ts) { ts->sec=t.tv_sec; ts->nsec=t.tv_nsec; }
    return 0;
}
static ABI uint64_t process_time(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)(t.tv_sec-process_start.tv_sec)*1000000+(uint64_t)((t.tv_nsec-process_start.tv_nsec)/1000);
}
static ABI uint64_t process_time_counter(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)(t.tv_sec-process_start.tv_sec)*1000000000+(uint64_t)(t.tv_nsec-process_start.tv_nsec);
}
static ABI uint64_t process_time_frequency(void) { return 1000000000; }
/* The game's TSC: the CPU's own on x86-64 when its code runs natively, else bbcpu's clock (the
 * same one its translated rdtsc reads). */
static ABI uint64_t read_tsc(void) {
#ifdef __x86_64__
    if (!bbcpu_enabled()) return __rdtsc();
#endif
    return bbcpu_tsc();
}
static uint64_t tsc_hz;
static ABI uint64_t tsc_frequency(void) {
    if (!tsc_hz && bbcpu_enabled()) tsc_hz=BBCPU_TSC_HZ;
#ifdef __x86_64__
    if (!tsc_hz) {
        struct timespec a,b,nap={0,20000000};
        clock_gettime(CLOCK_MONOTONIC,&a); uint64_t t0=__rdtsc();
        nanosleep(&nap,NULL);
        clock_gettime(CLOCK_MONOTONIC,&b); uint64_t t1=__rdtsc();
        uint64_t ns=(uint64_t)(b.tv_sec-a.tv_sec)*1000000000+(uint64_t)(b.tv_nsec-a.tv_nsec);
        tsc_hz=(t1-t0)*1000000000/(ns ? ns : 1);
    }
#endif
    return tsc_hz;
}
/* Shared with the GPU library so flip/label timestamps use the guest's clock. */
uint64_t runtime_process_time_us(void) { return process_time(); }
uint64_t runtime_process_time_counter(void) { return process_time_counter(); }
uint64_t runtime_tsc_frequency(void) { return tsc_frequency(); }
/* bbport (frame stats): how often and how long the game sleeps (it polls GPU labels that way). */
static _Atomic uint64_t sleep_calls, sleep_total_ns, sleep_requested_ns;
void runtime_sleep_stats(uint64_t *calls, uint64_t *ns, uint64_t *requested_ns) {
    *calls=atomic_exchange(&sleep_calls,0); *ns=atomic_exchange(&sleep_total_ns,0);
    *requested_ns=atomic_exchange(&sleep_requested_ns,0);
}
static int sleep_ns(uint64_t ns) {
    struct timespec t={.tv_sec=(time_t)(ns/1000000000),.tv_nsec=(long)(ns%1000000000)}, a, b;
    clock_gettime(CLOCK_MONOTONIC,&a);
    int result=0;
    while (nanosleep(&t,&t)) if (errno!=EINTR) { result=errno; break; }
    clock_gettime(CLOCK_MONOTONIC,&b);
    atomic_fetch_add(&sleep_calls,1);
    atomic_fetch_add(&sleep_requested_ns,ns);
    atomic_fetch_add(&sleep_total_ns,(uint64_t)((b.tv_sec-a.tv_sec)*1000000000+(b.tv_nsec-a.tv_nsec)));
    runtime_wait_note(3,(uint64_t)((b.tv_sec-a.tv_sec)*1000000000+(b.tv_nsec-a.tv_nsec)));
    return result;
}
static ABI int32_t kernel_usleep(uint32_t usec) { sleep_ns((uint64_t)usec*1000); return 0; }
static ABI int32_t posix_usleep(uint32_t usec) { sleep_ns((uint64_t)usec*1000); return 0; }
static ABI uint32_t posix_sleep(uint32_t seconds) { sleep_ns((uint64_t)seconds*1000000000); return 0; }
static ABI int32_t posix_nanosleep(const GuestTimespec *rq,GuestTimespec *rem) {
    if (!rq || rq->nsec<0 || rq->nsec>=1000000000 || rq->sec<0) return fail_posix(EINVAL);
    sleep_ns((uint64_t)rq->sec*1000000000+(uint64_t)rq->nsec);
    if (rem) { rem->sec=0; rem->nsec=0; }
    return 0;
}
static ABI int32_t kernel_nanosleep(const GuestTimespec *rq,GuestTimespec *rem) {
    return posix_nanosleep(rq,rem) ? ERR(*runtime_errno()) : 0;
}
typedef struct { int32_t minuteswest, dsttime; } GuestTimezone;
static ABI int32_t kernel_gettimezone(GuestTimezone *tz) {
    if (!tz) return ERR(22);
    time_t now=time(NULL); struct tm local; localtime_r(&now,&local);
    tz->minuteswest=(int32_t)(-local.tm_gmtoff/60); tz->dsttime=0;
    return 0;
}
static ABI int32_t posix_gettimeofday(GuestTimeval *tv,GuestTimezone *tz) {
    struct timeval t;
    gettimeofday(&t,NULL);
    if (tv) { tv->sec=t.tv_sec; tv->usec=t.tv_usec; }
    if (tz) kernel_gettimezone(tz);
    return 0;
}
static ABI int32_t kernel_gettimeofday(GuestTimeval *tv) {
    if (!tv) return ERR(22);
    return posix_gettimeofday(tv,NULL);
}
static ABI int64_t posix_time(int64_t *out) { int64_t t=(int64_t)time(NULL); if (out) *out=t; return t; }

/* ---- process ---- */
static ABI int32_t get_pagesize(void) { return PAGE; }
static ABI int32_t get_pid(void) { return 1000; }
static ABI int32_t yield(void) { sched_yield(); return 0; }
static ABI __attribute__((noreturn)) void hard_exit(int status) {
    printf("Runtime: guest requested _exit(%d)\n",status);
    runtime_report();
    fflush(stdout);
    _exit(status);
}
static ABI void raise_exception(uint32_t code,uint64_t argument) {
    /* The renderer's own debug assertions on blur-kernel sample counts ("nBaseSamples >= 3",
     * "nSamples >= 2": a game-data value that got small, at +0xbbc429 and +0xc33efe). The code
     * after the check goes on with the value, so a retail build just continued: logged, and the
     * game goes on. BB_GAME_ASSERT_STOP=1 stops as before. Ported from bbport 0.6
     * (deadinside28/bloodborne_pc 8185b88, issue #207); under bbcpu the site is the import's
     * guest return address instead of a host stack scan. */
    {
        const uint64_t base=BB_IMAGE_BASE, hi=base+0x50d96dcull;
        uint64_t at=0;
        if (bbcpu_enabled()) {
            const uint64_t ret=bbcpu_import_return();
            if (ret>=base && ret<hi) at=ret-base;
        } else {
            /* A native call goes through an import stub: the first game address up the stack. */
            const uint64_t *frame=(const uint64_t *)__builtin_frame_address(0);
            for (int i=0;i<64 && !at;++i) if (frame[i]>=base && frame[i]<hi) at=frame[i]-base;
        }
        static int stop=-1, told;
        if (stop<0) { const char *e=getenv("BB_GAME_ASSERT_STOP"); stop=e && e[0]=='1'; }
        if (!stop && code==0xa0020007u && ((at>=0xbbc3e0 && at<0xbbc700) || (at>=0xc33000 && at<0xc34200))) {
            if (told++<5) printf("Runtime: the game's blur-kernel assertion at +0x%llx ignored (BB_GAME_ASSERT_STOP=1: stop)\n",(unsigned long long)at);
            return;
        }
    }
    fprintf(stderr,"STOP: guest raised debug exception code=0x%x argument=0x%llx\n",code,(unsigned long long)argument);
    runtime_report();
    exit(23);
}
static ABI int32_t print_backtrace(void) {
    fputs("Runtime: guest requested a backtrace (not available)\n",stderr);
    return 0;
}
typedef struct { uint32_t bits[4]; } GuestSigset;
static _Thread_local GuestSigset signal_mask;
static uintptr_t handlers[128];
static ABI uintptr_t guest_signal(int sig,uintptr_t handler) {
    if (sig<=0 || sig>=128) { *runtime_errno()=22; return (uintptr_t)-1; } /* SIG_ERR */
    uintptr_t old=handlers[sig]; handlers[sig]=handler;
    printf("Runtime: guest signal(%d) handler recorded (host signals are not forwarded)\n",sig);
    return old;
}
static ABI int32_t guest_sigprocmask(int how,const GuestSigset *set,GuestSigset *old) {
    if (old) *old=signal_mask;
    if (!set) return 0;
    for (int i=0;i<4;++i) {
        if (how==1) signal_mask.bits[i]|=set->bits[i];        /* SIG_BLOCK */
        else if (how==2) signal_mask.bits[i]&=~set->bits[i];  /* SIG_UNBLOCK */
        else if (how==3) signal_mask.bits[i]=set->bits[i];    /* SIG_SETMASK */
        else return fail_posix(EINVAL);
    }
    return 0;
}
static ABI int32_t guest_sigfillset(GuestSigset *set) { if (!set) return fail_posix(EINVAL); memset(set,0xff,sizeof(*set)); return 0; }
static ABI int32_t guest_sigemptyset(GuestSigset *set) { if (!set) return fail_posix(EINVAL); memset(set,0,sizeof(*set)); return 0; }
typedef struct { GuestTimeval utime, stime; int64_t rest[14]; } GuestRusage;
static ABI int32_t guest_getrusage(int who,GuestRusage *out) {
    struct rusage r;
    if (!out || (who!=0 && who!=1)) return fail_posix(EINVAL);
    if (who==0) getrusage(RUSAGE_SELF,&r);
    else bb_thread_cpu_time(&r.ru_utime,&r.ru_stime);
    memset(out,0,sizeof(*out));
    out->utime=(GuestTimeval){r.ru_utime.tv_sec,r.ru_utime.tv_usec};
    out->stime=(GuestTimeval){r.ru_stime.tv_sec,r.ru_stime.tv_usec};
    return 0;
}
static ABI int32_t guest_sysctl(const int32_t *name,uint32_t namelen,void *old,uint64_t *oldlen,const void *new_value,uint64_t newlen) {
    (void)newlen;
    if (!name || namelen<2 || new_value) return fail_posix(EINVAL);
    if (name[0]==1 && name[1]==37) { /* kern.arandom */
        if (!old || !oldlen) return fail_posix(EINVAL);
        if (bb_random(old,(size_t)*oldlen)) return fail_posix(errno);
        return 0;
    }
    if (name[0]==6 && (name[1]==7 || name[1]==3)) { /* hw.pagesize / hw.ncpu */
        if (!oldlen) return fail_posix(EINVAL);
        int32_t value=name[1]==7 ? PAGE : 7;
        if (old) { if (*oldlen<4) return fail_posix(ENOMEM); memcpy(old,&value,4); }
        *oldlen=4; return 0;
    }
    fprintf(stderr,"STOP: unsupported sysctl mib");
    for (uint32_t i=0;i<namelen && i<8;++i) fprintf(stderr," %d",name[i]);
    fputc('\n',stderr);
    exit(21);
}

/* ---- pthread_once and thread-specific data ---- */
static ABI int32_t thread_once(int32_t *once,void (ABI *routine)(void)) {
    if (!once || !routine) return ERR(22);
    for (;;) {
        int32_t state=__atomic_load_n(once,__ATOMIC_ACQUIRE);
        if (state==1) return 0;
        if (state==0 && __atomic_compare_exchange_n(once,&state,2,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
            runtime_guest_call((const void *)routine,0,NULL);
            __atomic_store_n(once,1,__ATOMIC_RELEASE);
            return 0;
        }
        sched_yield();
    }
}
static ABI int32_t posix_once(int32_t *once,void (ABI *routine)(void)) { return thread_once(once,routine) ? 22 : 0; }
#define KEYS 256
typedef void (ABI *KeyDestructor)(void *);
static struct { int used; KeyDestructor destructor; } keys[KEYS];
static pthread_mutex_t key_lock=PTHREAD_MUTEX_INITIALIZER;
static _Thread_local void *key_values[KEYS];
static ABI int32_t key_create(uint32_t *key,KeyDestructor destructor) {
    if (!key) return ERR(22);
    pthread_mutex_lock(&key_lock);
    for (uint32_t i=1;i<KEYS;++i) if (!keys[i].used) {
        keys[i].used=1; keys[i].destructor=destructor;
        pthread_mutex_unlock(&key_lock);
        *key=i; return 0;
    }
    pthread_mutex_unlock(&key_lock);
    return ERR(35);
}
static ABI int32_t key_delete(uint32_t key) {
    if (!key || key>=KEYS) return ERR(22);
    pthread_mutex_lock(&key_lock);
    int32_t r=keys[key].used ? 0 : ERR(22);
    keys[key].used=0; keys[key].destructor=NULL;
    pthread_mutex_unlock(&key_lock);
    return r;
}
static ABI int32_t key_set(uint32_t key,void *value) {
    if (!key || key>=KEYS || !keys[key].used) return ERR(22);
    key_values[key]=value; return 0;
}
static ABI void *key_get(uint32_t key) { return key && key<KEYS ? key_values[key] : NULL; }
void runtime_thread_keys_cleanup(void) {
    for (int round=0;round<4;++round) {
        int any=0;
        for (uint32_t i=1;i<KEYS;++i) {
            void *value=key_values[i];
            if (!value || !keys[i].used || !keys[i].destructor) continue;
            key_values[i]=NULL; any=1;
            const uint64_t argument=(uint64_t)(uintptr_t)value;
            runtime_guest_call((const void *)keys[i].destructor,1,&argument);
        }
        if (!any) break;
    }
}
static ABI int32_t posix_key_create(uint32_t *k,KeyDestructor d) { int32_t r=key_create(k,d); return r ? r&0xffff : 0; }
static ABI int32_t posix_key_delete(uint32_t k) { int32_t r=key_delete(k); return r ? r&0xffff : 0; }
static ABI int32_t posix_key_set(uint32_t k,void *v) { int32_t r=key_set(k,v); return r ? r&0xffff : 0; }

static const RuntimeExport exports[]={
    {"sceKernelClockGettime",kernel_clock_gettime}, {"clock_gettime",posix_clock_gettime},
    {"clock_getres",posix_clock_getres},
    {"sceKernelGetProcessTime",process_time}, {"sceKernelGetProcessTimeCounter",process_time_counter},
    {"sceKernelGetProcessTimeCounterFrequency",process_time_frequency},
    {"sceKernelReadTsc",read_tsc}, {"sceKernelGetTscFrequency",tsc_frequency},
    {"sceKernelUsleep",kernel_usleep}, {"usleep",posix_usleep}, {"sleep",posix_sleep},
    {"nanosleep",posix_nanosleep}, {"sceKernelNanosleep",kernel_nanosleep},
    {"sceKernelGettimezone",kernel_gettimezone}, {"gettimeofday",posix_gettimeofday},
    {"sceKernelGettimeofday",kernel_gettimeofday},
    {"time",posix_time},
    {"getpagesize",get_pagesize}, {"getpid",get_pid}, {"sched_yield",yield},
    {"_exit",hard_exit},
    {"sceKernelDebugRaiseException",raise_exception},
    {"sceKernelDebugRaiseExceptionOnReleaseMode",raise_exception},
    {"sceKernelPrintBacktraceWithModuleInfo",print_backtrace},
    {"signal",guest_signal}, {"sigprocmask",guest_sigprocmask}, {"_sigprocmask",guest_sigprocmask},
    {"sigfillset",guest_sigfillset}, {"sigemptyset",guest_sigemptyset},
    {"getrusage",guest_getrusage}, {"sysctl",guest_sysctl},
    {"scePthreadOnce",thread_once}, {"pthread_once",posix_once},
    {"scePthreadKeyCreate",key_create}, {"scePthreadKeyDelete",key_delete},
    {"scePthreadSetspecific",key_set}, {"scePthreadGetspecific",key_get},
    {"pthread_key_create",posix_key_create}, {"pthread_key_delete",posix_key_delete},
    {"pthread_setspecific",posix_key_set}, {"pthread_getspecific",key_get},
};
uintptr_t runtime_kernel_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
#else
uintptr_t runtime_kernel_resolve(const char *name) { (void)name; return 0; }
int32_t runtime_guest_errno(int e) { return e ? 5 : 0; }
void runtime_thread_keys_cleanup(void) {}
#endif

static void sample_start(void);
static void sample_report(void);

/* bbport (frame stats): time guest threads spend blocked in the runtime (condition variables,
 * mutexes, semaphores, sleeps), by thread and guest call site: the first return address into the
 * game's code on the stack. Shows where the game waits for the GPU (labels, frame pacing). */
typedef struct { _Atomic uint64_t key; uint64_t site, site2, site3; int tid, kind; char name[16]; _Atomic uint64_t count, ns; } WaitSite;
static WaitSite wait_sites[512];
static _Thread_local int wait_tid;
void runtime_guest_call_sites(uint64_t out[3]);
/* The first three return addresses into the game's code on this thread's stack (guest offsets). */
static void guest_call_sites(uint64_t out[3]) {
    const uintptr_t text_lo=BB_IMAGE_BASE, text_hi=BB_IMAGE_BASE+0x50d96dcull;
    static _Thread_local uintptr_t stack_hi;
    if (!stack_hi) stack_hi=bb_thread_stack_top();
    const uintptr_t *sp=(const uintptr_t *)__builtin_frame_address(0);
    int found=0;
    out[0]=out[1]=out[2]=0;
    for (int i=0;i<400 && found<3 && (uintptr_t)(sp+i+1)<=stack_hi;++i) if (sp[i]>=text_lo && sp[i]<text_hi) out[found++]=sp[i]-text_lo;
}
static const char *wait_kinds[]={"cond","mutex","sema","sleep","equeue","gpu"};
static const char *wait_kind(int kind) { return kind>=0 && kind<6 ? wait_kinds[kind] : "?"; }

/* bbport BB_LONG_FRAMES=MS (with the frame statistics; 1 means 80 ms): for every frame longer than
 * MS, what each thread did during it: CPU time, time blocked in the runtime by kind, with the call
 * sites of its longest wait, and the rest ("other": runnable but not running, or a wait the runtime
 * does not see). A wait is counted in the frame it ends in. Off by default. */
typedef struct { _Atomic uint64_t tid, ns[6], longest; uint64_t site[3]; int kind; } FrameWaits;
static FrameWaits frame_waits[512];
static _Thread_local FrameWaits *my_frame_waits;
static int long_frames_ms(void) {
    static int ms=-1;
    if (ms<0) { const char *s=getenv("BB_LONG_FRAMES"); const int v=s ? atoi(s) : 0; ms=v==1 ? 80 : v>1 ? v : 0; }
    return ms;
}
static void frame_wait_note(int kind, uint64_t ns) {
    if (!my_frame_waits) {
        const uint64_t tid=bb_gettid();
        for (uint64_t i=0,slot=(tid*0x9E3779B97F4A7C15ull)>>55;i<512 && !my_frame_waits;++i) {
            FrameWaits *w=&frame_waits[(slot+i)%512];
            uint64_t expected=0;
            if (atomic_load(&w->tid)==tid || atomic_compare_exchange_strong(&w->tid,&expected,tid)) my_frame_waits=w;
        }
        if (!my_frame_waits) return;
    }
    FrameWaits *w=my_frame_waits;
    atomic_fetch_add(&w->ns[kind>=0 && kind<6 ? kind : 0],ns);
    if (ns>=2000000 && ns>atomic_load(&w->longest)) {
        uint64_t sites[3];
        guest_call_sites(sites);
        w->site[0]=sites[0]; w->site[1]=sites[1]; w->site[2]=sites[2]; w->kind=kind;
        atomic_store(&w->longest,ns);
    }
}
void runtime_long_frame(double frame_ms, uint64_t residency_commits) {
    const int ms=long_frames_ms();
    if (ms<=0) return;
    enum { MAX_THREADS=512 };
    static BbThreadTime last[MAX_THREADS]; static int last_n;
    static BbThreadTime now[MAX_THREADS];
    static uint64_t frames, last_vm[4], last_commits;
    static struct rusage last_ru;
    const int n=bb_list_threads(now,MAX_THREADS);
    uint64_t vm[4]; bb_system_memory_events(vm);
    struct rusage ru; getrusage(RUSAGE_SELF,&ru);
    /* This frame's waits, per thread id; every slot is emptied for the next frame. */
    static struct { uint64_t tid, ns[6], longest, site[3]; int kind; } waits[512];
    for (int i=0;i<512;++i) {
        FrameWaits *w=&frame_waits[i];
        waits[i].tid=atomic_load(&w->tid);
        for (int k=0;k<6;++k) waits[i].ns[k]=atomic_exchange(&w->ns[k],0);
        waits[i].site[0]=w->site[0]; waits[i].site[1]=w->site[1]; waits[i].site[2]=w->site[2]; waits[i].kind=w->kind;
        waits[i].longest=atomic_exchange(&w->longest,0);
    }
    if (frames++ && frame_ms>=ms) {
        typedef struct { const char *name; uint64_t id; double cpu, blocked[6], blocked_all, longest; int w; } Row;
        static Row rows[MAX_THREADS]; int r=0;
        for (int i=0;i<n;++i) {
            double cpu=0;
            for (int j=0;j<last_n;++j) if (last[j].id==now[i].id) { cpu=(now[i].cpu_ns-last[j].cpu_ns)/1e6; break; }
            Row row={now[i].name,now[i].id,cpu,{0},0,0,-1};
            for (int j=0;j<512;++j) if (waits[j].tid==now[i].id) {
                row.w=j;
                for (int k=0;k<6;++k) { row.blocked[k]=waits[j].ns[k]/1e6; row.blocked_all+=row.blocked[k]; }
                row.longest=waits[j].longest/1e6;
                break;
            }
            if (row.cpu>=3.0 || row.longest>=frame_ms/4) rows[r++]=row;
        }
        for (int i=1;i<r;++i) for (int j=i;j>0 && rows[j].cpu>rows[j-1].cpu;--j) { Row t=rows[j]; rows[j]=rows[j-1]; rows[j-1]=t; }
        printf("Long frame %.1f ms (frame %llu): %llu residency set commits; process %ld major faults, %ld minor, %ld involuntary switches; system %llu compressions, %llu decompressions, %llu swap-ins, %llu swap-outs\n",
               frame_ms,(unsigned long long)frames,(unsigned long long)(residency_commits-last_commits),ru.ru_majflt-last_ru.ru_majflt,ru.ru_minflt-last_ru.ru_minflt,ru.ru_nivcsw-last_ru.ru_nivcsw,
               (unsigned long long)(vm[0]-last_vm[0]),(unsigned long long)(vm[1]-last_vm[1]),(unsigned long long)(vm[2]-last_vm[2]),(unsigned long long)(vm[3]-last_vm[3]));
        for (int i=0;i<r && i<16;++i) {
            const Row *row=&rows[i];
            double other=frame_ms-row->cpu-row->blocked_all; if (other<0) other=0;
            if (row->name[0]) printf("  %-28s CPU %6.1f ms",row->name,row->cpu);
            else printf("  thread %-21llu CPU %6.1f ms",(unsigned long long)row->id,row->cpu);
            for (int k=0;k<6;++k) if (row->blocked[k]>=0.5) printf(", %s %.1f",wait_kind(k),row->blocked[k]);
            printf(", other %.1f",other);
            if (row->w>=0 && row->longest>0)
                printf("; longest %s %.1f ms at +%#llx<+%#llx<+%#llx",wait_kind(waits[row->w].kind),row->longest,
                       (unsigned long long)waits[row->w].site[0],(unsigned long long)waits[row->w].site[1],(unsigned long long)waits[row->w].site[2]);
            printf("\n");
        }
    }
    memcpy(last,now,sizeof(now[0])*(size_t)n); last_n=n;
    memcpy(last_vm,vm,sizeof(vm)); last_ru=ru; last_commits=residency_commits;
}

void runtime_wait_note(int kind, uint64_t ns) {
    if (long_frames_ms()>0) frame_wait_note(kind,ns);
    /* Opt-in (BB_WAIT_STATS=1, or BB_WAIT_LOG): the stack scan and the shared table cost 3-10% of
     * the game's worker threads on an iPhone, and the frame statistics are on for every player. */
    static int enabled=-1;
    if (enabled<0) {
        const char *on=getenv("BB_WAIT_STATS"), *log=getenv("BB_WAIT_LOG");
        enabled=(on && on[0]=='1') || (log && *log);
    }
    if (!enabled) return;
    if (!wait_tid) wait_tid=(int)bb_gettid();
    uint64_t sites[3];
    guest_call_sites(sites);
    const uint64_t key=((sites[0]<<20)^(sites[1]*0x9E3779B1ull)^(sites[2]<<7)^((uint64_t)wait_tid<<4)^(uint64_t)kind)|1;
    for (uint64_t i=0,slot=(key*0x9E3779B97F4A7C15ull)>>55;i<512;++i) {
        WaitSite *w=&wait_sites[(slot+i)%512];
        uint64_t expected=0;
        if (atomic_load(&w->key)==key || atomic_compare_exchange_strong(&w->key,&expected,key)) {
            if (!w->tid) { w->site=sites[0]; w->site2=sites[1]; w->site3=sites[2]; w->kind=kind; pthread_getname_np(pthread_self(),w->name,sizeof(w->name)); w->tid=wait_tid; }
            atomic_fetch_add(&w->count,1); atomic_fetch_add(&w->ns,ns);
            return;
        }
    }
}
void runtime_wait_report(double frames) {
    sample_start();
    sample_report();
    struct { WaitSite *w; uint64_t ns, count; } rows[512]; int n=0;
    for (int i=0;i<512;++i) {
        uint64_t ns=atomic_exchange(&wait_sites[i].ns,0), count=atomic_exchange(&wait_sites[i].count,0);
        if (count) { rows[n].w=&wait_sites[i]; rows[n].ns=ns; rows[n].count=count; ++n; }
    }
    if (!n || frames<=0) return;
    static FILE *dump; static int dump_checked;
    if (!dump_checked) { const char *path=getenv("BB_WAIT_LOG"); if (path && *path) dump=fopen(path,"w"); dump_checked=1; }
    if (dump) {
        for (int i=0;i<n;++i)
            fprintf(dump,"%s %d %s %#lx %#lx %#lx %.2f %.3f\n", rows[i].w->name, rows[i].w->tid, wait_kind(rows[i].w->kind),
                    (unsigned long)rows[i].w->site, (unsigned long)rows[i].w->site2, (unsigned long)rows[i].w->site3,
                    rows[i].count/frames, rows[i].ns/(frames*1e6));
        fprintf(dump,"--\n"); fflush(dump);
    }
    for (int i=1;i<n;++i) for (int j=i;j>0 && rows[j].ns>rows[j-1].ns;--j) { __typeof__(rows[0]) t=rows[j]; rows[j]=rows[j-1]; rows[j-1]=t; }
    printf("Guest waits per frame (thread kind +site):");
    for (int i=0,shown=0;i<n && shown<12;++i) if (rows[i].ns/rows[i].count<5000000)
        printf("%s %s %s +%#lx<+%#lx<+%#lx %.1fx %.2f ms", shown++ ? ";" : "", rows[i].w->name, wait_kind(rows[i].w->kind),
               (unsigned long)rows[i].w->site, (unsigned long)rows[i].w->site2, (unsigned long)rows[i].w->site3,
               rows[i].count/frames, rows[i].ns/(frames*1e6));
    printf("\n");
}

/* bbport BB_SAMPLE_THREAD=<name> (with frame stats): where that thread runs, sampled with SIGPROF
 * every 0.5 ms; reported with the wait profile. A thread that never blocks but waits for the GPU
 * shows up spinning in its polling loop. */
static _Atomic uint64_t sample_keys[1024], sample_counts[1024];
static uint64_t sample_rips[1024], sample_callers[1024];
static _Atomic uint64_t samples_total;
static void sample_handler(int sig, siginfo_t *info, void *context) {
    (void)sig; (void)info;
    const ucontext_t *uc=(const ucontext_t *)context;
    uint64_t rip=(uint64_t)BB_UC_RIP(uc);
    const uint64_t text_lo=BB_IMAGE_BASE, text_hi=BB_IMAGE_BASE+0x50d96dcull;
    /* Host code: keyed with its guest caller, the first return address into the game on the stack. */
    uint64_t caller=0;
    if (rip<text_lo || rip>=text_hi) {
        uint64_t stack[256]={0};
        const size_t got=bb_read_memory(stack,(uintptr_t)BB_UC_RSP(uc),sizeof(stack));
        for (size_t i=0;i<got/8;++i) if (stack[i]>=text_lo && stack[i]<text_hi) { caller=stack[i]-text_lo; break; }
    }
    const uint64_t key=(rip*0x9E3779B97F4A7C15ull)^caller^1;
    atomic_fetch_add(&samples_total,1);
    for (uint64_t i=0,slot=(key*0x9E3779B97F4A7C15ull)>>54;i<1024;++i) {
        _Atomic uint64_t *k=&sample_keys[(slot+i)%1024];
        uint64_t expected=0;
        if (atomic_load(k)==key || atomic_compare_exchange_strong(k,&expected,key)) {
            sample_rips[(slot+i)%1024]=rip; sample_callers[(slot+i)%1024]=caller;
            atomic_fetch_add(&sample_counts[(slot+i)%1024],1);
            return;
        }
    }
}
static void *sampler_main(void *arg) {
    const char *name=(const char *)arg;
    uint64_t thread=0;
    while (!(thread=bb_find_thread(name))) sleep(1);
    printf("Runtime: sampling thread %s (%#llx)\n",name,(unsigned long long)thread);
    for (;;) {
        if (bb_signal_thread(thread,SIGPROF)) break;
        struct timespec t={0,500000};
        nanosleep(&t,NULL);
    }
    return NULL;
}
static void sample_start(void) {
    static int started;
    const char *name=getenv("BB_SAMPLE_THREAD");
    if (started || !name || !*name) return;
    started=1;
    struct sigaction action={0};
    action.sa_sigaction=sample_handler;
    action.sa_flags=SA_SIGINFO|SA_RESTART;
    sigemptyset(&action.sa_mask);
    sigaction(SIGPROF,&action,NULL);
    pthread_t thread;
    pthread_create(&thread,NULL,sampler_main,(void *)name);
    pthread_detach(thread);
}
static void sample_report(void) {
    static int got_dumped;
    if (!got_dumped) {
        got_dumped=1;
        const char *got=getenv("BB_DUMP_GOT"); /* a guest GOT slot (offset): which host function it calls */
        if (got && *got) {
            const uint64_t target=*(const uint64_t *)(BB_IMAGE_BASE+strtoull(got,NULL,0));
            Dl_info dl={0};
            dladdr((void *)target,&dl);
            printf("Runtime: GOT %s -> %#lx %s:%s+%#lx\n",got,(unsigned long)target,dl.dli_fname ? dl.dli_fname : "?",
                   dl.dli_sname ? dl.dli_sname : "?",(unsigned long)(target-(uint64_t)(dl.dli_sname ? dl.dli_saddr : dl.dli_fbase)));
        }
    }
    const uint64_t total=atomic_exchange(&samples_total,0);
    if (!total) return;
    struct { uint64_t rip, caller, count; } rows[1024]; int n=0;
    for (int i=0;i<1024;++i) { uint64_t c=atomic_exchange(&sample_counts[i],0); if (c) { rows[n].rip=sample_rips[i]; rows[n].caller=sample_callers[i]; rows[n].count=c; ++n; } }
    for (int i=1;i<n;++i) for (int j=i;j>0 && rows[j].count>rows[j-1].count;--j) { __typeof__(rows[0]) t=rows[j]; rows[j]=rows[j-1]; rows[j-1]=t; }
    printf("Thread samples (%llu):",(unsigned long long)total);
    for (int i=0;i<n && i<16;++i) {
        const uint64_t text_lo=BB_IMAGE_BASE, text_hi=BB_IMAGE_BASE+0x50d96dcull;
        if (rows[i].rip>=text_lo && rows[i].rip<text_hi) {
            printf("%s +%#lx %.1f%%",i?";":"",(unsigned long)(rows[i].rip-text_lo),100.0*rows[i].count/total);
            continue;
        }
        Dl_info dl={0};
        dladdr((void *)rows[i].rip,&dl);
        const char *module=dl.dli_fname ? strrchr(dl.dli_fname,'/') : NULL;
        printf("%s host:%s%s%s+%#lx (from +%#lx) %.1f%%",i?";":"",module ? module+1 : "?",dl.dli_sname ? ":" : "",
               dl.dli_sname ? dl.dli_sname : "",(unsigned long)(rows[i].rip-(dl.dli_sname ? (uint64_t)dl.dli_saddr : (uint64_t)dl.dli_fbase)),
               (unsigned long)rows[i].caller,100.0*rows[i].count/total);
    }
    printf("\n");
}
/* The first three return addresses into the game's code on the calling thread's stack. */
void runtime_guest_call_sites(uint64_t out[3]) { guest_call_sites(out); }
