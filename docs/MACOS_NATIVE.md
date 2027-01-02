# macOS ARM64 native renderer (0.4.53+)

The Apple Silicon build now uses the upstream `doa4_native` SDL_GPU Metal renderer
and requires macOS 26 or later (Apple libc++ floating-point charconv support).
Windows and Linux presets are unchanged. No DXIL or Metal Shader Converter
runtime is needed by this renderer.

## Build

Use the SDK repository and commit in `netplay_sdk.txt` and the corresponding
generated sources (or regenerate from your own matching Rev 1 disc files as
described in [BUILDING.md](BUILDING.md)). The fixed SDK compatibility patch is
scoped to the pinned SDK revision and is applied by the macOS workflows:

From the project root, if the SDK compatibility patch has not yet been applied:

```sh
git -C out/sdk-source/rexglue-sdk apply "$PWD/patches/rexglue-b6fa242d-macos-native-compat.patch"
```

Install CMake, Ninja, Xcode 26+ and the Vulkan SDK version required by the
pinned upstream SDK. The Vulkan SDK is a build dependency; the native SDL
Metal-only release does not distribute the Vulkan loader or shader converter.

```sh
# From the project root, with the Vulkan SDK environment initialized:
cmake --preset mac-arm64-metal
cmake --build --preset mac-arm64-metal --target doa4_spirv_compiler_test dead_or_alive_4
out/build/mac-arm64-metal/doa4_spirv_compiler_test
./tools/run_macos.sh
```

The `mac-arm64-metal` preset includes rollback and the built-in online server
configuration. To run offline, use `./tools/run_macos.sh --offline`.
The `mac-arm64-release` preset (with explicit `REXSDK_DIR`) remains available
for offline native renderer verification.

The release workflow stages only the executable and required native runtime
libraries, verifies Mach-O architecture, bundled dependencies, and archive
checksums. It does not include generated game code, game files or user data.

## Regression tests

Run the shader compiler test above and the standalone repeated Darwin write-watch
test:

```sh
bash tests/macos/run_repeated_write_watch.sh 512
```

The previous Mac renderer notes in [MACOS_METAL.md](MACOS_METAL.md) describe the
older ReXGlue Metal translation backend, not the new SDL_GPU renderer.
