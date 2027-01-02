/*
 * Functions of Android's libbinder_ndk that the NDK does not list, because apps
 * may not offer services. They are looked up on the phone.
 */
#include <android/binder_ibinder.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <stdlib.h>

template <typename F> static F *platform(const char *name)
{
    void *f = dlsym(RTLD_DEFAULT, name);
    if (!f)
        abort(); /* not Android 11 or newer */
    return reinterpret_cast<F *>(f);
}
#define CALL(f, ...) platform<decltype(f)>(#f)(__VA_ARGS__)

extern "C" {
binder_exception_t AServiceManager_addService(AIBinder *binder, const char *instance)
{
    return CALL(AServiceManager_addService, binder, instance);
}
bool ABinderProcess_setThreadPoolMaxThreadCount(uint32_t n)
{
    return CALL(ABinderProcess_setThreadPoolMaxThreadCount, n);
}
void ABinderProcess_startThreadPool() { CALL(ABinderProcess_startThreadPool); }
void ABinderProcess_joinThreadPool() { CALL(ABinderProcess_joinThreadPool); }
void AIBinder_markVintfStability(AIBinder *binder) { CALL(AIBinder_markVintfStability, binder); }
}
