/* The Android app's side of the program (android.c; the app is native/android, its Java side RfActivity). */
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The folder holding user/: the app's folder on the shared storage (Android/data/<app>/files), which a PC reaches over
   USB, so the game file and the native code built on the PC can be copied in; the app's private folder without it. */
const char *rf_android_root(void);
/* The user folder's place (#39): the phone's storage (the app's folder there) or the SD card (the app's folder there).
   rf_android_root is the chosen one, read when the process starts; rf_android_phone_root the phone's; the SD card's
   from rf_android_sd_root (1, its path in out; 0 when there is no SD card). rf_android_root_missing: the folder chosen
   before when it is not there now (the card taken out: the phone's storage is in use), else "". rf_android_set_root
   records the place for the next start ("" or the phone's: the phone's storage); 0 when done. */
const char *rf_android_phone_root(void);
int rf_android_sd_root(char *out, size_t n);
const char *rf_android_root_missing(void);
int rf_android_set_root(const char *path);
/* The native code, copied from where the player put it (user/rf/recomp-android/librf_aot.so) to the app's private
   folder: Android loads code only from there. The copy's path, or the original's when the copy failed. */
const char *rf_android_module(const char *path);
/* The game's process is started again by the app: with these arguments (argc 0: the launcher). Does not return. */
void rf_android_relaunch(int argc, const char *const *argv);
/* GPU drivers the player installed (the launcher's GPU driver, vk_load.c): the app's private folder holding them, one
   folder each (files/gpu_drivers/<name>/: meta.json and the driver's libraries, as RfActivity unpacked them). */
const char *rf_android_gpu_drivers(void);
/* The app's native library folder (ApplicationInfo.nativeLibraryDir), where libadrenotools' hooks are; "" if unknown */
const char *rf_android_native_libs(void);
/* The system's file picker for a GPU driver package (.zip); RfActivity unpacks the one chosen and tells the launcher
   (rf_gpu_driver_installed, launcher.cpp) */
void rf_android_pick_gpu_driver(void);
/* the system's picker for the game file (2) or the PC's recomp-android folder (3), copied into `into` (RfActivity.pickFiles) */
void rf_android_pick_files(int what, const char *into);
/* A page in the system's browser (the launcher's Discord button, the bug reports' sign-in page and issue) */
void rf_android_open_url(const char *url);
/* An HTTPS request for the launcher's bug reports (RfActivity.httpRequest, on the calling thread): `headers` one a
   line, the body read from `body_path` ("" none), the answer's body written to `out_path`. Its status, -1 for none. */
int rf_android_http(const char *method, const char *url, const char *headers, const char *body_path, const char *out_path);

#ifdef __cplusplus
}
#endif
