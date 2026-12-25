/*
 * The host program: a libounce .nro that runs one musl island (lx_island_main) and answers its Linux syscalls.
 *
 * Start-up: sockets and nxlink (stdout/stderr go to `nxlink -s` on the PC when the app was sent that way), a report of
 * the memory the process has, then the island on its own 8 MiB main stack. Its exit status is logged and becomes
 * main's return value, after which the loader goes back to hbmenu.
 */
#include <switch.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lx_host.h"

#define LX_MAIN_STACK (8u << 20)

/* Where "/" of the island's file system is on the SD card (set per app by the Makefile's LX_ROOT). */
#ifndef LX_ROOT
#define LX_ROOT "sdmc:/switch/lx-root"
#endif

/* Linker symbols from libounce's switch.ld. */
extern char __code_start[], __rodata_start[], __data_start[], __bss_end__[];
extern char __tdata_lma[], __tdata_lma_end[], __tls_start[], __tls_end[];
extern const uint64_t __tls_align[];
extern char __eh_frame_hdr_start[], __eh_frame_hdr_end[];

/* LX_LOG_FILE=<island path> in lx-env: a copy of the whole log (host lines and the island's stdout/stderr) on the SD
   card, for runs without nxlink (undocked: the dock has the ethernet port). Flushed per write, so it survives a crash. */
static FILE *g_log_file;
static Mutex g_log_lock;

void lx_log_tee(const void *text, size_t len) {
    if (!g_log_file) return;
    mutexLock(&g_log_lock);
    fwrite(text, 1, len, g_log_file);
    fflush(g_log_file);
    mutexUnlock(&g_log_lock);
}

void lx_log_raw(const char *text, size_t len) {
    fwrite(text, 1, len, stderr);
    lx_log_tee(text, len);
}


void lx_logf(const char *format, ...) {
    char line[512];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(line, sizeof line - 1, format, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n > sizeof line - 2) n = sizeof line - 2;
    line[n++] = '\n';
    lx_log_raw(line, (size_t)n);
}

static void island_log(const char *text, size_t len) {
    lx_log_raw(text, len);
    lx_log_raw("\n", 1);
}

/* Phase 0 question: how much memory does a homebrew app get under kaiHEN? */
static void report_memory(void) {
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    lx_logf("lx: process memory: total %lu MiB, used %lu MiB", (unsigned long)(total >> 20),
            (unsigned long)(used >> 20));

    /* Largest single malloc, by binary search in MiB (the GC wants one big reservation). */
    size_t lo = 0, hi = 16384;
    while (lo < hi) {
        size_t mid = (lo + hi + 1) / 2;
        void *p = malloc(mid << 20);
        if (p) {
            free(p);
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    lx_logf("lx: largest malloc: %zu MiB", lo);
}

/* The island's environment: lines of /lx-env (KEY=VALUE, # comments) from the island root on the SD card, then from
   the .nro's romfs (a build's defaults), then the host's defaults. getenv returns the first match, so the SD card
   overrides the build, which overrides the defaults. */
#define MAX_ENV 96
static char *g_env[MAX_ENV + 1];
static int g_nenv;

static void env_add(char *line) {
    if (g_nenv < MAX_ENV && line && *line && *line != '#' && strchr(line, '=')) g_env[g_nenv++] = line;
}

static void env_load(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char buf[512];
    int n = 0;
    while (fgets(buf, sizeof buf, f)) {
        size_t len = strcspn(buf, "\r\n");
        buf[len] = 0;
        char *p = buf;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;
        env_add(strdup(p));
        n++;
    }
    fclose(f);
    lx_logf("lx: %d environment line(s) from %s", n, path);
}

static char **build_env(int romfs) {
    char path[512];
    snprintf(path, sizeof path, "%s/lx-env", lx_fd_root());
    env_load(path);
    if (romfs) env_load("romfs:/lx-env");
    env_add("HOME=/home");
    env_add("PWD=/");
    env_add("LANG=C.UTF-8");
    env_add("XDG_DATA_HOME=/");
    g_env[g_nenv] = NULL;
    return g_env;
}

static void log_file_open(void) {
    const char *key = "LX_LOG_FILE=";
    for (int i = 0; i < g_nenv; i++) {
        if (strncmp(g_env[i], key, strlen(key)) != 0) continue;
        const char *path = g_env[i] + strlen(key);
        if (!*path) return;
        char host_path[512];
        snprintf(host_path, sizeof host_path, "%s%s%s", lx_fd_root(), path[0] == '/' ? "" : "/", path);
        mutexInit(&g_log_lock);
        g_log_file = fopen(host_path, "w");
        lx_logf("lx: log copy in %s%s", host_path, g_log_file ? "" : " FAILED");
        return;
    }
}

int main(int argc, char **argv) {
    static uint8_t random16[16];
    struct lx_host host;
    int code;

    socketInitializeDefault();
    int sock = nxlinkStdio();
    setvbuf(stderr, NULL, _IONBF, 0);
    lx_logf("lx: host up (nxlink %s), core mask 0x%x", sock >= 0 ? "connected" : "not used", lx_process_core_mask());
    report_memory();

    memset(&host, 0, sizeof host);
    host.version = LX_ABI_VERSION;
    host.size = sizeof host;
    host.syscall = lx_syscall;
    host.clone = lx_clone;
    host.log = island_log;
    host.resolve_ipv4 = lx_resolve_ipv4;
    host.input_poll = lx_input_poll;
    host.tablet_watch = lx_tablet_watch;
    host.tablet_interfaces = lx_tablet_interfaces;
    host.tablet_request = lx_tablet_request;
    host.tablet_read = lx_tablet_read;
    host.rawkeys_watch = lx_rawkeys_watch;
    host.rawkeys_read = lx_rawkeys_read;
    host.audio_open = lx_audio_open;
    host.audio_submit = lx_audio_submit;
    host.audio_queued = lx_audio_queued;
    host.audio_close = lx_audio_close;
#ifdef LX_VULKAN
    /* The window is 1280x720 by default, and a swapchain of another size presents as VK_SUBOPTIMAL_KHR. Size it before
       anything is made: per console mode (lx_display.c), 1920x1080 handheld and the TV's size docked, until the
       program sets its own sizes (display_set). */
    host.vk_get_instance_proc_addr = lx_vk_get_instance_proc_addr;
    host.vi_window = nwindowGetDefault();
    lx_display_init();
    host.display_set = lx_display_set;
    host.display_get = lx_display_get;
    host.cpu_boost_set = lx_cpu_boost_set;
    host.keyboard_show = lx_keyboard_show;
#endif
    host.text_start = (uintptr_t)__code_start;
    host.text_end = (uintptr_t)__rodata_start;
    host.data_start = (uintptr_t)__data_start;
    host.data_end = (uintptr_t)__bss_end__;
    host.tls_image = (uintptr_t)__tdata_lma;
    host.tls_filesz = (uintptr_t)(__tdata_lma_end - __tdata_lma);
    host.tls_memsz = (uintptr_t)(__tls_end - __tls_start);
    host.tls_align = __tls_align[0];
    host.eh_frame_hdr = (uintptr_t)__eh_frame_hdr_start;
    host.eh_frame_hdr_size = (uintptr_t)(__eh_frame_hdr_end - __eh_frame_hdr_start);
    host.argc = argc > 0 ? argc : 1;
    host.argv = argc > 0 ? argv : (char *const[]){ "lx-app", NULL };
    randomGet(random16, sizeof random16);
    host.random16 = random16;

    lx_logf("lx: TLS image 0x%lx (%lu bytes, %lu in memory, align %lu), eh_frame_hdr %lu bytes",
            (unsigned long)host.tls_image, (unsigned long)host.tls_filesz, (unsigned long)host.tls_memsz,
            (unsigned long)host.tls_align, (unsigned long)host.eh_frame_hdr_size);
    if (host.tls_align && host.tls_image % host.tls_align)
        lx_logf("lx: WARNING: TLS image not aligned to its alignment: musl's TLS offsets would be wrong");

    lx_fd_setup_console();
    lx_fd_init(LX_ROOT);
    int romfs = R_SUCCEEDED(romfsInit());
    lx_fd_use_romfs(romfs);
    lx_logf("lx: island root is %s%s", lx_fd_root(), romfs ? " (+ the .nro's romfs)" : "");
    host.envp = build_env(romfs);
    log_file_open();
    for (int i = 0; host.envp[i]; i++)
        if (!strcmp(host.envp[i], "LX_TRACE=1")) lx_trace = 1;
    if (lx_trace) lx_logf("lx: syscall trace on (LX_TRACE=1)");

    void *stack = aligned_alloc(4096, LX_MAIN_STACK);
    if (!stack) {
        lx_logf("lx: no memory for the main stack");
        return 1;
    }
    lx_mem_set_main_stack((uintptr_t)stack, (uintptr_t)stack + LX_MAIN_STACK);

    uint64_t t0 = lx_monotonic_ns();
    code = lx_island_main(&host, stack, LX_MAIN_STACK);
    lx_logf("lx: program exited with status %d after %lu ms", code, (unsigned long)((lx_monotonic_ns() - t0) / 1000000));

    /* End every island thread, then give all island memory back: hbmenu (or the next program) runs in this same
       process. A paused thread never runs again, so freeing what it used is safe. */
    lx_threads_shutdown();
    lx_audio_close();
    lx_input_shutdown();
    lx_usb_shutdown();
    lx_cpu_shutdown();
#ifdef LX_VULKAN
    lx_vulkan_destroy_leftovers(); /* hbmenu needs the GPU next */
#endif
    size_t mapped = lx_mem_mapped();
    lx_mem_release_all();
    free(stack);
    lx_logf("lx: released %zu KiB of island memory", mapped >> 10);

    if (romfs) romfsExit();
    lx_logf("lx: back to hbmenu");
    socketExit();
    return code;
}
