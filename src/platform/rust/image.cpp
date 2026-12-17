#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>

#include <mln/util/image.hpp>

#ifdef __ANDROID__

#include <mutex>

#include <android/bitmap.h>
#include <dlfcn.h>

namespace {

constexpr uint32_t MAX_IMAGE_DIMENSION = 16384;
constexpr uint64_t MAX_IMAGE_ALLOC_BYTES = 512ULL * 1024ULL * 1024ULL;

struct AImageDecoderOpaque;
struct AImageDecoderHeaderInfoOpaque;

struct AndroidImageDecoderApi {
  int (*createFromBuffer)(
    const void* buffer, std::size_t length, AImageDecoderOpaque** outDecoder
  ) = nullptr;
  void (*destroy)(AImageDecoderOpaque* decoder) = nullptr;
  int (*setAndroidBitmapFormat)(AImageDecoderOpaque* decoder, int32_t format) =
    nullptr;
  int (*setUnpremultipliedRequired)(
    AImageDecoderOpaque* decoder, bool required
  ) = nullptr;
  const AImageDecoderHeaderInfoOpaque* (*getHeaderInfo)(
    const AImageDecoderOpaque* decoder
  ) = nullptr;
  int32_t (*getWidth)(const AImageDecoderHeaderInfoOpaque* info) = nullptr;
  int32_t (*getHeight)(const AImageDecoderHeaderInfoOpaque* info) = nullptr;
  int (*decodeImage)(
    AImageDecoderOpaque* decoder, void* pixels, std::size_t stride,
    std::size_t size
  ) = nullptr;

  [[nodiscard]] auto ready() const noexcept -> bool {
    return createFromBuffer != nullptr && destroy != nullptr &&
           setAndroidBitmapFormat != nullptr &&
           setUnpremultipliedRequired != nullptr && getHeaderInfo != nullptr &&
           getWidth != nullptr && getHeight != nullptr &&
           decodeImage != nullptr;
  }
};

auto loadAndroidImageDecoderApi() -> const AndroidImageDecoderApi& {
  static AndroidImageDecoderApi api;
  static std::once_flag once;
  std::call_once(once, [] {
    void* handle = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) return;
    // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
    api.createFromBuffer = reinterpret_cast<decltype(api.createFromBuffer)>(
      dlsym(handle, "AImageDecoder_createFromBuffer")
    );
    api.destroy = reinterpret_cast<decltype(api.destroy)>(
      dlsym(handle, "AImageDecoder_delete")
    );
    api.setAndroidBitmapFormat =
      reinterpret_cast<decltype(api.setAndroidBitmapFormat)>(
        dlsym(handle, "AImageDecoder_setAndroidBitmapFormat")
      );
    api.setUnpremultipliedRequired =
      reinterpret_cast<decltype(api.setUnpremultipliedRequired)>(
        dlsym(handle, "AImageDecoder_setUnpremultipliedRequired")
      );
    api.getHeaderInfo = reinterpret_cast<decltype(api.getHeaderInfo)>(
      dlsym(handle, "AImageDecoder_getHeaderInfo")
    );
    api.getWidth = reinterpret_cast<decltype(api.getWidth)>(
      dlsym(handle, "AImageDecoderHeaderInfo_getWidth")
    );
    api.getHeight = reinterpret_cast<decltype(api.getHeight)>(
      dlsym(handle, "AImageDecoderHeaderInfo_getHeight")
    );
    api.decodeImage = reinterpret_cast<decltype(api.decodeImage)>(
      dlsym(handle, "AImageDecoder_decodeImage")
    );
    // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
  });
  return api;
}

class ScopedAndroidDecoder {
 public:
  ScopedAndroidDecoder(
    const AndroidImageDecoderApi& api_, AImageDecoderOpaque* decoder_
  )
      : api(api_), decoder(decoder_) {}
  ScopedAndroidDecoder(const ScopedAndroidDecoder&) = delete;
  auto operator=(const ScopedAndroidDecoder&) -> ScopedAndroidDecoder& = delete;
  ScopedAndroidDecoder(ScopedAndroidDecoder&&) = delete;
  auto operator=(ScopedAndroidDecoder&&) -> ScopedAndroidDecoder& = delete;
  ~ScopedAndroidDecoder() {
    if (decoder != nullptr) api.destroy(decoder);
  }

  [[nodiscard]] auto get() const noexcept -> AImageDecoderOpaque* {
    return decoder;
  }

 private:
  const AndroidImageDecoderApi& api;
  AImageDecoderOpaque* decoder;
};

}  // namespace

namespace mln {

auto decodeImage(const std::string& encoded) -> PremultipliedImage {
  if (encoded.empty()) {
    throw std::runtime_error("image input is empty");
  }
  const auto& api = loadAndroidImageDecoderApi();
  if (!api.ready()) {
    throw std::runtime_error("Android AImageDecoder is unavailable");
  }

  AImageDecoderOpaque* rawDecoder = nullptr;
  if (
    api.createFromBuffer(encoded.data(), encoded.size(), &rawDecoder) != 0 ||
    rawDecoder == nullptr
  ) {
    throw std::runtime_error("Failed to create Android image decoder");
  }
  ScopedAndroidDecoder decoder{api, rawDecoder};

  const auto* info = api.getHeaderInfo(decoder.get());
  if (info == nullptr) {
    throw std::runtime_error("Failed to read Android image header");
  }
  const int32_t rawWidth = api.getWidth(info);
  const int32_t rawHeight = api.getHeight(info);
  if (rawWidth <= 0 || rawHeight <= 0) {
    throw std::runtime_error("Decoded image has non-positive dimensions");
  }
  const auto width = static_cast<uint32_t>(rawWidth);
  const auto height = static_cast<uint32_t>(rawHeight);
  if (width > MAX_IMAGE_DIMENSION || height > MAX_IMAGE_DIMENSION) {
    throw std::runtime_error("Decoded image exceeds dimension limit");
  }
  const uint64_t byteCount = uint64_t{width} * uint64_t{height} * 4ULL;
  if (byteCount > MAX_IMAGE_ALLOC_BYTES) {
    throw std::runtime_error("Decoded image exceeds allocation limit");
  }

  if (
    api.setAndroidBitmapFormat(
      decoder.get(), ANDROID_BITMAP_FORMAT_RGBA_8888
    ) != 0
  ) {
    throw std::runtime_error("Failed to configure RGBA_8888 image decode");
  }
  (void)api.setUnpremultipliedRequired(decoder.get(), false);

  auto image = PremultipliedImage{{width, height}};
  const std::size_t stride = static_cast<std::size_t>(width) * 4U;
  if (
    api.decodeImage(decoder.get(), image.data.get(), stride, image.bytes()) != 0
  ) {
    throw std::runtime_error("Failed to decode image pixels");
  }
  return image;
}

}  // namespace mln

#else

extern "C" {

struct MlnRustDecodedImage {
  uint32_t width;
  uint32_t height;
  uint8_t* data;
  std::size_t data_len;
  char* error;
};

auto mlnffi_rust_decode_image(const uint8_t* data, std::size_t dataLen)
  -> MlnRustDecodedImage;
void mlnffi_rust_decoded_image_free(MlnRustDecodedImage image);

}  // extern "C"

namespace {

class RustDecodedImage {
 public:
  explicit RustDecodedImage(MlnRustDecodedImage image_) : image(image_) {}
  RustDecodedImage(const RustDecodedImage&) = delete;
  auto operator=(const RustDecodedImage&) -> RustDecodedImage& = delete;
  RustDecodedImage(RustDecodedImage&&) = delete;
  auto operator=(RustDecodedImage&&) -> RustDecodedImage& = delete;

  ~RustDecodedImage() { mlnffi_rust_decoded_image_free(image); }

  [[nodiscard]] auto get() const -> const MlnRustDecodedImage& { return image; }

 private:
  MlnRustDecodedImage image;
};

}  // namespace

namespace mln {

auto decodeImage(const std::string& encoded) -> PremultipliedImage {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto* data = reinterpret_cast<const uint8_t*>(encoded.data());
  auto decoded = RustDecodedImage{
    mlnffi_rust_decode_image(data, encoded.size()),
  };

  const auto& rustImage = decoded.get();
  if (rustImage.error != nullptr) {
    throw std::runtime_error(rustImage.error);
  }

  if (rustImage.data == nullptr) {
    throw std::runtime_error("Rust image decoder returned no pixel data");
  }

  auto image = PremultipliedImage{{rustImage.width, rustImage.height}};
  if (rustImage.data_len != image.bytes()) {
    throw std::runtime_error(
      "Rust image decoder returned mismatched pixel data"
    );
  }

  std::copy_n(rustImage.data, rustImage.data_len, image.data.get());
  return image;
}

}  // namespace mln

#endif
