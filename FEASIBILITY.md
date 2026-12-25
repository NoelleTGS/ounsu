# osu! (lazer) → kaiHEN: progress log

A dated log of findings for the kaiHEN port. Append new entries; don't rewrite old ones. The HBLauncher/hbxl log
(2026-11-04 to 2026-11-11, every finding that made the earlier version playable) is in
the separate osu-HBLauncher repository (`FEASIBILITY.md` there).

## 2026-11-13: approach chosen

**How NativeAOT's linux-musl-arm64 output runs on libounce/newlib: as a "musl island".**

- The prebuilt NativeAOT libraries use the musl ABI. `libRuntime.WorkstationGC.a` imports ~130 libc symbols and
  `libSystem.Native.a` ~200, many with Linux struct layouts. Linking them against newlib would break silently (errno
  numbers, clock ids, pthread type sizes and struct layouts all differ).
- All native dependencies are already built for musl (`~/osu-HBLauncher/src/native/*/build-hbx`). SDL3 has no
  libounce backend, and Claude must not write SDL code.
- OunceVK uses `VK_NN_vi_surface` + `nwindowGetDefault()`, the same surface path as hbxl.

So: the ILC object, NativeAOT libs, native deps, C shims and musl libc are linked (musl toolchain, `ld -r`) into one
object whose only exports and imports are a syscall entry, `vkGetInstanceProcAddr` and a few host calls. A libounce
`.nro` implements the Linux syscalls on libnx. This is a port of the hbxl runtime, simplified: SD card instead of the
file server, libnx sockets/threads, futex via address arbitration.

Rejected: rebuilding everything for devkitA64/newlib. That would mean building the NativeAOT runtime and System.Native
from source, an SDL3 platform port, and re-patching every dependency.

Open (Phase 0): does the island's `tpidr_el0` stay free of libnx's TLS? Can the libnx exception handler resume with a
modified context? How big is the heap under hbloader? What are the JIT API's mapping addresses? What happens to threads
left running at exit?

## 2026-11-13: Phase 0 facts from the installed devkit (20261114)

- **The thread pointer is free for the island (checked).** libounce's build rules compile with `-mtp=soft`, so devkit
  code reaches `__thread` variables through `__aarch64_read_tp`, which is `mrs tpidrro_el0; ldr x0, [x0, #0x1f8]`.
  A byte scan for `mrs`/`msr tpidr_el0` finds **0** in libounce.a, libnx.a, libouncevk.a, libouncevk-gl.a, libvulkan.a,
  libEGL/GLES/glapi, libkaihen*.a and kaihen-jit.o. The kernel keeps `tpidr_el0` per thread (libnx's `ThreadContext` has
  a `tpidr` field), so the island can manage `tpidr_el0` as hbxl did. Still to confirm on hardware: two island threads
  keep their own TLS (Phase 1).
- **Exceptions can resume with a modified context (from the disassembly; not yet tried).** The kernel calls
  `__libnx_exception_entry(reason, ctx)`, where ctx holds x0-x8, lr, sp, pc, pstate, afsr0/1, esr and far (x9-x29 are
  still live in registers). libnx copies that into the global `__nx_exceptiondump` and rewrites ctx so that
  `svcReturnFromException(0)` resumes the thread on `__nx_exception_stack` in `__libnx_exception_returnentry`. That
  calls `__libnx_exception_handler(dump)` and then **`svcBreak`**, so stock libnx never resumes the faulting code. It
  also has only one dump and one stack for all threads. But `__libnx_exception_entry` is a **weak** symbol: our own
  entry can rewrite ctx (pc/sp/lr/x0-x8) to enter NativeAOT's fault-to-exception path, then resume. That makes Phase 5
  feasible. While a debugger is attached (svcGetInfo 8), the entry aborts unless `__nx_exception_ignoredebug` is set.
- `vulkan-clear` builds unchanged with the installed devkit (9.5 MB .nro).

## 2026-11-13: lessons from Dusklight's kaiHEN port (`~/switch2hax/dusklight`, `hen/`, CC0)

Dusklight (Twilight Princess decomp) runs on kaiHEN at 60 fps: a C++ app on newlib + libounce, Dawn on OunceVK, SDL3.
Things that matter for osu!:

- **CPU exceptions may not reach the app.** `hen/platform/hen_crash.c`: "Not reached on the HEN release of
  2026-11-09: its loader doesn't pass CPU exceptions on to the app" (tested with and without
  `__nx_exception_ignoredebug`). That puts Phase 5 at risk: re-test with release 20261114c before building on it.
  If exceptions don't arrive, faults stay fatal, as on hbxl.
- **A Switch 2 SDL3 exists and doesn't need any SDL code from us:** devkitPro's SDL `switch-sdl-3.4` rebased on
  `release-3.4.10` plus `hen/patches/sdl3-switch2.patch` (joystick slots, button labels, 1080p handheld, Vulkan
  windows without EGL, pref path). Our `src/native/SDL` is 3.4.10 too. Option for Phase 3: build that SDL3 on the
  **host** side (newlib) and let the island import `SDL_*`, instead of the hbxl SDL's offscreen driver plus the
  `SDL_PushEvent` input shim. The SDL API has no libc types to translate. To be decided once Vulkan works.
- **Threads run on one core** unless each thread widens its own core mask (`hen_thread.c`): Horizon keeps a new
  thread on the process's default core. Our clone emulation must do the same, or the update, draw and audio threads
  share one core. Default pthread stacks are 128 KiB.
- **Exit hygiene** (the loader runs hbmenu in the same process): a Vulkan instance left open means the next app gets
  no GPU (`hen_vulkan.c` destroys leftovers). Threads left waiting on condition variables steal wake-ups from the next
  program (`hen_cond.c`: wake-all plus signalling the waiters at exit; the same as Kaizhar's fix).
- newlib's malloc lock collapses under contention (`hen_malloc_lock.c`); the island uses musl's malloc, so this only
  matters on the host side, and our futex must not hand off through the kernel on every unlock either.
- OunceVK writes its shader cache synchronously, 30-50 ms per write on the SD card (`hen_file_defer.c` queues them on
  a thread). Veldrid's pipelines will hit the same.
- Logs: nxlink stdout, line-buffered, plus `--hen-log-file` on the SD card (`hen_app.c`), with options read from an
  args file when started from hbmenu.
- Licences: Dusklight's port code is CC0, so we may copy from it. Kaizhar is GPLv2+, so read it but don't copy.

## 2026-11-13: CPU exceptions don't reach the app (Test 0b, release 20261114c)

`exctest.nro` (libnx handler + `__nx_exception_ignoredebug = 1`, then a null store) printed its start line over
nxlink and died with no handler output. This matches Dusklight's finding for the 2026-11-09 release.
`ounce-hbloader/switch2/entry.S` does forward `__libnx_exception_entry` to the running NRO. The likely reason it never
runs: hbloader lives inside a game process, and the kernel delivers a user exception to the process's own entry point,
which is the game's startup code. The game's SDK then ends the process. Not verified further.

Consequence: **faults stay fatal, as on hbxl.** NativeAOT can't turn a null dereference into a
NullReferenceException, so Phase 5 is parked. It would need kaiHEN to route exceptions to the loader (a request for
kaiHEN's authors), or a game-specific hook, which isn't worth it. Keep patching null dereferences in osu! one by one;
crash reports must come from logs (nxlink / SD log file), not from a handler.
- Test 0 (vulkan-clear over nxlink) passed. A crash ends the whole game process: relaunch the game with R held; kaiHEN
  stays loaded, so no `hen.cjs` rerun. Every crash costs one game relaunch.

## 2026-11-13: Phase 1 passed: a musl program runs on the lx host (Test 1)

`probes/hello-island` (island: hello.c + lx/island + musl 1.2.6; host: lx/host on libounce) on hardware, first try:
**2022 of 2022 checks**. Four threads kept their own `__thread` values (.tdata and .tbss), which confirms the island
owns `tpidr_el0` next to libnx's `tpidrro_el0`. Also working: stdio over nxlink, malloc (2000 small blocks + 64 MiB),
a 100 ms nanosleep measured as 100 ms, the wall clock, getrandom, sysconf (6 CPUs, core mask 0x3f), a detached thread
unmapping its own stack, pthread_cond_timedwait timing out, and the exit back to the host and hbmenu (228 ms).

- **Memory:** svcGetInfo reports **9152 MiB total** for the process (9149 used, i.e. the heap is set to nearly all of
  it). A 16 GiB malloc (the search's upper limit) succeeded, so heap memory is apparently committed only when it is
  touched. That would make the GC's 1 GiB reservation cheap. Measure real use before relying on it (Phase 2).
- The wall clock is UTC (no time zone yet).
- The final image has no PT_TLS segment (libounce's switch.ld names its PHDRS), but `.tdata`/`.tbss` are 16-aligned
  and musl's TLS offsets match the linker's (16). The island's `.lx_init_array` was empty here; check where it lands
  once C++ constructors are in the island.

## 2026-11-13: Phase 2 passed: .NET NativeAOT runs on kaiHEN (Test 2)

`probes/aot-hello` (ILC object + the stock linux-musl-arm64 NativeAOT libraries, linked into an island by
`tools/aot-island.py`) passed every stage on hardware, the first time: dispatch, GC.Collect, **195 MiB of escaping
allocations in 57 ms with 11 gen0 collections**, 4 threads with [ThreadStatic] and GC while running, throw/catch,
ThreadPool/Task, **a delegate marshalled to native code** (musl's qsort calling a managed comparer through the
prebuilt thunk block), and **System.Console** (which aborted on hbxl for lack of pipe2).

What it took (details in the files):
- `lx/dotnet/lx_thunks.S` + `lx_dotnet.c`: 2040 prebuilt delegate thunks that reach their data with adrp/add, and
  --wraps of RhAllocateThunksMapping / RhpGetThunkDataBlockAddress / RhpGetThunkStubsBlockAddress (from the
  disassembly: managed code converts thunk<->data addresses only through these). pthread_kill suppressed, mlock ok.
- `lx/host/lx_fd.c`: an fd table (console, /dev/null|zero|urandom, SD files and directories with the island's "/" at
  `sdmc:/switch/<app>`, in-process pipes, /proc and /sys = ENOENT), Linux flags and errno.
- `lx/island/island-r.ld`: `__managedcode`/`__modules`/`__unbox` with their `__start_`/`__stop_` symbols (ld only makes
  those in a final link), and **all read-only data moved to `.data.rel.ro`**: musl and every HBLauncher-built library are
  position-dependent, so their constant tables need load-time fixups, which libounce's `-z text` forbids in read-only
  memory.
- `tools/make-island.sh`: drops undefined symbols that no relocation uses (`dst`, `val`: macro debris in the runtime's
  WriteBarriers.S.o), allows musl's `__restore` (sigreturn; never runs). `__dso_handle` is defined by the island.
- The security-cookie fix from HBLauncher is still needed (read-only data can't be made writable).
- Note: .NET 10 stack-allocates small non-escaping arrays; the old stage 3 never touched the GC.

**Clean exit:** after the program returns, the host sets an "exiting" flag, wakes every island thread blocked in the
host (futex waits record their address, sleeps wait on a per-thread word, pipe reads wake every 100 ms), and each one
ends inside the host without returning to island code. A thread still running island code after 2 s would be paused
(`svcSetThreadActivity`). Then all island memory is freed (aot-hello: 300 MiB, mostly the GC's reserved range). Result:
"5 thread(s) ended, 0 paused".

## 2026-11-13: Phase 3 step 1 passed: Vulkan from the island (Test 3)

`probes/vk-island` (vulkan-clear moved into a musl island; every function from vkGetInstanceProcAddr, forwarded to
OunceVK by the host's tracking wrapper `lx/host/lx_vulkan.c`; VK_NN_vi_surface on `lx_vi_window()`): GPU "Switch 2 GPU
(NVK model 0x808)", Vulkan 1.4.0; default window surface **1280x720**, R8G8B8A8_UNORM (37), 3 images, FIFO;
**304 frames in 5.01 s = 60.7 fps**, slowest 22.4 ms; everything destroyed (`0 open`), clean exit, hbmenu fine.
Unlike nn's driver on HBLauncher, nothing special was needed (a UNORM swapchain presents). OunceVK keeps its shader
cache at `sdmc:/config/ouncevk/shader-cache/`. The window size per console mode (Dusklight: 1080p handheld, 4K docked)
is for later.

## 2026-11-13: SDL decision: the HBLauncher-built SDL3 stays inside the island

Option (b), Dusklight's Switch 2 SDL3 in the host, fails on threads: SDL's audio thread and event/hint callbacks would
call managed code from host threads, which have no musl thread pointer and no .NET thread registration. In the island
every SDL thread is an island thread. So: the hbxl SDL3 (offscreen video + hbx drivers, `src/native/SDL` with
`patches/SDL.diff`, unmodified) is linked into the island. Its only non-libc imports are `hbx_input_poll`, `hbxl_ctx`,
`hbxl_sdk_memalign` and `hbxl_sdk_free`, which the island provides. Input (pad, touch, keyboard, mouse, six-axis) and
audio output come from the host through plain C entries in `struct lx_host`, backed by libnx hid and audout. This also
covers the Joy-Con 2 mouse idea.

## 2026-11-13: Phase 3 step 2 passed: Veldrid on OunceVK (Test 4)

`probes/gfx-probe` (ppy.Veldrid, as osu-framework uses it; island built with `aot-island.py --vulkan`, host with
VULKAN=1): every stage. Swapchain 1920x1080 R8G8B8A8_UNORM, clears 16.45 ms/frame, triangle 16.66 ms/frame (60 fps,
FIFO), texture upload/readback, offscreen and textured draws, 192 MiB of ballast textures, and all osu-framework-like
draws (depth LessEqual, UBO set 0 + texture set 1, scissor, alpha blend) with the right pixels. Clip Y inverted, depth
0..1, UBO alignment 64.

- **Swapchain recreation fails on the console's window**, both ways: new swapchain with oldSwapchain then destroying
  the old one (acquire fails), and old destroyed first (VK_ERROR_SURFACE_LOST_KHR). libounce's native_window.h:
  "One producer presents to the layer at a time ... the previous one unregisters the layer's image ... and waits for
  its releases". Veldrid recreated because its 1920x1080 swapchain on the default 1280x720 window presented
  VK_SUBOPTIMAL_KHR. **Fix: the host sizes the window to 1920x1080 before anything is made** (`nwindowSetDimensions`).
  If osu! ever recreates its swapchain, keep the one swapchain (as HBLauncher did).
- None of HBLauncher's nn-driver workarounds were needed (UNORM swapchain presents correctly, no gamma issue).
- `lx/dotnet/lx_vk.c` keeps the lazy trampolines (785 commands) and the Wayland->vi translation, and logs failed
  acquires/presents. The island's fake libdl is general now (Vulkan; OpenSSL and FFmpeg tables via weak symbols).
- Teardown printed `MESA: warning: GPU retirement after the last instance: status 0x104`; everything was destroyed.
  Watch whether hbmenu ever lacks its GPU after a run.
- For later (libounce native_window.h): `nwindowSetModeDimensions` (per-mode size, e.g. 4K docked) and
  `nwindowSetFrameRates` (120 Hz on the handheld screen, VRR): osu! at 120 fps handheld.

## 2026-11-13: Phase 3 step 3 passed: networking (Test 5)

`probes/net-probe` on hardware: **13 of 13** after one fix. DNS through the console's resolver (osu.ppy.sh -> 2
addresses, 74 ms), blocking and async TCP (epoll, 53 MiB/s), HTTP, HTTPS with a chain build against the probe CA,
10 concurrent HTTPS requests, 20 MiB HTTP to the SD card (10.4 MiB/s, the card is the limit) and 4 MiB HTTPS
(50 MiB/s), WebSocket echo, cancellation, connection refused, 40 sockets at once, and one HTTPS GET to osu.ppy.sh
verified against the CA bundle.

- `lx/host/lx_net.c`: libnx BSD sockets translated to Linux (sockaddr without sin_len, SOL_SOCKET 1, SO_/MSG_
  values, errno); every host socket non-blocking with blocking calls and SO_RCVTIMEO/SNDTIMEO emulated by 10 ms polls;
  epoll emulated with armed bits (any receive/send re-arms); DNS via newlib's getaddrinfo (sfdnsres). Island side:
  `lx/island/lx_net.c` (getaddrinfo/freeaddrinfo wraps, from hbxl_net.c). ABI version 3 (`resolve_ipv4`).
- **The one bug:** closing an fd must drop it from epoll sets (Linux does). .NET reuses fd numbers at once, so the next
  socket's EPOLL_CTL_ADD hit the stale entry: EEXIST, which surfaced as "Unknown socket error" on connect. Entries
  now remember the open file's generation number (not its address: malloc reuses those too).
- romfs: the host mounts the .nro's romfs; read-only lookups that miss on the SD card fall back to it (the probe carries
  its CA and the CA bundle that way). `ROMFS=dir` in the host Makefile.
- make-island: weak references are resolved inside the island (relink with -u; still missing -> 0). OpenSSL's weak
  getentropy would otherwise have bound to newlib's. The svc check reads the object directly (`tools/svc-scan.py`);
  objdump -d took over 8 minutes on an island with OpenSSL.

## 2026-11-14: osu! starts on kaiHEN (Test 6, runs 1-4)

osu-game links as an island (168 MB .nro) and runs: LinuxGameHost, SDL3 (offscreen), the Vulkan renderer on OunceVK
(1920x1080 swapchain), **draw and update at 60 fps**, GC quiet (16 MiB heap), delegate thunks in use. The screen stayed
empty and osu! never got past its database. What the runs found, in order:

1. **Realm's lock file** (`client.realm.lock`): Realm sizes it with posix_fallocate before mapping it. The host answered
   fallocate with success without growing the file -> Realm saw a 0-byte lock file and retried forever (25 000 log
   lines). Fixed: `lx_fallocate` really extends the file (or the shared buffer).
2. **The console's file system refuses to open a file again while it is open for writing (EIO).** Linux allows it. It
   hit the shm write-back (second handle), the shm read-in (Realm saw an empty lock file again) and finally Realm itself
   (it opens the lock file twice: "Failed to open file ... client.realm.lock: I/O error", then Realm started a fresh
   database). Fixed (built, NOT yet run on hardware): **one shared card handle per file** (`struct hfile` in lx_fd.c),
   reference-counted, every island descriptor with its own position, positioned transfers under the handle's lock, a
   read-only handle reopened read-write when a writer joins. Shared mappings write back through it.
3. **osu-framework recreates its swapchain once at start** ("vkCreateSwapchainKHR ... replacing one"). In gfx-probe a
   second swapchain on the console's window stopped presenting. This is the prime suspect for the empty screen even
   at 60 fps: next step is to keep the one swapchain in lx_vk.c (HBLauncher did) when a recreation has the same size.
4. Build-side findings: COMDAT groups must be dissolved in the island link (`--force-group-allocation`: the final link
   kept OunceVK's copy of C++ typeinfo and dropped the island's); osu!'s relocatable object has >65535 sections (ELF
   then keeps the counts in section header 0: tools/svc-scan.py and tools/unused-undef.py handle it; `readelf -rW`
   took 16+ minutes on it and is no longer used); FFmpeg must be position-independent (its NEON assembly has absolute
   addresses in .text otherwise: tools/build-ffmpeg.sh, output src/native/ffmpeg/build-lx); OpenSSL's weak getentropy
   and libstdc++'s weak `_ITM_*` are resolved inside the island.
5. Harmless: MIDI's ALSA lookup fails and is caught; inotify (EMFILE now), sched_getparam/getscheduler answered.
6. ounceshell's FTP server (port 1337) crashed on `LIST /` (a path argument). `tools/ftp-upload.py` uses only CWD by
   bare name, CDUP, plain LIST, MKD and STOR; it put osu-resources (127 MiB) on the card at 1.4 MiB/s.

## 2026-11-14: osu! renders and takes input (Test 6, runs 5-10)

- **Run 5:** the shared card handles work: Realm opens ("Opened realm ... at version 52"), osu! reaches the main menu
  at 60 fps. It died after ~20 s with the system's "there was a problem and the software needed to close" (a CPU
  fault; Test 0b: faults never reach the app).
- **Runs 6-8:** the same fault after ~3 s, right after "switch2 settings: loaded". The syscall trace of runs 5 and 8
  ended the same way on one thread: `openat(".../cache/fonts", O_DIRECTORY)`, fcntl, mmap: the start of a directory
  listing. **Cause: lx_getdents64 used newlib's telldir/seekdir to push back an entry that didn't fit the 2 KiB
  buffer; they don't work on libnx's DIR.** Only a listing over one buffer takes that path, and the font cache
  (~75-character glyph-page names) was the first, once a previous run had filled it. Fixed with a one-entry stash in
  the fd. Lesson: when every run dies at the same syscall, suspect the host's handler of the NEXT call too.
- **Empty screen:** osu-framework recreates its swapchain once at start (and again for a present mode change, FIFO ->
  MAILBOX). lx_vk.c now hands back the existing swapchain for a same-size recreation and swallows the destroy of the
  "old" one (HBLauncher did the same), and gives back the image acquired before the reuse on the next acquire (empty
  submit signalling its semaphore/fence), as HBLauncher's shim did. `LX_VK_KEEP_SWAPCHAIN=0` turns it off.
- **Run 9:** first-run setup on screen (ShadowCast), main menu at 60 fps draw / 240 Hz update, stable for 75 s.
- The card's file system also fails **stat (ENOENT) and unlink (EIO) on an open file**: osu!'s online.db.bz2 download
  (three concurrent writers, then open-for-read -> ENOENT, delete -> EIO). stat/open now look up the shared handle
  first, and unlink of an open file is deferred to its last close (the path reads as gone meanwhile).
- **Run 10: input works, all of it** (user-tested): controllers (buttons ORed, each stick from the pad pushed
  furthest), touch screen, gyro cursor (4 six-axis sensors started: handheld, full key, Joy-Con pair), USB keyboard
  and mouse, and the **Joy-Con 2 mouse** through libounce's PadPointer (absolute 1920x1080 pointer; the Joy-Con's
  L/ZL or R/ZR click, so those buttons send no key while it is active). Host: `lx/host/lx_input.c`, one
  `input_poll(struct lx_input *, flags)` entry (ABI 4). Island: `console/osu-game/shim/lx_input.c` wraps
  SDL_PumpEvents and pushes SDL events (the HBLauncher mapping, minus its SDK offsets and watchdog).
- The first ShadowCast frame after opening the device can be black even with `select=gte(n,10)`: take a second one.

## 2026-11-14: audio, GC downgrade, clean exit (runs 11-14)

- **Audio (run 11, user-tested: no crackles, almost no latency):** ABI 5 adds audio_open/submit/queued/close
  (`lx/host/lx_audio.c`, plain libnx audout: works on kaiHEN as in Kaizhar). `shim/lx_audio_out.c` takes over
  mysoundlib's device stream like hbxl_audio_out.c did; default 3 x 128 frames (8 ms), the Switch 2 settings set it
  (the user's saved 2 x 128 = 5.3 ms also played clean). The dropout counter counted sub-millisecond "gaps" ~25 times
  a second (the estimate counts the playing buffer whole): it now ignores gaps under 1 ms.
- **GC:** `shim/lx_gc.c`: AddMemoryPressure's gen2 runs as gen1 ("induced gen 1" in the log). Pauses 2-30 ms with
  suspension in microseconds (hbxl: 25-35 ms typical, pressure gen2s up to 312 ms).
- **Exit (runs 12-14):** osu!'s teardown and the island's exit were already clean; the host died in its Vulkan
  leftover cleanup. osu-framework leaves its device, swapchain, surface and instance open, and (1) the host destroyed
  the device under a live swapchain, (2) the host's real destroy functions were NULL: they are learned when the island
  first looks them up, and osu! never destroys its device. Now swapchains -> device -> surfaces -> instance, with
  missing functions resolved at exit. The host also closes audout and releases the Joy-Con 2 mouse and six-axis
  sensors. **hbmenu comes back and launches the next program** (run 14). Still printed: `MESA: warning: GPU
  retirement after the last instance: status 0x102` (harmless so far).
- Undocking drops the ethernet and with it the nxlink log; the game keeps running.
- **Joy-Con mouse per side (runs 15-16, user-tested):** with the left Joy-Con as a mouse, its stick moved the cursor
  and scrolled at once. libounce's PadPointer sets `active` whenever a Joy-Con 2 is attached (it reads every Nmouse
  handle; disassembled) and merges both sides, so `active` said nothing about a Joy-Con on a table. ABI 6: the host
  reads hid Nmouse itself, per Joy-Con, and reports left/right separately. **Nmouse flag bit 1 = the sensor tracks a
  surface** (0x3 on the table, 0x1 lifted; it flickers briefly while sliding). The shim keeps a per-side "mouse mode"
  (on with tracked movement, held 0.75 s after the last tracked sample, stick push or button): in mouse mode the stick
  only scrolls and L/ZL or R/ZR only click, otherwise the Joy-Con is an ordinary controller. The Nmouse wheel is not
  used: one small stick push gave a huge value (volume straight to 0/100%); the stick scrolls at the right stick's
  rate instead. Settings: Joy-Con mouse Off / Left / Right / Both (default Both) and a sensitivity slider.
  Side effect fixed: L/ZL/R/ZR no longer lose their hit keys just because Joy-Con 2s are attached.

## 2026-11-14: resolution per console mode and 120 Hz (run 17)

- **Docked looked blurry on a 1440p monitor** because the window was fixed at 1920x1080 and the system scaled it up.
  ABI 7 adds `display_set(handheld_h, docked_h, fps)` / `display_get` (`lx/host/lx_display.c`): libounce's
  `nwindowSetModeDimensions` (0 = the console's default: 1080p handheld, the TV output setting docked) and
  `nwindowSetFrameRates` (0 = every refresh at the highest rate, VRR). On the user's 1440p monitor the docked window
  is 2560x1440 and the monitor runs at **120 Hz docked too**; handheld 120 Hz. Draw 121 fps / update ~800 Hz at
  1440p docked. User: smooth, sharp, every option works.
- **The host never handled applet messages** before: libounce only changes the window size per mode inside
  `appletMainLoop`, so `display_get` (called once per frame by osu-framework's window thread) pumps it (at most every
  4 ms). An exit request is only logged for now.
- **Swapchain recreation at a new size works** (1440p -> 4K -> 1440p -> 1080p -> 720p -> Automatic, and
  dock/undock while running). gfx-probe's failure (2026-11-13) came from recreating at the same mismatched size while
  holding an acquired image. lx_vk.c now (1) reports acquire's VK_SUBOPTIMAL_KHR as VK_SUCCESS, so Veldrid doesn't
  recreate at the old size before osu-framework notices the new one, and (2) presents the held image before a
  size-changing recreation, as in Dusklight's (Dawn) order, with no image outstanding (`LX_VK_RESIZE=pass` turns that
  off; not needed so far). Presents return VK_SUBOPTIMAL_KHR right after a change (harmless).
- osu-framework (`#if HBXL`): the windowed size is pinned to the host's window size instead of 1920x1080 and follows
  `HbxlNative.Display()` every frame (SDL offscreen window resize -> Veldrid `ResizeMainWindow`); the display mode's
  refresh rate is the host's frame rate, so the frame limiters follow 60/120.
- Settings, Switch 2 -> Display: handheld 1080p/900p/720p, docked Automatic/4K/1440p/1080p/720p, frame rate Highest
  or 60 fps. `Switch2Config.ApplyDisplayEarly` reads switch2.ini before the window exists, so the first swapchain
  already has the right size.
- `LX_LOG_FILE=<island path>` in lx-env: a copy of the whole log on the SD card (undocking cuts nxlink).
- The ShadowCast (1080p60) captures only black at 1440p/120 Hz: use 1080p + 60 fps for captures.

## 2026-11-14: OptimizationPreference=Speed (run speed1)

- Size was for hbxl's ~240 MiB SDK heap; kaiHEN has ~9 GiB. Speed: code 113 MB vs 103 MB, .nro 178 MB vs 168 MB,
  ILC ~6 min. Run speed1 (1440p/120, 3 maps, clean exit) against joymouse-2 (Size, 1080p/60, 2 maps): GC work in
  gameplay median 9.0 / p90 29.7 / max 169 ms (Size: 9.0 / 34.7 / 136), outside gameplay 13.7 / 65 / 310 ms (Size:
  17.1 / 77 / 353). 120 fps held at 1440p. User: about the same as Size, maybe a little better. Kept.
- **The real problem is long GC pauses** in both builds: 100-300 ms, mostly in song select and map loading, but also a
  few in gameplay (3 of 80 GCs > 100 ms in speed1), each one an audio dropout ("mixing blocked") and a visible hitch.
  Most are allocation-triggered young GCs ("alloc 0"), which should take a few ms.
- nxlink delivers stdout in bursts, so PC-side timestamps are only good to seconds (no startup-time comparison).

## 2026-11-14: no GCs during gameplay (runs bgc1, nobgc1, nogc1)

- **Cause of the gameplay hitches:** ConsoleOsuGame never cached an `IHighPerformanceSessionManager` (osu.Desktop
  does), so gameplay ran in the default latency mode: blocking gen2s of 100-170 ms mid-map. BackgroundDataStoreProcessor
  also never paused for gameplay.
- **osu.Desktop's session (LowLatency) doesn't suit the console:** LowLatency pins the gen0 AND gen1 budgets at 256 KB
  (gc.cpp `low_latency_alloc`), so a gen1 every 256 KB: ~14/s at ~4.6 ms each (run nobgc1), longer than a short audio
  queue. /proc is not the cost (lx_fd.c answers ENOENT at once); it is real collection work.
- **Background GC (run bgc1): rejected.** Song select kept blocking pauses of 110-240 ms; gen0 budget is capped at 6 MB
  with concurrent GC (more GCs); audio stalls of 160-390 ms with no matching pause (likely allocations waiting for the
  background GC). `ConcurrentGarbageCollection` stays false; `DOTNET_gcConcurrent` in lx-env overrides it either way.
- **Fix: `console/osu-game/GameplayGcSession.cs`.** The session sets LowLatency, then starts a 1.5 GiB no-GC region
  (`LX_NOGC_MB`, 0 = desktop behaviour); if a long map exhausts it, the runtime collects once and falls back to
  LowLatency. HeapHardLimit 640 MiB -> 3 GiB, RegionRange 1 -> 4 GiB (kaiHEN has ~9 GiB). Run nogc1: 3 sessions
  (220, 89, 773 MiB allocated, the last ~5.5 min), **zero GCs and zero audio dropouts during play**, region always
  held. User: no major freezes during gameplay.
- **Cost / for later (user: fine as is, no further optimisation for now):**
  - The garbage is collected leaving the map: 255 + 326 ms after a 1-minute map, 562 + 446 ms after 773 MiB (the
    plan phase walks the whole region, dead objects included: ~0.7 ms/MiB).
  - Gameplay allocates ~4 MB/s, a lot for osu!: probably port glue per frame (input, display, audio). Less allocation
    would shrink the post-map pause.
  - Song select / loading GCs of 100-300 ms are unchanged (same slow GC work, no session there).

## 2026-11-14: USB drawing tablet, first look (probes/usb-probe, runs usb-probe-1..8)

Tablet: Wacom CTL-671 (056a:0301) with a custom high-polling-rate firmware. OpenTabletDriver (`~/OpenTabletDriver`,
`Configurations/Wacom/CTL-671.json`): feature report `02 02` switches it to Wacom mode, then 10-byte Intuos reports
(id 0x02, X/Y u16 at 2/4, pressure u16 at 6; 21600x13500).

- **`usb:hs` is closed to us.** sm (through kaiHEN's sm proxy, which forwards GetServiceHandle over FS's session) gives
  a `usb:hs` session, the domain conversion works, and then **every request gets 0xF601 (kernel ConnectionClosed)**:
  BindClientProcess with the pseudo handle or the real process handle from hbloader, with or without a domain, unbound
  queries, and over TIPC as well (BindClientProcess, ids 0-31 without arguments). The server closes the session
  whatever arrives, so it is neither the protocol nor the command table. Likely the usb sysmodule rejects this client
  (process/policy check), or the server behind the name is not serving.
- `smGetService("usb:hs:a")` **blocks forever** (sm waits for unregistered names): that name doesn't exist on this
  firmware. Never ask sm for a name that may not exist without a timeout plan.
- **hid does not turn the tablet into a mouse:** `hidGetMouseStates` showed a connected mouse (attr=2) but no movement
  while the pen moved.
- Run 1 crashed the whole console (needed ns2jb again); its nxlink output was lost. Unknown which call; later runs
  with the same usbHsInitialize did not crash.
- Probe gotchas: `nxlinkStdio()` needs `socketInitializeDefault()` first; run nxlink with `stdbuf -oL` when writing to
  a file; libounce has no text console, so the probe prompts (A/B) only show in the nxlink log.
- **Correction (run 7): 0xF601 is not a permission refusal.** Control on `set`: an unknown id (999) or cmd 1 without
  its buffer also gets 0xF601. Switch 2 sf servers close the session on any request whose id or layout they don't
  accept. So `usb:hs` is reachable (sm hands out the real session: kaiHEN's sm proxy just forwards GetServiceHandle,
  `hen/source/sm_proxy.cpp`, and the server answers ConvertToDomain), but its Switch 2 command ids/layouts differ
  from libnx's Switch 1 wrapper. Ids 0-63 with pid, with pid + process handle, and with pid + u64 pid: all closed.
  libounce's Switch 2 patches show the same pattern elsewhere (audout manager from `aud:u`, nv from GSV).
- **Run 8: a blind layout scan crashed the whole console.** Raw CMIF requests over request type x data size (0-0x30)
  x pid x copy handle x buffer set, a fresh session per try, id 0 first. The `set` control request passed (svc 0,
  cmif 0); the console died before id 0's 728 tries finished (no per-id summary line). Run 1's crash may have the same
  cause. **Never scan usb:hs blindly again**: every crash costs a console reboot and ns2jb (~20 % per try).
- **Status: parked.** The way forward is the real Switch 2 `usb:hs` interface: from the usb sysmodule's code
  (firmware RE) or from whoever maps Switch 2 services for libounce, not more probing on the console.

## 2026-11-14: renamed to ounsu!

- For a public release the port no longer presents itself as osu!: "osu!" and the logo are ppy's trademarks, which
  the MIT licence doesn't cover. The app is now **ounsu!** (osu! + Ounce): `build/ounsu.nro`, hbmenu title "ounsu!",
  no more lazer logo as the icon (`console/osu-game/icon.jpg`, the user's own, is used if present), and the SD root
  `/switch/ounsu` (was `/switch/osu`; existing cards need the folder renamed). The README says it's unofficial and not
  affiliated with ppy. Inside the game, osu!'s own branding stays as ppy's code and resources draw it.

## 2026-11-15: pre-release sweep (HBXL names gone, native builds in this repo)

- **Names.** Every `HBXL`/`Hbxl`/`hbxl` identifier became `OUNSU`/`Ounsu`/`ounsu` (defines, build properties, classes,
  the `DirectPInvoke "ounsu"` glue, environment variables); realm-core's `HBX_SWITCH2` became `OUNSU_ISLAND`. The one
  exception is `__hbx_syscall`, which the musl toolchain is built with. Found on the way: the "Switch 2" settings read
  `HBXL_AUDIO_PERIOD/BUFFERS` and `HBXL_GC_LOG` for their defaults while the shims read `LX_*`; both use `LX_*` now,
  with the same meaning (`LX_GC_LOG` unset: every GC, 0: none, N: pauses of N ms and more).
- **Native libraries.** `tools/build-native.sh` builds SDL3, SQLite, OpenSSL, FFmpeg, veldrid-spirv and Realm into
  `src/native/*/build-lx` with `tools/musl-toolchain.cmake`; the builds reused from the HBLauncher version
  (`build-hbx`, configured with a toolchain file from another repository) are no longer used. Checked against them:
  SDL's generated build config is identical, SQLite's compile options and object size are identical, veldrid-spirv
  and Realm produce the same set of archives. `tools/fetch-sources.sh` checks the sources out at the pinned commits and
  applies the patches (tested on mysoundlib, SQLite and veldrid-spirv: identical to the working checkouts), and
  `patches/musl.md` has the toolchain recipe with HBLauncher's syscall-hook patch.
- **SDL is unmodified.** The HBLauncher `hbx` audio/joystick drivers were never used on kaiHEN (they declined because
  `hbxl_ctx` was NULL). Without them the stubs in `shim/lx_osu.c` go too, and `patches/SDL.diff` is empty.
- **Removed:** Program.cs's GC watch thread, stall and screen-load detectors, periodic screenshots, test hooks and exit
  timer (HBLauncher-era diagnostics); the silent stopwatch track for maps (`OUNSU_NO_AUDIO`, from before audio worked);
  `probes/usb-probe` (the findings are above); `vk-include/` (symlinks into `/usr/include`; the musl compiler now uses
  OunceVK's headers, which match the driver).

## 2026-11-15: osu! 2026.1115.0-lazer (first update by UPDATING.md)

- **Versions.** osu! `28283cdbfd` (2026.1026.0 + 32) → tag `2026.1115.0-lazer` (32 commits), osu-framework
  `2026.1030.0` → `2026.1114.0` (10 commits), resources `2026.1021.0` → `2026.1112.1`. Realm, SignalR, MessagePack,
  Newtonsoft unchanged; `ppy.osu.Framework.NativeLibs` bumped (BASS only, stubbed here); no SDL3-CS or Veldrid bump.
- **Merge.** Framework: no conflicts (upstream's `AudioThread` WASAPI-recovery change calls `AudioManager.UpdateDevice`,
  which PR #6002's abstract `AudioManager` still inherits from `AudioCollectionManager`). osu!: only the expected
  `osu.Game.csproj` conflict (framework PackageReference stays deleted). `APIAccess.cs` and `SubmittingPlayer.cs`
  merged on their own (upstream: localisation only). File lists and `#if OUNSU` counts (25 / 33) unchanged; the patch
  diffs differ only in offsets. No new AOT-risky calls, no Realm model/schema changes (realm stays at version 52), no
  metadata hub changes; the new `MatchmakingUserStats` is a local model of the matchmaking screen.
- **Resources.** Four new icons; `Skins/Retro/skin.ini` removed upstream. The card's folder was deleted and uploaded
  fresh. `rd.xml` came out unchanged from the second build.
- **GitHub's release notes** list everything since the previous *Latest* release (2026.1005.0-lazer), most of which our
  old base already had: judge an update by `git log OLD..TAG`, not by the notes.
- **Console (run update-run1):** starts, realm opens with no migration, maps in several rulesets at 120 fps, results
  screen, online login, chat, beatmap lookups; the user saw no problems. Only oddity in the log: `GET
  /api/v2/notifications` answered HTTP 500 `{"error":null}` on every attempt (it worked under HBLauncher), so the
  notification websocket kept retrying with upstream's backoff. Nothing in this update changes that request; the user
  saw no visible effect. Watch it on the next runs.

## 2026-11-17: USB tablets, second look (ouncemtp, libounce #2, probes/usbhs-probe run 1)

- **Everything working on USB so far is `usb:ds` (console as a USB device), not `usb:hs` (host).** ouncemtp
  (github.com/venustrikes/ouncemtp, ISC, an MTP server), libounce issue #2 and kaihen#12 (usbComms) all found the same:
  `usb:ds` keeps Switch 1 11.0.0+'s two-step open (root cmd 0, no arguments → service object, then BindDevice on it),
  the IDsService and IDsEndpoint commands are unchanged, and only IDsInterface was renumbered (AppendConfigurationData
  10 → 6; cmd 5 now returns 2293-0605, which breaks libnx's `usbDsRegisterInterface`). Errors are module 293. It shows
  the usb sysmodule serves kaiHEN homebrew through the same sm proxy, so nothing about `usb:hs` points to a
  permission problem.
- **Another crash from a wider request loop:** kaihen#12's RegisterInterface loop crashed the console past index 23
  (2162-0002), like our run 8. The usb sysmodule falls over on some out-of-range requests.
- **`usb:hs` doesn't have that two-step open.** Our first probe never sent an argument-free cmd 0 (its CMIF scans
  all sent the pid). usbhs-probe run 1: smGetService and ConvertToDomain ok, then **root cmd 0 with no arguments →
  0xF601** like everything before. No crash. Together with 2026-11-14, these simple shapes are now all closed: cmd 0 with
  a process handle (pseudo or real, domain or not), cmd 0 without arguments, ids 0-63 with a pid (± process handle,
  ± u64 pid), unbound cmd 3 / 6, and TIPC ids 0-31.
- **Status: still parked.** What's left would be guessing layouts on a service that can crash the console. The way
  forward is unchanged: the real Switch 2 `usb:hs` interface from firmware RE, or from someone in the scene who
  maps it (worth asking the people behind ouncemtp / libounce #2 whether anyone has looked at host mode).

## 2026-12-03: USB drawing tablet, second look (usbtool-ns2's usb:hs layout)

- **Source.** [usbtool-ns2](https://github.com/ignotusbucius/usbtool-ns2) (5.4.0, a microSD <-> USB drive file
  manager) has a working Switch 2 `usb:hs` client, `usbfs2rw/source/usbhs2.c`, tested on a retail console with
  hot-plug. Its README says it has **no open-source licence yet**: read it, don't copy code; the command ids and layouts
  below are facts we use in our own code.
- **Why our 2026-11-14 probes got 0xF601:** the first request is not libnx's BindClientProcess. On a domain session,
  **root cmd 0 OpenClientSession** takes raw 0x28 bytes = a 0x20-byte filter + u64 0, copies `CUR_PROCESS_HANDLE`, and
  returns one domain object. Filter: `{u8 present, u8 pad, u16 value}` for idVendor, idProduct, bcdDevice min/max
  (0x00-0x0f), then `{u8 present, u8 value}` for device class/sub/proto and interface class/sub/proto (0x10-0x1b),
  4 zero bytes. Our scan never tried a 0x28-byte raw block with a handle.
- **The rest:** client cmd 0 state-change event (fires when an interface is assigned to the session), cmd 1
  QueryAvailableInterface (Out|HipcPointer|FixedSize 0x128 profile: +0 id, +0x18 device descriptor, +0x2a interface
  descriptor, +0x36 30 x {present, 7-byte endpoint descriptor}), cmd 2 AcquireInterface (u32 id, out object);
  interface cmd 4 OpenEndpoint ({u8 addr, 3 x 0, u32 maxUrb}, out object), cmd 2 = control transfer (layout not
  given, never used there); endpoint cmd 0 BindBuffer ({u32 size, u32 0x1000, u64 data addr} + copy handle of a
  separate Perm_Rw transfer-memory report page), cmd 1 completion event, cmd 2 BatchBufferAsync ({u32 offset, u32 0},
  In|HipcPointer u32 sizes[] = one per URB, out u32 transfer id; completion = a 0x18-byte slot in the report page,
  word 0 = id, +4 result, +0x10 bytes), cmd 3 cancel (u32 id).
- **Hazards they found:** a second BindBuffer on one endpoint object aborts the usb sysmodule if it fails; the
  interface released last can't be re-acquired until the device is replugged; attach attempts at least 1 s apart.
  Closing the client session re-enumerates the device.
- **Open for the tablet:** (1) does usb:hs offer a HID device at all, or does hid keep it (it showed up as a mouse
  in November)? usbtool-ns2 deliberately never uses a filter that could match HID (class 3), without saying why.
  (2) The CTL-671 needs the feature report `02 02` (SET_REPORT, a control transfer) before it sends Wacom reports;
  interface cmd 2's layout is unknown, and guessing it is a blind scan (don't). (3) Only bulk endpoints are tested;
  the tablet's are interrupt IN.
- **Probe `probes/usbhs-query`** (now `probes/usbhs-tablet`, which adds step 2) answers (1) without acquiring anything: sm -> domain -> OpenClientSession with a
  VID:PID filter (056a:0301 only) -> state event -> QueryAvailableInterface (repeatable on A) -> close. A before each
  IPC step, log in nxlink and `sdmc:/usbhs-query.log` (now `usbhs-tablet.log`).
- **Run usbhs-query-1 (2026-12-03): the tablet is offered.** sm session (pointer buffer 0x1000), domain conversion,
  OpenClientSession with the VID:PID filter: all rc 0 (the 0x28-byte layout was what the November probes lacked). The
  state event was already signalled; QueryAvailableInterface returned profile id 152 for 056a:0301: device class
  00/00/00, bcdUSB 0200, speed byte 1; **interface 0 only, class 03/01/02 (HID boot mouse)**, one endpoint **0x81
  interrupt IN, mps 16, interval 1**. Clean close, no crash. Whether AcquireInterface takes the device from hid, and
  whether the interrupt endpoint works with BindBuffer/BatchBufferAsync, is step 2. In boot-mouse mode the reports are
  probably relative mouse reports; Wacom pen reports still need the `02 02` feature report (control transfer).
- **Run usbhs-tablet-1 (2026-12-03, step 2): acquiring and reading work.** Same profile (new id 156: the id changes per
  attachment). AcquireInterface, OpenEndpoint 0x81 (maxUrb 4), heap data page + report page (both type 5 heap,
  attr 0, RW), tmemCreateFromMemory, BindBuffer {0x1000, 0x1000, data}, completion event: all rc 0. Reads of 16 bytes
  through BatchBufferAsync completed: **7 reports in 30 s, all `c0 00 00 00 00 00 00 00 00 00` (10 bytes)**, about one
  every 5 s, none when the pen moved. Teardown: cancel of the outstanding read rc 0, its slot came back with result
  0x1525 (= cancelled, presumably); tmemClose rc 0; clean exit, no crash. So `usb:hs` hands a HID device to homebrew
  and interrupt IN works, but in its default mode the tablet sends no pen data on this interface (matches hid seeing a
  mouse that never moves). Next blocker: the `02 02` feature report, i.e. interface cmd 2 (control transfer), whose
  layout is still unknown.
- **Confirmed by the user:** during those 30 s the pen was moved, lifted and put down repeatedly; nothing but the
  idle report came. Default mode gives no pen data. libounce's usbhs (2026-12-03) is still libnx's Switch 1 wrapper
  (`usbHsIfCtrlXfer` = Switch 1 cmd ids 5/6/7), so it doesn't give the Switch 2 control-transfer layout either.
  **Status: parked on interface cmd 2's layout** (ask usbtool-ns2's author, other Switch 2 homebrew, or usb sysmodule
  RE). Everything up to reading reports is proven, so once `02 02` can be sent, the rest is decoding Intuos reports
  (id 0x02, X/Y u16 at 2/4, pressure u16 at 6) and a host-side input path like lx_input.
- **From the Discord (2026-11-27, unverified):** sm skips the access-control (SAC) check for FS (PID 1), which is why
  kaiHEN's sm proxy (it forwards GetServiceHandle over FS's session) gets us `usb:hs` though the game's NPDM doesn't
  list it. The Switch 2 usb sysmodule (`usb.gen2`) allows **6 sessions** on `usb:hs`; when stock sysmodules hold all of
  them, sm's GetServiceHandle **blocks** until one frees, and every object opened without a domain costs its own
  session. Our two runs fit that: one session, converted to a domain at once, every object a domain subservice.
  Rules for the game: exactly one `usb:hs` session per process, domain form, never cloned, never a new session per
  retry (November's blind scan opened a fresh one per try).

## 2026-12-23: osu! 2026.1223.1-lazer

- **Versions.** osu! `2026.1117.0-lazer` → `2026.1223.1-lazer` (115 commits), osu-framework `2026.1117.0` →
  `2026.1222.0` (10 commits), resources `2026.1112.1` → `2026.1222.0`, `ppy.SDL3-CS` 2026.1002.1 → 2026.1217.0. Realm,
  SignalR, MessagePack, Newtonsoft and Veldrid unchanged.
- **SDL moved too**, `8e37db5` (2026-05-31) → `b733aef` (2026-12-17), the commit the new bindings are generated from,
  still unmodified. The old build was already older than the previous bindings; the event structs and enums have since
  grown.
- **Merge.** Framework: no conflicts. osu!: `osu.Game.csproj` as always, and `ModelDownloader.cs` (`Download` now takes
  the finished request; our two-downloads-at-a-time limit went back on top). File lists and `#if OUNSU` counts (35 / 28)
  unchanged; no new AOT-risky calls.
- **Input path changed upstream** (framework #6863): gamepad, joystick, touch and pen events are now handled in SDL's
  event filter instead of the polled queue. `shim/lx_input.c` pushes with `SDL_PushEvent`, which runs the filter.
- **Realm schema 52 → 53** (`BeatmapSetInfo.OnlineOffset`). `OunsuRealmCopier` works by reflection and needs no change. An
  older build can't open the database once this one has migrated it.
- **Resources.** Ten new files, none changed or removed, so an upload over the existing folder is enough.
- **.NET stays on 10**, like upstream: a root `global.json` (upstream's pin) keeps an installed SDK 11 from being picked.
  This build used SDK 10.0.114.
- **Crashes in song select on a card with damaged files (runs update-1223, -2, -3).** 1633 of 1933 files in the card's
  `osu/files` no longer matched their hash: every lone LF byte had become CRLF (a text-mode copy, before this update).
  The desktop comparison build under Xvfb with the same data showed two older bugs that damaged files trigger:
  - ImageSharp dereferences null on a JPEG without a frame header (19 of the damaged backgrounds). Desktop catches the
    NullReferenceException; on the console the fault ends the game. All three runs died while loading damaged
    backgrounds. `TextureUpload` now rejects such files first.
  - `swr_convert` (mysoundlib's `FFmpegDecoder`) read missing channel planes when a damaged MP3 changed its channel count
    midway: a crash on desktop too. Fixed; not what ended run -3, which already had this fix.
  - **Run update-1223-4 (both fixes, hardware): no crash.** About 39 map changes in song select on the still damaged
    data, ~60 fps, clean exit to hbmenu. In a later session the user found everything else working (new results screen,
    UI scale per mode), except that no song would play, new downloads included.
- **No song plays after one damaged hitsound.** A damaged WAV's chunk header pointed past the end of the file. The
  console's file system fails such a read (EIO; Linux returns 0), osu-framework's audio callback turned the exception
  into "0 bytes", and FFmpeg retries that forever. All tracks and samples share one decoder thread, so nothing loaded
  after it (and the log grew by 219 MB). Fixed in `lx/host/lx_fd.c` (such a read returns 0) and in
  `SDL3AudioFileCallbacks` (an exception ends the file). Simulated on the PC with failing reads past the end: 82 of the
  card's 336 audio files got stuck before, none after. **Confirmed on the console (run update-1223-5):** the
  same results screen that started the loop, about 25 map changes between damaged and good songs, two maps played, no
  read errors, clean exit after 318 s. A map whose own song is damaged still stays at the start: download it again.
- **The ESP32 controller (`switchpad`) can drive osu!:** X = Enter, D-pad = arrows, Plus = Escape, left stick + A = click.
- **Finding faults the console can't report:** run the desktop build under gdb with `handle SIGSEGV stop print pass`. Every
  managed null dereference shows up with a stack trace, also the ones .NET catches, and each would end the game on the
  console.
- **osu! repairs its own store:** importing a map again rewrites any file whose content doesn't match its hash.
- **The card's maps, downloaded again (2026-12-23).** All 41 sets deleted and fetched one at a time through osu!'s own
  downloader (temporary code, not kept). Checking every file in `osu/files` against its name over FTP takes 20 s for 330
  MB: the new files all matched. Two traps: `GetAllUsableBeatmapSets()` returns detached sets whose `Files` are empty (use
  `QueryBeatmapSet(...).PerformRead`), and the bundled intro songs are protected, so "delete all" leaves them (and any
  damage in them) alone.

## 2026-12-23: devkit check, CPU boost

- **Devkit:** libounce 20261127, OunceVK 20261123.1 and libkaihen 20261201.1 are the newest packages; nothing in the
  unreleased libounce changes matters here. usbtool-ns2 still doesn't document the control transfer the USB tablet needs.
- **CPU boost (ABI 9, `lx/host/lx_cpu.c`, setting under Switch 2 -> Performance, default off).** Docked the CPU runs at
  998.4 MHz. The system's own boost (1523.2 MHz) slows the GPU to 306 MHz, so only the CPU's rate is set, through `clkrst`.
  On hardware, docked (run boost-on1): 998.4 -> 1523.2 MHz accepted and read back, 998.4 again at exit, clean exit.
- **Effect, one boosted run against three without:** the five songs loaded in both took 25 to 57% less time to read and
  decode (the menu song 1.21-1.31 s -> 0.71 s). GC pauses looked shorter too, but there are too few samples to say.
  Not measured: handheld, heat, battery, frame times while playing.

## 2026-12-23: the console's software keyboard

- **ABI 10, `lx/host/lx_keyboard.c`:** `swkbdShow`, the full-screen system applet, on a thread of its own. It works from
  the .nro and the game goes on at 60 fps behind it. The text is never logged.
- **osu-framework:** `KeyboardAttached` (SDL knows no keyboard here) now comes from hid. Without a keyboard osu! behaves as on
  phones: search boxes don't take focus by themselves and dropdowns don't search. `TextBox` opens the keyboard on focus
  or click, with its current text (empty for passwords). OK replaces the text and commits it like Enter, cancel changes
  nothing, and the box loses focus either way. Chooses a number pad or QWERTY from `TextInputProperties.Type`.
- **Input is withheld** while the keyboard is open and until everything is released (`hide_from_keyboard` in the shim).
  Its OK (Plus) and Cancel (X) buttons are osu!'s Escape and Enter, which would otherwise go back or start the map.
- **Keyboard connected:** the upper 32 bits of libnx's `HidKeyboardState.modifiers` are hid's attributes, bit 0
  "connected". Reads 0 without a keyboard. The user tested it afterwards: works as expected.
- **Hardware run kbd1 (docked, controller):** song select search, reopening with the text kept, cancel, the skin rename box
  and the settings search work; dropdowns don't open it; clean exit. Not tested: handheld and touch, number pad,
  password and chat boxes.

## 2026-12-24: USB tablet, third look — firmware dump decompression fixed, usb:hs symbols found

- **The earlier "compression is non-standard" conclusion was wrong: the dump was truncated.** Every `exefs/main` NSO in
  the first dump was cut short by 31 bytes (e.g. `0400000000000006/exefs/main` was 714741 bytes, correct is 714772 =
  0xae814, exactly `data_off 0x870fd + data_csize 0x27717`). A re-dump over `ns2-fwftp`
  (`ftp://192.168.1.177:1337/<id>/exefs/main`) decompresses cleanly: segments are plain **LZ4** (flag bit 7 ZBIC is
  clear), and all three segments match their header SHA-256 hashes. The NSO header layout was right all along: segments
  at `0x10+i*0x10` (file_off/mem_off/dec_size), module name off@0x1C size@0x2C, bss@0x3C, build_id@0x40..0x5F,
  compressed sizes@0x60/0x64/0x68, hashes@0xA0/0xC0/0xE0. mem_offs: text 0x0, rodata 0xb6000, data 0xe7000.
  Decompressed `usb.gen2` segments saved at `~/switch2hax/fw-usbgen2/{text,rodata,data}.bin` (+ `usbgen2.nso`);
  disassembly `/tmp/usbgen2/text.asm` (aarch64 objdump, addresses == text offsets).
- **Symbols (demangled from rodata):** the usb:hs interface object is `nn::usb::hs::server::InterfaceSession`. The
  control-transfer command reaches `nn::usb::hs::driver::Interface::CtrlXferAsync(UsbCtrlRequest, u64, u64)` — the two
  u64 are almost certainly the data buffer (address) and length. Result comes back via
  `Interface::GetXferReport(nn::sf::Out<XferReport>)`. `UsbCtrlRequest` (typeinfo name @rodata 0x3e04) is the standard
  8-byte USB setup packet (`bmRequestType` u8@0, `bRequest` u8@1, `wValue` u16@2, `wIndex` u16@4, `wLength` u16@6);
  `XferReport` (@rodata 0x9dd2) is the transfer result.
- **So the `02 02` SET_REPORT is:** `bmRequestType=0x21`, `bRequest=0x09`, `wValue=0x0302` (report type 3=feature,
  id 2), `wIndex=0`, `wLength=2`, data `02 02`. Still to pin down: the exact CMIF byte packing of interface **cmd 2**
  (how the 8-byte `UsbCtrlRequest` + the data buffer are laid out in the request), and the `XferReport` struct — i.e.
  read the `InterfaceSession` cmd 2 handler in `text.asm` (cmd 4 OpenEndpoint, `{u8 addr, 3 pad, u32 maxUrb}`, is the
  known sibling to anchor the dispatch table). To resume: `objdump -D -b binary -m aarch64 --start-address=…` on
  `text.bin`; ADRP targets in the disasm are relative to text 0x0 (rodata at 0xb6000, data at 0xe7000).
- **The full driver-level `Interface` method set** (each maps to an interface-object CMIF command), demangled from the
  `GetConfigedInterface`/`GetAttachedInterface` coroutine template names in rodata:
  `CancelTransfer`, `GetXferReport(nn::sf::Out<XferReport>)`, `OpenEndpoint` (on `EndpointSession`),
  `GetProfile(nn::sf::Out<InterfaceProfile>)`, `GetProfileForAltSetting(Out<InterfaceProfile>, u8)`, `ResetDevice`,
  **`CtrlXferAsync(UsbCtrlRequest, u64, u64)`** (the control transfer = cmd 2; the two u64 are the data buffer
  address + length, cf. `Device::CtrlXferAsync(Interface&, UsbCtrlRequest, DmaBuffer)`), `GetCurrentFrameId(Out<u32>)`,
  `GetConfigDescriptor(u8, OutBuffer, Out<u32>)`, `Ignore`. So cmd 2's input is the 8-byte `UsbCtrlRequest` setup
  packet plus a data buffer; the transfer is async and its result comes back through the separate `GetXferReport`
  command. The server-side dispatch is a hash map (`nn::sf::cmif` → `Dictionary<cmd_id, CommandHandler{method,
  CommandArg[]}>`), so a flat `{cmd_id, handler}` pointer table does not exist — the byte layout lives in the
  `CommandArg[]` metadata, not in the handler. Finding the exact `CommandArg[]` for cmd 2 (raw-8-byte setup packet +
  a HipcPointer data buffer is the strong guess) is the remaining step.
- **cmd 2 conclusion (high confidence, not yet 100%):** interface cmd 2 = the control transfer, and its request is the
  **8-byte `UsbCtrlRequest` setup packet as raw data + one `In|HipcPointer` data buffer** (descriptor X = `In(1)|Pointer(8)`).
  The `wLength` field inside the setup packet is the actual transfer length; the buffer's address+size are the two
  `u64` args to `CtrlXferAsync`. So the probe sends, for `02 02`: raw `{0x21, 0x09, 0x02, 0x03, 0x00, 0x00, 0x02, 0x00}`
  (bmRequestType 0x21, bRequest 0x09 SET_REPORT, wValue 0x0302 feature-report id 2, wIndex 0, wLength 2, little-endian
  u16s) plus a 2-byte `In|HipcPointer` buffer `02 02`, and reads the result back via the separate `GetXferReport`
  command. The disasm confirms the buffer descriptor types (A/B/X/C) at text 0x6d960. To get to 100%: find the
  `InterfaceSession` `CommandArg[]` blob for cmd 2 (the raw-8 + X-buffer layout), or just test this one informed
  request on the console (a single shaped request, not a blind scan).

## 2026-12-24: USB tablet, control-transfer layout read from usb.gen2 (probes/usbhs-control, not run yet)

- **Corrects the "cmd 2 conclusion" above: there is no pointer buffer.** The code cited for it (text 0x6d960) is not IPC
  code; it walks xHCI extended capabilities. The "server dispatch is a hash map" note is wrong too: the
  `IInterfaceSession` dispatcher is a plain switch at 0x6ef70 (jump table 0xbec20, command metadata from 0xbee2c).
- **Method: RTTI.** Type info -> vtable 0xeb980 (`IInterfaceSession` object); each method's async job has its name in its
  own RTTI. Interface command ids: 0 event, **1 control-transfer completion event**, **2 CtrlXferAsync**,
  **3 GetXferReport**, 4 OpenEndpoint, 5 ResetDevice, 6 GetProfile, 7 GetProfileForAltSetting (u8), 8 Ignore,
  9 GetCurrentFrameId, 10 CancelTransfer, 11 GetConfigDescriptor (u8 + out buffer).
- **cmd 2 = raw 0x18 bytes: `{8-byte setup packet, u64 buffer address, u64}`**, no buffers, no handles (0x72450). The
  address is in the client's address space and must be page-aligned, else 0xcf25; the last u64 is never read. The server
  maps `wLength` rounded up to 0x1000 (nothing if 0) with the same call BindBuffer uses for its data page (0x75940,
  0x7b2c0), so a heap page works. Class requests are not filtered; standard ones are (GET_DESCRIPTOR device/config and
  SET_ADDRESS, among others: 0x1125). One transfer at a time per interface, else 0x57d25.
- **cmd 3 = out raw 0x18: `{u32 id, u32 result, u64 buffer address, u64 bytes transferred}`** (0x75f00, filled at
  0x51570/0x53950, before the cmd 1 event is signalled). 0x57d25 while there is none.
- **Probe `probes/usbhs-control`:** the proven path, then cmd 1, a harmless control read (HID report descriptor,
  `81 06 00 22 ..`), then SET_REPORT `21 09 02 03 00 00 02 00` + `02 02`, then interrupt reads with the pen reports
  decoded, ending in a VERDICT line. Built, **not tested on hardware yet**.
- **Run usbhs-control-2 (2026-12-24): it works, the tablet sends pen data.** (Run 1 was stopped at the first prompt.)
  cmd 1 rc 0; control read of the HID report descriptor: result 0, 228 bytes, report's buffer address = ours;
  SET_REPORT `02 02`: result 0, 2 bytes transferred. Then **15482 reports in 30 s, 15300 with pen data** (10 bytes, id
  02, OpenTabletDriver's Intuos layout), peaking at 4982 in 5 s = **about 1000 Hz with one read outstanding at a time**.
  Clean teardown, no crash. **Not shown by this run:** pressure and pen buttons. The probe logs only the first 400
  differing reports, and all of those were hover (pressure 0, no buttons).
- **Next:** a host-side tablet input path in `lx/host` (like lx_input.c) feeding osu!, with hot-plug and the
  one-session rules of 2026-12-03.

## 2026-12-24: USB tablet in the game (ABI 11)

- **Host:** `lx/host/lx_tablet.c`, one blocking thread: usbhs-control's sequence, then reads into a 512-sample queue. Waits
  for the client's device event to attach again after a replug; an interface id is used once. While reading, an unplug is
  noticed by a failed read, or by interface cmd 9 (GetCurrentFrameId) after 2 s of silence or a device event. cmd 9 is
  read from the firmware but untested, so it is tried once right after attaching and ignored if it fails there.
- **Game:** `OunsuTabletHandler` in osu-framework replaces OpenTabletDriverHandler on the console (it empties the queue in
  `CollectPendingInputs`) and implements `ITabletHandler`, so osu!'s own Tablet settings (area, rotation, output area,
  tap threshold, on/off) apply and are saved in input.json. Switching it off gives the tablet back to the system.
- **To test:** aim, tap pressure, pen buttons, the Tablet settings, unplug/replug, off/on in the settings, exit to hbmenu.
- **Run tablet-game-1 (2026-12-25, 15 minutes): works; the user says it felt great to use.** Found and in pen mode at
  launch without any input; about 134000 reports; cmd 9 works on hardware. Three disconnects, each picked up again without
  a restart (the user unplugged it to test this; the third one wasn't confirmed separately). An unplug shows as read
  result 0x32925 while cmd 9 still succeeds. Clean exit to hbmenu, no thread paused.
- **Not tested:** tapping (pressure): the user's tablet runs a custom firmware that gives up pen tap for a higher polling
  rate, so its pressure is always 0; it needs a stock CTL-671. The area settings work (user). Still
  open: switching the tablet off and on in the settings. Pen buttons don't matter for osu! (user): don't ask for a test.
- **Known limit:** after a failed read the interface is given up, so a mere USB glitch would need a replug.

## 2026-12-25: report rates through usb:hs, tablet and keyboard (probes/usbhs-rate)

20 s each, one read outstanding, timestamps in memory, arrival time as seen by the program.

- **CTL-671 with the user's firmware: 999.6 reports/s** (17535 reports, no pause; interval median 1000 us, 1-99 %
  939-1059 us, max 5003 us once). 17533 of 17534 had a new X/Y. Doesn't show whether the sensor itself scans that often.
- **A keyboard with a fast report rate: usb:hs hands over a keyboard too**, all rc 0, clean teardown. The filter's interface class
  fields work: VID:PID + 03/01/01 picked interface 1 (endpoint 0x82, mps 28). The profile's byte at 0x33 is 1 for
  every device, bulk 512 and 1024 ones included (usb-list-1), so it is not the speed. The bus speed here is therefore
  unknown: on a PC this keyboard runs at 480 Mbit/s, where interval 1 means 125 us.
- It only reports on a change: 2171 while mashing, all different. **1302 of 1956 intervals were under 7 ms**, the
  shortest 534 us; hid's 125 samples/s (8 ms) can't show those apart. So usb:hs does get around hid's limit.
- **For the game:** its reports are 28 bytes (a key bitmap, NKRO), not the 8-byte boot layout, so a reader has to parse
  the report descriptor or ask for the boot protocol (SET_PROTOCOL, 6 keys). A filter on class 03/01/01 without a
  VID:PID, which "any keyboard" would need, is untested.
- **hid does not take the keyboard back** after the clean teardown: the user had to replug it before it worked again.
  A reader in the game needs a fix for that first, or every exit leaves the keyboard dead in hbmenu.
- **ResetDevice (interface cmd 5, no arguments) sent right before closing the interface: rc 0, no crash, but it doesn't
  help** (usbhs-rate-3; in the game's next run hid had no keyboard, and it wasn't replugged). Next: usbhs-rate now lets
  go step by step and logs what hid and usb:hs see after each step.
- **Exit crash, once, unexplained:** the tablet build (2026.1225.0) crashed the game, not the console, while closing in
  a run without nxlink. Not reproduced: exit-crash-1 closed cleanly with the same build. The card's
  `/switch/ounsu/lx-last.log` has the log of the last run: copy it before starting the game again.
- **Letting go step by step (usbhs-rate-4, no reset, freshly plugged-in keyboard):** closing the interface: hid still has
  no keyboard, and usb:hs offers the interface again under the same id. Closing the client session: hid reports the
  keyboard connected, then not connected again within the same 3 s. Closing usb:hs changes nothing. A replug brings it
  back. So hid does get it back for a moment and then loses it; why is open. Not run yet: the same with ResetDevice first.
- The user saw the keyboard's lights come on for a split second in run 4's blip and go off again: the keyboard itself is
  shut off, not just ignored by hid.
- **Fix found (usbhs-rate-5): ResetDevice, then wait before letting go.** With the interface still held for 3 s after the
  reset, usb:hs enumerated the keyboard again (id 797 -> 802, device event signalled); interface closed, 3 s, client
  session closed: hid reports the keyboard connected and it stays so, no replug. usbhs-rate-3 sent the same reset but
  closed everything at once, and failed. One run so far; how much of the waiting is needed isn't known (waiting for the
  device event and a new id is the obvious condition).

## 2026-12-25: detecting any tablet

- The game only looks for 056a:0301, so other tablets can't be found. osu-framework already contains OpenTabletDriver's
  definitions (363 tablets, 264 VID:PID pairs, 16 vendors) and its detection works on an `IDeviceHub` / `IDeviceEndpoint`
  pair, which can be implemented on top of the host's usb:hs code: then detection, start-up reports and parsing are OTD's.
- **usb:obsv** (usb.gen2, 3 sessions, 5 system programs may use it) lists interfaces without acquiring them: root cmd 0 ->
  IHostObserverSession; cmd 0 event (copy handle), cmd 1 GetInterfaceCount (raw 0x1c filter -> u32), cmd 2
  GetInterfaceProfile (raw 0x1c filter, buffer attr 0x22 = Out|HipcAutoSelect, 0x128 each -> u32 count). Same profile and
  same filter code (0x54480) as usb:hs; an all-zero filter matches everything. Read from the code; **works on
  hardware** (usb-list-1: 15 interfaces, the dock, Bluetooth and the CTL-671's two among them; no crash).
- **The user's tablets as usb:obsv lists them** (named by `tools/match-tablets.py`; the user confirmed the CTH-670):
  056a:0301 CTL-671; 056a:00df CTH-670; 056a:0374 CTL-4100 (one interface, 192-byte reports over mps 64, no start-up
  report); 056a:030e CTL-480 (three interfaces); 28bd:0930 XP-Pen Deco Fun XS (three interfaces, start-up output report
  `02 b0 04` through interrupt OUT endpoint 0x03).
- **In the game (built, not run yet):** `lx/host/lx_tablet.c` now takes all HID interfaces of the first device whose
  VID:PID OpenTabletDriver knows and offers descriptors, feature/output reports, strings and input reports;
  `OunsuDeviceHub` in osu-framework presents them to OpenTabletDriver, and osu!'s own OpenTabletDriverHandler is back in
  place of the CTL-671-only one. Presence is checked with usb:obsv instead of cmd 9. A device is given back with
  ResetDevice + waiting for its new id. New on hardware: several interfaces at once, reports over several packets,
  interrupt OUT, resetting a tablet. String descriptors aren't refused by the sysmodule (only device and configuration
  descriptors are: 0x72610), but none of these tablets needs one.
- **usb:obsv always writes 0 as the interface id** (0x7fb1c), so it can't tell devices apart (tablets-game-1/2: every
  tablet after the first one was ignored). The u32 at +0x10 can: a serial number per enumeration (0x4f9a0), the same for
  a device's interfaces and in both services. Opening a client session for a device enumerates it again, and so does
  closing it: +1 each (tablets-game-3 compared with the number from before and dropped the tablet in a loop).
- **Run tablets-game-4 (2026-12-25): all five tablets detected by name, swapped while the game ran**, each with pen
  reports: CTL-671, CTL-480 (3442 reports; three interfaces), CTL-4100 (13590; 192-byte reports over 64-byte packets),
  CTH-670 (2848), XP-Pen Deco Fun XS (3366; start-up report through interrupt OUT accepted). Switching the tablet off
  and on in the settings works: ResetDevice, enumerated again after 300 ms, opened again. Clean exit, tablet given back.
  The user: aim as expected on all of them, and tapping clicks on the four with normal firmware (the CTL-671's has no
  pen tap).

## 2026-12-25: keyboards read directly in the game (built, not run yet)

- `lx/host/lx_usb.c` now has the usb:hs/usb:obsv part of the tablet code, with one thread per device; `lx_tablet.c` and
  the new `lx_rawkeys.c` (ABI 12) are its two users and share the one usb:hs session. Setting "Read the keyboard
  directly", off by default.
- Only interface class 03/01/01 of one keyboard is taken, which is what usbhs-rate proved with one keyboard. Left to
  hid: devices with a boot mouse interface (03/01/02) as well, and tablets OpenTabletDriver knows.
- Reports are read by their report descriptor (`lx_hid_keys.h`: key bitmaps and key code lists, report ids).
  `tools/test-hid-keys.c` runs it on a PC with a real key bitmap descriptor, the boot layout and damaged descriptors.
- Each change of the held keys is queued, and the shim turns every one into key events, so a press and release between two
  polls isn't lost. The log gives the changes, those within 7 ms of the last one and the time until the game read them.
- Untested: a tablet and a keyboard at the same time, other keyboards, sleep, giving back on switching off.
- **Run rawkeys-game-1 (2026-12-25): works, a keyboard and a tablet at the same time.** 544 key changes, 18 of them
  within 7 ms of the last one (shortest 621 us); the game read them 513 us after arrival on average, 993 us at most (a
  second, short stretch: 3366 us at most). The tablet sent 200031 reports meanwhile. Switching the setting off gave the
  keyboard back without a replug (enumerated again after 300 ms, hid: connected); the exit reset and closed it the same
  way. The user tested typing, a map and the keyboard after the exit: all fine. Not tested yet: other
  keyboards, sleep.
- **Run rawkeys-game-2 (2026-12-25): unplugging and replugging the keyboard while it is read directly works**, twice in
  one run (794 key changes after the second time; the user: works perfectly). Open: at the exit, right after the tablet
  was given back, the keyboard was no longer listed under its instance ("a transfer never finished", "gone, nothing to
  give back"), so it got no reset. Either it was unplugged at that moment or something enumerated it again, perhaps the
  tablet's reset; rawkeys-game-1 closed normally with the same two devices. If a keyboard is ever dead after an exit,
  look here first.
- **The keyboard was not unplugged at the end of rawkeys-game-2** (the user), so the system enumerated it again by itself.
  At the start of runs 2 and 3 its instance number also changed while the tablet was being opened: opening or giving back
  the tablet probably does it (not proven). "A transfer never finished" was wrong: `pipe_cancel` didn't look for the
  finished read when the cancel was refused. Fixed; at the exit the keyboard is now given back first, alone, and a device
  that is listed again by itself is let go only once it is back.
- **Run rawkeys-game-3 (2026-12-25, no cable touched, 171 s):** no dropout, 1557 key changes (30 within 7 ms of the last
  one, shortest 592 us), read by the game after 499 us on average, 984 us at most. Exit: keyboard given back, then the
  tablet, both normally. Open: rawkeys-game-2 lost the keyboard twice within about 10 s; whether both were the user's
  unplugging isn't known. The log now says when a device was lost and for how long.
- **Run keyboards-game-1 (2026-12-25): two more keyboards read directly**, three in all, swapped while the game ran; the
  user: all work perfectly. These two have a boot interface with 8-byte reports (6 keys) instead of a key bitmap. With one
  of them hid still says "connected" while we have that interface, so it probably keeps another one of the same keyboard,
  whose keys the shim adds. Shortest gaps between changes 940 us and 5982 us. Given back normally at the exit. Not tested
  yet: sleep, a receiver for keyboard and mouse.
