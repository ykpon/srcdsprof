#pragma once
#define SMEXT_CONF_NAME "SRCDS Profiler"
#define SMEXT_CONF_DESCRIPTION "SourcePawn and tick profiler"
#define SMEXT_CONF_VERSION "1.0.0"
#define SMEXT_CONF_AUTHOR "ykpon"
#define SMEXT_CONF_URL "https://amxprof.hmm.su"
#define SMEXT_CONF_LOGTAG "SRCDSPROF"
#define SMEXT_CONF_LICENSE "GPL"
#define SMEXT_CONF_DATESTRING __DATE__
#define SMEXT_LINK(name) SDKExtension *g_pExtensionIface = name;
#define SMEXT_ENABLE_PLUGINSYS
