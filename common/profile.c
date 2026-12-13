#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <inttypes.h>
#include <stdarg.h>
#include <pthread.h>
#include "profile.h"
#define COUNT(a) (sizeof(a)/sizeof((a)[0]))
#define SAMPLE_CAP 131072u
#define MAP_CAP 1536
#define MS 1000000ULL

typedef struct {
    uintptr_t begin, end;
    uint64_t offset;
    char path[512], label[280];
    unsigned rss, pss, priv, size, memory;
} Mapping;
typedef struct { uint64_t start, end, cpu, number, best_cpu; unsigned best; } Gap;
typedef struct { uint64_t cpu, wall, max, calls, allocated; } Timing;
typedef struct {
    char file[160], name[128], version[64];
    unsigned first, measured;
    uint64_t bytes, frame_cpu, frame;
    Timing time;
} Plugin;
typedef struct { unsigned plugin, next; char name[192]; Timing time; } Function;
typedef struct { unsigned fn, token; uint64_t cpu,wall,alloc,child_cpu,child_wall,child_alloc; } Call;

static struct {
    uint64_t start, start_cpu, previous, previous_cpu, end, end_cpu, timeout, threshold;
    uint64_t gaps, gap_total, gap_max, slow_count, histogram[1002];
    Gap worst[32];
    uint64_t peaks[600], window_ns;
    size_t windows, worst_count, mapping_count;
    Mapping mappings[MAP_CAP];
    Plugin plugins[512];
    Function functions[4096];
    Call stack[128];
    unsigned plugin_count, function_count, depth, omitted, best;
    uint64_t best_cpu;
    unsigned timeout_s, rate, sequence, tick_us;
    int active, sampling_error, cs2;
    long created;
    pthread_t owner;
    char directory[640], map[128], reason[24];
} session;
static char install_dir[512];

/* The sampling signal targets only the game main thread. The handler
 * publishes one fixed-size sample without allocating or walking a stack. */
static volatile uintptr_t pcs[SAMPLE_CAP];
static volatile sig_atomic_t ticks[SAMPLE_CAP], micros[SAMPLE_CAP];
static volatile sig_atomic_t delivered, overruns;
static volatile sig_atomic_t epoch_seconds, epoch_nanos;
static timer_t timer_id;
static int sample_signal;
static struct sigaction previous_action;
static unsigned sequence, next_token;

static uint64_t clock_ns(clockid_t clock)
{
    struct timespec ts;
    if (clock_gettime(clock, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static uint64_t since(uint64_t later, uint64_t earlier)
{
    return later >= earlier ? later - earlier : 0;
}

static void sample_handler(int signo, siginfo_t *info, void *ucontext)
{
    int saved_errno = errno;
    struct timespec now;
    sig_atomic_t count = delivered;
    if (info->si_code == SI_TIMER && info->si_value.sival_ptr == &timer_id &&
        count < INT32_MAX && clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
        long sec = now.tv_sec - epoch_seconds;
        long ns = now.tv_nsec - epoch_nanos;
        if (ns < 0) {
            ns += 1000000000L;
            --sec;
        }
        if (sec >= 0 && sec <= (INT32_MAX - 999) / 1000) {
            unsigned index = (unsigned)count % SAMPLE_CAP;
            const ucontext_t *context = ucontext;
            ticks[index] = (sig_atomic_t)(sec * 1000 + ns / 1000000L);
            micros[index] = (ns / 1000L) % 1000;
            #if defined(__x86_64__)
            pcs[index] = (uintptr_t)context->uc_mcontext.gregs[REG_RIP];
#else
            pcs[index] = (uintptr_t)context->uc_mcontext.gregs[REG_EIP];
#endif
            delivered = count + 1;
            if (info->si_overrun > 0 && overruns <= INT32_MAX - info->si_overrun)
                overruns += info->si_overrun;
        }
    }
    (void)signo;
    errno = saved_errno;
}

static void stop_sampler(void)
{
    if (!sample_signal)
        return;
    sigset_t set, prior;
    struct timespec zero = {0, 0};
    sigemptyset(&set);
    sigaddset(&set, sample_signal);
    sigprocmask(SIG_BLOCK, &set, &prior);
    timer_delete(timer_id);
    while (sigtimedwait(&set, NULL, &zero) >= 0 || errno == EINTR) {}
    sigaction(sample_signal, &previous_action, NULL);
    sigprocmask(SIG_SETMASK, &prior, NULL);
    sample_signal = 0;
}

static int start_sampler(unsigned hz)
{
    sigset_t mask, pending;
    sigprocmask(SIG_SETMASK, NULL, &mask);
    sigpending(&pending);
    for (int signo = SIGRTMAX; signo >= SIGRTMIN; --signo) {
        if (!sigismember(&mask, signo) && !sigismember(&pending, signo) &&
            sigaction(signo, NULL, &previous_action) == 0 &&
            previous_action.sa_handler == SIG_DFL) {
            sample_signal = signo;
            break;
        }
    }
    if (!sample_signal)
        return EBUSY;

    struct sigevent event;
    memset(&event, 0, sizeof(event));
    event.sigev_notify = SIGEV_THREAD_ID;
    event.sigev_signo = sample_signal;
    event.sigev_value.sival_ptr = &timer_id;
    event._sigev_un._tid = (pid_t)syscall(SYS_gettid);
    if (timer_create(CLOCK_THREAD_CPUTIME_ID, &event, &timer_id) != 0) {
        sample_signal = 0;
        return errno;
    }
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    action.sa_sigaction = sample_handler;
    if (sigaction(sample_signal, &action, NULL) != 0) {
        int error = errno;
        timer_delete(timer_id);
        sample_signal = 0;
        return error;
    }
    struct itimerspec interval = {{0, 1000000000L / hz}, {0, 1000000000L / hz}};
    if (timer_settime(timer_id, 0, &interval, NULL) != 0) {
        int error = errno;
        stop_sampler();
        return error;
    }
    return 0;
}

static const char *basename_of(const char *path)
{
    if (!path)
        return "[unknown]";
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static size_t utf8_sequence(const unsigned char *s)
{
    if (s[0] >= 0xc2 && s[0] <= 0xdf && (s[1] & 0xc0) == 0x80)
        return 2;
    if (s[0] >= 0xe0 && s[0] <= 0xef && (s[1] & 0xc0) == 0x80 &&
        !(s[0] == 0xe0 && s[1] < 0xa0) && !(s[0] == 0xed && s[1] >= 0xa0) &&
        (s[2] & 0xc0) == 0x80)
        return 3;
    if (s[0] >= 0xf0 && s[0] <= 0xf4 && (s[1] & 0xc0) == 0x80 &&
        !(s[0] == 0xf0 && s[1] < 0x90) && !(s[0] == 0xf4 && s[1] >= 0x90) &&
        (s[2] & 0xc0) == 0x80 && (s[3] & 0xc0) == 0x80)
        return 4;
    return 1;
}

static void json_string(FILE *f, const char *str)
{
    fputc('"', f);
    const unsigned char *s = (const unsigned char *)str;
    while (*s) {
        size_t length = utf8_sequence(s);
        if (length > 1)
            fwrite(s, 1, length, f);
        else if (*s == '"' || *s == '\\')
            fprintf(f, "\\%c", *s);
        else if (*s < 32 || *s >= 127)
            fprintf(f, "\\u%04x", (unsigned)*s);
        else
            fputc(*s, f);
        s += length;
    }
    fputc('"', f);
}

static void print_ms(FILE *f, uint64_t ns)
{
    fprintf(f, "%llu.%03llu", (unsigned long long)(ns / MS),
            (unsigned long long)((ns / 1000) % 1000));
}

static void print_u64(FILE *f, uint64_t n)
{
    fprintf(f, "%llu", (unsigned long long)n);
}

static void field(FILE *f, const char *name, const char *value)
{
    fprintf(f, "\"%s\":", name);
    json_string(f, value);
}

static unsigned percentile(unsigned pct)
{
    uint64_t wanted = (session.gaps * pct + 99) / 100, seen = 0;
    unsigned i = 0;
    while (i + 1 < COUNT(session.histogram) && (seen += session.histogram[i]) < wanted)
        ++i;
    return i;
}

static int compare_gaps(const void *left, const void *right)
{
    const Gap *a = left, *b = right;
    uint64_t x = a->end - a->start, y = b->end - b->start;
    return x < y ? 1 : x > y ? -1 : 0;
}



static void maps(int memory)
{
    FILE *f = fopen(memory ? "/proc/self/smaps" : "/proc/self/maps","r");
    if (!f) return;
    char line[1024], perms[5];
    Mapping *lib = NULL;
    while (fgets(line,sizeof(line),f)) {
        uintptr_t start, end;
        uint64_t off;
        unsigned kb;
        int n = 0;
        if (sscanf(line,"%" SCNxPTR "-%" SCNxPTR " %4s %" SCNx64 " %*s %*s %n",
                   &start,&end,perms,&off,&n)==4 && n>0) {
            lib = NULL;
            char *path = line+n;
            path[strcspn(path,"\r\n")]=0;
            if (*path!='/') continue;
            const char *name = basename_of(path);
            if (memory) {
                for (unsigned j=0; j<session.mapping_count; ++j) {
                    if (!strcmp(path,session.mappings[j].path)) { lib=&session.mappings[j]; break; }
                }
            } else if (perms[2]=='x' && session.mapping_count<MAP_CAP) {
                unsigned i=session.mapping_count++;
                Mapping *m=&session.mappings[i];
                m->begin=start; m->end=end; m->offset=off;
                snprintf(m->path,sizeof(m->path),"%s",path);
                unsigned count=1;
                for (unsigned j=0;j<i;++j) {
                    Mapping *prev=&session.mappings[j];
                    if (!strcmp(path,prev->path)) {
                        memcpy(m->label,prev->label,sizeof(m->label));
                        break;
                    }
                    if (!strcmp(name,basename_of(prev->path))) ++count;
                }
                if (!*m->label) {
                    if (count==1) snprintf(m->label,sizeof(m->label),"%.255s",name);
                    else snprintf(m->label,sizeof(m->label),"%.255s #%u",name,count);
                }
            }
        } else if (lib) {
            if (sscanf(line,"Rss: %u",&kb)==1) { lib->rss+=kb; lib->memory|=1; }
            else if (sscanf(line,"Pss: %u",&kb)==1) {lib->pss+=kb; lib->memory|=2;}
            else if (sscanf(line,"Size: %u",&kb)==1) lib->size+=kb;
            else if (sscanf(line,"Private_Clean: %u",&kb)==1 || sscanf(line,"Private_Dirty: %u",&kb)==1)
                lib->priv+=kb;
        }
    }
    fclose(f);
}

int prof_plugin(const char *file, const char *name, const char *version, uint64_t bytes, int measured)
{
    if (!session.active || !file || !*file) return -1;
    unsigned i;
    for (i=0;i<session.plugin_count;++i)
        if (!strcmp(session.plugins[i].file,file)) break;
    if (i==COUNT(session.plugins)) { ++session.omitted; return -1; }
    Plugin *p=&session.plugins[i];
    if (i==session.plugin_count) ++session.plugin_count;
    snprintf(p->file,sizeof(p->file),"%s",file);
    snprintf(p->name,sizeof(p->name),"%s",name ? name : file);
    snprintf(p->version,sizeof(p->version),"%s",version ? version : "");
    p->bytes=bytes;
    p->measured|=measured;
    return (int)i;
}

int prof_function(int id, const char *name)
{
    if (id<0 || (unsigned)id>=session.plugin_count || !name) return -1;
    Plugin *p=&session.plugins[id];
    for (unsigned j=p->first;j;j=session.functions[j-1].next)
        if (!strncmp(session.functions[j-1].name,name,sizeof(session.functions[0].name)-1)) return j-1;
    if (session.function_count==COUNT(session.functions)) { ++session.omitted; return -1; }
    unsigned idx=session.function_count++;
    Function *fn=&session.functions[idx];
    fn->plugin=id; fn->next=p->first; p->first=idx+1; p->measured=1;
    snprintf(fn->name,sizeof(fn->name),"%s",name);
    return idx;
}

unsigned prof_enter(int fn, uint64_t alloc)
{
    if (!session.active || fn<0 || (unsigned)fn>=session.function_count ||
        !pthread_equal(session.owner,pthread_self())) return 0;
    if (session.depth==COUNT(session.stack)) {++session.omitted;return 0;}
    Call *r=&session.stack[session.depth++];
    if (!++next_token) ++next_token;
    *r=(Call){.fn=(unsigned)fn,.token=next_token,.alloc=alloc};
    r->wall=clock_ns(CLOCK_MONOTONIC); r->cpu=clock_ns(CLOCK_THREAD_CPUTIME_ID);
    return r->token;
}

static void record(Timing *t, uint64_t cpu, uint64_t wall, uint64_t max, uint64_t alloc)
{
    ++t->calls; t->cpu+=cpu; t->wall+=wall; t->allocated+=alloc;
    if (max>t->max) t->max=max;
}

void prof_leave(unsigned token, uint64_t alloc)
{
    if (!token || !session.active || !session.depth) return;
    Call *r=&session.stack[session.depth-1];
    if (r->token!=token) return;
    uint64_t cpu=since(clock_ns(CLOCK_THREAD_CPUTIME_ID),r->cpu);
    uint64_t wall=since(clock_ns(CLOCK_MONOTONIC),r->wall);
    alloc=since(alloc,r->alloc);
    if (--session.depth) {
        Call *up=&session.stack[session.depth-1];
        up->child_cpu+=cpu; up->child_wall+=wall; up->child_alloc+=alloc;
    }
    cpu=since(cpu,r->child_cpu);
    alloc=since(alloc,r->child_alloc);
    Function *fn=&session.functions[r->fn];
    Plugin *p=&session.plugins[fn->plugin];
    record(&p->time,cpu,since(wall,r->child_wall),wall,alloc);
    record(&fn->time,cpu,since(wall,r->child_wall),wall,alloc);
    if (p->frame!=session.gaps) {p->frame=session.gaps;p->frame_cpu=0;}
    p->frame_cpu+=cpu;
    if (p->frame_cpu>session.best_cpu) {session.best_cpu=p->frame_cpu;session.best=fn->plugin+1;}
}

static void timing(FILE *f, Timing *t)
{
    fputs(",\"calls\":",f); print_u64(f,t->calls);
    fputs(",\"cpu_ns\":",f); print_u64(f,t->cpu);
    fputs(",\"cpu_ms\":",f); print_ms(f,t->cpu);
    fputs(",\"wall_ms\":",f); print_ms(f,t->wall);
    fputs(",\"max_wall_ms\":",f); print_ms(f,t->max);
    if (session.cs2) {fputs(",\"allocated_bytes\":",f);print_u64(f,t->allocated);}
}

static void write_plugins(FILE *f)
{
    fprintf(f,"\"engine\":\"%s\",\"tick_us\":%u,\"vm_modes\":%u,\"vm_omitted_calls\":%u,\"inventory\":[",
        session.cs2?"cs2":"css",session.tick_us,session.function_count ? 1:0,session.omitted);
    for (unsigned i=0;i<session.plugin_count;++i) {
        Plugin *p=&session.plugins[i];
        fprintf(f,"%s{\"kind\":\"pawn_plugin\",\"status\":\"running\",",i?",":"");
        field(f,"file",p->file);fputc(',',f);field(f,"name",p->name);fputc(',',f);field(f,"version",p->version);fputc('}',f);
    }
    fputs("],\"plugin_usage\":[",f);
    for (unsigned i=0;i<session.plugin_count;++i) {
        Plugin *p=&session.plugins[i];
        fprintf(f,"%s{",i?",":""); field(f,"file",p->file);
        fprintf(f,",\"mode\":\"%s\",\"measured\":%s",session.cs2?".NET":"SourcePawn",p->measured?"true":"false");
        if (p->bytes) {fputs(",\"vm_bytes\":",f);print_u64(f,p->bytes);}
        if (p->measured) timing(f,&p->time);
        fputs(",\"functions\":[",f);
        int comma=0;
        for (unsigned j=p->first;j;j=session.functions[j-1].next) {
            Function *fn=&session.functions[j-1];
            if (!fn->time.calls) continue;
            fprintf(f,"%s{",comma?",":"");field(f,"name",fn->name);timing(f,&fn->time);fputc('}',f);comma=1;
        }
        fputs("]}",f);
    }
    fputs("],\"library_usage\":[",f);
    int comma=0;
    for (unsigned i=0;i<session.mapping_count;++i) {
        Mapping *m=&session.mappings[i];
        if (!m->memory) continue;
        fprintf(f,"%s{",comma?",":"");comma=1;
        field(f,"file",m->label);
        fprintf(f,",\"mapped_kib\":%u,\"rss_kib\":%u,\"private_kib\":%u",m->size,m->rss,m->priv);
        if (m->memory&2) fprintf(f,",\"pss_kib\":%u",m->pss);
        fputs(",\"functions\":[],\"measured\":false}",f);
    }
    fputs("],",f);
}

static void write_json(FILE *f)
{
    fprintf(f, "{\"schema\":1,\"pid\":%ld,\"unix_start\":%ld,", (long)getpid(), session.created);
    write_plugins(f);
    field(f, "map", session.map);
    fputc(',', f);
    field(f, "stop_reason", session.reason);
    fprintf(f, ",\"timeout_s\":%u,\"duration_ms\":", session.timeout_s);
    print_ms(f, since(session.end, session.start));
    fputs(",\"main_thread_cpu_ms\":", f);
    print_ms(f, since(session.end_cpu, session.start_cpu));
    fputs(",\"frames\":{\"interval_count\":", f);
    print_u64(f, session.gaps);
    fputs(",\"mean_ms\":", f);
    if (session.gaps) print_ms(f, session.gap_total / session.gaps); else fputs("null", f);
    fputs(",\"max_ms\":", f);
    if (session.gaps) print_ms(f, session.gap_max); else fputs("null", f);
    fputs(",\"p50_ms_upper_bound\":", f);
    unsigned p50 = percentile(50), p95 = percentile(95), p99 = percentile(99);
    if (session.gaps && p50 <= 1000) fprintf(f, "%u", p50); else fputs("null", f);
    fputs(",\"p95_ms_upper_bound\":", f);
    if (session.gaps && p95 <= 1000) fprintf(f, "%u", p95); else fputs("null", f);
    fputs(",\"p99_ms_upper_bound\":", f);
    if (session.gaps && p99 <= 1000) fprintf(f, "%u", p99); else fputs("null", f);
    fputs(",\"slow_threshold_ms\":", f);
    print_ms(f, session.threshold);
    fputs(",\"slow_count\":", f);
    print_u64(f, session.slow_count);
    fputs(",\"window_ms\":", f);
    print_ms(f, session.window_ns);
    fputs(",\"peaks_ms\":[", f);
    for (size_t i = 0; i < session.windows; ++i) {
        if (i) fputc(',', f);
        if (session.peaks[i]) print_ms(f, session.peaks[i]); else fputs("null", f);
    }
    fputs("],\"slowest\":[", f);
    qsort(session.worst, session.worst_count, sizeof(session.worst[0]), compare_gaps);
    for (size_t i = 0; i < session.worst_count; ++i) {
        const Gap *gap = &session.worst[i];
        fprintf(f, "%s{\"number\":", i ? "," : "");
        print_u64(f, gap->number);
        fputs(",\"start_ms\":", f);
        print_ms(f, since(gap->start, session.start));
        fputs(",\"end_ms\":", f);
        print_ms(f, since(gap->end, session.start));
        fputs(",\"wall_ms\":", f);
        print_ms(f, gap->end - gap->start);
        fputs(",\"thread_cpu_ms\":", f);
        print_ms(f, gap->cpu);
        if (gap->best) {
            fputc(',', f);
            field(f, "top_plugin", session.plugins[gap->best-1].file);
            fputs(",\"top_plugin_cpu_ms\":", f);
            print_ms(f, gap->best_cpu);
        }
        fputc('}', f);
    }
    unsigned total = (unsigned)delivered;
    unsigned first = total > SAMPLE_CAP ? total - SAMPLE_CAP : 0;
    fprintf(f, "]},\"sampling\":{\"requested_hz\":%u,\"error\":%d,\"delivered\":%u,"
               "\"overruns\":%u,\"overwritten\":%u},\"maps\":[",
            session.rate, session.sampling_error, total, (unsigned)overruns, first);
    for (size_t i = 0; i < session.mapping_count; ++i) {
        const Mapping *mapping = &session.mappings[i];
        fprintf(f,"%s{\"begin\":%" PRIuPTR ",\"end\":%" PRIuPTR ",\"offset\":%" PRIu64 ",",
            i?",":"",mapping->begin,mapping->end,mapping->offset);
        field(f,"path",mapping->path);fputc(',',f);field(f,"label",mapping->label);fputc('}',f);
    }
    fputs("],\"jit\":[],\"scopes\":[],\"samples\":[",f);
    for (unsigned i=first;i<total;++i)
        fprintf(f,"%s[%d.%03d,%" PRIuPTR "]",i==first?"":",",ticks[i%SAMPLE_CAP],micros[i%SAMPLE_CAP],pcs[i%SAMPLE_CAP]);
    fputs("]}\n",f);
}
static void record_peak(uint64_t at, uint64_t elapsed)
{
    while (at >= session.window_ns * COUNT(session.peaks)) {
        for (size_t i = 0; i < COUNT(session.peaks) / 2; ++i) {
            uint64_t first = session.peaks[2*i], second = session.peaks[2*i+1];
            session.peaks[i] = first > second ? first : second;
        }
        memset(session.peaks + COUNT(session.peaks)/2, 0, sizeof(session.peaks)/2);
        session.window_ns *= 2;
        session.windows = (session.windows + 1) / 2;
    }
    size_t index = at / session.window_ns;
    if (session.windows <= index) session.windows = index + 1;
    if (session.peaks[index] < elapsed) session.peaks[index] = elapsed;
}

int prof_tick(void)
{
    if (!session.active)
        return 0;
    uint64_t now = clock_ns(CLOCK_MONOTONIC), cpu = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    if (session.previous) {
        uint64_t elapsed = since(now, session.previous);
        record_peak(since(session.previous, session.start), elapsed);
        uint64_t bucket = (elapsed + MS - 1) / MS;
        if (bucket >= COUNT(session.histogram))
            bucket = COUNT(session.histogram) - 1;
        ++session.histogram[bucket];
        ++session.gaps;
        session.gap_total += elapsed;
        if (elapsed > session.gap_max)
            session.gap_max = elapsed;
        if (elapsed >= session.threshold) {
            ++session.slow_count;
            size_t row = session.worst_count;
            if (row < COUNT(session.worst)) {
                ++session.worst_count;
            } else {
                row = 0;
                for (size_t i = 1; i < session.worst_count; ++i)
                    if (session.worst[i].end - session.worst[i].start <
                        session.worst[row].end - session.worst[row].start)
                        row = i;
            }
            if (elapsed > session.worst[row].end - session.worst[row].start) {
                Gap gap = {session.previous, now, since(cpu, session.previous_cpu), session.gaps,
                           session.best_cpu, session.best};
                session.worst[row] = gap;
            }
        }
    }
    session.previous = now;
    session.best_cpu = session.best = 0;
    session.previous_cpu = cpu;
    if (session.timeout && since(now, session.start) >= session.timeout) {
        prof_stop("timeout");
        return 0;
    }
    return 1;
}


#include <spawn.h>
#include <dirent.h>
#include <sys/wait.h>
// An uploader may outlive the server. Do not retain game sockets or log files.
static int launch_uploader(pid_t *child, char *helper, const char *path)
{
    DIR *dir = opendir("/proc/self/fd");
    if (!dir)
        return errno;
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error) {
        closedir(dir);
        return error;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        int fd = atoi(entry->d_name);
        if (fd > 2 && fd != dirfd(dir)) {
            error = posix_spawn_file_actions_addclose(&actions, fd);
            if (error)
                break;
        }
    }
    closedir(dir);
    char *args[] = {helper, (char *)path, NULL};
    char *env[] = {"PATH=/usr/bin:/bin", "LC_ALL=C", "GOMAXPROCS=1", NULL};
    if (!error)
        error = posix_spawn(child, helper, &actions, NULL, args, env);
    posix_spawn_file_actions_destroy(&actions);
    return error;
}



static char message[2048], last_report[768], sending[768];
static pid_t child_pid;

static void note(const char *format,...)
{
    size_t off=strlen(message);
    if (off && off+2<sizeof(message)) message[off++]='\n';
    va_list ap;va_start(ap,format);
    vsnprintf(message+off,sizeof(message)-off,format,ap);
    va_end(ap);
}

const char *prof_poll(void)
{
    if (child_pid) {
        int status=0;
        pid_t pid=waitpid(child_pid,&status,WNOHANG);
        if (pid>0 || (pid<0 && errno==ECHILD)) {
            child_pid=0;
            char receipt[800],id[40]={0};
            snprintf(receipt,sizeof(receipt),"%s.link",sending);
            FILE *f=fopen(receipt,"r");
            if (f) {if (!fgets(id,sizeof(id),f)) id[0]=0;fclose(f);}
            if ((pid<0 || (WIFEXITED(status) && WEXITSTATUS(status)==0)) &&
                strlen(id)==32 && strspn(id,"0123456789abcdef")==32)
                note("https://amxprof.hmm.su/r/%s",id);
            else note("Upload failed (%d). Retry: srcds_prof_upload",pid>0 && WIFEXITED(status)?WEXITSTATUS(status):-1);
        }
    }
    static char output[2048];
    if (!message[0]) return NULL;
    memcpy(output,message,sizeof(output));
    message[0]=0;
    return output;
}

void prof_retry(void)
{
    if (!*last_report) {note("No completed capture.");return;}
    if (child_pid) {note("Upload busy. Retry later: srcds_prof_upload");return;}
    char local[560],helper[560];
    snprintf(local,sizeof(local),"%s/local-only",install_dir);
    if (access(local,F_OK)==0 || errno!=ENOENT) {note("Local only.");return;}
    snprintf(helper,sizeof(helper),"%s/srcdsprof-upload",install_dir);
    pid_t pid;
    int err=launch_uploader(&pid,helper,last_report);
    if (err) {note("Cannot start srcdsprof-upload (%d). Check chmod +x.",err);return;}
    child_pid=pid;
    memcpy(sending,last_report,sizeof(sending));
}

int prof_start(const char *root,const char *engine,const char *map,int seconds,int hz,int slow_ms,int tick_us)
{
    if (session.active) {note("Already recording.");return 0;}
    if (!root || !*root || strlen(root)>=sizeof(install_dir) || seconds<0 || seconds>86400 ||
        hz<10 || hz>199 || slow_ms<1 || slow_ms>60000) {note("Invalid arguments.");return 0;}
    memset(&session,0,sizeof(session));
    snprintf(install_dir,sizeof(install_dir),"%s",root);
    snprintf(session.directory,sizeof(session.directory),"%s/reports",root);
    if (mkdir(session.directory,0700)!=0 && errno!=EEXIST) {note("Cannot create reports folder (%d).",errno);return 0;}
    if (access(session.directory,W_OK|X_OK)) {note("Reports directory is not writable.");return 0;}
    session.owner=pthread_self();
    session.cs2=!strcmp(engine,"cs2");
    session.created=(long)time(NULL);
    session.sequence=++sequence;
    session.timeout_s=seconds;session.timeout=(uint64_t)seconds*1000*MS;
    session.threshold=(uint64_t)slow_ms*MS;session.rate=hz;session.tick_us=tick_us;
    session.window_ns=100*MS;
    snprintf(session.map,sizeof(session.map),"%s",map&&*map ? map : "unknown");
    maps(0);
    delivered=overruns=0;
    session.start=clock_ns(CLOCK_MONOTONIC);
    session.start_cpu=clock_ns(CLOCK_THREAD_CPUTIME_ID);
    epoch_seconds=session.start/1000000000;
    epoch_nanos=session.start%1000000000;
    session.active=1;
    session.sampling_error=start_sampler(hz);
    note("Recording %s. Timeout %d s, %d Hz, slow tick >= %d ms.",session.map,seconds,hz,slow_ms);
    if (session.sampling_error) note("CPU sampling unavailable (%d). Tick and callback timings active.",session.sampling_error);
    return 1;
}

int prof_active(void) {return session.active;}
const char *prof_status(void)
{
    static char line[256];
    snprintf(line,sizeof(line),"%s | %llu ticks | %d CPU samples | %u plugins | upload %s",
        session.active?"Recording":"Idle",(unsigned long long)session.gaps,delivered,session.plugin_count,child_pid?"active":"idle");
    return line;
}

void prof_stop(const char *reason)
{
    if (!session.active) {note("No active capture.");return;}
    session.end=clock_ns(CLOCK_MONOTONIC);
    session.end_cpu=clock_ns(CLOCK_THREAD_CPUTIME_ID);
    stop_sampler();
    session.active=0;
    snprintf(session.reason,sizeof(session.reason),"%s",reason);
    maps(1);
    char path[768],tmp[800];
    snprintf(path,sizeof(path),"%s/src-%ld-%ld-%u.json",session.directory,session.created,(long)getpid(),session.sequence);
    snprintf(tmp,sizeof(tmp),"%s.XXXXXX",path);
    int fd=mkstemp(tmp);
    if (fd<0) {note("Report create failed (%d).",errno);return;}
    FILE *f=fdopen(fd,"w");
    int ok=0;
    if (f) {write_json(f);ok=!ferror(f);if(fclose(f)) ok=0;}
    else close(fd);
    if (!ok || rename(tmp,path)) {unlink(tmp);note("Report write failed.");return;}
    snprintf(last_report,sizeof(last_report),"%s",path);
    note("%s: %s (%llu ticks)",reason,path,(unsigned long long)session.gaps);
    prof_retry();
}
