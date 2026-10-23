package com.example.ceyx;

import android.graphics.PixelFormat;
import android.hardware.HardwareBuffer;
import android.media.Image;
import android.media.ImageReader;
import android.media.ImageWriter;
import android.os.Handler;
import android.os.Looper;
import androidx.annotation.NonNull;
import io.flutter.embedding.engine.plugins.FlutterPlugin;
import io.flutter.plugin.common.MethodCall;
import io.flutter.plugin.common.MethodChannel;
import io.flutter.view.TextureRegistry;
import java.util.HashMap;
import java.util.Map;

/**
 * Android half of the display-surface texture bridge (channel "ceyx/display_surface", see
 * plugin/lib/src/display_surface.dart).
 *
 * <p>Flutter takes Android external textures as {@link Image} objects ({@link
 * TextureRegistry.ImageTextureEntry#pushImage}), and an Image over a GPU buffer can only come
 * from an ImageReader. Each registered surface therefore owns an ImageWriter feeding an
 * ImageReader: the plugin dequeues an Image, hands its HardwareBuffer to native (which imports
 * it into Vulkan as the surface image), and on frameAvailable queues the written Image and
 * pushes it to the engine, then binds the next buffer.
 */
public final class CeyxDisplayPlugin implements FlutterPlugin, MethodChannel.MethodCallHandler {
  // One Image held by the engine, one pending in the texture entry, one being written.
  private static final int MAXIMUM_IMAGES = 3;

  private MethodChannel channel;
  private TextureRegistry textures;
  private final Map<Long, Binding> bindings = new HashMap<>();

  // native/src/display/display_surface_vulkan_android.cpp
  private static native int nativeAttachHardwareBuffer(long surface, HardwareBuffer buffer);

  private static native long nativeSurfaceSize(long surface);

  @Override
  public void onAttachedToEngine(@NonNull FlutterPluginBinding binding) {
    // The same library Dart opens through FFI; loading it here registers the JNI methods.
    System.loadLibrary("dng_decoder_native");
    textures = binding.getTextureRegistry();
    channel = new MethodChannel(binding.getBinaryMessenger(), "ceyx/display_surface");
    channel.setMethodCallHandler(this);
  }

  @Override
  public void onDetachedFromEngine(@NonNull FlutterPluginBinding binding) {
    channel.setMethodCallHandler(null);
    for (Binding surfaceBinding : bindings.values()) {
      surfaceBinding.release();
    }
    bindings.clear();
  }

  @Override
  public void onMethodCall(@NonNull MethodCall call, @NonNull MethodChannel.Result result) {
    if (call.method.equals("register")) {
      final Number surface = call.argument("surface");
      final Binding binding = new Binding(surface.longValue(), textures.createImageTexture());
      final String error = binding.bindNextBuffer();
      if (error != null) {
        binding.release();
        result.error("surface_unavailable", error, null);
        return;
      }
      bindings.put(binding.entry.id(), binding);
      result.success(binding.entry.id());
      return;
    }
    final Number textureId = call.argument("textureId");
    final Binding binding = textureId == null ? null : bindings.get(textureId.longValue());
    if (binding == null) {
      result.error("unknown_texture", "No display surface is registered under this id.", null);
      return;
    }
    switch (call.method) {
      case "frameAvailable":
        binding.queueWrittenBuffer();
        reply(result, binding.bindNextBuffer());
        break;
      case "refresh":
        reply(result, binding.bindNextBuffer());
        break;
      case "unregister":
        bindings.remove(textureId.longValue());
        binding.release();
        result.success(null);
        break;
      default:
        result.notImplemented();
    }
  }

  private static void reply(MethodChannel.Result result, String error) {
    if (error == null) {
      result.success(null);
    } else {
      result.error("surface_unavailable", error, null);
    }
  }

  private static final class Binding {
    final long surface;
    final TextureRegistry.ImageTextureEntry entry;
    private ImageReader reader;
    private ImageWriter writer;
    private Image dequeued;
    private int width;
    private int height;

    Binding(long surface, TextureRegistry.ImageTextureEntry entry) {
      this.surface = surface;
      this.entry = entry;
    }

    /** Dequeues a buffer of the surface's current size and attaches it; null on success. */
    String bindNextBuffer() {
      final long size = nativeSurfaceSize(surface);
      final int surfaceWidth = (int) (size >>> 32);
      final int surfaceHeight = (int) size;
      if (surfaceWidth <= 0 || surfaceHeight <= 0) {
        return "The display surface handle is invalid.";
      }
      if (reader == null || surfaceWidth != width || surfaceHeight != height) {
        closeQueues();
        reader =
            ImageReader.newInstance(
                surfaceWidth,
                surfaceHeight,
                PixelFormat.RGBA_8888,
                MAXIMUM_IMAGES,
                HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE | HardwareBuffer.USAGE_GPU_COLOR_OUTPUT);
        reader.setOnImageAvailableListener(
            imageReader -> {
              final Image image = imageReader.acquireLatestImage();
              if (image != null) {
                entry.pushImage(image);
              }
            },
            new Handler(Looper.getMainLooper()));
        writer = ImageWriter.newInstance(reader.getSurface(), MAXIMUM_IMAGES);
        width = surfaceWidth;
        height = surfaceHeight;
      }
      if (dequeued != null) {
        dequeued.close();
      }
      dequeued = writer.dequeueInputImage();
      try (HardwareBuffer buffer = dequeued.getHardwareBuffer()) {
        final int attached = nativeAttachHardwareBuffer(surface, buffer);
        return attached == 0 ? null : "Attaching the buffer failed with code " + attached + ".";
      }
    }

    /** Hands the written buffer to the reader, whose listener pushes it to the engine. */
    void queueWrittenBuffer() {
      if (dequeued == null) {
        return;
      }
      writer.queueInputImage(dequeued);
      dequeued = null;
    }

    void release() {
      entry.release();
      closeQueues();
    }

    private void closeQueues() {
      if (dequeued != null) {
        dequeued.close();
        dequeued = null;
      }
      if (writer != null) {
        writer.close();
        writer = null;
      }
      if (reader != null) {
        reader.close();
        reader = null;
      }
    }
  }
}
