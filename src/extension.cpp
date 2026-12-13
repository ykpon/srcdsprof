#include <smsdk_ext.h>
#include "profile.h"
#include <dlfcn.h>
#include <cstdio>
#include <cstring>

using namespace SourcePawn;
using namespace SourceMod;

static ISourcePawnEngine2 *engine;
static char root[512];

class Tool final : public IProfilingTool {
    unsigned depth = 0, tokens[256] = {};
    struct PluginEntry { char file[160]; int id; };
    PluginEntry entries[512] = {};
    unsigned count = 0;
public:
    const char *Name() override { return "srcdsprof"; }
    const char *Description() override { return "SRCDS Profiler"; }
    void RenderHelp(void (*)(const char*,...)) override {}
    bool Start() override {return true;}
    void Stop(void (*)(const char*,...)) override {}
    void Dump() override {}
    bool IsActive() override {return prof_active();}
    bool IsAttached() override {return true;}

    void Begin() {
        count=depth=0;
        auto it=plsys->GetPluginIterator();
        for (;it->MorePlugins() && count<512;it->NextPlugin()) {
            auto plugin=it->GetPlugin();
            if (plugin->GetStatus()!=Plugin_Running || !plugin->GetRuntime()) continue;
            const auto *meta=plugin->GetPublicInfo();
            const char *file=plugin->GetFilename();
            auto &entry=entries[count++];
            snprintf(entry.file,sizeof(entry.file),"%s",file);
            entry.id=prof_plugin(file,meta?meta->name:file,meta?meta->version:"",
                                 plugin->GetRuntime()->GetMemUsage(),1);
        }
        it->Release();
        engine->SetProfilingTool(this);
        engine->EnableProfiling();
    }
    void End() {
        engine->DisableProfiling();
        engine->SetProfilingTool(nullptr);
        depth=0;
    }
    void EnterScope(const char *group,const char *name) override {
        if (depth++>=256) return;
        tokens[depth-1]=0;
        if (!prof_active() || !name || !group || strcmp(group,"SourcePawn")) return;
        const char *sep=strstr(name,"::");
        if (!sep) return;
        size_t len=sep-name;
        for (unsigned i=0;i<count;++i) {
            const char *file=entries[i].file;
            size_t n=strlen(file);
            if (len<n || (len>n && name[len-n-1]!='/') || memcmp(name+len-n,file,n)) continue;
            tokens[depth-1]=prof_enter(prof_function(entries[i].id,sep+2),0);
            break;
        }
    }
    void LeaveScope() override {
        if (depth && --depth<256) prof_leave(tokens[depth],0);
    }
};
static Tool tool;

static void Frame(bool simulating) {
    (void)simulating;
    if (prof_active() && !prof_tick()) tool.End();
}
static cell_t StartCapture(IPluginContext *ctx,const cell_t *args) {
    char *map=nullptr;
    if (ctx->LocalToString(args[1],&map)!=SP_ERROR_NONE) return 0;
    if (!prof_start(root,"css",map,args[2],args[3],args[4],args[5])) return 0;
    tool.Begin();
    return 1;
}
static cell_t StopCapture(IPluginContext *,const cell_t *args) {
    if (prof_active()) tool.End();
    prof_stop(args[1]?"map_end":"manual");
    return 1;
}
static cell_t ReadMessage(IPluginContext *ctx,const cell_t *args) {
    const char *line=args[3]?prof_status():prof_poll();
    if (!line) return 0;
    ctx->StringToLocalUTF8(args[1],args[2],line,nullptr);
    return 1;
}
static cell_t Retry(IPluginContext *,const cell_t *) {prof_retry();return 1;}
static cell_t Active(IPluginContext *,const cell_t *) {return prof_active();}
static const sp_nativeinfo_t natives[]={
    {"SrcProf_Begin",StartCapture},{"SrcProf_End",StopCapture},{"SrcProf_Read",ReadMessage},
    {"SrcProf_Retry",Retry},{"SrcProf_Active",Active},{nullptr,nullptr}
};

class Extension final : public SDKExtension {
public:
    bool SDK_OnLoad(char *error,size_t maxlen,bool) override {
        char jit[512];
        smutils->BuildPath(Path_SM,root,sizeof(root),"data/srcdsprof");
        smutils->BuildPath(Path_SM,jit,sizeof(jit),"bin/sourcepawn.jit.x86.so");
        void *lib=dlopen(jit,RTLD_NOW|RTLD_NOLOAD);
        auto factoryFn=lib?reinterpret_cast<GetSourcePawnFactoryFn>(dlsym(lib,"GetSourcePawnFactory")):nullptr;
        auto factory=factoryFn?factoryFn(SOURCEPAWN_API_VERSION):nullptr;
        auto env=factory?factory->CurrentEnvironment():nullptr;
        engine=env?env->APIv2():nullptr;
        if (lib) dlclose(lib);
        if (!engine || engine->GetAPIVersion()!=SOURCEPAWN_ENGINE2_API_VERSION) {
            snprintf(error,maxlen,"SourcePawn 1.12 x86 profiling API unavailable");
            return false;
        }
        sharesys->AddNatives(myself,natives);
        smutils->AddGameFrameHook(Frame);
        return true;
    }
    void SDK_OnUnload() override {
        smutils->RemoveGameFrameHook(Frame);
        if (prof_active()) {tool.End();prof_stop("unload");}
        prof_shutdown();
    }
};
static Extension extension;
SMEXT_LINK(&extension)
