/* Included by profile.c. Only the background worker reads the frozen capture. */
#include <dlfcn.h>
#include <elf.h>
#include <link.h>

typedef struct { unsigned lib, count; const char *name; } Hit;
typedef struct { unsigned us; Hit hit; } Point;
static Point points[SAMPLE_CAP];
static unsigned npoints;
static char *symbols[SAMPLE_CAP];
static unsigned nsymbols;

static const char *kind(const Mapping *m)
{
    const char *p=m->path, *n=basename_of(p);
    if (strstr(p,"/addons/sourcemod/extensions/")) return "sourcemod_extension";
    if (strstr(p,"/addons/sourcemod/")) return "sourcemod";
    if (strstr(p,"/addons/counterstrikesharp/")) return "counterstrikesharp";
    if (strstr(p,"/addons/")) return "metamod_extension";
    if (!strcmp(n,"srcds_linux") || !strcmp(n,"cs2") || !strcmp(n,"engine_srv.so") ||
        !strcmp(n,"engine.so") || !strcmp(n,"libengine2.so")) return "source_engine";
    if (!strcmp(n,"server_srv.so") || !strcmp(n,"server.so") || !strcmp(n,"libserver.so")) return "game_dll";
    return "native_library";
}

static int key_order(const void *a,const void *b)
{
    const Hit *x=a,*y=b;
    if (x->lib!=y->lib) return (int)x->lib-(int)y->lib;
    return strcmp(x->name,y->name);
}
static int rank_order(const void *a,const void *b)
{
    const Hit *x=a,*y=b;
    return x->count==y->count ? key_order(a,b) : (int)y->count-(int)x->count;
}

static void resolve_points(void)
{
    unsigned total=delivered;
    npoints=nsymbols=0;
    for (unsigned i=total>SAMPLE_CAP?total-SAMPLE_CAP:0;i<total;i++) {
        unsigned k=i%SAMPLE_CAP;
        uintptr_t pc=pcs[k];
        unsigned j=0;
        for (;j<session.mapping_count;j++)
            if (session.mappings[j].begin<=pc && pc<session.mappings[j].end) break;
        const char *name="";
        Dl_info info;
        if (j<session.mapping_count && dladdr((void*)pc,&info) && info.dli_sname) {
            char *copy=strndup(info.dli_sname,240);
            if (copy) name=symbols[nsymbols++]=copy;
        }
        points[npoints++]=(Point){k,{j,1,name}};
    }
}

static void rows(FILE *f,Hit *a,unsigned n,unsigned limit,int functions,int estimate)
{
    qsort(a,n,sizeof(Hit),key_order);
    unsigned used=0;
    for (unsigned i=0;i<n;i++) {
        if (used && !key_order(&a[used-1],&a[i])) ++a[used-1].count;
        else a[used++]=a[i];
    }
    qsort(a,used,sizeof(Hit),rank_order);
    fputc('[',f);
    for (unsigned i=0;i<used && i<limit;i++) {
        Hit *h=a+i;
        fputs(i?",{":"{",f);
        field(f,"component",h->lib<session.mapping_count?session.mappings[h->lib].label:"[unmapped]");
        if (functions) {
            if (*h->name) {fputc(',',f);field(f,"function",h->name);}
            else fputs(",\"function\":null",f);
        }
        unsigned pct=(10000ULL*h->count+n/2)/n;
        fprintf(f,",\"samples\":%u,\"percent\":%u.%02u",h->count,pct/100,pct%100);
        if (estimate) {
            fputs(",\"estimated_cpu_ms\":",f);
            print_ms(f,(uint64_t)((long double)since(session.end_cpu,session.start_cpu)*h->count/n));
        }
        fputc('}',f);
    }
    fputc(']',f);
}

static void cpu_json(FILE *f,const Gap *gap)
{
    static Hit a[SAMPLE_CAP],b[SAMPLE_CAP];
    unsigned n=0,bins[60]={0};
    uint64_t duration=since(session.end,session.start);
    int estimate=!gap && (unsigned)delivered<=SAMPLE_CAP;
    for (unsigned i=0;i<npoints;i++) {
        unsigned k=points[i].us;
        uint64_t t=session.start+(uint64_t)ticks[k]*MS+micros[k]*1000ULL;
        if (gap && (t<gap->start || t>=gap->end)) continue;
        unsigned bin=duration?(unsigned)((t-session.start)*60/duration):0;
        ++bins[bin<60?bin:59];
        a[n]=b[n]=points[i].hit;
        a[n++].name="";
    }
    fprintf(f,",\"cpu\":{\"sample_count\":%u,\"components\":",n);
    rows(f,a,n,MAP_CAP+1,0,estimate);
    fputs(",\"functions\":",f);
    rows(f,b,n,gap?8:256,1,estimate);
    if (estimate) {
        fputs(",\"samples_by_time\":[",f);
        for (unsigned i=0;i<60;i++) fprintf(f,"%s%u",i?",":"",bins[i]);
        fputc(']',f);
    }
    fputc('}',f);
}

static void inventory_json(FILE *f)
{
    fputs(",\"scope_timing\":[],\"native_inventory\":[",f);
    unsigned n=0;
    for (unsigned i=0;i<session.mapping_count;i++) {
        Mapping *m=session.mappings+i;
        unsigned j=0;
        for (;j<i;j++) if (!strcmp(m->path,session.mappings[j].path)) break;
        if (j<i) continue;
        fputs(n++?",{":"{",f);
        field(f,"path",m->label); fputc(',',f);field(f,"kind",kind(m));
        fputc('}',f);
    }
    fputc(']',f);
    cpu_json(f,NULL);
}
