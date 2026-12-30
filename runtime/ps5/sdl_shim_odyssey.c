// SDL calls of Odyssey's runtime beyond Savage Wind's (sdl_shim_odyssey.h). The window's and the gamepad's are in
// runtime/ps5/window.c and input.c, SDL_WasInit in audio.c.
// SPDX-License-Identifier: GPL-3.0-or-later
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>

#include "../platform.h"
#include "sdl_shim.h"

void SDL_DelayNS(uint64_t ns) { plat_sleep_until_ns(plat_now_ns() + ns); }
const char *SDL_GetPlatform(void) { return "PlayStation 5"; }
const char *SDL_GetCurrentAudioDriver(void) { return "sceaudioout"; }

// ---- threads
struct SDL_Thread {
    pthread_t thread;
    SDL_ThreadFunction fn;
    void *data;
    int status;
};
static void *thread_main(void *arg) {
    SDL_Thread *t = arg;
    ps5_thread_level(PS5_THREAD_LEVEL);  // (as SDL: not the priority of the thread that made it)
    t->status = t->fn(t->data);
    return NULL;
}
SDL_Thread *SDL_CreateThread(SDL_ThreadFunction fn, const char *name, void *data) {
    SDL_Thread *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->fn = fn, t->data = data;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);  // (SDL's default on desktop is the OS's: 8 MB on Linux)
    int rc = pthread_create(&t->thread, &attr, thread_main, t);
    pthread_attr_destroy(&attr);
    if (rc) {
        char e[96];
        snprintf(e, sizeof e, "pthread_create(%s): %d", name ? name : "?", rc);
        ps5_sdl_error(strdup(e));
        free(t);
        return NULL;
    }
    return t;
}
void SDL_WaitThread(SDL_Thread *t, int *status) {
    if (!t) return;
    pthread_join(t->thread, NULL);
    if (status) *status = t->status;
    free(t);
}
void SDL_DetachThread(SDL_Thread *t) {
    // shortcut: the handle leaks (a few bytes per detached thread); they are long-lived worker threads
    if (t) pthread_detach(t->thread);
}
// Every thread of the title starts at one priority, and this used to do nothing: the shader builds (exec.c: 9 threads
// and more, busy for seconds) ran level with the game's and with RADV's own two - one starts the GPU's work, the other
// shows the finished picture. Seen on a first play (14.42, 2026-12-29): 0.35-0.78 s in vkAcquireNextImageKHR again and
// again while shaders were built, never once they were done. So the builds go behind the rest (ps5_thread_behind), and
// further behind when nothing waits for them (SDL_THREAD_PRIORITY_LOW).
// And the few whose time is the point - the vsync clock, the presenter, the sound, RADV's two - go ahead of the game's, as
// the desktop has them (plat_thread_realtime), the game's main thread and the renderer's one step ahead of its loaders
// (plat_thread_guest_priority).
// The system's scale: 256 first, 767 last, 700 for a title's threads.
enum { PRIO_FIRST = 256, PRIO_LAST = 767 };
static int prio_title, prio_policy;  // (prio_title 0: not known, priorities are left alone)
static pthread_once_t prio_once = PTHREAD_ONCE_INIT;
static __thread int thread_ahead;  // (ps5_thread_level)
static void prio_read(void) {
    struct sched_param sp = {0};
    int rc = pthread_getschedparam(pthread_self(), &prio_policy, &sp);
    if (!rc && sp.sched_priority >= PRIO_FIRST && sp.sched_priority <= PRIO_LAST) prio_title = sp.sched_priority;
    ps5_logf("[ps5] thread priority %d, policy %d (%d)%s\n", sp.sched_priority, prio_policy, rc,
             prio_title ? "" : ": not on the known scale, left alone");
}
bool SDL_SetCurrentThreadPriority(SDL_ThreadPriority priority) {
    pthread_once(&prio_once, prio_read);
    if (!prio_title) return false;
    int at = prio_title - thread_ahead;
    if (priority == SDL_THREAD_PRIORITY_LOW) at = prio_title + (PRIO_LAST - prio_title) * 3 / 4;
    struct sched_param sp = {.sched_priority = at < PRIO_FIRST ? PRIO_FIRST : at > PRIO_LAST ? PRIO_LAST : at};
    int rc = pthread_setschedparam(pthread_self(), prio_policy, &sp);
    static _Atomic int said;
    if (rc && atomic_fetch_add(&said, 1) < 4) ps5_logf("[ps5] thread priority %d refused: %d\n", sp.sched_priority, rc);
    return rc == 0;
}
int ps5_thread_level(int ahead) {
    int was = thread_ahead;
    thread_ahead = ahead;
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_NORMAL);
    return was;
}
void ps5_thread_behind(void) { ps5_thread_level(PS5_THREAD_BEHIND); }

// ---- paths
bool SDL_GetPathInfo(const char *path, SDL_PathInfo *info) {
    struct stat st;
    if (stat(path, &st)) return false;
    if (info) {
        info->type = S_ISREG(st.st_mode) ? SDL_PATHTYPE_FILE : S_ISDIR(st.st_mode) ? SDL_PATHTYPE_DIRECTORY : SDL_PATHTYPE_OTHER;
        info->size = (uint64_t)st.st_size;
        info->create_time = info->modify_time = (SDL_Time)st.st_mtime * 1000000000;
        info->access_time = (SDL_Time)st.st_atime * 1000000000;
    }
    return true;
}
bool SDL_CreateDirectory(const char *path) {
    char p[1024];
    snprintf(p, sizeof p, "%s", path);
    for (char *c = p + 1; *c; c++)  // (SDL creates the parents too)
        if (*c == '/') { *c = 0; mkdir(p, 0777); *c = '/'; }
    return !mkdir(p, 0777) || errno == EEXIST;
}
bool SDL_RenamePath(const char *oldpath, const char *newpath) { return rename(oldpath, newpath) == 0; }
bool SDL_RemovePath(const char *path) { return !remove(path) || errno == ENOENT; }
int SDL_setenv_unsafe(const char *name, const char *value, int overwrite) { return setenv(name, value, overwrite); }
char *SDL_strcasestr(const char *s, const char *find) {
    size_t n = strlen(find);
    for (;; s++) {
        size_t i = 0;
        while (i < n && s[i] && tolower((unsigned char)s[i]) == tolower((unsigned char)find[i])) i++;
        if (i == n) return (char *)(uintptr_t)s;
        if (!*s) return NULL;
    }
}
// shortcut: one folder, and a pattern of one * (its only caller's "*.ride": hle/odyssey_ride.c)
char **SDL_GlobDirectory(const char *path, const char *pattern, uint32_t flags, int *count) {
    (void)flags;
    if (count) *count = 0;
    DIR *d = opendir(path);
    if (!d) { ps5_sdl_error("no such folder"); return NULL; }
    const char *star = pattern ? strchr(pattern, '*') : NULL;
    size_t before = star ? (size_t)(star - pattern) : 0, after = star ? strlen(star + 1) : 0, n = 0, room = 0;
    char **found = NULL;
    for (struct dirent *e; (e = readdir(d));) {
        size_t len = strlen(e->d_name);
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || len < before + after ||
            (star ? strncmp(e->d_name, pattern, before) || strcmp(e->d_name + len - after, star + 1)
                  : pattern && strcmp(e->d_name, pattern))) continue;
        if (n == room) {
            char **more = realloc(found, (room = room ? room * 2 : 32) * sizeof *found);
            if (!more) break;
            found = more;
        }
        if (!(found[n] = strdup(e->d_name))) break;
        n++;
    }
    closedir(d);
    // (as SDL's: the list and its names in one block, ending in NULL)
    size_t size = (n + 1) * sizeof(char *);
    for (size_t i = 0; i < n; i++) size += strlen(found[i]) + 1;
    char **list = malloc(size);
    if (list) {
        char *at = (char *)(list + n + 1);
        for (size_t i = 0; i < n; i++) {
            size_t len = strlen(found[i]) + 1;
            list[i] = memcpy(at, found[i], len);
            at += len;
        }
        list[n] = NULL;
        if (count) *count = (int)n;
    }
    for (size_t i = 0; i < n; i++) free(found[i]);
    free(found);
    return list;
}

// ---- files
SDL_IOStream *SDL_IOFromFile(const char *file, const char *mode) {
    FILE *f = fopen(file, mode);
    if (!f) ps5_sdl_error("the file could not be opened");
    return (SDL_IOStream *)f;
}
size_t SDL_ReadIO(SDL_IOStream *s, void *data, size_t size) { return fread(data, 1, size, (FILE *)s); }
size_t SDL_WriteIO(SDL_IOStream *s, const void *data, size_t size) { return fwrite(data, 1, size, (FILE *)s); }
bool SDL_CloseIO(SDL_IOStream *s) { return fclose((FILE *)s) == 0; }

// ---- surfaces, the renderer, message boxes: none
bool SDL_ShowSimpleMessageBox(uint32_t flags, const char *title, const char *message, SDL_Window *window) {
    (void)flags, (void)window;
    ps5_logf("[ps5] message box: %s: %s\n", title ? title : "", message ? message : "");
    return true;
}
bool SDL_ShowMessageBox(const SDL_MessageBoxData *d, int *buttonid) {
    ps5_logf("[ps5] message box: %s: %s\n", d && d->title ? d->title : "", d && d->message ? d->message : "");
    if (buttonid) *buttonid = -1;  // (as closed without a choice)
    return false;
}
bool SDL_OpenURL(const char *url) { ps5_logf("[ps5] no web browser for %s\n", url ? url : ""); return false; }
bool SDL_SetClipboardText(const char *text) { (void)text; return false; }
bool SDL_RunOnMainThread(SDL_MainThreadCallback cb, void *userdata, bool wait) {
    (void)wait;  // shortcut: runs on the calling thread; only the clipboard request uses it, and that does nothing here
    cb(userdata);
    return true;
}
bool SDL_SetHintWithPriority(const char *name, const char *value, SDL_HintPriority p) { (void)name, (void)value, (void)p; return false; }
SDL_Surface *SDL_CreateSurface(int w, int h, SDL_PixelFormat f) {
    (void)w, (void)h, (void)f;
    ps5_sdl_error("no SDL surfaces on the PS5");
    return NULL;
}
SDL_Cursor *SDL_CreateColorCursor(SDL_Surface *s, int x, int y) { (void)s, (void)x, (void)y; return NULL; }
SDL_Cursor *SDL_GetDefaultCursor(void) { return NULL; }
SDL_Cursor *SDL_GetCursor(void) { return NULL; }
bool SDL_SetCursor(SDL_Cursor *c) { (void)c; return false; }
void SDL_DestroyCursor(SDL_Cursor *c) { (void)c; }
SDL_Surface *SDL_CreateSurfaceFrom(int w, int h, SDL_PixelFormat f, void *p, int pitch) {
    (void)w, (void)h, (void)f, (void)p, (void)pitch;
    ps5_sdl_error("no SDL surfaces on the PS5");
    return NULL;
}
void SDL_DestroySurface(SDL_Surface *s) { (void)s; }
SDL_Surface *SDL_LoadPNG(const char *file) { (void)file; ps5_sdl_error("no SDL surfaces on the PS5"); return NULL; }
bool SDL_SavePNG(SDL_Surface *s, const char *file) { (void)s, (void)file; return false; }
bool SDL_SaveBMP(SDL_Surface *s, const char *file) { (void)s, (void)file; return false; }
bool SDL_SetWindowIcon(SDL_Window *w, SDL_Surface *s) { (void)w, (void)s; return false; }
SDL_Renderer *SDL_CreateRenderer(SDL_Window *w, const char *name) {
    (void)w, (void)name;
    ps5_sdl_error("no SDL renderer on the PS5");
    return NULL;
}
void SDL_DestroyRenderer(SDL_Renderer *r) { (void)r; }
SDL_Surface *SDL_RenderReadPixels(SDL_Renderer *r, const SDL_Rect *rect) { (void)r, (void)rect; return NULL; }
bool SDL_RenderPresent(SDL_Renderer *r) { (void)r; return false; }

// ---- joysticks: no virtual devices
SDL_Joystick *SDL_GetGamepadJoystick(SDL_Gamepad *g) { (void)g; return NULL; }
SDL_Joystick *SDL_OpenJoystick(SDL_JoystickID id) { (void)id; ps5_sdl_error("no SDL joysticks on the PS5"); return NULL; }
void SDL_CloseJoystick(SDL_Joystick *j) { (void)j; }
SDL_JoystickID SDL_AttachVirtualJoystick(const SDL_VirtualJoystickDesc *d) {
    (void)d;
    ps5_sdl_error("no virtual joysticks on the PS5");
    return 0;
}
bool SDL_DetachVirtualJoystick(SDL_JoystickID id) { (void)id; return false; }
bool SDL_IsJoystickVirtual(SDL_JoystickID id) { (void)id; return false; }
bool SDL_SetJoystickVirtualAxis(SDL_Joystick *j, int a, Sint16 v) { (void)j, (void)a, (void)v; return false; }
bool SDL_SetJoystickVirtualButton(SDL_Joystick *j, int b, bool d) { (void)j, (void)b, (void)d; return false; }
bool SDL_SendJoystickVirtualSensorData(SDL_Joystick *j, SDL_SensorType t, Uint64 ts, const float *d, int n) {
    (void)j, (void)t, (void)ts, (void)d, (void)n;
    return false;
}

// ---- HID devices: none
SDL_hid_device_info *SDL_hid_enumerate(unsigned short v, unsigned short p) { (void)v, (void)p; return NULL; }
void SDL_hid_free_enumeration(SDL_hid_device_info *d) { (void)d; }
SDL_hid_device *SDL_hid_open_path(const char *path) { (void)path; return NULL; }
int SDL_hid_close(SDL_hid_device *d) { (void)d; return 0; }
int SDL_hid_send_feature_report(SDL_hid_device *d, const unsigned char *b, size_t n) { (void)d, (void)b, (void)n; return -1; }
int SDL_hid_get_feature_report(SDL_hid_device *d, unsigned char *b, size_t n) { (void)d, (void)b, (void)n; return -1; }
int SDL_hid_read_timeout(SDL_hid_device *d, unsigned char *b, size_t n, int ms) { (void)d, (void)b, (void)n, (void)ms; return -1; }

// ---- the overlay menu's (runtime/ui/menu.mm): the TV as the one display, its mode the system's
void SDL_Log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
void SDL_LogWarn(int category, const char *fmt, ...) {
    (void)category;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
SDL_DisplayID *SDL_GetDisplays(int *count) {
    SDL_DisplayID *ids = calloc(2, sizeof *ids);  // (0-terminated, the caller's SDL_free)
    if (ids) ids[0] = SDL_GetPrimaryDisplay();
    if (count) *count = ids ? 1 : 0;
    return ids;
}
const char *SDL_GetDisplayName(SDL_DisplayID display) { (void)display; return "TV"; }
SDL_DisplayMode **SDL_GetFullscreenDisplayModes(SDL_DisplayID display, int *count) {
    (void)display;
    if (count) *count = 0;
    return calloc(1, sizeof(SDL_DisplayMode *));  // (none to choose: the system sets the TV's mode)
}
bool SDL_GetClosestFullscreenDisplayMode(SDL_DisplayID display, int w, int h, float refresh_rate,
                                         bool include_high_density_modes, SDL_DisplayMode *closest) {
    (void)display, (void)w, (void)h, (void)refresh_rate, (void)include_high_density_modes, (void)closest;
    return false;
}
SDL_Window *SDL_GetMouseFocus(void) { return SDL_GetKeyboardFocus(); }
float SDL_GetWindowPixelDensity(SDL_Window *window) { (void)window; return 1.0f; }
bool SDL_SetWindowFullscreen(SDL_Window *window, bool fullscreen) { (void)window, (void)fullscreen; return true; }
bool SDL_SetWindowFullscreenMode(SDL_Window *window, const SDL_DisplayMode *mode) { (void)window, (void)mode; return true; }
bool SDL_SetWindowPosition(SDL_Window *window, int x, int y) { (void)window, (void)x, (void)y; return true; }
bool SDL_SyncWindow(SDL_Window *window) { (void)window; return true; }
bool SDL_StartTextInput(SDL_Window *window) { (void)window; return true; }  // (the menu's own on-screen keyboard: ui/osk.mm)
bool SDL_StopTextInput(SDL_Window *window) { (void)window; return true; }
void SDL_ShowOpenFileDialog(SDL_DialogFileCallback callback, void *userdata, SDL_Window *window,
                            const SDL_DialogFileFilter *filters, int nfilters, const char *default_location,
                            bool allow_many) {
    (void)window, (void)filters, (void)nfilters, (void)default_location, (void)allow_many;
    fprintf(stderr, "[ps5] no file dialog on the PS5\n");
    static const char *const none[] = {NULL};
    if (callback) callback(userdata, none, -1);  // (an empty list: nothing picked)
}
