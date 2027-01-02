/* What is used of Android's libcamera_metadata, which the NDK does not have.
 * Only to link with; on the phone the real library is loaded. */
void allocate_camera_metadata(void) {}
void free_camera_metadata(void) {}
void add_camera_metadata_entry(void) {}
void sort_camera_metadata(void) {}
void get_camera_metadata_compact_size(void) {}
void copy_camera_metadata(void) {}
