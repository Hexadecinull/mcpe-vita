/* main.c -- Minecraft PE 0.10.5 .so loader
 *
 * Based on the so-loader technique by TheFloW / Rinnegatamante.
 * Adapted for Minecraft PE 0.10.5 (ARMv7, GLES2, OpenSL ES, NativeActivity).
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.
 */

#include <vitasdk.h>
#include <kubridge.h>
#include <vitashark.h>
#include <vitaGL.h>
#include <EGL/egl.h>
#include <SLES/OpenSLES.h>

#include <malloc.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <wchar.h>
#include <wctype.h>
#include <math.h>
#include <math_neon.h>
#include <errno.h>
#include <ctype.h>
#include <setjmp.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <zlib.h>

#include "main.h"
#include "dialog.h"
#include "so_util.h"
#include "config.h"

/* ---------------------------------------------------------------------------
 * Debug logging
 * ---------------------------------------------------------------------------*/
/* #define ENABLE_DEBUG */
#ifdef ENABLE_DEBUG
#define dlog sceClibPrintf
#else
#define dlog(...)
#endif

/* ---------------------------------------------------------------------------
 * Bionic ctype tables (provided by ctype_patch.c)
 * ---------------------------------------------------------------------------*/
extern const char  *BIONIC_ctype_;
extern const short *BIONIC_tolower_tab_;
extern const short *BIONIC_toupper_tab_;

/* ---------------------------------------------------------------------------
 * Globals
 * ---------------------------------------------------------------------------*/
static char data_path[256];
static char fake_vm[0x1000];
static char fake_env[0x1000];

int _newlib_heap_size_user = MEMORY_NEWLIB_MB * 1024 * 1024;

so_module mcpe_mod;

/* ---------------------------------------------------------------------------
 * vglMalloc wrappers  (activated by --wrap linker flags in CMakeLists.txt)
 * ---------------------------------------------------------------------------*/
void *__wrap_calloc(uint32_t n, uint32_t sz)     { return vglCalloc(n, sz); }
void  __wrap_free(void *p)                        { vglFree(p); }
void *__wrap_malloc(uint32_t sz)                  { return vglMalloc(sz); }
void *__wrap_memalign(uint32_t a, uint32_t sz)    { return vglMemalign(a, sz); }
void *__wrap_realloc(void *p, uint32_t sz)        { return vglRealloc(p, sz); }

/* ---------------------------------------------------------------------------
 * Simple helpers
 * ---------------------------------------------------------------------------*/
int file_exists(const char *path) {
    SceIoStat st;
    return sceIoGetstat(path, &st) >= 0;
}
int ret0(void) { return 0; }
int ret1(void) { return 1; }

int debugPrintf(char *text, ...) {
#ifdef ENABLE_DEBUG
    va_list ap; static char buf[0x2000];
    va_start(ap, text); vsprintf(buf, text, ap); va_end(ap);
    sceClibPrintf("[mcpe] %s\n", buf);
#endif
    return 0;
}

/* ---------------------------------------------------------------------------
 * Android log stubs
 * ---------------------------------------------------------------------------*/
int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
#ifdef ENABLE_DEBUG
    va_list ap; static char buf[0x1000];
    va_start(ap, fmt); vsprintf(buf, fmt, ap); va_end(ap);
    dlog("[LOG/%s] %s\n", tag, buf);
#endif
    return 0;
}
int __android_log_write(int prio, const char *tag, const char *msg) {
    dlog("[LOG/%s] %s\n", tag, msg); return 0;
}
int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap) {
#ifdef ENABLE_DEBUG
    static char buf[0x1000]; vsprintf(buf, fmt, ap);
    dlog("[LOG/%s] %s\n", tag, buf);
#endif
    return 0;
}

/* ---------------------------------------------------------------------------
 * Path rewriting
 *   /sdcard/... -> ux0:data/minecraftpe/...
 *   /...        -> ux0:data/minecraftpe/...
 *   relative    -> ux0:data/minecraftpe/<path>
 *   Vita prefix -> pass through unchanged
 * ---------------------------------------------------------------------------*/
static void rewrite_path(const char *in, char *out, size_t outsz) {
    if (!in) { out[0] = '\0'; return; }
    if (strncmp(in, "ux0:", 4) == 0 || strncmp(in, "ur0:", 4) == 0 ||
        strncmp(in, "app0:", 5) == 0) { snprintf(out, outsz, "%s", in); return; }
    if (strncmp(in, "/sdcard", 7) == 0)
        { snprintf(out, outsz, "%s%s", data_path, in + 7); return; }
    if (in[0] == '/')
        { snprintf(out, outsz, "%s%s", data_path, in); return; }
    snprintf(out, outsz, "%s/%s", data_path, in);
}

FILE *fopen_hook(const char *fname, const char *mode) {
    char r[512]; rewrite_path(fname, r, sizeof(r));
    dlog("fopen(%s)\n", r); return fopen(r, mode);
}
int open_hook(const char *fname, int flags, mode_t mode) {
    char r[512]; rewrite_path(fname, r, sizeof(r));
    dlog("open(%s)\n", r); return open(r, flags, mode);
}
/* Bionic stat64 places st_size at byte offset 0x30 on 32-bit ARM. */
int stat_hook(const char *path, void *statbuf) {
    char r[512]; rewrite_path(path, r, sizeof(r));
    struct stat st; int res = stat(r, &st);
    if (res == 0) *(uint64_t *)((uint8_t *)statbuf + 0x30) = st.st_size;
    dlog("stat(%s) => %d\n", r, res); return res;
}
int fstat_hook(int fd, void *statbuf) {
    struct stat st; int res = fstat(fd, &st);
    if (res == 0) *(uint64_t *)((uint8_t *)statbuf + 0x30) = st.st_size;
    return res;
}
int mkdir_hook(const char *path, mode_t mode) {
    char r[512]; rewrite_path(path, r, sizeof(r));
    dlog("mkdir(%s)\n", r); return mkdir(r, mode);
}
char *getcwd_hook(char *buf, size_t sz) {
    strncpy(buf, data_path, sz - 1); buf[sz - 1] = '\0'; return buf;
}
int chdir_hook(const char *p) { return 0; }

/* MCPE uses mmap for chunk storage — back with plain heap. */
void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    return memalign(0x1000, len);
}
int munmap(void *addr, size_t len) { free(addr); return 0; }

uint64_t lseek64(int fd, uint64_t off, int whence) { return lseek(fd, off, whence); }

/* Null-deref so the debugger shows us a useful crash address. */
void abort_hook(void) { volatile uint8_t *p = NULL; *p = 1; }

/* ---------------------------------------------------------------------------
 * Android-compatible opendir / readdir / closedir
 * Bionic's dirent layout differs from Vita's newlib.
 * ---------------------------------------------------------------------------*/
#define SCE_ERRNO_MASK 0xFF
#define DT_DIR 4
#define DT_REG 8

struct android_dirent { char pad[18]; unsigned char d_type; char d_name[256]; };
typedef struct { SceUID uid; struct android_dirent dir; } android_DIR;

int closedir_fake(android_DIR *dirp) {
    if (!dirp || dirp->uid < 0) { errno = EBADF; return -1; }
    int res = sceIoDclose(dirp->uid); dirp->uid = -1; free(dirp);
    if (res < 0) { errno = res & SCE_ERRNO_MASK; return -1; }
    errno = 0; return 0;
}
android_DIR *opendir_fake(const char *path) {
    dlog("opendir(%s)\n", path);
    SceUID uid = sceIoDopen(path);
    if (uid < 0) { errno = uid & SCE_ERRNO_MASK; return NULL; }
    android_DIR *d = calloc(1, sizeof(android_DIR));
    if (!d) { sceIoDclose(uid); errno = ENOMEM; return NULL; }
    d->uid = uid; errno = 0; return d;
}
struct android_dirent *readdir_fake(android_DIR *dirp) {
    if (!dirp) { errno = EBADF; return NULL; }
    SceIoDirent d; int res = sceIoDread(dirp->uid, &d);
    if (res < 0) { errno = res & SCE_ERRNO_MASK; return NULL; }
    if (res == 0) { errno = 0; return NULL; }
    dirp->dir.d_type = SCE_S_ISDIR(d.d_stat.st_mode) ? DT_DIR : DT_REG;
    strncpy(dirp->dir.d_name, d.d_name, 255); dirp->dir.d_name[255] = '\0';
    return &dirp->dir;
}

/* ---------------------------------------------------------------------------
 * clock_gettime shim
 * ---------------------------------------------------------------------------*/
int clock_gettime_hook(int clk_id, struct timespec *t) {
    struct timeval tv; int rv = gettimeofday(&tv, NULL); if (rv) return rv;
    t->tv_sec = tv.tv_sec; t->tv_nsec = tv.tv_usec * 1000; return 0;
}

/* ---------------------------------------------------------------------------
 * Misc stubs / bionic compat
 * ---------------------------------------------------------------------------*/
static int  __stack_chk_guard_fake = 0x42424242;
static FILE __sF_fake[0x1000][3];

int    posix_memalign(void **p, size_t a, size_t s) { *p = memalign(a, s); return 0; }
void  *sceClibMemclr(void *d, SceSize l)             { return sceClibMemset(d, 0, l); }
void  *sceClibMemset2(void *d, SceSize l, int c)     { return sceClibMemset(d, c, l); }
size_t __strlen_chk(const char *s, size_t n)         { return strlen(s); }
int    pthread_setname_np_stub(pthread_t t, const char *n) { return 0; }

/* ---------------------------------------------------------------------------
 * AEABI helpers – resolved from vitasdk at link time
 * ---------------------------------------------------------------------------*/
extern void *__aeabi_atexit;
extern void *__aeabi_ddiv, *__aeabi_dmul, *__aeabi_dadd, *__aeabi_i2d;
extern void *__aeabi_idiv, *__aeabi_idivmod;
extern void *__aeabi_ldivmod, *__aeabi_uldivmod;
extern void *__aeabi_uidiv, *__aeabi_uidivmod;
extern void *__cxa_atexit, *__cxa_finalize;
extern void *__cxa_guard_acquire, *__cxa_guard_release;
extern void *__gnu_unwind_frame, *__stack_chk_fail;

/* ---------------------------------------------------------------------------
 * EGL hooks
 * vitaGL already owns the real EGL display and context.  We give MCPE fake
 * handles so its EGL init succeeds without touching vitaGL's internals.
 * eglSwapBuffers MUST call vglSwapBuffers to present the rendered frame.
 * ---------------------------------------------------------------------------*/
#define FAKE_EGL_DISPLAY ((EGLDisplay)1)
#define FAKE_EGL_CONTEXT ((EGLContext)1)
#define FAKE_EGL_SURFACE ((EGLSurface)1)
#define FAKE_EGL_CONFIG  ((EGLConfig)1)

EGLDisplay eglGetDisplay_hook(void *id)                            { return FAKE_EGL_DISPLAY; }
EGLBoolean eglInitialize_hook(EGLDisplay d, EGLint *maj, EGLint *min)
    { if (maj) *maj=1; if (min) *min=4; return EGL_TRUE; }
EGLBoolean eglChooseConfig_hook(EGLDisplay d, const EGLint *attr,
    EGLConfig *cfgs, EGLint sz, EGLint *n)
    { if (cfgs && sz>0) cfgs[0]=FAKE_EGL_CONFIG; if (n) *n=1; return EGL_TRUE; }
EGLBoolean eglGetConfigAttrib_hook(EGLDisplay d, EGLConfig c, EGLint a, EGLint *v)
    { if (v) *v=8; return EGL_TRUE; }
EGLContext eglCreateContext_hook(EGLDisplay d, EGLConfig c, EGLContext s, const EGLint *a)
    { return FAKE_EGL_CONTEXT; }
EGLSurface eglCreateWindowSurface_hook(EGLDisplay d, EGLConfig c, void *w, const EGLint *a)
    { return FAKE_EGL_SURFACE; }
EGLBoolean eglMakeCurrent_hook(EGLDisplay d, EGLSurface dr, EGLSurface rd, EGLContext c)
    { return EGL_TRUE; } /* vitaGL context already current */
EGLBoolean eglSwapBuffers_hook(EGLDisplay d, EGLSurface s)
    { vglSwapBuffers(GL_FALSE); return EGL_TRUE; }
EGLBoolean eglQuerySurface_hook(EGLDisplay d, EGLSurface s, EGLint a, EGLint *v) {
    if (v) { if (a==EGL_WIDTH){*v=SCREEN_W;return EGL_TRUE;}
              if (a==EGL_HEIGHT){*v=SCREEN_H;return EGL_TRUE;} *v=0; }
    return EGL_TRUE;
}
EGLBoolean eglSwapInterval_hook(EGLDisplay d, EGLint i)   { return EGL_TRUE; }
EGLBoolean eglDestroyContext_hook(EGLDisplay d, EGLContext c) { return EGL_TRUE; }
EGLBoolean eglDestroySurface_hook(EGLDisplay d, EGLSurface s) { return EGL_TRUE; }
EGLBoolean eglTerminate_hook(EGLDisplay d)                 { return EGL_TRUE; }
EGLint     eglGetError_hook(void)                          { return EGL_SUCCESS; }

/* ---------------------------------------------------------------------------
 * pthread soloader wrappers
 * Bionic passes mutex/cond/attr as pointer-to-pointer because its internal
 * sizes differ from Vita's newlib.  Pattern copied from Thimbleweed Park port.
 * ---------------------------------------------------------------------------*/
static pthread_t s_pthreadSelfRet;

static void init_static_mutex(pthread_mutex_t **m) {
    switch ((int)*m) {
    case 0x0000: { pthread_mutex_t t=PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_t *p=calloc(1,sizeof*p); sceClibMemcpy(p,&t,sizeof*p); *m=p; break; }
    case 0x4000: { pthread_mutex_t t=PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
        pthread_mutex_t *p=calloc(1,sizeof*p); sceClibMemcpy(p,&t,sizeof*p); *m=p; break; }
    case 0x8000: { pthread_mutex_t t=PTHREAD_ERRORCHECK_MUTEX_INITIALIZER;
        pthread_mutex_t *p=calloc(1,sizeof*p); sceClibMemcpy(p,&t,sizeof*p); *m=p; break; }
    default: break; }
}
static void init_static_cond(pthread_cond_t **c) {
    if (*c==NULL) { pthread_cond_t t=PTHREAD_COND_INITIALIZER;
        pthread_cond_t *p=calloc(1,sizeof*p); sceClibMemcpy(p,&t,sizeof*p); *c=p; }
}

int pthread_attr_destroy_soloader(pthread_attr_t **a)
    { int r=pthread_attr_destroy(*a); free(*a); return r; }
int pthread_attr_getstack_soloader(const pthread_attr_t **a, void **sp, size_t *ss)
    { return pthread_attr_getstack(*a,sp,ss); }
int pthread_attr_init_soloader(pthread_attr_t **a)
    { *a=calloc(1,sizeof(pthread_attr_t)); return pthread_attr_init(*a); }
int pthread_attr_setdetachstate_soloader(pthread_attr_t **a, int s)
    { return pthread_attr_setdetachstate(*a,!s); }
int pthread_attr_setstacksize_soloader(pthread_attr_t **a, size_t sz)
    { return pthread_attr_setstacksize(*a,sz); }
int pthread_attr_setschedparam_soloader(pthread_attr_t **a, const struct sched_param *p)
    { return pthread_attr_setschedparam(*a,p); }
int pthread_attr_setstack_soloader(pthread_attr_t **a, void *sp, size_t ss)
    { return pthread_attr_setstack(*a,sp,ss); }

int pthread_condattr_init_soloader(pthread_condattr_t **a)
    { *a=calloc(1,sizeof(pthread_condattr_t)); return pthread_condattr_init(*a); }
int pthread_condattr_destroy_soloader(pthread_condattr_t **a)
    { int r=pthread_condattr_destroy(*a); free(*a); return r; }

int pthread_cond_init_soloader(pthread_cond_t **c, const pthread_condattr_t **a)
    { *c=calloc(1,sizeof(pthread_cond_t));
      return (a&&*a)?pthread_cond_init(*c,*a):pthread_cond_init(*c,NULL); }
int pthread_cond_destroy_soloader(pthread_cond_t **c)
    { int r=pthread_cond_destroy(*c); free(*c); return r; }
int pthread_cond_signal_soloader(pthread_cond_t **c)
    { init_static_cond(c); return pthread_cond_signal(*c); }
int pthread_cond_broadcast_soloader(pthread_cond_t **c)
    { init_static_cond(c); return pthread_cond_broadcast(*c); }
int pthread_cond_wait_soloader(pthread_cond_t **c, pthread_mutex_t **m)
    { return pthread_cond_wait(*c,*m); }
int pthread_cond_timedwait_soloader(pthread_cond_t **c, pthread_mutex_t **m,
                                     struct timespec *t)
    { init_static_cond(c); init_static_mutex(m);
      return pthread_cond_timedwait(*c,*m,t); }

int pthread_create_soloader(pthread_t **t, const pthread_attr_t **a,
                              void *(*fn)(void*), void *arg) {
    *t = calloc(1, sizeof(pthread_t));
    if (a && *a) {
        /* cast away const — storage was allocated by pthread_attr_init_soloader */
        pthread_attr_setstacksize((pthread_attr_t *)*a, 512*1024);
        return pthread_create(*t,*a,fn,arg);
    }
    pthread_attr_t at; pthread_attr_init(&at);
    pthread_attr_setstacksize(&at,512*1024);
    return pthread_create(*t,&at,fn,arg);
}
int pthread_detach_soloader(const pthread_t *t)         { return pthread_detach(*t); }
int pthread_join_soloader(const pthread_t *t, void **v) { return pthread_join(*t,v); }
int pthread_equal_soloader(const pthread_t *a, const pthread_t *b) {
    if (a==b) return 1; if (!a||!b) return 0; return pthread_equal(*a,*b);
}
pthread_t *pthread_self_soloader(void)
    { s_pthreadSelfRet=pthread_self(); return &s_pthreadSelfRet; }

int pthread_mutexattr_init_soloader(pthread_mutexattr_t **a)
    { *a=calloc(1,sizeof(pthread_mutexattr_t)); return pthread_mutexattr_init(*a); }
int pthread_mutexattr_destroy_soloader(pthread_mutexattr_t **a)
    { int r=pthread_mutexattr_destroy(*a); free(*a); return r; }
int pthread_mutexattr_settype_soloader(pthread_mutexattr_t **a, int t)
    { return pthread_mutexattr_settype(*a,t); }
int pthread_mutexattr_setpshared_soloader(pthread_mutexattr_t **a, int s)
    { return pthread_mutexattr_setpshared(*a,s); }

int pthread_mutex_init_soloader(pthread_mutex_t **m, const pthread_mutexattr_t **a)
    { *m=calloc(1,sizeof(pthread_mutex_t));
      return (a&&*a)?pthread_mutex_init(*m,*a):pthread_mutex_init(*m,NULL); }
int pthread_mutex_destroy_soloader(pthread_mutex_t **m)
    { int r=pthread_mutex_destroy(*m); free(*m); return r; }
int pthread_mutex_lock_soloader(pthread_mutex_t **m)
    { init_static_mutex(m); return pthread_mutex_lock(*m); }
int pthread_mutex_trylock_soloader(pthread_mutex_t **m)
    { init_static_mutex(m); return pthread_mutex_trylock(*m); }
int pthread_mutex_unlock_soloader(pthread_mutex_t **m)
    { return pthread_mutex_unlock(*m); }

int pthread_setschedparam_soloader(const pthread_t *t, int pol,
                                    const struct sched_param *p)
    { return pthread_setschedparam(*t,pol,p); }
int pthread_getschedparam_soloader(const pthread_t *t, int *pol,
                                    struct sched_param *p)
    { return pthread_getschedparam(*t,pol,p); }
int pthread_getattr_np_soloader(pthread_t *t, pthread_attr_t *a) { return 0; }

/* ---------------------------------------------------------------------------
 * AAssetManager shim
 * Assets are extracted from the APK to ux0:data/minecraftpe/assets/
 * ---------------------------------------------------------------------------*/
typedef struct { void *buf; size_t len; size_t pos; } mcpe_asset_t;

void *AAssetManager_open(void *mgr, const char *fname, int mode) {
    if (!fname) return NULL;
    char path[512]; snprintf(path,sizeof(path),"%s/assets/%s",data_path,fname);
    dlog("AAssetManager_open(%s)\n",path);
    FILE *fp=fopen(path,"rb"); if (!fp) return NULL;
    fseek(fp,0,SEEK_END); long len=ftell(fp); fseek(fp,0,SEEK_SET);
    if (len<=0) { fclose(fp); return NULL; }
    mcpe_asset_t *a=malloc(sizeof*a); if (!a) { fclose(fp); return NULL; }
    a->buf=malloc(len); if (!a->buf) { fclose(fp); free(a); return NULL; }
    a->len=(size_t)len; a->pos=0; fread(a->buf,1,len,fp); fclose(fp); return a;
}
void       AAsset_close(void *asset)     { if(!asset)return; mcpe_asset_t*a=(mcpe_asset_t*)asset; free(a->buf); free(a); }
const void *AAsset_getBuffer(void *asset){ return asset?((mcpe_asset_t*)asset)->buf:NULL; }
int         AAsset_getLength(void *asset){ return asset?(int)((mcpe_asset_t*)asset)->len:0; }

/* ---------------------------------------------------------------------------
 * AConfiguration shim
 * ---------------------------------------------------------------------------*/
void *AConfiguration_new(void)                            { return calloc(1,128); }
void  AConfiguration_delete(void *c)                      { free(c); }
void  AConfiguration_fromAssetManager(void *c, void *am)  { (void)c;(void)am; }
int   AConfiguration_getLanguage(void *c)                 { return 0; }
int   AConfiguration_getCountry(void *c)                  { return 0; }

/* ---------------------------------------------------------------------------
 * Input event system
 *
 * Correct ALooper / AInputQueue call sequence used by android_native_app_glue:
 *   ALooper_prepare()
 *   AInputQueue_attachLooper(queue, looper, IDENT, ...)  <- stores IDENT
 *   loop:
 *     r = ALooper_pollAll(...)   <- returns IDENT when events are pending
 *                                    does NOT pop the event
 *     if (r == IDENT):
 *       AInputQueue_getEvent(queue, &ev)  <- pops one; returns -1 when empty
 *       AInputQueue_preDispatchEvent(...)
 *       handle ev
 *       AInputQueue_finishEvent(...)
 * ---------------------------------------------------------------------------*/
#define MAX_TOUCH_POINTS  5
#define EVENT_QUEUE_SIZE 128

#define AINPUT_EVENT_TYPE_KEY    1
#define AINPUT_EVENT_TYPE_MOTION 2
#define AMOTION_ACTION_DOWN          0x00000000
#define AMOTION_ACTION_UP            0x00000001
#define AMOTION_ACTION_MOVE          0x00000002
#define AMOTION_ACTION_POINTER_DOWN  0x00000005
#define AMOTION_ACTION_POINTER_UP    0x00000006
#define AMOTION_ACTION_POINTER_INDEX_SHIFT 8
#define AKEY_ACTION_DOWN  0
#define AKEY_ACTION_UP    1
#define AKEYCODE_BACK   4
#define AKEYCODE_MENU  82
#define AINPUT_SOURCE_TOUCHSCREEN 0x00001002
#define AINPUT_SOURCE_KEYBOARD    0x00000101
#define ALOOPER_POLL_TIMEOUT (-3)

typedef struct {
    int   type, action, source, pointer_count;
    int   pointer_ids[MAX_TOUCH_POINTS];
    float x[MAX_TOUCH_POINTS], y[MAX_TOUCH_POINTS];
    int   key_code;
} mcpe_input_event_t;

static mcpe_input_event_t g_event_queue[EVENT_QUEUE_SIZE];
static volatile int       g_eq_head=0, g_eq_tail=0;
static SceUID             g_input_mutex;
static volatile int       g_input_running=0;
/* ident registered by game via AInputQueue_attachLooper (standard value = 2) */
static int                g_input_queue_ident=2;
/* current popped event — filled by AInputQueue_getEvent */
static mcpe_input_event_t g_current_event;

static void eq_push(const mcpe_input_event_t *ev) {
    sceKernelLockMutex(g_input_mutex,1,NULL);
    int next=(g_eq_tail+1)%EVENT_QUEUE_SIZE;
    if (next!=g_eq_head){ g_event_queue[g_eq_tail]=*ev; g_eq_tail=next; }
    sceKernelUnlockMutex(g_input_mutex,1);
}
static int eq_has_events(void) {
    sceKernelLockMutex(g_input_mutex,1,NULL);
    int r=(g_eq_head!=g_eq_tail);
    sceKernelUnlockMutex(g_input_mutex,1); return r;
}
static int eq_pop(mcpe_input_event_t *ev) {
    sceKernelLockMutex(g_input_mutex,1,NULL);
    if (g_eq_head==g_eq_tail){ sceKernelUnlockMutex(g_input_mutex,1); return 0; }
    *ev=g_event_queue[g_eq_head]; g_eq_head=(g_eq_head+1)%EVENT_QUEUE_SIZE;
    sceKernelUnlockMutex(g_input_mutex,1); return 1;
}

static SceTouchData g_prev_touch={0};
static SceCtrlData  g_prev_ctrl={0};

static int input_thread(SceSize args, void *argp) {
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT,SCE_TOUCH_SAMPLING_STATE_START);
    sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);

    while (g_input_running) {
        SceTouchData touch={0};  sceTouchRead(SCE_TOUCH_PORT_FRONT,&touch,1);
        SceCtrlData  ctrl={0};   sceCtrlReadBufferPositive(0,&ctrl,1);

        /* ---- touch ---- */
        if (touch.reportNum!=g_prev_touch.reportNum ||
            (touch.reportNum>0 && g_prev_touch.reportNum>0)) {

            mcpe_input_event_t ev={0};
            ev.type=AINPUT_EVENT_TYPE_MOTION; ev.source=AINPUT_SOURCE_TOUCHSCREEN;
            int cnt=touch.reportNum; if(cnt>MAX_TOUCH_POINTS)cnt=MAX_TOUCH_POINTS;
            ev.pointer_count=cnt;
            for(int i=0;i<cnt;i++){
                ev.pointer_ids[i]=touch.report[i].id;
                ev.x[i]=touch.report[i].x*(float)SCREEN_W/1920.0f;
                ev.y[i]=touch.report[i].y*(float)SCREEN_H/1088.0f;
            }

            if (g_prev_touch.reportNum>0 && touch.reportNum==0) {
                int pcnt=g_prev_touch.reportNum;
                if(pcnt>MAX_TOUCH_POINTS)pcnt=MAX_TOUCH_POINTS;
                ev.pointer_count=pcnt;
                for(int i=0;i<pcnt;i++){
                    ev.pointer_ids[i]=g_prev_touch.report[i].id;
                    ev.x[i]=g_prev_touch.report[i].x*(float)SCREEN_W/1920.0f;
                    ev.y[i]=g_prev_touch.report[i].y*(float)SCREEN_H/1088.0f;
                }
                ev.action=AMOTION_ACTION_UP; eq_push(&ev);
            } else if (g_prev_touch.reportNum==0 && touch.reportNum>0) {
                ev.action=AMOTION_ACTION_DOWN; eq_push(&ev);
            } else if (touch.reportNum>g_prev_touch.reportNum) {
                int idx=touch.reportNum-1;
                ev.action=AMOTION_ACTION_POINTER_DOWN|(idx<<AMOTION_ACTION_POINTER_INDEX_SHIFT);
                eq_push(&ev);
            } else if (touch.reportNum<g_prev_touch.reportNum) {
                int idx=g_prev_touch.reportNum-1;
                ev.action=AMOTION_ACTION_POINTER_UP|(idx<<AMOTION_ACTION_POINTER_INDEX_SHIFT);
                eq_push(&ev);
            } else if (touch.reportNum>0) {
                ev.action=AMOTION_ACTION_MOVE; eq_push(&ev);
            }
        }

        /* ---- buttons ---- */
        uint32_t pressed=ctrl.buttons&~g_prev_ctrl.buttons;
        uint32_t released=~ctrl.buttons&g_prev_ctrl.buttons;
#define PUSH_KEY(act,code) do{ mcpe_input_event_t e={0}; \
    e.type=AINPUT_EVENT_TYPE_KEY; e.source=AINPUT_SOURCE_KEYBOARD; \
    e.action=(act); e.key_code=(code); eq_push(&e); }while(0)
        if(pressed  &SCE_CTRL_CIRCLE) PUSH_KEY(AKEY_ACTION_DOWN, AKEYCODE_BACK);
        if(released &SCE_CTRL_CIRCLE) PUSH_KEY(AKEY_ACTION_UP,   AKEYCODE_BACK);
        if(pressed  &SCE_CTRL_START)  PUSH_KEY(AKEY_ACTION_DOWN, AKEYCODE_MENU);
        if(released &SCE_CTRL_START)  PUSH_KEY(AKEY_ACTION_UP,   AKEYCODE_MENU);
#undef PUSH_KEY
        g_prev_touch=touch; g_prev_ctrl=ctrl;
        sceKernelDelayThread(8333); /* ~120 Hz */
    }
    return 0;
}

/* ---- ALooper ---- */
static int g_looper_sentinel=0;
void *ALooper_prepare(int opts) { return &g_looper_sentinel; }
/* Signal IDENT if events are pending — does NOT consume them. */
int ALooper_pollAll(int timeout_ms, int *out_fd, int *out_events, void **out_data) {
    if (eq_has_events()) {
        if(out_fd)     *out_fd=0;
        if(out_events) *out_events=1;
        if(out_data)   *out_data=NULL;
        return g_input_queue_ident;
    }
    sceKernelDelayThread(500);
    return ALOOPER_POLL_TIMEOUT;
}
int ALooper_addFd(void *l, int fd, int ident, int ev, void *cb, void *d) { return 1; }

/* ---- AInputQueue ---- */
void AInputQueue_attachLooper(void *queue, void *looper, int ident,
                               void *cb, void *data) {
    g_input_queue_ident=ident;
    dlog("AInputQueue_attachLooper: ident=%d\n",ident);
}
void AInputQueue_detachLooper(void *queue) {}
/* Pop one event; return 0 on success, -1 when queue is empty. */
int AInputQueue_getEvent(void *queue, void **event_out) {
    if (eq_pop(&g_current_event)) { *event_out=&g_current_event; return 0; }
    return -1;
}
int  AInputQueue_preDispatchEvent(void *q, void *ev) { return 0; }
void AInputQueue_finishEvent(void *q, void *ev, int h) {}

/* ---- AInputEvent accessors ---- */
int32_t AInputEvent_getType(const void *e)     { return ((mcpe_input_event_t*)e)->type; }
int32_t AInputEvent_getSource(const void *e)   { return ((mcpe_input_event_t*)e)->source; }
int32_t AInputEvent_getDeviceId(const void *e) { return 0; }
int32_t AMotionEvent_getAction(const void *e)  { return ((mcpe_input_event_t*)e)->action; }
size_t  AMotionEvent_getPointerCount(const void *e) { return (size_t)((mcpe_input_event_t*)e)->pointer_count; }
int32_t AMotionEvent_getPointerId(const void *e,size_t i) { return ((mcpe_input_event_t*)e)->pointer_ids[i]; }
float   AMotionEvent_getX(const void *e,size_t i) { return ((mcpe_input_event_t*)e)->x[i]; }
float   AMotionEvent_getY(const void *e,size_t i) { return ((mcpe_input_event_t*)e)->y[i]; }
float   AMotionEvent_getRawX(const void *e,size_t i) { return ((mcpe_input_event_t*)e)->x[i]; }
float   AMotionEvent_getRawY(const void *e,size_t i) { return ((mcpe_input_event_t*)e)->y[i]; }
int32_t AKeyEvent_getAction(const void *e)     { return ((mcpe_input_event_t*)e)->action; }
int32_t AKeyEvent_getKeyCode(const void *e)    { return ((mcpe_input_event_t*)e)->key_code; }
int32_t AKeyEvent_getMetaState(const void *e)  { return 0; }
int32_t AKeyEvent_getRepeatCount(const void *e){ return 0; }
int32_t ANativeWindow_setBuffersGeometry(void *w, int32_t wd, int32_t ht, int32_t f) { return 0; }
void    ANativeActivity_finish(void *a) { sceAppMgrExitToLiveArea(); }

/* ---------------------------------------------------------------------------
 * OpenSL ES IID aliases
 * MCPE imports SL_IID_* as data symbols; we expose non-const global copies
 * so so_resolve can patch the GOT.  Initialised at boot from vitaSDK values.
 * ---------------------------------------------------------------------------*/
SLInterfaceID MCPE_SL_IID_ENGINE;
SLInterfaceID MCPE_SL_IID_BUFFERQUEUE;
SLInterfaceID MCPE_SL_IID_PLAY;
SLInterfaceID MCPE_SL_IID_VOLUME;

static void init_opensl_iids(void) {
    MCPE_SL_IID_ENGINE      = SL_IID_ENGINE;
    MCPE_SL_IID_BUFFERQUEUE = SL_IID_BUFFERQUEUE;
    MCPE_SL_IID_PLAY        = SL_IID_PLAY;
    MCPE_SL_IID_VOLUME      = SL_IID_VOLUME;
}

/* ---------------------------------------------------------------------------
 * JNI fake_vm / fake_env
 * Raw byte arrays with function pointers at standard JNI 1.6 offsets (32-bit).
 * ---------------------------------------------------------------------------*/
enum MCPE_MethodID {
    MCPE_METHOD_UNKNOWN=0, MCPE_METHOD_GETWIDTH, MCPE_METHOD_GETHEIGHT,
    MCPE_METHOD_IS_TABLET, MCPE_METHOD_GET_LOCALE, MCPE_METHOD_GET_BUILD_VERSION,
    MCPE_METHOD_SHOW_KEYBOARD, MCPE_METHOD_HIDE_KEYBOARD, MCPE_METHOD_GET_KEYBOARD_TEXT,
    MCPE_METHOD_LOGIN_XBL, MCPE_METHOD_LOGOUT, MCPE_METHOD_INIT,
};
typedef struct { const char *name; int id; } NameToMID;
static NameToMID mcpe_methods[] = {
    {"getwidth",        MCPE_METHOD_GETWIDTH},
    {"getheight",       MCPE_METHOD_GETHEIGHT},
    {"isTablet",        MCPE_METHOD_IS_TABLET},
    {"getLocale",       MCPE_METHOD_GET_LOCALE},
    {"getBuildVersion", MCPE_METHOD_GET_BUILD_VERSION},
    {"showKeyboard",    MCPE_METHOD_SHOW_KEYBOARD},
    {"hideKeyboard",    MCPE_METHOD_HIDE_KEYBOARD},
    {"getKeyboardText", MCPE_METHOD_GET_KEYBOARD_TEXT},
    {"loginXBL",        MCPE_METHOD_LOGIN_XBL},
    {"logout",          MCPE_METHOD_LOGOUT},
    {"<init>",          MCPE_METHOD_INIT},
    {NULL, MCPE_METHOD_UNKNOWN}
};

int GetMethodID(void *env, void *cls, const char *name, const char *sig) {
    dlog("GetMethodID: %s\n",name);
    for(int i=0;mcpe_methods[i].name;i++)
        if(strcmp(name,mcpe_methods[i].name)==0) return mcpe_methods[i].id;
    return MCPE_METHOD_UNKNOWN;
}
int GetStaticMethodID(void *env, void *cls, const char *name, const char *sig)
    { return GetMethodID(env,cls,name,sig); }

void CallVoidMethodV(void *e, void *o, int m, uintptr_t *a)
    { dlog("CallVoidMethodV(%d)\n",m); }
void CallStaticVoidMethodV(void *e, void *c, int m, uintptr_t *a) {}

int CallIntMethodV(void *e, void *o, int m, uintptr_t *a) {
    if(m==MCPE_METHOD_GETWIDTH)  return SCREEN_W;
    if(m==MCPE_METHOD_GETHEIGHT) return SCREEN_H;
    return 0;
}
int CallStaticIntMethodV(void *e, void *c, int m, uintptr_t *a)
    { return CallIntMethodV(e,c,m,a); }
int CallBooleanMethodV(void *e, void *o, int m, uintptr_t *a)
    { return (m==MCPE_METHOD_IS_TABLET)?0:0; }
int CallStaticBooleanMethodV(void *e, void *c, int m, uintptr_t *a)
    { return CallBooleanMethodV(e,c,m,a); }
int64_t CallLongMethodV(void *e, void *o, int m, uintptr_t *a)        { return -1; }
int64_t CallStaticLongMethodV(void *e, void *c, int m, uintptr_t *a)  { return 0; }
float   CallStaticFloatMethodV(void *e, void *c, int m, uintptr_t *a) { return 0.0f; }

void *CallObjectMethodV(void *env, void *obj, int mid, uintptr_t *args) {
    if(mid==MCPE_METHOD_GET_KEYBOARD_TEXT)  return "";
    if(mid==MCPE_METHOD_GET_BUILD_VERSION)  return "0.10.5";
    if(mid==MCPE_METHOD_GET_LOCALE) {
        int lang=-1; sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG,&lang);
        switch(lang){
        case SCE_SYSTEM_PARAM_LANG_FRENCH:  return "fr";
        case SCE_SYSTEM_PARAM_LANG_SPANISH: return "es";
        case SCE_SYSTEM_PARAM_LANG_GERMAN:  return "de";
        case SCE_SYSTEM_PARAM_LANG_ITALIAN: return "it";
        case SCE_SYSTEM_PARAM_LANG_RUSSIAN: return "ru";
        default:                            return "en";
        }
    }
    return (void*)0x34343434;
}
void *CallStaticObjectMethodV(void *e, void *c, int m, uintptr_t *a) { return NULL; }

void  *FindClass(void)                           { return (void*)0x41414141; }
void  *NewGlobalRef(void *e, char *s)            { return (void*)0x42424242; }
void   DeleteGlobalRef(void *e, char *s)         {}
void  *NewObjectV(void *e,void*c,int m,uintptr_t a){ return (void*)0x43434343; }
void  *GetObjectClass(void *e, void *o)          { return (void*)0x44444444; }
char  *NewStringUTF(void *e, char *s)            { return s; }
char  *GetStringUTFChars(void *e,char *s,int *c) { return s; }
size_t GetStringUTFLength(void *e, char *s)      { return s?strlen(s):0; }
void   GetStringUTFRegion(void *e,char *s,size_t st,size_t l,char *buf)
    { sceClibMemcpy(buf,&s[st],l); buf[l]='\0'; }

/* JNI field accessors — exact offsets per JNI 1.6 32-bit ABI:
   0x178 GetFieldID  0x17C GetObjectField  0x180 GetBooleanField
   0x190 GetIntField 0x198 GetFloatField                          */
int    GetFieldID(void *e,void*c,const char*n,const char*s) { return 0; }
void  *GetObjectField(void *e,void*o,int f)    { return NULL; }
int    GetBooleanField(void *e,void*o,int f)   { return 0; }
int    GetIntField(void *e,void*o,int f)       { return 0; }
float  GetFloatField(void *e,void*o,int f)     { return 0.0f; }
int    GetStaticFieldID(void *e,void*c,const char*n,const char*s) { return 0; }
void  *GetStaticObjectField(void *e,void*c,int f) { return NULL; }
void  *GetObjectArrayElement(void *e,void*a,int i){ return NULL; }
int    GetArrayLength(void *e,void *a)            { return 0; }

int GetEnv(void *vm,void**env,int v)  { *env=fake_env; return 0; }
int GetJavaVM(void *env,void**vm)     { *vm=fake_vm;   return 0; }

/* ---------------------------------------------------------------------------
 * kubridge check
 * ---------------------------------------------------------------------------*/
int check_kubridge(void) { int u[2]; return _vshKernelSearchModuleByName("kubridge",u); }

/* ---------------------------------------------------------------------------
 * patch_game — MCPE-specific binary patches before so_initialize
 * ---------------------------------------------------------------------------*/
void patch_game(void) {
    /* Stub out Mojang's online auth gate — we have no token on Vita. */
    uintptr_t sym;
    sym = so_symbol(&mcpe_mod,
        "Java_com_mojang_minecraftpe_MainActivity_nativeLoginData");
    if (sym) hook_addr(sym,(uintptr_t)&ret0);

    sym = so_symbol(&mcpe_mod,
        "Java_com_mojang_minecraftpe_MainActivity_nativeWebRequestCompleted");
    if (sym) hook_addr(sym,(uintptr_t)&ret0);
}

/* ---------------------------------------------------------------------------
 * Symbol resolution table
 * Every symbol imported by libminecraftpe.so must appear here.
 * ---------------------------------------------------------------------------*/
static so_default_dynlib default_dynlib[] = {
    /* aeabi */
    {"__aeabi_atexit",   (uintptr_t)&__aeabi_atexit  },
    {"__aeabi_uidiv",    (uintptr_t)&__aeabi_uidiv   },
    {"__aeabi_uidivmod", (uintptr_t)&__aeabi_uidivmod},
    {"__aeabi_idiv",     (uintptr_t)&__aeabi_idiv    },
    {"__aeabi_idivmod",  (uintptr_t)&__aeabi_idivmod },
    {"__aeabi_ldivmod",  (uintptr_t)&__aeabi_ldivmod },
    {"__aeabi_uldivmod", (uintptr_t)&__aeabi_uldivmod},
    {"__aeabi_ddiv",     (uintptr_t)&__aeabi_ddiv    },
    {"__aeabi_dmul",     (uintptr_t)&__aeabi_dmul    },
    {"__aeabi_dadd",     (uintptr_t)&__aeabi_dadd    },
    {"__aeabi_i2d",      (uintptr_t)&__aeabi_i2d     },
    {"__aeabi_memcpy",   (uintptr_t)&sceClibMemcpy   },
    {"__aeabi_memcpy4",  (uintptr_t)&sceClibMemcpy   },
    {"__aeabi_memcpy8",  (uintptr_t)&sceClibMemcpy   },
    {"__aeabi_memmove",  (uintptr_t)&memmove         },
    {"__aeabi_memmove4", (uintptr_t)&memmove         },
    {"__aeabi_memmove8", (uintptr_t)&memmove         },
    {"__aeabi_memset",   (uintptr_t)&sceClibMemset2  },
    {"__aeabi_memset4",  (uintptr_t)&sceClibMemset2  },
    {"__aeabi_memset8",  (uintptr_t)&sceClibMemset2  },
    {"__aeabi_memclr",   (uintptr_t)&sceClibMemclr   },
    {"__aeabi_memclr4",  (uintptr_t)&sceClibMemclr   },
    {"__aeabi_memclr8",  (uintptr_t)&sceClibMemclr   },
    /* C++ runtime */
    {"__cxa_atexit",          (uintptr_t)&__cxa_atexit        },
    {"__cxa_finalize",        (uintptr_t)&__cxa_finalize      },
    {"__cxa_guard_acquire",   (uintptr_t)&__cxa_guard_acquire },
    {"__cxa_guard_release",   (uintptr_t)&__cxa_guard_release },
    /* bionic-specific */
    {"__android_log_print",     (uintptr_t)&__android_log_print    },
    {"__android_log_write",     (uintptr_t)&__android_log_write    },
    {"__android_log_vprint",    (uintptr_t)&__android_log_vprint   },
    {"__errno",                 (uintptr_t)&__errno                },
    {"__assert2",               (uintptr_t)&__assert_fail          },
    {"__sF",                    (uintptr_t)&__sF_fake              },
    {"__stack_chk_fail",        (uintptr_t)&__stack_chk_fail       },
    {"__stack_chk_guard",       (uintptr_t)&__stack_chk_guard_fake },
    {"__gnu_Unwind_Find_exidx", (uintptr_t)&ret0                   },
    {"__gnu_unwind_frame",      (uintptr_t)&__gnu_unwind_frame     },
    {"__strlen_chk",            (uintptr_t)&__strlen_chk           },
    {"_ctype_",                 (uintptr_t)&BIONIC_ctype_          },
    {"_tolower_tab_",           (uintptr_t)&BIONIC_tolower_tab_    },
    {"__system_property_get",   (uintptr_t)&ret0                   },
    /* memory */
    {"abort",         (uintptr_t)&abort_hook      },
    {"calloc",        (uintptr_t)&calloc          },
    {"free",          (uintptr_t)&free            },
    {"malloc",        (uintptr_t)&malloc          },
    {"realloc",       (uintptr_t)&realloc         },
    {"memalign",      (uintptr_t)&memalign        },
    {"posix_memalign",(uintptr_t)&posix_memalign  },
    {"mmap",          (uintptr_t)&mmap            },
    {"munmap",        (uintptr_t)&munmap          },
    {"memchr",        (uintptr_t)&sceClibMemchr   },
    {"memcmp",        (uintptr_t)&memcmp          },
    {"memcpy",        (uintptr_t)&sceClibMemcpy   },
    {"memmove",       (uintptr_t)&memmove         },
    {"memset",        (uintptr_t)&sceClibMemset   },
    /* string */
    {"strlen",      (uintptr_t)&strlen             },
    {"strnlen",     (uintptr_t)&strnlen            },
    {"strcmp",      (uintptr_t)&sceClibStrcmp      },
    {"strncmp",     (uintptr_t)&sceClibStrncmp     },
    {"strcasecmp",  (uintptr_t)&strcasecmp         },
    {"strncasecmp", (uintptr_t)&sceClibStrncasecmp },
    {"strcpy",      (uintptr_t)&strcpy             },
    {"strncpy",     (uintptr_t)&sceClibStrncpy     },
    {"strcat",      (uintptr_t)&strcat             },
    {"strncat",     (uintptr_t)&sceClibStrncat     },
    {"strchr",      (uintptr_t)&strchr             },
    {"strrchr",     (uintptr_t)&sceClibStrrchr     },
    {"strstr",      (uintptr_t)&sceClibStrstr      },
    {"strpbrk",     (uintptr_t)&strpbrk            },
    {"strtok",      (uintptr_t)&strtok             },
    {"strtol",      (uintptr_t)&strtol             },
    {"strtoul",     (uintptr_t)&strtoul            },
    {"strtoll",     (uintptr_t)&strtoll            },
    {"strtoull",    (uintptr_t)&strtoull           },
    {"strtod",      (uintptr_t)&strtod             },
    {"strerror",    (uintptr_t)&strerror           },
    {"strftime",    (uintptr_t)&strftime           },
    {"strcoll",     (uintptr_t)&strcoll            },
    {"strxfrm",     (uintptr_t)&strxfrm            },
    {"strdup",      (uintptr_t)&strdup             },
    {"strlcpy",     (uintptr_t)&strlcpy            },
    {"atoi",        (uintptr_t)&atoi               },
    {"atof",        (uintptr_t)&atof               },
    {"atol",        (uintptr_t)&atol               },
    {"atoll",       (uintptr_t)&atoll              },
    /* stdio */
    {"printf",    (uintptr_t)&ret0       }, /* silence game's internal log spam */
    {"fprintf",   (uintptr_t)&fprintf    },
    {"sprintf",   (uintptr_t)&sprintf    },
    {"snprintf",  (uintptr_t)&snprintf   },
    {"sscanf",    (uintptr_t)&sscanf     },
    {"vsprintf",  (uintptr_t)&vsprintf   },
    {"vsnprintf", (uintptr_t)&vsnprintf  },
    {"vsscanf",   (uintptr_t)&vsscanf    },
    {"vfprintf",  (uintptr_t)&vfprintf   },
    {"vprintf",   (uintptr_t)&vprintf    },
    {"puts",      (uintptr_t)&puts       },
    {"putc",      (uintptr_t)&putc       },
    {"putchar",   (uintptr_t)&putchar    },
    {"fputc",     (uintptr_t)&fputc      },
    {"fputs",     (uintptr_t)&fputs      },
    {"fgets",     (uintptr_t)&fgets      },
    {"getc",      (uintptr_t)&getc       },
    {"ungetc",    (uintptr_t)&ungetc     },
    {"putwc",     (uintptr_t)&putwc      },
    {"ungetwc",   (uintptr_t)&ungetwc    },
    {"setvbuf",   (uintptr_t)&setvbuf    },
    {"perror",    (uintptr_t)&perror     },
    {"clearerr",  (uintptr_t)&clearerr   },
    {"ferror",    (uintptr_t)&ferror     },
    {"feof",      (uintptr_t)&feof       },
    /* file I/O */
    {"fopen",    (uintptr_t)&fopen_hook  },
    {"fdopen",   (uintptr_t)&fdopen      },
    {"fclose",   (uintptr_t)&fclose      },
    {"fread",    (uintptr_t)&fread       },
    {"fwrite",   (uintptr_t)&fwrite      },
    {"fseek",    (uintptr_t)&fseek       },
    {"fseeko",   (uintptr_t)&fseeko      },
    {"ftell",    (uintptr_t)&ftell       },
    {"ftello",   (uintptr_t)&ftello      },
    {"fflush",   (uintptr_t)&fflush      },
    {"rewind",   (uintptr_t)&rewind      },
    {"open",     (uintptr_t)&open_hook   },
    {"close",    (uintptr_t)&close       },
    {"read",     (uintptr_t)&read        },
    {"write",    (uintptr_t)&write       },
    {"writev",   (uintptr_t)&writev      },
    {"pread",    (uintptr_t)&pread       },
    {"lseek",    (uintptr_t)&lseek       },
    {"lseek64",  (uintptr_t)&lseek64     },
    {"stat",     (uintptr_t)&stat_hook   },
    {"fstat",    (uintptr_t)&fstat_hook  },
    {"access",   (uintptr_t)&access      },
    {"unlink",   (uintptr_t)&unlink      },
    {"remove",   (uintptr_t)&remove      },
    {"rename",   (uintptr_t)&rename      },
    {"mkdir",    (uintptr_t)&mkdir_hook  },
    {"rmdir",    (uintptr_t)&rmdir       },
    {"pipe",     (uintptr_t)&pipe        },
    {"select",   (uintptr_t)&select      },
    {"poll",     (uintptr_t)&ret0        },
    {"fcntl",    (uintptr_t)&ret0        },
    {"dlopen",   (uintptr_t)&ret0        },
    {"dlsym",    (uintptr_t)&ret0        },
    {"dlclose",  (uintptr_t)&ret0        },
    {"dlerror",  (uintptr_t)&ret0        },
    {"opendir",  (uintptr_t)&opendir_fake },
    {"readdir",  (uintptr_t)&readdir_fake },
    {"closedir", (uintptr_t)&closedir_fake},
    {"getcwd",   (uintptr_t)&getcwd_hook  },
    {"chdir",    (uintptr_t)&chdir_hook   },
    /* time */
    {"time",         (uintptr_t)&time              },
    {"clock_gettime",(uintptr_t)&clock_gettime_hook},
    {"gettimeofday", (uintptr_t)&gettimeofday      },
    {"nanosleep",    (uintptr_t)&nanosleep         },
    {"usleep",       (uintptr_t)&usleep            },
    /* misc */
    {"sysconf",    (uintptr_t)&ret0     },
    {"setlocale",  (uintptr_t)&ret0     },
    {"div",        (uintptr_t)&div      },
    {"raise",      (uintptr_t)&raise    },
    {"bsd_signal", (uintptr_t)&ret0     },
    {"sigaction",  (uintptr_t)&ret0     },
    {"srand48",    (uintptr_t)&srand48  },
    {"syscall",    (uintptr_t)&ret0     },
    {"getpid",     (uintptr_t)&ret0     },
    {"getenv",     (uintptr_t)&ret0     },
    {"setenv",     (uintptr_t)&ret0     },
    /* networking */
    {"socket",    (uintptr_t)&socket    }, {"bind",      (uintptr_t)&bind      },
    {"connect",   (uintptr_t)&connect   }, {"accept",    (uintptr_t)&accept    },
    {"send",      (uintptr_t)&send      }, {"sendto",    (uintptr_t)&sendto    },
    {"recv",      (uintptr_t)&recv      }, {"recvfrom",  (uintptr_t)&recvfrom  },
    {"setsockopt",(uintptr_t)&setsockopt}, {"shutdown",  (uintptr_t)&shutdown  },
    /* pthreads (soloader double-pointer wrappers) */
    {"pthread_attr_destroy",         (uintptr_t)&pthread_attr_destroy_soloader        },
    {"pthread_attr_getstack",        (uintptr_t)&pthread_attr_getstack_soloader       },
    {"pthread_attr_init",            (uintptr_t)&pthread_attr_init_soloader           },
    {"pthread_attr_setdetachstate",  (uintptr_t)&pthread_attr_setdetachstate_soloader },
    {"pthread_attr_setstacksize",    (uintptr_t)&pthread_attr_setstacksize_soloader   },
    {"pthread_attr_setschedparam",   (uintptr_t)&pthread_attr_setschedparam_soloader  },
    {"pthread_attr_setstack",        (uintptr_t)&pthread_attr_setstack_soloader       },
    {"pthread_cond_broadcast",       (uintptr_t)&pthread_cond_broadcast_soloader      },
    {"pthread_cond_destroy",         (uintptr_t)&pthread_cond_destroy_soloader        },
    {"pthread_cond_init",            (uintptr_t)&pthread_cond_init_soloader           },
    {"pthread_cond_signal",          (uintptr_t)&pthread_cond_signal_soloader         },
    {"pthread_cond_timedwait",       (uintptr_t)&pthread_cond_timedwait_soloader      },
    {"pthread_cond_wait",            (uintptr_t)&pthread_cond_wait_soloader           },
    {"pthread_create",               (uintptr_t)&pthread_create_soloader              },
    {"pthread_detach",               (uintptr_t)&pthread_detach_soloader              },
    {"pthread_equal",                (uintptr_t)&pthread_equal_soloader               },
    {"pthread_exit",                 (uintptr_t)&pthread_exit                         },
    {"pthread_getattr_np",           (uintptr_t)&pthread_getattr_np_soloader          },
    {"pthread_getschedparam",        (uintptr_t)&pthread_getschedparam_soloader       },
    {"pthread_getspecific",          (uintptr_t)&pthread_getspecific                  },
    {"pthread_join",                 (uintptr_t)&pthread_join_soloader                },
    {"pthread_key_create",           (uintptr_t)&pthread_key_create                   },
    {"pthread_key_delete",           (uintptr_t)&pthread_key_delete                   },
    {"pthread_mutex_destroy",        (uintptr_t)&pthread_mutex_destroy_soloader       },
    {"pthread_mutex_init",           (uintptr_t)&pthread_mutex_init_soloader          },
    {"pthread_mutex_lock",           (uintptr_t)&pthread_mutex_lock_soloader          },
    {"pthread_mutex_trylock",        (uintptr_t)&pthread_mutex_trylock_soloader       },
    {"pthread_mutex_unlock",         (uintptr_t)&pthread_mutex_unlock_soloader        },
    {"pthread_mutexattr_destroy",    (uintptr_t)&pthread_mutexattr_destroy_soloader   },
    {"pthread_mutexattr_init",       (uintptr_t)&pthread_mutexattr_init_soloader      },
    {"pthread_mutexattr_setpshared", (uintptr_t)&pthread_mutexattr_setpshared_soloader},
    {"pthread_mutexattr_settype",    (uintptr_t)&pthread_mutexattr_settype_soloader   },
    {"pthread_once",                 (uintptr_t)&pthread_once                         },
    {"pthread_self",                 (uintptr_t)&pthread_self_soloader                },
    {"pthread_setname_np",           (uintptr_t)&pthread_setname_np_stub             },
    {"pthread_setschedparam",        (uintptr_t)&pthread_setschedparam_soloader       },
    {"pthread_setspecific",          (uintptr_t)&pthread_setspecific                  },
    {"sched_get_priority_min",       (uintptr_t)&ret0                                 },
    {"sched_get_priority_max",       (uintptr_t)&ret0                                 },
    /* math */
    {"sin",sin},{"sinf",sinf},{"cos",cos},{"cosf",cosf},{"tan",tan},{"tanf",tanf},
    {"atan",atan},{"atan2",atan2},{"atan2f",atan2f},
    {"acos",acos},{"acosf",acosf},{"asin",asin},{"asinf",asinf},
    {"pow",pow},{"powf",powf},{"exp",exp},{"expf",expf},
    {"log",log},{"logf",logf},{"log10",log10},{"log10f",log10f},
    {"sqrt",sqrt},{"sqrtf",sqrtf},{"ceil",ceil},{"ceilf",ceilf},
    {"floor",floor},{"floorf",floorf},{"fabs",fabs},{"fabsf",fabsf},
    {"fmod",fmod},{"fmodf",fmodf},{"round",round},{"roundf",roundf},
    {"rint",rint},{"rintf",rintf},{"nearbyint",nearbyint},
    {"lrint",lrint},{"lrintf",lrintf},{"frexp",frexp},{"frexpf",frexpf},
    {"ldexp",ldexp},{"ldexpf",ldexpf},{"modf",modf},{"modff",modff},
    /* wide-char */
    {"btowc",btowc},{"wctob",wctob},{"wctype",wctype},
    {"towlower",towlower},{"towupper",towupper},
    {"mbrtowc",mbrtowc},{"wcrtomb",wcrtomb},{"wcslen",wcslen},
    {"wcscoll",wcscoll},{"wcsncpy",wcsncpy},{"wcsftime",wcsftime},
    {"wcsxfrm",wcsxfrm},{"wmemchr",wmemchr},{"wmemcmp",wmemcmp},
    {"wmemcpy",wmemcpy},{"wmemmove",wmemmove},{"wmemset",wmemset},
    /* zlib */
    {"compress",compress},{"compressBound",compressBound},
    {"deflate",deflate},{"deflateEnd",deflateEnd},{"deflateInit_",deflateInit_},
    {"inflate",inflate},{"inflateEnd",inflateEnd},{"inflateInit_",inflateInit_},
    {"zlibVersion",zlibVersion},
    /* libandroid */
    {"AAssetManager_open",               (uintptr_t)&AAssetManager_open              },
    {"AAsset_close",                     (uintptr_t)&AAsset_close                    },
    {"AAsset_getBuffer",                 (uintptr_t)&AAsset_getBuffer                },
    {"AAsset_getLength",                 (uintptr_t)&AAsset_getLength                },
    {"AConfiguration_new",               (uintptr_t)&AConfiguration_new             },
    {"AConfiguration_delete",            (uintptr_t)&AConfiguration_delete          },
    {"AConfiguration_fromAssetManager",  (uintptr_t)&AConfiguration_fromAssetManager},
    {"AConfiguration_getLanguage",       (uintptr_t)&AConfiguration_getLanguage     },
    {"AConfiguration_getCountry",        (uintptr_t)&AConfiguration_getCountry      },
    {"AInputEvent_getType",              (uintptr_t)&AInputEvent_getType            },
    {"AInputEvent_getSource",            (uintptr_t)&AInputEvent_getSource          },
    {"AInputEvent_getDeviceId",          (uintptr_t)&AInputEvent_getDeviceId        },
    {"AInputQueue_attachLooper",         (uintptr_t)&AInputQueue_attachLooper        },
    {"AInputQueue_detachLooper",         (uintptr_t)&AInputQueue_detachLooper        },
    {"AInputQueue_finishEvent",          (uintptr_t)&AInputQueue_finishEvent         },
    {"AInputQueue_getEvent",             (uintptr_t)&AInputQueue_getEvent            },
    {"AInputQueue_preDispatchEvent",     (uintptr_t)&AInputQueue_preDispatchEvent    },
    {"AKeyEvent_getAction",              (uintptr_t)&AKeyEvent_getAction             },
    {"AKeyEvent_getKeyCode",             (uintptr_t)&AKeyEvent_getKeyCode            },
    {"AKeyEvent_getMetaState",           (uintptr_t)&AKeyEvent_getMetaState          },
    {"AKeyEvent_getRepeatCount",         (uintptr_t)&AKeyEvent_getRepeatCount        },
    {"ALooper_addFd",                    (uintptr_t)&ALooper_addFd                   },
    {"ALooper_pollAll",                  (uintptr_t)&ALooper_pollAll                 },
    {"ALooper_prepare",                  (uintptr_t)&ALooper_prepare                 },
    {"AMotionEvent_getAction",           (uintptr_t)&AMotionEvent_getAction          },
    {"AMotionEvent_getPointerCount",     (uintptr_t)&AMotionEvent_getPointerCount    },
    {"AMotionEvent_getPointerId",        (uintptr_t)&AMotionEvent_getPointerId       },
    {"AMotionEvent_getX",                (uintptr_t)&AMotionEvent_getX               },
    {"AMotionEvent_getY",                (uintptr_t)&AMotionEvent_getY               },
    {"AMotionEvent_getRawX",             (uintptr_t)&AMotionEvent_getRawX            },
    {"AMotionEvent_getRawY",             (uintptr_t)&AMotionEvent_getRawY            },
    {"ANativeActivity_finish",           (uintptr_t)&ANativeActivity_finish          },
    {"ANativeWindow_setBuffersGeometry", (uintptr_t)&ANativeWindow_setBuffersGeometry},
    /* libEGL — all hooked, vitaGL owns the real context */
    {"eglChooseConfig",        (uintptr_t)&eglChooseConfig_hook        },
    {"eglCreateContext",       (uintptr_t)&eglCreateContext_hook       },
    {"eglCreateWindowSurface", (uintptr_t)&eglCreateWindowSurface_hook },
    {"eglDestroyContext",      (uintptr_t)&eglDestroyContext_hook      },
    {"eglDestroySurface",      (uintptr_t)&eglDestroySurface_hook      },
    {"eglGetConfigAttrib",     (uintptr_t)&eglGetConfigAttrib_hook     },
    {"eglGetDisplay",          (uintptr_t)&eglGetDisplay_hook          },
    {"eglGetError",            (uintptr_t)&eglGetError_hook            },
    {"eglInitialize",          (uintptr_t)&eglInitialize_hook          },
    {"eglMakeCurrent",         (uintptr_t)&eglMakeCurrent_hook         },
    {"eglQuerySurface",        (uintptr_t)&eglQuerySurface_hook        },
    {"eglSwapBuffers",         (uintptr_t)&eglSwapBuffers_hook         },
    {"eglSwapInterval",        (uintptr_t)&eglSwapInterval_hook        },
    {"eglTerminate",           (uintptr_t)&eglTerminate_hook           },
    /* libGLESv2 (vitaGL) */
    {"glActiveTexture",            (uintptr_t)&glActiveTexture           },
    {"glAttachShader",             (uintptr_t)&glAttachShader            },
    {"glBindAttribLocation",       (uintptr_t)&glBindAttribLocation      },
    {"glBindBuffer",               (uintptr_t)&glBindBuffer              },
    {"glBindFramebuffer",          (uintptr_t)&glBindFramebuffer         },
    {"glBindTexture",              (uintptr_t)&glBindTexture             },
    {"glBlendFunc",                (uintptr_t)&glBlendFunc               },
    {"glBlendFuncSeparate",        (uintptr_t)&glBlendFuncSeparate       },
    {"glBufferData",               (uintptr_t)&glBufferData              },
    {"glBufferSubData",            (uintptr_t)&glBufferSubData           },
    {"glClear",                    (uintptr_t)&glClear                   },
    {"glClearColor",               (uintptr_t)&glClearColor              },
    {"glClearDepthf",              (uintptr_t)&glClearDepthf             },
    {"glColorMask",                (uintptr_t)&glColorMask               },
    {"glCompileShader",            (uintptr_t)&glCompileShader           },
    {"glCompressedTexImage2D",     (uintptr_t)&glCompressedTexImage2D    },
    {"glCreateProgram",            (uintptr_t)&glCreateProgram           },
    {"glCreateShader",             (uintptr_t)&glCreateShader            },
    {"glCullFace",                 (uintptr_t)&glCullFace                },
    {"glDeleteBuffers",            (uintptr_t)&glDeleteBuffers           },
    {"glDeleteFramebuffers",       (uintptr_t)&glDeleteFramebuffers      },
    {"glDeleteProgram",            (uintptr_t)&glDeleteProgram           },
    {"glDeleteShader",             (uintptr_t)&glDeleteShader            },
    {"glDeleteTextures",           (uintptr_t)&glDeleteTextures          },
    {"glDepthFunc",                (uintptr_t)&glDepthFunc               },
    {"glDepthMask",                (uintptr_t)&glDepthMask               },
    {"glDisable",                  (uintptr_t)&glDisable                 },
    {"glDisableVertexAttribArray", (uintptr_t)&glDisableVertexAttribArray},
    {"glDrawArrays",               (uintptr_t)&glDrawArrays              },
    {"glDrawElements",             (uintptr_t)&glDrawElements            },
    {"glEnable",                   (uintptr_t)&glEnable                  },
    {"glEnableVertexAttribArray",  (uintptr_t)&glEnableVertexAttribArray },
    {"glFinish",                   (uintptr_t)&glFinish                  },
    {"glFlush",                    (uintptr_t)&glFlush                   },
    {"glFramebufferTexture2D",     (uintptr_t)&glFramebufferTexture2D    },
    {"glFrontFace",                (uintptr_t)&glFrontFace               },
    {"glGenBuffers",               (uintptr_t)&glGenBuffers              },
    {"glGenFramebuffers",          (uintptr_t)&glGenFramebuffers         },
    {"glGenTextures",              (uintptr_t)&glGenTextures             },
    {"glGetAttribLocation",        (uintptr_t)&glGetAttribLocation       },
    {"glGetError",                 (uintptr_t)&glGetError                },
    {"glGetIntegerv",              (uintptr_t)&glGetIntegerv             },
    {"glGetProgramInfoLog",        (uintptr_t)&glGetProgramInfoLog       },
    {"glGetProgramiv",             (uintptr_t)&glGetProgramiv            },
    {"glGetShaderInfoLog",         (uintptr_t)&glGetShaderInfoLog        },
    {"glGetShaderiv",              (uintptr_t)&glGetShaderiv             },
    {"glGetString",                (uintptr_t)&glGetString               },
    {"glGetUniformLocation",       (uintptr_t)&glGetUniformLocation      },
    {"glLineWidth",                (uintptr_t)&glLineWidth               },
    {"glLinkProgram",              (uintptr_t)&glLinkProgram             },
    {"glPixelStorei",              (uintptr_t)&ret0                      },
    {"glPolygonOffset",            (uintptr_t)&glPolygonOffset           },
    {"glReadPixels",               (uintptr_t)&glReadPixels              },
    {"glScissor",                  (uintptr_t)&glScissor                 },
    {"glShaderSource",             (uintptr_t)&glShaderSource            },
    {"glStencilFunc",              (uintptr_t)&glStencilFunc             },
    {"glStencilMask",              (uintptr_t)&glStencilMask             },
    {"glStencilOp",                (uintptr_t)&glStencilOp               },
    {"glTexImage2D",               (uintptr_t)&glTexImage2D              },
    {"glTexParameterf",            (uintptr_t)&glTexParameterf           },
    {"glTexParameteri",            (uintptr_t)&glTexParameteri           },
    {"glTexSubImage2D",            (uintptr_t)&glTexSubImage2D           },
    {"glUniform1f",                (uintptr_t)&glUniform1f               },
    {"glUniform1i",                (uintptr_t)&glUniform1i               },
    {"glUniform2f",                (uintptr_t)&glUniform2f               },
    {"glUniform3f",                (uintptr_t)&glUniform3f               },
    {"glUniform4f",                (uintptr_t)&glUniform4f               },
    {"glUniformMatrix4fv",         (uintptr_t)&glUniformMatrix4fv        },
    {"glUseProgram",               (uintptr_t)&glUseProgram              },
    {"glVertexAttrib4f",           (uintptr_t)&glVertexAttrib4f          },
    {"glVertexAttribPointer",      (uintptr_t)&glVertexAttribPointer     },
    {"glViewport",                 (uintptr_t)&glViewport                },
    /* libOpenSLES */
    {"slCreateEngine",    (uintptr_t)&slCreateEngine          },
    {"SL_IID_ENGINE",     (uintptr_t)&MCPE_SL_IID_ENGINE      },
    {"SL_IID_BUFFERQUEUE",(uintptr_t)&MCPE_SL_IID_BUFFERQUEUE },
    {"SL_IID_PLAY",       (uintptr_t)&MCPE_SL_IID_PLAY        },
    {"SL_IID_VOLUME",     (uintptr_t)&MCPE_SL_IID_VOLUME      },
};

static size_t numhooks = sizeof(default_dynlib)/sizeof(*default_dynlib);

/* ---------------------------------------------------------------------------
 * Game boot thread
 * ---------------------------------------------------------------------------*/
void *pthread_main(void *arg) {
    int  (*fn_JNI_OnLoad)(void *vm, void *reserved) =
        (void *)so_symbol(&mcpe_mod,"JNI_OnLoad");
    void (*fn_nativeRegisterThis)(void *env, void *thiz) =
        (void *)so_symbol(&mcpe_mod,
            "Java_com_mojang_minecraftpe_MainActivity_nativeRegisterThis");

    if (!fn_JNI_OnLoad || !fn_nativeRegisterThis)
        fatal_error("Could not find MCPE JNI entry points.");

    /* Let the game register its internal JNI dispatch table. */
    fn_JNI_OnLoad(fake_vm, NULL);

    /* Start the game's GL + event-loop threads.
     * fake_env delivers getwidth/getheight/getLocale callbacks.
     * 0x43434343 is the fake MainActivity jobject. */
    fn_nativeRegisterThis(fake_env, (void *)0x43434343);

    for (;;) sceKernelDelayThread(1000000);
    return NULL;
}

/* ---------------------------------------------------------------------------
 * main
 * ---------------------------------------------------------------------------*/
int main(int argc, char *argv[]) {
    SceAppUtilInitParam init_param={0}; SceAppUtilBootParam boot_param={0};
    sceAppUtilInit(&init_param,&boot_param);

    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);

    if (check_kubridge()<0)
        fatal_error("kubridge.skprx is not installed.");
    if (!file_exists("ur0:/data/libshacccg.suprx") &&
        !file_exists("ur0:/data/external/libshacccg.suprx"))
        fatal_error("libshacccg.suprx is not installed.");

    snprintf(data_path,sizeof(data_path),"%s",DATA_PATH);

    /* ---- load and link ---- */
    char so_path[512];
    snprintf(so_path,sizeof(so_path),"%s/libminecraftpe.so",data_path);
    sceClibPrintf("[mcpe] Loading %s\n",so_path);

    if (so_file_load(&mcpe_mod,so_path,LOAD_ADDRESS)<0)
        fatal_error("Could not load libminecraftpe.so.\n"
                    "Place it at ux0:data/minecraftpe/libminecraftpe.so");

    so_relocate(&mcpe_mod);
    so_resolve(&mcpe_mod,default_dynlib,sizeof(default_dynlib),0);

    /* ---- vitaGL (must be before so_initialize so GL is live) ---- */
    vglUseTripleBuffering(GL_FALSE);
    vglSetParamBufferSize(4*1024*1024);
    vglInitWithCustomThreshold(0,SCREEN_W,SCREEN_H,
        MEMORY_VITAGL_THRESHOLD_MB*1024*1024,0,0,0,SCE_GXM_MULTISAMPLE_NONE);

    init_opensl_iids();

    patch_game();
    so_flush_caches(&mcpe_mod);
    so_initialize(&mcpe_mod);

    /* ---- fake JavaVM ----
     * Layout (32-bit ABI):
     *   [0x00] = self pointer (vtable ptr = &fake_vm)
     *   [0x10] = DestroyJavaVM
     *   [0x14] = AttachCurrentThread
     *   [0x18] = GetEnv                                */
    memset(fake_vm,'A',sizeof(fake_vm));
    *(uintptr_t*)(fake_vm+0x00)=(uintptr_t)fake_vm;
    *(uintptr_t*)(fake_vm+0x10)=(uintptr_t)ret0;
    *(uintptr_t*)(fake_vm+0x14)=(uintptr_t)ret0;
    *(uintptr_t*)(fake_vm+0x18)=(uintptr_t)GetEnv;

    /* ---- fake JNIEnv ----
     * Offsets per JNI 1.6 spec, 32-bit ABI (4 bytes per slot).         */
    memset(fake_env,'A',sizeof(fake_env));
    *(uintptr_t*)(fake_env+0x00) =(uintptr_t)fake_env;      /* vtable = self */
    *(uintptr_t*)(fake_env+0x18) =(uintptr_t)FindClass;
    *(uintptr_t*)(fake_env+0x4C) =(uintptr_t)ret0;          /* PushLocalFrame */
    *(uintptr_t*)(fake_env+0x50) =(uintptr_t)ret0;          /* PopLocalFrame  */
    *(uintptr_t*)(fake_env+0x54) =(uintptr_t)NewGlobalRef;
    *(uintptr_t*)(fake_env+0x58) =(uintptr_t)DeleteGlobalRef;
    *(uintptr_t*)(fake_env+0x5C) =(uintptr_t)ret0;          /* DeleteLocalRef */
    *(uintptr_t*)(fake_env+0x74) =(uintptr_t)NewObjectV;
    *(uintptr_t*)(fake_env+0x7C) =(uintptr_t)GetObjectClass;
    *(uintptr_t*)(fake_env+0x84) =(uintptr_t)GetMethodID;
    *(uintptr_t*)(fake_env+0x8C) =(uintptr_t)CallObjectMethodV;
    *(uintptr_t*)(fake_env+0x98) =(uintptr_t)CallBooleanMethodV;
    *(uintptr_t*)(fake_env+0xC8) =(uintptr_t)CallIntMethodV;
    *(uintptr_t*)(fake_env+0xD4) =(uintptr_t)CallLongMethodV;
    *(uintptr_t*)(fake_env+0xF8) =(uintptr_t)CallVoidMethodV;
    *(uintptr_t*)(fake_env+0x178)=(uintptr_t)GetFieldID;
    *(uintptr_t*)(fake_env+0x17C)=(uintptr_t)GetObjectField;   /* 0x17C = GetObjectField  */
    *(uintptr_t*)(fake_env+0x180)=(uintptr_t)GetBooleanField;  /* 0x180 = GetBooleanField */
    *(uintptr_t*)(fake_env+0x190)=(uintptr_t)GetIntField;
    *(uintptr_t*)(fake_env+0x198)=(uintptr_t)GetFloatField;
    *(uintptr_t*)(fake_env+0x1C4)=(uintptr_t)GetStaticMethodID;
    *(uintptr_t*)(fake_env+0x1CC)=(uintptr_t)CallStaticObjectMethodV;
    *(uintptr_t*)(fake_env+0x1D8)=(uintptr_t)CallStaticBooleanMethodV;
    *(uintptr_t*)(fake_env+0x208)=(uintptr_t)CallStaticIntMethodV;
    *(uintptr_t*)(fake_env+0x21C)=(uintptr_t)CallStaticLongMethodV;
    *(uintptr_t*)(fake_env+0x220)=(uintptr_t)CallStaticFloatMethodV;
    *(uintptr_t*)(fake_env+0x238)=(uintptr_t)CallStaticVoidMethodV;
    *(uintptr_t*)(fake_env+0x240)=(uintptr_t)GetStaticFieldID;
    *(uintptr_t*)(fake_env+0x244)=(uintptr_t)GetStaticObjectField;
    *(uintptr_t*)(fake_env+0x29C)=(uintptr_t)NewStringUTF;
    *(uintptr_t*)(fake_env+0x2A0)=(uintptr_t)GetStringUTFLength;
    *(uintptr_t*)(fake_env+0x2A4)=(uintptr_t)GetStringUTFChars;
    *(uintptr_t*)(fake_env+0x2A8)=(uintptr_t)ret0;             /* ReleaseStringUTFChars */
    *(uintptr_t*)(fake_env+0x2AC)=(uintptr_t)GetArrayLength;
    *(uintptr_t*)(fake_env+0x2B4)=(uintptr_t)GetObjectArrayElement;
    *(uintptr_t*)(fake_env+0x35C)=(uintptr_t)ret0;             /* RegisterNatives */
    *(uintptr_t*)(fake_env+0x36C)=(uintptr_t)GetJavaVM;
    *(uintptr_t*)(fake_env+0x374)=(uintptr_t)GetStringUTFRegion;

    /* ---- input polling thread ---- */
    g_input_mutex  =sceKernelCreateMutex("mcpe_input",0,0,NULL);
    g_input_running=1;
    SceUID itid=sceKernelCreateThread("mcpe_input_poll",input_thread,
                                       0x10000100,0x4000,0,0,NULL);
    sceKernelStartThread(itid,0,NULL);

    /* ---- game thread ---- */
    pthread_t thr; pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr,512*1024);
    pthread_create(&thr,&attr,pthread_main,NULL);
    pthread_join(thr,NULL);

    return 0;
}
