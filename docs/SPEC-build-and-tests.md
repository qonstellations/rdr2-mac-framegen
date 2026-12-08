# Spec: `build-and-tests`

## Objective

Provide a deterministic, warning-clean (`-Wall -Wextra -Werror` on project code) cross-compilation build and a host-runnable ASan/UBSan test harness + GitHub Actions CI that exercises the **actual pure-logic production C/C++ files** rather than duplicate stubs.

## Tech Stack

- Cross-compiler: `mingw-w64` (`x86_64-w64-mingw32-gcc`, `x86_64-w64-mingw32-g++`)
- External build dependencies: NVIDIA Streamline SDK `v2.14.16` headers (`-isystem ../streamline/src/include`), Dear ImGui `v1.91.9` (`-isystem ../imgui -isystem ../imgui/backends`)
- Host test compiler: `clang` / `gcc` + `clang++` / `g++` with `-fsanitize=address,undefined`
- CI: GitHub Actions (`macos-latest` or `ubuntu-latest`)

## Commands

```sh
./src/build.sh
./tests/run_tests.sh
```

## Project Structure

```text
tests/
  run_tests.sh        -> compiles & executes host tests with ASan/UBSan (-Wall -Wextra -Werror)
  test_stability.cpp  -> directly links src/pure_ring.c, pure_rtv.c, pure_logcache.c, pure_fifo.c, config.c
  test_fsr2_abi.c     -> compiles FfxDispatch20/21 layout checks with -fshort-wchar (2-byte wchar_t!)
  test_dynamic_fg.cpp -> added by dynamic-fg-and-flick (links src/pure_dynamic_fg.c)
  test_camera_math.cpp-> added by camera-and-fidelity (links src/pure_camera.c)
.github/workflows/
  ci.yml              -> fetches Streamline v2.14.16 + ImGui v1.91.9, runs tests/run_tests.sh & src/build.sh
```

## Design Requirements

1. **Compiler Warning Policy (`src/build.sh`):**
   - Compile all project `src/*.c` and `src/*.cpp` with `-Wall -Wextra -Werror`.
   - Include upstream Streamline and Dear ImGui headers via `-isystem` and compile `imgui*.cpp` without `-Werror` so upstream third-party warnings never fail builds.
2. **Shared Production Units (No Mock Duplication):**
   - `pure_ring.c`, `pure_rtv.c`, `pure_logcache.c`, `pure_fifo.c`, `pure_dynamic_fg.c`, and `pure_camera.c` contain zero `<windows.h>`/`<d3d12.h>` includes (only `<stdint.h>`, `<stddef.h>`, `<stdbool.h>`, `<math.h>`, `<string.h>`).
   - Both `version.dll` (`src/build.sh`) and `tests/run_tests.sh` compile those exact `.c` files.
3. **`wchar_t` ABI Safety (`test_fsr2_abi.c`):**
   - Host test `test_fsr2_abi.c` MUST pass **`-fshort-wchar`** so `sizeof(wchar_t) == 2` matches Windows x64 (`FfxRes21::name[64]` = 128 bytes), AND verify `mingw-w64` cross-compile checks identical `_Static_assert` offsets in `upscaler_fsr2.c` against AMD's FSR 2.0/2.1 struct definitions.
4. **Test Coverage Scope:**
   - `test_stability.cpp`:
     - `pure_logcache`: 250+ unique hashes from concurrent threads (wrapped by test mutex matching `SRWLOCK` contract) -> zero hangs, cap at 3 logs per seen slot, overflow flag triggers once without unthrottled spam.
     - `pure_rtv`: `h == 0` rejection, collision probing, and 65,536-slot saturation evicting oldest `seq` without overwriting active neighbors.
     - `pure_ring`: `ULONG` index wrap-around and `snprintf` truncation clamping (`> 200` byte strings).
     - `pure_fifo`: interleaved `push(N), push(N+1), pop() -> N, pop() -> N+1` ordering and drain on resize.
     - `config`: float (`dlss_fov=67.5`), `#` comment lines, out-of-range clamping, and legacy `framegen=0/1` fallback parsing.

## Boundaries

- **Always:** Run `./tests/run_tests.sh` before finishing any edit; keep `version.dll` statically linked (`-static -fno-threadsafe-statics`).
- **Ask first:** Upgrading pinned Streamline (`v2.14.16`) or Dear ImGui (`v1.91.9`).
- **Never:** Silence warnings with casts or remove assertions to make CI pass; duplicate production algorithms inside `tests/`.

## Success Criteria

- `./tests/run_tests.sh` passes under ASan + UBSan with zero warnings/leaks in `<5s`.
- `./src/build.sh` compiles all `src/` files with `-Wall -Wextra -Werror` and produces `src/version.dll`.
- `.github/workflows/ci.yml` executes both scripts on push/PR.

## Open Questions

- Should we install `mingw-w64` and clone `streamline/` + `imgui/` locally during Phase 4 implementation so local `./src/build.sh` verification runs before pushing?
