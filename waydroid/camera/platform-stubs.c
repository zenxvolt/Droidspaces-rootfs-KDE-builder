/* Names of functions that Android's own libraries have and the NDK does not
 * list. Only used to link; on the phone the real libraries are loaded. */
#ifdef STUB_BINDER
void AServiceManager_addService(void) {}
void ABinderProcess_setThreadPoolMaxThreadCount(void) {}
void ABinderProcess_startThreadPool(void) {}
void ABinderProcess_joinThreadPool(void) {}
void AIBinder_markVintfStability(void) {}
#else
void allocate_camera_metadata(void) {}
void free_camera_metadata(void) {}
void add_camera_metadata_entry(void) {}
void sort_camera_metadata(void) {}
void get_camera_metadata_compact_size(void) {}
void copy_camera_metadata(void) {}
#endif
