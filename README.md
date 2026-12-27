# pcrecomp-wasm

This repository is a minimal fork of [sp00nznet/pcrecomp](https://github.com/sp00nznet/pcrecomp) that carries the Emscripten/WebAssembly runtime fixes, generic host hooks, Win32 HLE additions, and multi-code-section lifter support needed by [babelthuap/civ3-wasm](https://github.com/babelthuap/civ3-wasm).

Game-specific browser code (the demand-paged HTTP-Range/OPFS VFS, `<video>` Bink bridge, and `<audio>` Miles MP3 bridge) lives in `civ3-wasm/src/web/`, not here. This fork exists only until the generic changes below can be reviewed and merged upstream into `sp00nznet/pcrecomp`, after which it can be retired.

See [babelthuap/civ3-wasm](https://github.com/babelthuap/civ3-wasm) and upstream [sp00nznet/pcrecomp](https://github.com/sp00nznet/pcrecomp) for more information.

## Diffs from Upstream `sp00nznet/pcrecomp` (`a21419f`)

Total delta: **17 files** (`+1,780 / -202` lines) across `runtime/win32hle/`, `runtime/recomp32/`, and `tools/lift/`.

### Browser Presenter & GDI Graphics
- **`runtime/win32hle/screen.c`**: Adds generic browser presenter callbacks (`hlePresent`, `hlePresentRect`, `hleMenu`, `hlePopupMenu`) supporting both 16-bpp and 32-bpp surfaces plus dirty-rect uploads via a 4-slot ring buffer (keeping fallbacks to upstream's `ra2Present`/`ra2Menu`/`ra2PopupMenu`). Also adds `hle_screen_is_video_thread()`, throttled pump/mid-draw presents, a 64-bit HiDPI coordinate overflow fix, and guards SDL's `Alt+Enter` fullscreen toggle under `#ifndef __EMSCRIPTEN__`.
- **`runtime/win32hle/gdidc.c` & `module.c`**: Adds dirty-rect tracking (`hle_gdi_window_take_dirty`), clipped fast paths in `blt()` and `rectfill()`, a 64K-entry RGB565→BGRX LUT, an RGB555 `mix()` fix, `TransparentBlt` (`msimg32`), and a minimal `gdiplus` flat API (`GdiplusStartup`, graphics/pen lifecycle, `GdipDrawLineI`).

### Audio & Multimedia I/O
- **`runtime/win32hle/winmm.c`**: Implements buffered `mmio*` window state (`mmioSetBuffer`, `mmioGetInfo`, `mmioSetInfo`, `mmioAdvance`, position sync across read/seek/descend/ascend) to fix streaming WAV playback buzz/RIFF-header glitches. Replaces per-`timeSetEvent` detached thread creation with a single persistent timer worker thread (fixing timer IDs `0`/`97`, self-kill return status, and periodic catch-up bursts).
- **`runtime/win32hle/dsound.c`**: Improves `play_at` cursor interpolation and audio-feeder timing, wraps `off == b->bytes` to `0` in `b_Lock()` with diagnostic logging for invalid/long-playing buffers, and wires generic out-of-heap stream control hooks (`hle_dsound_ext_ctl`, `hle_dsound_ext_probe`, `hle_dsound_bind_music`) with overflow-safe bounds checks in `b_Unlock()`.

### Threading, Memory & Waits
- **`runtime/win32hle/host_lite.c` & `guest_mem.c`**: Adds `pthread_key_t` destructors to free per-thread `GUEST_STACK`, TIB, static TLS, and 256 KiB scratch buffers on thread exit. Replaces spin-polling lock handoff with `emscripten_futex_wait`/`wake` on Emscripten. Raises `WASM_MAX_RES` to `4096`, adds `hle_vm_stats()`, and wires `hle_on_alloc_fail` reporting on allocation failure.
- **`runtime/win32hle/kernel32.c` & `user32.c`**: Replaces `usleep` busy-polling in waits and message waits with event-driven wakeup (`hle_wait_gen`, `hle_wait_notify`, `hle_wait_sleep_ms`, using futexes on Emscripten and condvars natively). Makes `QueryPerformanceCounter` strictly monotonic. Synthesizes `WM_*BUTTONDBLCLK` for `CS_DBLCLKS` windows and standard controls.

### Files, INI, Path, CRT, EH & Networking
- **`runtime/win32hle/kernel32_ext.c`**: Raises `MAX_VIEWS` from `64` to `2048` (with exhaustion logging), adds `MapViewOfFile` writeback, and implements an in-place deduplicating `WritePrivateProfileStringA` writer.
- **`runtime/win32hle/kernel32_crt.c`**: Ref-counts `thread_arg` across thread exit, adds `CP_UTF8` (`65001`) support in `MultiByteToWideChar`/`WideCharToMultiByte`, and adds minimal `__cdecl` `msvcrt.dll` runtime helpers (`malloc`/`calloc`/`realloc`/`free`, `snprintf`, `qsort`, string/memory functions).
- **`runtime/win32hle/eh32.c`**: Adds `recomp_eh_longjmp` mirroring `runtime/native32/eh32.c`.
- **`runtime/win32hle/wsock32.c`**: Uses the offline Winsock stub on `__EMSCRIPTEN__` alongside `_WIN32`.

### Generic Host Hooks
- **`runtime/win32hle/win32hle.h`, `hle_path.c`, `kernel32.c`, `winmm.c`, `dsound.c`**: Exposes small optional callbacks so downstream browser ports can plug in custom VFS/media backends without patching `pcrecomp`:
  - `hle_set_exe_path(const char *path)` (defaults to upstream's `/opfs/save/ra2` / `/save/ra2` on Emscripten)
  - `hle_path_fast_resolve(const char *path, char *out, size_t cap)`
  - `hle_mmio_open_external(const char *name, uint32_t flags)`
  - `hle_dsound_ext_ctl`, `hle_dsound_ext_probe`, and `hle_dsound_bind_music`

### Lifter & Codegen
- **`tools/lift/drive32.py`**: Adds multi-code-section PE support (discovering, bounding, and lifting functions and jump tables across all code sections rather than only `.text`).
- **`runtime/recomp32/recomp_types.h`**: Adds `RECOMP_CALL_RET` and `RECOMP_ICALL_RET` macros to push an explicit guest return address at call sites that inspect it.

## License

MIT — see [LICENSE](LICENSE).
