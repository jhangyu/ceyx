# libwebp distribution (Android x86_64, NDK r30) — provenance

Twin of `libwebp-dist-android-arm64-v8a`: same producer, manifest, configure
options and source (libwebp 1.6.0, SHA-256 in `.pins`), NDK 30.0.16248370.
Flags, contents and assertions: `../libwebp-dist-android-arm64-v8a/PROVENANCE.md`.

```
python3 native/scripts/build_deps.py build libwebp --platform android \
    --arch x86_64 --android-ndk <NDK r30 root> \
    --dist native/third_party/libwebp-dist-android-x86_64
```

Verified statically only (llvm-readelf Machine X86-64). Not verified on a device.
