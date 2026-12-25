/* Host side of the musl island (devkitA64, libounce/newlib). Internal interfaces between the host's files. */
#ifndef LX_HOST_H
#define LX_HOST_H

#include <stddef.h>
#include <stdint.h>

#include "lx_abi.h"

/* Linux struct timespec (aarch64). */
struct lx_timespec {
    int64_t sec, nsec;
};

/* lx_host.c */
void lx_logf(const char *format, ...) __attribute__((format(printf, 1, 2)));
void lx_log_raw(const char *text, size_t len);
void lx_log_tee(const void *text, size_t len); /* the SD card copy only (LX_LOG_FILE) */

/* lx_syscall.c */
extern int lx_trace;
long lx_syscall(long n, long a, long b, long c, long d, long e, long f);
uint64_t lx_monotonic_ns(void);

/* lx_mem.c */
void lx_mem_set_main_stack(uintptr_t lo, uintptr_t hi);
long lx_mmap(uintptr_t addr, size_t len, int prot, int flags, int fd, long off);
long lx_munmap(uintptr_t addr, size_t len);
long lx_mremap(uintptr_t addr, size_t old_len, size_t new_len, int flags);
long lx_madvise(uintptr_t addr, size_t len, int advice);
size_t lx_mem_mapped(void);
void lx_mem_release_all(void);

/* lx_fd.c */
void lx_fd_init(const char *root);
void lx_fd_use_romfs(int mounted);
const char *lx_fd_root(void);
void lx_fd_setup_console(void);
long lx_errno(int newlib_errno);
long lx_openat(int dirfd, const char *path, int flags, int mode);
long lx_close(int fd);
long lx_read(int fd, void *buf, size_t len);
long lx_write(int fd, const void *buf, size_t len);
long lx_pread(int fd, void *buf, size_t len, long off, int is_write);
long lx_lseek(int fd, long off, int whence);
long lx_fstat(int fd, void *out);
long lx_fstatat(int dirfd, const char *path, void *out, int flags);
long lx_faccessat(int dirfd, const char *path, int mode);
long lx_getdents64(int fd, void *buf, size_t cap);
long lx_mkdirat(int dirfd, const char *path, int mode);
long lx_unlinkat(int dirfd, const char *path, int flags);
long lx_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath);
long lx_ftruncate(int fd, long len);
long lx_fallocate(int fd, int mode, long off, long len);
long lx_fsync(int fd);
long lx_dup(int fd, int newfd, int flags, int min);
long lx_fcntl(int fd, int cmd, long arg);
long lx_pipe2(int *fds, int flags);
int lx_fd_poll_state(int fd, int events);
long lx_getcwd(char *buf, size_t size);
long lx_chdir(const char *path);
long lx_statfs(void *out);
void *lx_fd_map_shared(int fd, uint64_t len, uint64_t off, long *err);
int lx_fd_unmap_shared(uintptr_t addr);
long lx_fd_remap_shared(uintptr_t addr, uint64_t new_len);
long lx_fd_msync(uintptr_t addr);
long lx_fd_read_at(int fd, void *buf, uint64_t len, uint64_t off);

/* lx_net.c */
long lx_socket(int domain, int type, int protocol);
long lx_connect(int fd, const void *addr, uint32_t len);
long lx_bind(int fd, const void *addr, uint32_t len);
long lx_listen(int fd, int backlog);
long lx_accept4(int fd, void *addr, uint32_t *len, int flags);
long lx_recvfrom(int fd, void *buf, size_t len, int flags, void *addr, uint32_t *addrlen);
long lx_sendto(int fd, const void *buf, size_t len, int flags, const void *addr, uint32_t addrlen);
long lx_sendmsg(int fd, const void *msg, int flags);
long lx_recvmsg(int fd, void *msg, int flags);
long lx_shutdown(int fd, int how);
long lx_getsockname(int fd, void *addr, uint32_t *len, int peer);
long lx_setsockopt(int fd, int level, int name, const void *val, uint32_t len);
long lx_getsockopt(int fd, int level, int name, void *val, uint32_t *len);
long lx_sock_ioctl(int fd, unsigned long req, void *arg);
long lx_epoll_create(int flags);
long lx_epoll_ctl(int epfd, int op, int fd, const void *ev);
long lx_epoll_wait(int epfd, void *events, int max, int timeout_ms);
int lx_resolve_ipv4(const char *name, uint32_t *out, int max);
void lx_input_poll(struct lx_input *out, uint32_t flags); /* lx_input.c */
void lx_input_shutdown(void);
int lx_audio_open(uint32_t period, uint32_t buffers);      /* lx_audio.c */
int lx_audio_submit(const void *pcm, uint32_t bytes);
int lx_audio_queued(void);
void lx_audio_close(void);

/* lx_display.c */
void lx_display_init(void);
int lx_display_set(uint32_t handheld_height, uint32_t docked_height, uint32_t fps);
void lx_display_get(struct lx_display *out);

/* lx_cpu.c */
void lx_cpu_boost_set(uint32_t mode);
void lx_cpu_tick(void);
void lx_cpu_shutdown(void);

/* lx_tablet.c */
void lx_tablet_watch(const uint32_t *ids, int count);
int lx_tablet_interfaces(struct lx_tablet_iface *out, int max);
int lx_tablet_request(uint32_t generation, int index, int op, uint8_t *data, int size, int max);
int lx_tablet_read(uint32_t generation, int index, uint32_t *position, uint8_t *out, int max, int timeout_ms);
int lx_tablet_list_known(void);
int lx_tablet_knows(uint16_t vid, uint16_t pid);

/* lx_rawkeys.c */
void lx_rawkeys_watch(int on);
int lx_rawkeys_read(uint32_t *position, uint8_t keys[32]);

/* lx_usb.c */
void lx_usb_shutdown(void);

/* lx_keyboard.c */
int lx_keyboard_show(const struct lx_keyboard *req, char *out, uint32_t out_size);

/* lx_vulkan.c (hosts built with VULKAN=1) */
void *lx_vk_get_instance_proc_addr(void *instance, const char *name);
void lx_vulkan_destroy_leftovers(void);

/* lx_thread.c */
int lx_gettid(void);
long lx_clone(int (*fn)(void *), void *stack, long flags, void *arg, int *ptid, void *tls, int *ctid);
long lx_futex(int32_t *uaddr, int op, int32_t val, const struct lx_timespec *timeout, int32_t *uaddr2, int32_t val3);
void lx_thread_exit(int code, uintptr_t unmap_base, size_t unmap_size) __attribute__((noreturn));
long lx_exit_group(int code);
int lx_threads_shutdown(void);
int lx_exiting(void);
void lx_exit_check(void);
void lx_sleep_ns(int64_t ns);
uint32_t lx_process_core_mask(void);

#endif
