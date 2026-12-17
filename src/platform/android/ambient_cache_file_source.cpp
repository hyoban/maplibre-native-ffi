#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <mln/actor/scheduler.hpp>
#include <mln/platform/settings.hpp>
#include <mln/storage/database_file_source.hpp>
#include <mln/storage/file_source_request.hpp>
#include <mln/storage/resource.hpp>
#include <mln/storage/resource_options.hpp>
#include <mln/storage/response.hpp>
#include <mln/util/client_options.hpp>
#include <mln/util/compression.hpp>
#include <mln/util/constants.hpp>
#include <mln/util/logging.hpp>
#include <mln/util/platform.hpp>
#include <mln/util/thread.hpp>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mln {
namespace {

constexpr uint32_t kCacheMagic = 0x4D4C5431u;  // "MLT1"
constexpr uint8_t kFlagNoContent = 1u << 0;
constexpr uint8_t kFlagMustRevalidate = 1u << 1;
constexpr uint8_t kFlagCompressed = 1u << 2;
constexpr uint8_t kFlagHasModified = 1u << 3;
constexpr uint8_t kFlagHasExpires = 1u << 4;
constexpr uint8_t kFlagHasEtag = 1u << 5;

#pragma pack(push, 1)
struct EntryHeader {
  uint32_t magic;
  uint8_t flags;
  uint8_t reserved[3];
  int64_t modifiedSec;
  int64_t expiresSec;
  uint16_t keyLen;
  uint16_t etagLen;
  uint32_t dataLen;
};
#pragma pack(pop)

static_assert(sizeof(EntryHeader) == 32, "EntryHeader must be 32 bytes");

struct KeyId {
  uint64_t hi;
  uint64_t lo;
  auto operator==(const KeyId& other) const noexcept -> bool = default;
};

struct KeyIdHash {
  auto operator()(const KeyId& k) const noexcept -> std::size_t {
    return static_cast<std::size_t>(k.lo ^ (k.hi * 0x9E3779B97F4A7C15ull));
  }
};

auto mix64(uint64_t x) noexcept -> uint64_t {
  x ^= x >> 30;
  x *= 0xBF58476D1CE4E5B9ull;
  x ^= x >> 27;
  x *= 0x94D049BB133111EBull;
  x ^= x >> 31;
  return x;
}

auto hash_key(std::string_view key) noexcept -> KeyId {
  uint64_t h1 = 0xCBF29CE484222325ull;
  uint64_t h2 = 0x84222325CBF29CE4ull;
  for (unsigned char c : key) {
    h1 ^= c;
    h1 *= 0x100000001B3ull;
    h2 ^=
      static_cast<uint64_t>(c) + 0x9E3779B97F4A7C15ull + (h2 << 6) + (h2 >> 2);
  }
  return KeyId{mix64(h1 ^ key.size()), mix64(h2 ^ (key.size() << 32))};
}

void append_hex64(std::string& out, uint64_t v) {
  static constexpr char kHex[] = "0123456789abcdef";
  for (int shift = 60; shift >= 0; shift -= 4) {
    out.push_back(kHex[(v >> shift) & 0xFu]);
  }
}

auto parse_hex64(std::string_view s, uint64_t& out) noexcept -> bool {
  if (s.size() != 16) return false;
  uint64_t v = 0;
  for (char c : s) {
    uint64_t nibble = 0;
    if (c >= '0' && c <= '9') {
      nibble = static_cast<uint64_t>(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      nibble = static_cast<uint64_t>(10 + (c - 'a'));
    } else if (c >= 'A' && c <= 'F') {
      nibble = static_cast<uint64_t>(10 + (c - 'A'));
    } else {
      return false;
    }
    v = (v << 4) | nibble;
  }
  out = v;
  return true;
}

auto make_cache_key(const Resource& resource) -> std::string {
  if (resource.kind == Resource::Kind::Tile && resource.tileData) {
    const auto& td = *resource.tileData;
    char coords[64];
    const int n = std::snprintf(
      coords, sizeof(coords), "|%u|%d|%d|%d",
      static_cast<unsigned>(td.pixelRatio), static_cast<int>(td.z), td.x, td.y
    );
    std::string out;
    out.reserve(
      2 + td.urlTemplate.size() + static_cast<std::size_t>(n > 0 ? n : 0)
    );
    out.append("T|");
    out.append(td.urlTemplate);
    if (n > 0) out.append(coords, static_cast<std::size_t>(n));
    return out;
  }
  std::string out;
  out.reserve(3 + resource.url.size());
  out.push_back('R');
  out.push_back(static_cast<char>('0' + static_cast<uint8_t>(resource.kind)));
  out.push_back('|');
  out.append(resource.url);
  return out;
}

auto is_memory_path(const std::string& p) noexcept -> bool {
  return p.empty() || p == ":memory:" || p.starts_with("file::memory:");
}

auto to_seconds(Timestamp ts) noexcept -> int64_t {
  return std::chrono::duration_cast<Seconds>(ts.time_since_epoch()).count();
}

auto from_seconds(int64_t sec) noexcept -> Timestamp {
  return Timestamp{Seconds{sec}};
}

class AmbientTileCache {
 public:
  explicit AmbientTileCache(std::string path) { setPath(std::move(path)); }

  void setPath(std::string path) {
    index_.clear();
    memStore_.clear();
    totalBytes_ = 0;
    invalidatedSeq_ = 0;
    inMemory_ = is_memory_path(path);
    if (inMemory_) {
      rootDir_.clear();
      initialized_ = true;
      return;
    }
    rawDbPath_ = std::move(path);
    rootDir_ = rawDbPath_ + ".tiles";
    initialized_ = false;
  }

  void setReadOnly(bool ro) noexcept { readOnly_ = ro; }

  auto get(const Resource& resource) -> std::optional<Response> {
    ensureInitialized();
    if (maxBytes_ == 0) return std::nullopt;

    const std::string key = make_cache_key(resource);
    if (key.size() > 65000) return std::nullopt;
    const KeyId id = hash_key(key);

    auto it = index_.find(id);
    if (it == index_.end()) return std::nullopt;

    std::string raw;
    if (inMemory_) {
      auto mit = memStore_.find(id);
      if (mit == memStore_.end()) {
        eraseEntry(it);
        return std::nullopt;
      }
      raw = mit->second;
    } else {
      const std::string filePath = entryPath(id);
      const int fd = ::open(filePath.c_str(), O_RDONLY | O_CLOEXEC);
      if (fd < 0) {
        eraseEntry(it);
        return std::nullopt;
      }
      struct stat st{};
      if (
        ::fstat(fd, &st) != 0 ||
        st.st_size < static_cast<off_t>(sizeof(EntryHeader))
      ) {
        ::close(fd);
        ::unlink(filePath.c_str());
        eraseEntry(it);
        return std::nullopt;
      }
      raw.resize(static_cast<std::size_t>(st.st_size));
      std::size_t got = 0;
      while (got < raw.size()) {
        const ssize_t n = ::read(fd, raw.data() + got, raw.size() - got);
        if (n <= 0) break;
        got += static_cast<std::size_t>(n);
      }
      ::close(fd);
      if (got != raw.size()) {
        ::unlink(filePath.c_str());
        eraseEntry(it);
        return std::nullopt;
      }
    }

    Response resp;
    if (!decodeRecord(raw, key, resp)) {
      if (!inMemory_)
        ::unlink(entryPath(id).c_str());
      else
        memStore_.erase(id);
      eraseEntry(it);
      return std::nullopt;
    }

    if (it->second.writeSeq <= invalidatedSeq_) {
      resp.expires = Timestamp{Seconds{0}};
    }
    it->second.accessSeq = ++clock_;
    return resp;
  }

  void put(const Resource& resource, const Response& response) {
    if (readOnly_ || response.error || maxBytes_ == 0) return;
    ensureInitialized();

    const std::string key = make_cache_key(resource);
    if (key.size() > 65000) return;
    const KeyId id = hash_key(key);

    if (response.notModified) {
      auto existing = get(resource);
      if (!existing) return;
      existing->expires = response.expires;
      existing->mustRevalidate = response.mustRevalidate;
      if (response.etag) existing->etag = response.etag;
      if (response.modified) existing->modified = response.modified;
      writeEntry(id, key, *existing);
      return;
    }

    writeEntry(id, key, response);
  }

  auto invalidate() -> std::exception_ptr {
    ensureInitialized();
    invalidatedSeq_ = clock_;
    return nullptr;
  }

  auto clear() -> std::exception_ptr {
    if (readOnly_) return nullptr;
    index_.clear();
    memStore_.clear();
    totalBytes_ = 0;
    invalidatedSeq_ = 0;
    if (!inMemory_ && !rootDir_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(rootDir_, ec);
      initialized_ = false;
    }
    return nullptr;
  }

  auto setMaxSize(uint64_t size) -> std::exception_ptr {
    maxBytes_ = size;
    if (maxBytes_ == 0) {
      return clear();
    }
    ensureInitialized();
    if (totalBytes_ > maxBytes_) {
      evictTo(maxBytes_);
    }
    return nullptr;
  }

 private:
  struct IndexMeta {
    uint32_t bytes;
    uint64_t accessSeq;
    uint64_t writeSeq;
  };

  void ensureInitialized() {
    if (initialized_) return;
    initialized_ = true;
    if (inMemory_ || rootDir_.empty()) return;

    std::error_code ec;
    // Reclaim any legacy SQLite files at the old database path.
    for (const char* suffix : {"", "-journal", "-wal", "-shm"}) {
      std::filesystem::remove(rawDbPath_ + suffix, ec);
    }

    std::filesystem::create_directories(rootDir_, ec);
    for (int shard = 0; shard < 16; ++shard) {
      char sub[4];
      std::snprintf(sub, sizeof(sub), "/%x", shard);
      const std::string shardDir = rootDir_ + sub;
      std::filesystem::create_directories(shardDir, ec);
      DIR* dir = ::opendir(shardDir.c_str());
      if (!dir) continue;
      const int dfd = ::dirfd(dir);
      while (struct dirent* ent = ::readdir(dir)) {
        const std::string_view name{ent->d_name};
        if (name == "." || name == "..") continue;
        if (name.ends_with(".tmp")) {
          ::unlinkat(dfd, ent->d_name, 0);
          continue;
        }
        if (name.size() != 36 || !name.ends_with(".bin")) continue;
        KeyId id{};
        if (
          !parse_hex64(name.substr(0, 16), id.hi) ||
          !parse_hex64(name.substr(16, 16), id.lo)
        ) {
          continue;
        }
        struct stat st{};
        if (::fstatat(dfd, ent->d_name, &st, 0) != 0 || st.st_size <= 0)
          continue;
        const auto sz = static_cast<uint32_t>(st.st_size);
        const auto seq =
          static_cast<uint64_t>(st.st_mtim.tv_sec > 0 ? st.st_mtim.tv_sec : 1);
        if (seq > clock_) clock_ = seq;
        index_[id] = IndexMeta{sz, seq, seq};
        totalBytes_ += sz;
      }
      ::closedir(dir);
    }
    if (totalBytes_ > maxBytes_) {
      evictTo(maxBytes_);
    }
  }

  auto entryPath(const KeyId& id) const -> std::string {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string p;
    p.reserve(rootDir_.size() + 40);
    p.append(rootDir_);
    p.push_back('/');
    p.push_back(kHex[(id.hi >> 60) & 0xFu]);
    p.push_back('/');
    append_hex64(p, id.hi);
    append_hex64(p, id.lo);
    p.append(".bin");
    return p;
  }

  void eraseEntry(
    std::unordered_map<KeyId, IndexMeta, KeyIdHash>::iterator it
  ) {
    if (totalBytes_ >= it->second.bytes)
      totalBytes_ -= it->second.bytes;
    else
      totalBytes_ = 0;
    index_.erase(it);
  }

  static auto decodeRecord(
    const std::string& raw, std::string_view expectedKey, Response& out
  ) -> bool {
    if (raw.size() < sizeof(EntryHeader)) return false;
    EntryHeader hdr{};
    std::memcpy(&hdr, raw.data(), sizeof(EntryHeader));
    if (hdr.magic != kCacheMagic) return false;
    const std::size_t totalNeeded =
      sizeof(EntryHeader) + hdr.keyLen + hdr.etagLen + hdr.dataLen;
    if (raw.size() != totalNeeded) return false;

    const char* ptr = raw.data() + sizeof(EntryHeader);
    if (std::string_view{ptr, hdr.keyLen} != expectedKey) return false;
    ptr += hdr.keyLen;

    if ((hdr.flags & kFlagHasEtag) != 0) {
      out.etag = std::string{ptr, hdr.etagLen};
    }
    ptr += hdr.etagLen;

    out.noContent = (hdr.flags & kFlagNoContent) != 0;
    out.mustRevalidate = (hdr.flags & kFlagMustRevalidate) != 0;
    if ((hdr.flags & kFlagHasModified) != 0) {
      out.modified = from_seconds(hdr.modifiedSec);
    }
    if ((hdr.flags & kFlagHasExpires) != 0) {
      out.expires = from_seconds(hdr.expiresSec);
    }

    if (!out.noContent) {
      if ((hdr.flags & kFlagCompressed) != 0) {
        try {
          out.data = std::make_shared<std::string>(
            util::decompress(std::string{ptr, hdr.dataLen})
          );
        } catch (...) {
          return false;
        }
      } else {
        out.data = std::make_shared<std::string>(ptr, hdr.dataLen);
      }
    }
    return true;
  }

  void writeEntry(
    const KeyId& id, std::string_view key, const Response& response
  ) {
    std::string compressedBuf;
    std::string_view payload{};
    bool compressed = false;
    if (!response.noContent && response.data) {
      if (!response.data->empty()) {
        try {
          compressedBuf = util::compress(*response.data);
          if (compressedBuf.size() < response.data->size()) {
            compressed = true;
            payload = compressedBuf;
          } else {
            payload = *response.data;
          }
        } catch (...) {
          payload = *response.data;
        }
      }
    } else if (!response.data && !response.noContent) {
      // Response without body (e.g. cached 204/404 tile).
    }

    const std::string_view etag =
      (response.etag && response.etag->size() <= 65000)
        ? std::string_view{*response.etag}
        : std::string_view{};

    EntryHeader hdr{};
    hdr.magic = kCacheMagic;
    hdr.flags = 0;
    if (response.noContent || !response.data) hdr.flags |= kFlagNoContent;
    if (response.mustRevalidate) hdr.flags |= kFlagMustRevalidate;
    if (compressed) hdr.flags |= kFlagCompressed;
    if (response.modified) {
      hdr.flags |= kFlagHasModified;
      hdr.modifiedSec = to_seconds(*response.modified);
    }
    if (response.expires) {
      hdr.flags |= kFlagHasExpires;
      hdr.expiresSec = to_seconds(*response.expires);
    }
    if (response.etag && response.etag->size() <= 65000) {
      hdr.flags |= kFlagHasEtag;
      hdr.etagLen = static_cast<uint16_t>(etag.size());
    }
    hdr.keyLen = static_cast<uint16_t>(key.size());
    hdr.dataLen = static_cast<uint32_t>(payload.size());

    const std::size_t recordBytes =
      sizeof(EntryHeader) + hdr.keyLen + hdr.etagLen + hdr.dataLen;
    if (recordBytes > maxBytes_) return;

    if (totalBytes_ + recordBytes > maxBytes_) {
      const uint64_t target =
        maxBytes_ > recordBytes ? ((maxBytes_ - recordBytes) * 9) / 10 : 0;
      evictTo(target);
    }

    std::string blob;
    blob.resize(recordBytes);
    char* dst = blob.data();
    std::memcpy(dst, &hdr, sizeof(EntryHeader));
    dst += sizeof(EntryHeader);
    if (!key.empty()) {
      std::memcpy(dst, key.data(), key.size());
      dst += key.size();
    }
    if (!etag.empty()) {
      std::memcpy(dst, etag.data(), etag.size());
      dst += etag.size();
    }
    if (!payload.empty()) {
      std::memcpy(dst, payload.data(), payload.size());
    }

    if (inMemory_) {
      memStore_[id] = std::move(blob);
    } else {
      const std::string finalPath = entryPath(id);
      const std::string tmpPath = finalPath + ".tmp";
      const int fd =
        ::open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
      if (fd < 0) return;
      std::size_t written = 0;
      while (written < blob.size()) {
        const ssize_t n =
          ::write(fd, blob.data() + written, blob.size() - written);
        if (n <= 0) break;
        written += static_cast<std::size_t>(n);
      }
      ::close(fd);
      if (
        written != blob.size() ||
        ::rename(tmpPath.c_str(), finalPath.c_str()) != 0
      ) {
        ::unlink(tmpPath.c_str());
        return;
      }
    }

    const auto seq = ++clock_;
    if (auto it = index_.find(id); it != index_.end()) {
      if (totalBytes_ >= it->second.bytes)
        totalBytes_ -= it->second.bytes;
      else
        totalBytes_ = 0;
      it->second = IndexMeta{static_cast<uint32_t>(recordBytes), seq, seq};
    } else {
      index_.emplace(
        id, IndexMeta{static_cast<uint32_t>(recordBytes), seq, seq}
      );
    }
    totalBytes_ += recordBytes;
  }

  void evictTo(uint64_t targetBytes) {
    if (totalBytes_ <= targetBytes || index_.empty()) return;
    struct Candidate {
      KeyId id;
      uint64_t accessSeq;
      uint32_t bytes;
    };
    std::vector<Candidate> items;
    items.reserve(index_.size());
    for (const auto& [id, meta] : index_) {
      items.push_back(Candidate{id, meta.accessSeq, meta.bytes});
    }
    std::ranges::sort(items, [](const Candidate& a, const Candidate& b) {
      return a.accessSeq < b.accessSeq;
    });
    for (const auto& c : items) {
      if (totalBytes_ <= targetBytes) break;
      if (!inMemory_) {
        ::unlink(entryPath(c.id).c_str());
      } else {
        memStore_.erase(c.id);
      }
      if (auto it = index_.find(c.id); it != index_.end()) {
        eraseEntry(it);
      }
    }
  }

  std::string rawDbPath_;
  std::string rootDir_;
  bool inMemory_{true};
  bool initialized_{false};
  bool readOnly_{false};
  uint64_t maxBytes_{util::DEFAULT_MAX_CACHE_SIZE};
  uint64_t totalBytes_{0};
  uint64_t clock_{1};
  uint64_t invalidatedSeq_{0};
  std::unordered_map<KeyId, IndexMeta, KeyIdHash> index_;
  std::unordered_map<KeyId, std::string, KeyIdHash> memStore_;
};

}  // namespace

class DatabaseFileSourceThread {
 public:
  explicit DatabaseFileSourceThread(const std::string& cachePath)
      : cache(cachePath) {}

  void request(
    const Resource& resource, const ActorRef<FileSourceRequest>& req
  ) {
    std::optional<Response> offlineResponse =
      (resource.storagePolicy != Resource::StoragePolicy::Volatile)
        ? cache.get(resource)
        : std::nullopt;
    if (!offlineResponse) {
      offlineResponse.emplace();
      offlineResponse->noContent = true;
      offlineResponse->error = std::make_unique<Response::Error>(
        Response::Error::Reason::NotFound, "Not found in ambient cache"
      );
    } else if (!offlineResponse->isUsable()) {
      offlineResponse->error = std::make_unique<Response::Error>(
        Response::Error::Reason::NotFound, "Cached resource is unusable"
      );
    }
    req.invoke(&FileSourceRequest::setResponse, *offlineResponse);
  }

  void setDatabasePath(
    const std::string& path, const std::function<void()>& callback
  ) {
    cache.setPath(path);
    if (callback) callback();
  }

  void forward(
    const Resource& resource, const Response& response,
    const std::function<void()>& callback
  ) {
    cache.put(resource, response);
    if (callback) callback();
  }

  void resetDatabase(const std::function<void(std::exception_ptr)>& callback) {
    auto err = cache.clear();
    if (callback) callback(err);
  }

  void packDatabase(const std::function<void(std::exception_ptr)>& callback) {
    if (callback) callback(nullptr);
  }

  void runPackDatabaseAutomatically(bool) {}

  void put(const Resource& resource, const Response& response) {
    cache.put(resource, response);
  }

  void invalidateAmbientCache(
    const std::function<void(std::exception_ptr)>& callback
  ) {
    auto err = cache.invalidate();
    if (callback) callback(err);
  }

  void clearAmbientCache(
    const std::function<void(std::exception_ptr)>& callback
  ) {
    auto err = cache.clear();
    if (callback) callback(err);
  }

  void setMaximumAmbientCacheSize(
    uint64_t size, const std::function<void(std::exception_ptr)>& callback
  ) {
    auto err = cache.setMaxSize(size);
    if (callback) callback(err);
  }

  void listRegions(
    const std::function<void(expected<OfflineRegions, std::exception_ptr>)>&
      callback
  ) {
    if (callback) callback(OfflineRegions{});
  }

  void getRegion(
    int64_t,
    const std::function<
      void(expected<std::optional<OfflineRegion>, std::exception_ptr>)>&
      callback
  ) {
    if (callback) callback(std::optional<OfflineRegion>{});
  }

  void createRegion(
    const OfflineRegionDefinition&, const OfflineRegionMetadata&,
    const std::function<void(expected<OfflineRegion, std::exception_ptr>)>&
      callback
  ) {
    if (callback) {
      callback(
        unexpected<std::exception_ptr>(std::make_exception_ptr(
          std::runtime_error("Offline downloads disabled.")
        ))
      );
    }
  }

  void mergeOfflineRegions(
    const std::string&,
    const std::function<void(expected<OfflineRegions, std::exception_ptr>)>&
      callback
  ) {
    if (callback) callback(OfflineRegions{});
  }

  void updateMetadata(
    int64_t, const OfflineRegionMetadata& metadata,
    const std::function<
      void(expected<OfflineRegionMetadata, std::exception_ptr>)>& callback
  ) {
    if (callback) callback(metadata);
  }

  void getRegionStatus(
    int64_t,
    const std::function<
      void(expected<OfflineRegionStatus, std::exception_ptr>)>& callback
  ) {
    if (callback) {
      callback(
        unexpected<std::exception_ptr>(std::make_exception_ptr(
          std::runtime_error("Offline downloads disabled.")
        ))
      );
    }
  }

  void deleteRegion(
    OfflineRegion, const std::function<void(std::exception_ptr)>& callback
  ) {
    if (callback) callback(nullptr);
  }

  void invalidateRegion(
    int64_t, const std::function<void(std::exception_ptr)>& callback
  ) {
    if (callback) callback(nullptr);
  }

  void setRegionObserver(int64_t, std::unique_ptr<OfflineRegionObserver>) {}
  void setRegionDownloadState(int64_t, OfflineRegionDownloadState) {}
  void setOfflineMapboxTileCountLimit(uint64_t) {}
  void reopenDatabaseReadOnly(bool readOnly) { cache.setReadOnly(readOnly); }

 private:
  AmbientTileCache cache;
};

class DatabaseFileSource::Impl {
 public:
  Impl(
    const ResourceOptions& resourceOptions_, const ClientOptions& clientOptions_
  )
      : thread(
          std::make_unique<util::Thread<DatabaseFileSourceThread>>(
            util::makeThreadPrioritySetter(
              platform::EXPERIMENTAL_THREAD_PRIORITY_DATABASE
            ),
            "DatabaseFileSource", resourceOptions_.cachePath()
          )
        ),
        resourceOptions(resourceOptions_.clone()),
        clientOptions(clientOptions_.clone()) {}

  auto actor() const -> ActorRef<DatabaseFileSourceThread> {
    return thread->actor();
  }
  void pause() { thread->pause(); }
  void resume() { thread->resume(); }

  void setResourceOptions(ResourceOptions options) {
    const std::scoped_lock lock(resourceOptionsMutex);
    resourceOptions = std::move(options);
  }

  auto getResourceOptions() -> ResourceOptions {
    const std::scoped_lock lock(resourceOptionsMutex);
    return resourceOptions.clone();
  }

  void setClientOptions(ClientOptions options) {
    const std::scoped_lock lock(clientOptionsMutex);
    clientOptions = std::move(options);
  }

  auto getClientOptions() -> ClientOptions {
    const std::scoped_lock lock(clientOptionsMutex);
    return clientOptions.clone();
  }

 private:
  const std::unique_ptr<util::Thread<DatabaseFileSourceThread>> thread;
  mutable std::mutex resourceOptionsMutex;
  mutable std::mutex clientOptionsMutex;
  ResourceOptions resourceOptions;
  ClientOptions clientOptions;
};

DatabaseFileSource::DatabaseFileSource(
  const ResourceOptions& resourceOptions, const ClientOptions& clientOptions
)
    : impl(std::make_unique<Impl>(resourceOptions, clientOptions)) {}

DatabaseFileSource::~DatabaseFileSource() = default;

auto DatabaseFileSource::request(const Resource& resource, Callback callback)
  -> std::unique_ptr<AsyncRequest> {
  auto req = std::make_unique<FileSourceRequest>(std::move(callback));
  impl->actor().invoke(
    &DatabaseFileSourceThread::request, resource, req->actor()
  );
  return req;
}

void DatabaseFileSource::forward(
  const Resource& res, const Response& response, std::function<void()> callback
) {
  if (res.storagePolicy == Resource::StoragePolicy::Volatile) return;
  std::function<void()> wrapper;
  if (callback) {
    wrapper = Scheduler::GetCurrent()->bindOnce(std::move(callback));
  }
  impl->actor().invoke(
    &DatabaseFileSourceThread::forward, res, response, std::move(wrapper)
  );
}

auto DatabaseFileSource::canRequest(const Resource& resource) const -> bool {
  return resource.hasLoadingMethod(Resource::LoadingMethod::Cache) &&
         resource.url.rfind(mln::util::ASSET_PROTOCOL, 0) ==
           std::string::npos &&
         resource.url.rfind(mln::util::FILE_PROTOCOL, 0) == std::string::npos;
}

void DatabaseFileSource::setDatabasePath(
  const std::string& path, std::function<void()> callback
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::setDatabasePath, path, std::move(callback)
  );
}

void DatabaseFileSource::resetDatabase(
  std::function<void(std::exception_ptr)> callback
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::resetDatabase, std::move(callback)
  );
}

void DatabaseFileSource::packDatabase(
  std::function<void(std::exception_ptr)> callback
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::packDatabase, std::move(callback)
  );
}

void DatabaseFileSource::runPackDatabaseAutomatically(bool autopack) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::runPackDatabaseAutomatically, autopack
  );
}

void DatabaseFileSource::put(
  const Resource& resource, const Response& response
) {
  impl->actor().invoke(&DatabaseFileSourceThread::put, resource, response);
}

void DatabaseFileSource::invalidateAmbientCache(
  std::function<void(std::exception_ptr)> callback
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::invalidateAmbientCache, std::move(callback)
  );
}

void DatabaseFileSource::clearAmbientCache(
  std::function<void(std::exception_ptr)> callback
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::clearAmbientCache, std::move(callback)
  );
}

void DatabaseFileSource::setMaximumAmbientCacheSize(
  uint64_t size, std::function<void(std::exception_ptr)> callback
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::setMaximumAmbientCacheSize, size,
    std::move(callback)
  );
}

void DatabaseFileSource::listOfflineRegions(
  std::function<void(expected<OfflineRegions, std::exception_ptr>)> callback
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::listRegions, std::move(callback)
  );
}

void DatabaseFileSource::getOfflineRegion(
  int64_t regionID,
  std::function<
    void(expected<std::optional<OfflineRegion>, std::exception_ptr>)>
    callback
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::getRegion, regionID, std::move(callback)
  );
}

void DatabaseFileSource::createOfflineRegion(
  const OfflineRegionDefinition& definition,
  const OfflineRegionMetadata& metadata,
  std::function<void(expected<OfflineRegion, std::exception_ptr>)> callback
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::createRegion, definition, metadata,
    std::move(callback)
  );
}

void DatabaseFileSource::mergeOfflineRegions(
  const std::string& sideDatabasePath,
  std::function<void(expected<OfflineRegions, std::exception_ptr>)> callback
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::mergeOfflineRegions, sideDatabasePath,
    std::move(callback)
  );
}

void DatabaseFileSource::updateOfflineMetadata(
  int64_t regionID, const OfflineRegionMetadata& metadata,
  std::function<void(expected<OfflineRegionMetadata, std::exception_ptr>)>
    callback
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::updateMetadata, regionID, metadata,
    std::move(callback)
  );
}

void DatabaseFileSource::deleteOfflineRegion(
  const OfflineRegion& region, std::function<void(std::exception_ptr)> callback
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::deleteRegion, region, std::move(callback)
  );
}

void DatabaseFileSource::invalidateOfflineRegion(
  const OfflineRegion& region, std::function<void(std::exception_ptr)> callback
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::invalidateRegion, region.getID(),
    std::move(callback)
  );
}

void DatabaseFileSource::setOfflineRegionObserver(
  const OfflineRegion& region, std::unique_ptr<OfflineRegionObserver> observer
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::setRegionObserver, region.getID(),
    std::move(observer)
  );
}

void DatabaseFileSource::setOfflineRegionDownloadState(
  const OfflineRegion& region, OfflineRegionDownloadState state
) {
  impl->actor().invoke(
    &DatabaseFileSourceThread::setRegionDownloadState, region.getID(), state
  );
}

void DatabaseFileSource::getOfflineRegionStatus(
  const OfflineRegion& region,
  std::function<void(expected<OfflineRegionStatus, std::exception_ptr>)>
    callback
) const {
  impl->actor().invoke(
    &DatabaseFileSourceThread::getRegionStatus, region.getID(),
    std::move(callback)
  );
}

void DatabaseFileSource::setOfflineMapboxTileCountLimit(uint64_t limit) const {
  impl->actor().invoke(
    &DatabaseFileSourceThread::setOfflineMapboxTileCountLimit, limit
  );
}

void DatabaseFileSource::setProperty(
  const std::string& key, const mapbox::base::Value& value
) {
  if (key == READ_ONLY_MODE_KEY && value.getBool()) {
    impl->actor().invoke(
      &DatabaseFileSourceThread::reopenDatabaseReadOnly, *value.getBool()
    );
  } else {
    const std::string message =
      "Resource provider does not support property " + key;
    Log::Error(Event::General, message.c_str());
  }
}

void DatabaseFileSource::pause() { impl->pause(); }
void DatabaseFileSource::resume() { impl->resume(); }

void DatabaseFileSource::setResourceOptions(ResourceOptions options) {
  impl->setResourceOptions(options.clone());
}

auto DatabaseFileSource::getResourceOptions() -> ResourceOptions {
  return impl->getResourceOptions();
}

void DatabaseFileSource::setClientOptions(ClientOptions options) {
  impl->setClientOptions(options.clone());
}

auto DatabaseFileSource::getClientOptions() -> ClientOptions {
  return impl->getClientOptions();
}

}  // namespace mln
