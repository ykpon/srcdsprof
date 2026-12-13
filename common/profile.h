#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define API __attribute__((visibility("default")))
API int prof_start(const char *root, const char *engine, const char *map, int seconds, int hz, int slow_ms, int tick_us);
API int prof_active(void);
API int prof_tick(void);
API void prof_stop(const char *reason);
API int prof_plugin(const char *file, const char *name, const char *version, uint64_t vm_bytes, int measured);
API int prof_function(int plugin, const char *name);
API unsigned prof_enter(int function, uint64_t allocated);
API void prof_leave(unsigned token, uint64_t allocated);
API const char *prof_poll(void);
API void prof_retry(void);
API void prof_shutdown(void);
API int prof_pending(void);
API char *prof_payload(void);
API void prof_complete(const char *id);
API const char *prof_status(void);
#ifdef __cplusplus
}
#endif
