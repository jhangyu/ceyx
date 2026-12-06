# libjxl distribution (Android x86_64, NDK r30) — provenance

Twin of `libjxl-dist-android-arm64-v8a`: same producer, manifest, configure
options and source (libjxl v0.13.0, commit `5a7da83447212fe4900fc29ce97430b881caa67e`,
same submodule pins), NDK 30.0.16248370. Flags, contents and assertions:
`../libjxl-dist-android-arm64-v8a/PROVENANCE.md` (ANDROID_ABI=x86_64 here).

```
python3 native/scripts/build_deps.py build libjxl --platform android \
    --arch x86_64 --android-ndk <NDK r30 root> \
    --dist native/third_party/libjxl-dist-android-x86_64
```

Verified statically only (llvm-readelf Machine X86-64 on every archive member).
Not verified on a device.
