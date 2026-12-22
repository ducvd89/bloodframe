# Bloodframe 2.1.0

Frame generation for native Android (Bionic) Vulkan apps. Bloodframe is one shared library,
`libbloodframe.so`, that a host process loads to turn each frame it renders into 2, 3 or 4 frames. The host
hands it real frames as `AHardwareBuffer`s and gets generated frames back as `AHardwareBuffer`s with sync
files, so the host keeps its own presentation.

Three backends sit behind the same C API:

| | **LSFG 3.1** | **LSFG 4.0 (new in 2.1.0)** | **MAKO-FG (experimental, new in 2.0)** |
|---|---|---|---|
| Model | Lossless Scaling Frame Generation 3.1 | Lossless Scaling Frame Generation 4.0 | MAKO-FG V1.24 learned blend + Bloodframe's own motion estimation |
| Needs | Your own `Lossless.dll` (Lossless Scaling, Steam app 993090) | The same, from Lossless Scaling 3.3 or newer | The MAKO-FG V1.24 model files (downloaded separately, SHA-256 checked) |
| Init | `bb_lsfg_init` | `bb_lsfg_init_v2` with `BB_LSFG_BACKEND_LSFG4` | `bb_lsfg_init_v2` with `BB_LSFG_BACKEND_MAKO_EXPERIMENTAL` |
| Formats | RGBA8, RGBA16F | RGBA8, RGBA16F | RGBA8 (SDR) only |
| Precision | FP16 or FP32 SPIR-V from the dll; DXBC translation as the last resort | FP32, translated from the dll's DXBC | FP16 motion analysis, FP32 blend |
| Licence of what it runs | Your Lossless Scaling licence | Your Lossless Scaling licence | CC BY-NC 4.0, non-commercial only |

No backend's model is in this repository or in its builds.

## Tested on

| Device | Backend | Result |
|---|---|---|
| AYN Thor (Snapdragon 8 Gen 2, Adreno 740, Turnip 26.3.0) | LSFG, FP16 | 2× at about 34 real + 34 generated frames/s |
| AYN Thor (Snapdragon 8 Gen 2, Adreno 740, Turnip Gen8 V41) | LSFG 4.0, FP32, sync files | Picture OK in two games (an earlier build, in FP16). In a benchmark, about 10 ms GPU per real frame for 2× at 1920×1080, flow scale 0.65, at the full 680 MHz; see [its cost](#the-lsfg-40-backend) |
| AYN Thor (Snapdragon 8 Gen 2, Adreno 740, Turnip Gen8 V39) | MAKO-FG, `fp16-motion/fp32-blend`, sync files | 2× at 33–34 real + 33–34 generated frames/s at 1920×1080; about 4 ms GPU per real frame; real frames ready about 29 ms after the flip; no CPU waits |
| Oppo Find N5 (Snapdragon 8 Elite, Adreno 830, Turnip Gen8) | LSFG, FP16 and FP32 SPIR-V | Clean. FP16 fixed a ghosting bug (10–40% of generated frames doubled) that the older DXBC translation path had on this GPU |

All results are from a Bloodborne port running on these phones. MAKO-FG was tested on one device only;
Mali and other Adreno generations are untested.

## The MAKO-FG backend

Bloodframe 2.0 includes an independent Android ARM64 Vulkan runtime for the released MAKO-FG V1.24 model.
**It is not the official MAKO-FG runtime and does not use or reproduce it.** The official runtime is only
published as x64/x86 Linux binaries.

What runs:

- **The released learned blend:** MAKO-FG's `transport.spv` and its 211 weights from `weights.bin`, unmodified and checked
  by SHA-256 at initialization. `ops.spv` and `mixture.spv` are kept with the package but not dispatched.
- **Bloodframe's own motion estimation**, written for this backend (`mako/`):
  - a luma pyramid (`luma.comp`);
  - a coarse-to-fine search with subpixel refinement (`flow.comp`), run once per pair of real frames at a
    size set by the flow scale;
  - a 3×3 median against outliers (`smooth.comp`);
  - per-output guidance in the convention the blend shader expects (`guide.comp`).
- **Occlusion:** a visibility prior from the divergence of the motion field. This is a heuristic, not a
  forward–backward consistency check.
- **A static-overlay (HUD) mask** (`mask.comp`). It keeps still HUD elements from being dragged by moving
  scenery.
- **Asynchronous sync.** When the driver supports sync files, `present` returns at once with a sync file
  per output, so nothing waits on the CPU. Up to three batches are in flight.

What it does not do: MAKO-FG's official motion search, thin-object stage, scene-cut logic and motion-reuse
modes (Quality / Balanced / Performance / Extra Performance) are unpublished and not implemented. Repeating
textures, fast reversals, scene cuts and content entering at the frame edge can show artifacts.

Settings:

- `performance=1` narrows the coarse search and skips the last refinement level. This is Bloodframe's own
  mode, not MAKO-FG's Performance mode.
- `flow_scale` (0.25–1.0) sets the motion-analysis resolution.
- `fp16=1` runs the analysis passes in half precision when the device has `shaderFloat16`, otherwise FP32.
  The released blend shader has no half-precision mode.

Environment switches, for testing:

- `BB_MAKO_SYNC=host` forces the blocking CPU-wait path.
- `BB_MAKO_HUD=0` turns off the overlay mask.

**Model licence.** The MAKO-FG model files are **MAKO FG by Eugenio Segala**, licensed
[CC BY-NC 4.0](https://creativecommons.org/licenses/by-nc/4.0/). Their release also passes on the
X4K1000FPS training data's condition: non-commercial research and educational use only. Keep the model's
`LICENSE` with it, credit the author, and do not use it commercially. Bloodframe's own code stays MIT;
using or shipping it with these files does not lift the model's restrictions. See the
[model card](https://github.com/eugeniosegala/MAKO/blob/main/engine/docs/mako-fg/MODEL_CARD.md).

Fetch and verify the model:

    python scripts/fetch_mako_model.py --out out/mako-fg

The downloader pins a Hugging Face revision, checks every file against `mako/release.json`, and keeps the
original licence. Host integration, the sync contract and limitations are in
[docs/MAKO_FG_ANDROID.md](docs/MAKO_FG_ANDROID.md).

## The LSFG 3.1 backend

- **Your own `Lossless.dll`.** The shaders are read at run time from the `Lossless.dll` of your own copy of
  Lossless Scaling; the host gives the path (`BbLsfgConfig.dll_path`).
- **Shader sets, in order:**
  1. **FP16 SPIR-V**, when the host asks for it, the dll has the set, and the GPU has `shaderFloat16`.
  2. **FP32 SPIR-V.**
  3. **DXBC (translated)**, for an old dll without SPIR-V sets, a module that fails the checks, or a driver
     that rejects a set at the first context. The fallback holds for the rest of the process.

  `bb_lsfg_shader_set()` reports which set runs and why; `bb_lsfg_precision()` reports half or full.
- **Lossless Scaling 3.3 dropped the SPIR-V sets.** With its `Lossless.dll` (checked with 3.3.0.0), LSFG 3.1
  always runs from the DXBC translation, the path that ghosted on Adreno 830. For the SPIR-V sets, keep the
  dll of an older version.

## The LSFG 4.0 backend

`BB_LSFG_BACKEND_LSFG4` runs the LSFG 4.0 shaders of Lossless Scaling 3.3 or newer (resources 401–432 of the
`Lossless.dll`). It is opt-in: `bb_lsfg_init` still starts LSFG 3.1.

- **How a frame is made.** Motion between two real frames is searched once, in both directions, over an image
  pyramid. Each generated frame is then a single pass, so 3× and 4× cost little more than 2×. A mask of still
  overlays keeps the HUD in place.
- **One model.** `performance` is ignored: the dll has one LSFG 4.0 model, and only as DXBC.
- **`fp16` is ignored**, everything runs in FP32. The shaders do mark what may run in half precision, but on an
  Adreno 740 with Turnip the large ones took two to three times longer that way.
- **Cost.** More than the light LSFG 3.1 model, which `performance=1` selects, but less than the full one. GPU time
  per real frame on an Adreno 740 with Turnip, 2× at 1920×1080 in RGBA16F, worked out for its full 680 MHz:

  | Model | Flow scale | GPU time |
  |---|---|---|
  | LSFG 3.1, light | 0.65 | 3.8 ms |
  | LSFG 3.1, full | 0.65 | 11.6 ms |
  | LSFG 4.0 | 0.65 | 10 ms |
  | LSFG 4.0 | 0.5 | 8.0 ms |
  | LSFG 4.0 | 0.35 | 6.4 ms |
  | LSFG 4.0 | 0.25 | 5.7 ms |

- **`flow_scale`** sets the resolution of the motion search, as for 3.1. The shorter side of the frames times
  the flow scale must be at least 17 pixels.
- **Memory:** about 63 MB of images at 1920×1080 with flow scale 1.0, 28 MB with 0.5.
- **Old dll or old library:** `bb_lsfg_init_v2` returns -1 and says why, so a host can fall back to
  `BB_LSFG_BACKEND_LSFG`.

The pass graph (`framegen/v4.0_src/graph.cpp`) is plain data. `lsfg4-graph-test` checks it on any machine
without a GPU or the dll. On a phone, configure with `-DBLOODFRAME_BUILD_SMOKE=ON`, build
`bloodframe-lsfg4-smoke`, and run it next to `libbloodframe.so`, `libc++_shared.so` and your dll:

    LD_LIBRARY_PATH=. ./bloodframe-lsfg4-smoke ./Lossless.dll

It prints the time of each frame.

## C API

`android/bb_lsfg.h` is the whole interface. Only `bb_lsfg_*` symbols are exported (`android/bb_lsfg.map`):

- **Setup:** `bb_lsfg_init`, or `bb_lsfg_init_v2` to choose the backend.
- **Per frame:** `bb_lsfg_create_context`, `bb_lsfg_present`, `bb_lsfg_wait`, `bb_lsfg_destroy_context`.
- **Teardown:** `bb_lsfg_shutdown`.
- **Reporting:** `bb_lsfg_backend`, `bb_lsfg_shader_set`, `bb_lsfg_precision`, `bb_lsfg_diagnostics`.

Nothing throws; failures return -1 and write a message into the `err` buffer.

- **Same driver as the host.** Bloodframe makes its own `VkInstance` and `VkDevice` through the host's
  `vkGetInstanceProcAddr`, on the host's physical device, so it runs on the driver the process loaded, such
  as a user-supplied Turnip.
- **Not a layer.** Bloodframe is not a Vulkan layer and has no config file: the host decides everything
  through the C API.
- **Compatible with 1.x hosts.** `bb_lsfg_init` and `BbLsfgConfig` are unchanged, so a 1.x host keeps
  running LSFG 3.1. A host opts into LSFG 4.0 or MAKO-FG by resolving `bb_lsfg_init_v2` with `dlsym`.

## Building

Needs the Android NDK (r27 or newer), `git`, `cmake` 3.18 or newer, `ninja`, and a **host**
`glslangValidator` (it compiles the MAKO-FG backend's shaders). This is an arm64-v8a cross build:

    git clone https://github.com/ducvd89/bloodframe.git
    cd bloodframe
    ./build-android.sh --ndk /path/to/android-ndk --api 30 --out out

Arguments:

- `--ndk PATH`: defaults to `$ANDROID_NDK_HOME`, then `$ANDROID_NDK_ROOT`, then the newest NDK under
  `$ANDROID_HOME/ndk`.
- `--api N`: default 30.
- `--out DIR`: default `./out`.
- `--build-dir DIR`, `--jobs N`.

On Windows, use `build-android.ps1 -Ndk C:\path\to\android-ndk`.

The build writes:

- `out/lib/libbloodframe.so`, stripped of debug info and built against the `c++_shared` STL, so ship the
  NDK's `libc++_shared.so` with it;
- the licences in `out/licenses/`.

`docs/MAKO_FG_ANDROID.md` describes the packaging script and the on-device smoke test.

With CMake directly:

    git submodule update --init -- thirdparty/pe-parse thirdparty/volk
    cmake -S . -B build -G Ninja -DBLOODFRAME=ON \
      -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
      -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-30 -DANDROID_STL=c++_shared -DCMAKE_BUILD_TYPE=Release
    cmake --build build --target bloodframe

## Credits and licence

Bloodframe is based on **lsfg-vk 1.0 by PancakeTAS** (MIT), via **GameNative's Android fork by Ragnarok93**
([lsfg-vk-android](https://github.com/Ragnarok93/lsfg-vk-android), MIT). This repository continues that
fork's history: the commits up to `0802cd3` are theirs; later commits are Bloodframe's. The fork's original
README is kept as `README.lsfg-vk-android.md`.

`LICENSE.md` is the fork's MIT licence with a copyright line for Bloodframe's changes, including the
MAKO-FG backend (also MIT). These are linked into `libbloodframe.so`, each under its own licence, and
`build-android.sh` copies their licences next to the library:

- dxbc (PancakeTAS, from DXVK), vendored in `thirdparty/dxbc` at commit 78ab59a because its repository was
  deleted;
- [pe-parse](https://github.com/trailofbits/pe-parse) (Trail of Bits);
- [volk](https://github.com/zeux/volk) (Arseny Kapoulkine).

The MAKO-FG model files are not part of this repository; their licence is described above.

Bloodframe is **not affiliated with Lossless Scaling (THS), lsfg-vk, or MAKO / MAKO-FG**. "Lossless
Scaling" and "MAKO-FG" are named only to say which models the library is compatible with.

## Changes from the Android fork

- **`android/`:**
  - the C API (`bb_lsfg.cpp`, `bb_lsfg.h`) with backend selection;
  - the dll's SPIR-V shader sets (`bb_spirv.cpp`);
  - the MAKO-FG host glue (`bb_mako.cpp`);
  - the CMake target `bloodframe`, which builds everything into one library.

  The fork's Vulkan layer, toml11 and UI are not built.
- **`framegen/`:** the Vulkan instance can come from the host's `vkGetInstanceProcAddr`, SPIR-V 1.0 modules
  are taken unchanged, and `shaderFloat16` is enabled only when the host asks for it. `v4.0_src/` is the LSFG
  4.0 backend.
- **`src/extract/`:** the `Lossless.dll` is read from a path the host sets, and the extractor hands out the
  dll's resources and shader names.
- **`mako/`, new in 2.0:** the independent MAKO-FG runtime, its shaders, and model loading and verification.
