# Building

[简体中文](building.zh.md)

Works on a Mac, and on Ubuntu 24.04: that is how GitHub builds every change (`.github/actions/parts/action.yml` has the packages it needs).

**Needed:** clang, LLVM's linker (Rust's `rust-lld` or the NDK's `ld.lld`), `glslangValidator`, Python 3, JDK 21, the Android SDK (platform 37) and NDK, Docker. For Mesa also meson, ninja, bison 3 (macOS' own is too old), flex, and Python 3.10 or later with mako and pyyaml (without them meson says that Python itself is missing). Paths that differ go into `local.env` (not in git), see the head of `tools/env.sh`.

Once:

1. `sh tools/sysroot.sh` puts the headers for HarmonyOS' side into `build/sysroot`.
2. `MESA=GIT_CHECKOUT sh drivers/mesa/mesa.sh` builds Turnip and OpenGL ES (`build/vulkan.tu.so`, `build/gles`). The commit is named in the script.
   `MESA=GIT_CHECKOUT sh drivers/mesa/mesa.sh venus` separately builds an experimental musl Venus ICD (`build/vulkan.venus.so`) with pinned venus-protocol 1.1.3 and libdrm 2.4.125. The regular GitHub Build workflow verifies it in the APK; the signed Release workflow leaves it out. The guest requires an accessible `virtio_gpu` render node at `/dev/dri/renderD128` and waits for Android's buffer release instead of exporting KGSL or Kbase display fences. Native-buffer import and first-frame presentation still need device validation.
3. `sh drivers/mali/mali.sh` fetches Mesa and the patches for Arm's kernel driver at the commits named in it, and builds PanVK (`build/vulkan.mali.so`). On Linux only; the packages it needs are in `.github/actions/parts/action.yml`.
4. `sh chip/build.sh` fetches OpenHarmony's sources and builds the security chip (`build/chip`). The commits are in `chip/sources.txt`; `REF=master` takes the newest instead. No firmware is needed: the names of HarmonyOS' functions in `chip/names.txt` are enough for the linker.

Then:

* `sh build.sh all` builds runtime, drivers, Android's side and the app, runs the tests, and leaves `build/droidmony.apk`.
* `sh build.sh` is enough when only `app/`, `shared/`, `overlay/` or `tools/` changed.

`VARIANT=debug sh build.sh` makes one whose files `adb shell run-as moe.n4tsu.ash` can read. Do not give that one to others.

**The key.** The first local build makes `build/debug.jks`. Another one is named by `DROIDMONY_KEY`, `DROIDMONY_KEY_ALIAS` and `DROIDMONY_KEY_PASS_FILE`, a file with nothing but the passphrase; `VARIANT=debug` never uses it. Android accepts an update only with the same key; with another one the app has to be removed first, and every container goes with it. The main/manual GitHub Build therefore requires repository secrets `DROIDMONY_CI_KEY` (base64-encoded JKS) and `DROIDMONY_CI_KEY_PASS`; its APK can be installed with `adb install -r` without losing containers. Create that key once with alias `droidmony`, keep the JKS private, and add its base64 bytes and passphrase as those two encrypted repository secrets. For example: `keytool -genkeypair -keystore droidmony-ci.jks -storepass CHANGE_ME -keypass CHANGE_ME -alias droidmony -keyalg RSA -keysize 2048 -validity 9000 -dname CN=Droidmony`, then put `base64 -w0 droidmony-ci.jks` into `DROIDMONY_CI_KEY` and the same passphrase into `DROIDMONY_CI_KEY_PASS` in the repository's Settings > Secrets and variables > Actions page. PR checks and the reusable build called by Release deliberately keep their temporary key. How a release is made: [releasing.md](releasing.md).

## Tests
* `sh tests/display.sh` uses the NDK and adb to test display registration, buffer allocation and frame fences on an Android phone. It needs no firmware or installed app. The Android handler acknowledges the frame without a visible surface, so this checks the display protocol only.
* `sh tests/display-sync.sh` uses a simulated Android peer on Linux to check the synchronous Virtio display handshake, acknowledgement and failure cases. It does not test Android's actual release fences.
* After `sh drivers/build.sh`, `sh tests/venus-smoke.sh` cross-builds `build/tests/venus-smoke`. Run it inside the HarmonyOS guest with the experimental Venus build, not in `adb shell`. It checks the guest Vulkan loader, device creation, a real Android display buffer import, a GPU clear and a sync-file. It does not present to the display. For first-frame acceptance, also start HarmonyOS normally and confirm that the home screen appears and `render_service` stays up; `first picture` in the Android log shows that native display code received a frame, not that the frame was visible. With Kernarium/KosmicKrisp on Apple, the host side must carry Kernarium's dependency-closed virglrenderer series plus its Mesa KosmicKrisp queue-foreign/DRM-modifier series: the host must expose `VK_EXT_external_memory_host`, bridge HOST3D shared memory through guest dma-bufs, advertise `VK_EXT_queue_family_foreign`, and provide Metal scanouts. The guest ICD cannot manufacture those host capabilities. Use the full host series rather than cherry-picking only the final bridge patches; key entries include `venus-use-truthful-Apple-external-memory-capabilities`, `venus-bridge-host-memory-through-guest-dma-bufs`, `venus-present-native-Metal-scanouts`, `util-allocate-anonymous-shared-files-on-Darwin`, and `kosmickrisp-advertise-VK_EXT_queue_family_foreign`.
* `tests/dev.cc` additionally probes `/dev/dri/renderD128` and the existing release-fence path when run inside a guest. Virtio still requires a real completion fence; a generic eventfd is not a substitute.
* `./gradlew :shared:jvmTest` (part of `build.sh`). `DROIDMONY_SIGNER=hap-sign-tool.jar` also checks signed HAPs with OpenHarmony's own tool, `DROIDMONY_HAP=FILE` with a real package.
* `sh tools/try.sh UPDATE.zip DIR` makes a HarmonyOS out of an update package on the computer, with the code that runs on the phone.
* `sh tools/licenses.sh` after changing a dependency: is every library on the app's page of licences?
* `tests/` holds small programs for the runtime, each with its use in its head.
* After `sh drivers/build.sh`, run `sh tests/blur.sh` and copy `build/tests/blur` into the running guest. Run it there to check the HPS descriptor set limit, scaling, both blur axes and reuse of larger work images. The timings include queue submission and waiting for the GPU, excluding upload and readback.

## Folders
| Folder | What |
|---|---|
| `app/` | the Android app: pages, the screen HarmonyOS runs in, recovery |
| `shared/` | the app's logic without Android (firmware, containers, HAP signing), with tests |
| `native/` | Android's side of screen, sound, video, camera and terminal; reader of firmware images |
| `runtime/` | the kernel's parts: system calls, binder, paths, devices, network |
| `drivers/` | HarmonyOS' side of the hardware, and the patch for Mesa |
| `protocol/` | what `native/` and `drivers/` say to each other |
| `chip/` | the security chip as software |
| `overlay/` | files laid over a firmware's |
