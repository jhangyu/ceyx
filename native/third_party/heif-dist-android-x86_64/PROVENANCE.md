# HEIF distribution (Android x86_64, NDK r30 cross-compile) — provenance

Twin of `heif-dist-android-arm64-v8a`: same producer, same manifest, same
configure options, same versions. Only the ABI differs. Full rationale,
flag set and assertion description: `../heif-dist-android-arm64-v8a/PROVENANCE.md`.

```
python3 native/scripts/build_deps.py build heif-stack \
    --platform android --arch x86_64 \
    --android-ndk <NDK r30 root> \
    --dist native/third_party/heif-dist-android-x86_64
```

Versions and NDK revision are recorded in `.pins` (libheif 1.23.7, libde265 1.1.3,
kvazaar 2.3.2, aom 3.15.3, NDK 30.0.16248370). ABI vocabulary and API level
(`android-24`) come from `native/deps/arch_map.toml [x86_64]`.
Verified statically only: `llvm-readelf -h` Machine is X86-64 for libheif.so and
libde265.so. Not verified on a device.
