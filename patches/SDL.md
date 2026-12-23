# SDL (`src/native/SDL`)

Upstream: [libsdl-org/SDL](https://github.com/libsdl-org/SDL) main, the commit `ppy.SDL3-CS` 2026.1217.0 is generated from, base in `SDL.base` (`b733aef`), **unmodified**
(`SDL.diff` is empty).

**SDL's own `CLAUDE.md` forbids AI-generated code in SDL.** Anything the port needs from SDL goes into the port's own
shims instead (`--wrap` plus SDL's public API, in `console/osu-game/shim/`):

- Video: SDL's stock offscreen driver. The display goes through Vulkan on the console's window (see `osu-framework.md`).
- Audio: osu!'s mixer output is taken from SDL's audio stream calls (`--wrap=SDL_OpenAudioDeviceStream` and friends) by
  `shim/lx_audio_out.c` and played through the host's audout (`lx/host/lx_audio.c`). SDL itself runs its dummy driver
  (`SDL_AUDIO_DRIVER=dummy`).
- Input: `shim/lx_input.c` wraps `SDL_PumpEvents`, reads the controllers, touchscreen, keyboard and mouse through the
  host (`lx/host/lx_input.c`) and pushes ordinary SDL events.

`sh tools/build-native.sh sdl` builds it with the musl toolchain as a static library (`SDL_UNIX_CONSOLE_BUILD`: no X11
or Wayland) into `build-lx/libSDL3.a`.

## Restoring

```sh
git -C src/native/SDL checkout -f b733aef37d2f4f48d201a2a98603160dde8b797e
sh tools/build-native.sh sdl
```
