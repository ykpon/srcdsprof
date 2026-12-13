#pragma semicolon 1
#pragma newdecls required
#include <sourcemod>

public Plugin myinfo = {
    name = "SRCDS Profiler", author = "ykpon", description = "SourcePawn and tick profiler",
    version = "1.0.0", url = "https://amxprof.hmm.su"
};
public Extension __ext_srcdsprof = {
    name = "SRCDS Profiler", file = "srcdsprof.ext", autoload = 1, required = 1
};
native bool SrcProf_Begin(const char[] map, int seconds, int hz, int slow, int tickUs);
native void SrcProf_End(bool mapEnd);
native bool SrcProf_Read(char[] output, int size, bool status);
native void SrcProf_Retry();
native bool SrcProf_Active();

public void OnPluginStart() {
    RegServerCmd("srcds_prof_start", Start);
    RegServerCmd("srcds_prof_stop", Stop);
    RegServerCmd("srcds_prof_status", Status);
    RegServerCmd("srcds_prof_upload", Retry);
    RegServerCmd("hlds_prof_start", Start);
    RegServerCmd("hlds_prof_stop", Stop);
    RegServerCmd("hlds_prof_status", Status);
    RegServerCmd("hlds_prof_upload", Retry);
}
void Flush(bool status=false) {
    char text[2048];
    if (SrcProf_Read(text,sizeof(text),status)) PrintToServer("[srcdsprof] %s",text);
}
public void OnGameFrame() {
    static int ticks;
    if (++ticks>=16) { ticks=0; Flush(); }
}
public void OnMapEnd() { if (SrcProf_Active()) { SrcProf_End(true); Flush(); } }
public void OnPluginEnd() { OnMapEnd(); }
public Action Start(int argc) {
    int values[3]={120,99,25};
    bool valid=argc<=3;
    for (int i=0;valid && i<argc;i++) {
        char arg[16];
        int len=GetCmdArg(i+1,arg,sizeof(arg));
        valid=len>0 && len<=5 && StringToIntEx(arg,values[i])==len;
    }
    if (!valid || values[0]<0 || values[0]>86400 || values[1]<10 || values[1]>199 || values[2]<1 || values[2]>60000) {
        PrintToServer("srcds_prof_start [seconds 0-86400] [Hz 10-199] [slow ms 1-60000]");
        return Plugin_Handled;
    }
    char map[128]; GetCurrentMap(map,sizeof(map));
    SrcProf_Begin(map,values[0],values[1],values[2],RoundFloat(GetTickInterval()*1000000.0));
    Flush();
    return Plugin_Handled;
}
public Action Stop(int argc) { SrcProf_End(false); Flush(); return Plugin_Handled; }
public Action Status(int argc) { Flush(); Flush(true); return Plugin_Handled; }
public Action Retry(int argc) { SrcProf_Retry(); Flush(); return Plugin_Handled; }
