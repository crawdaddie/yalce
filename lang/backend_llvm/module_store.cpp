#include "module_store.h"
#include <llvm/Support/SHA256.h>
#include <llvm/ADT/StringRef.h>
#include <filesystem>
#include <string>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <link.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace fs = std::filesystem;
using llvm::SHA256;
using llvm::StringRef;
static constexpr size_t DIGEST_HEX_SIZE = 64;
static constexpr size_t MAX_BYTES = 64 * 1024 * 1024;
static constexpr size_t MAX_MANIFEST = 1024;
static constexpr mode_t PRIVATE_DIR = 0700;
static constexpr mode_t PRIVATE_FILE = 0600;
static const char FORMAT[] = "ylc-module-bundle-v1";
enum class FileAccess { Resource, Private };

static std::string digest(const void *data, size_t size) {
  SHA256 hash;
  hash.update(StringRef(static_cast<const char *>(data), size));
  auto bytes = hash.final();
  const char digits[] = "0123456789abcdef";
  std::string result;
  for (auto byte : bytes) {
    result += digits[byte >> 4];
    result += digits[byte & 15];
  }
  return result;
}

// Reject special files before reading; cache artifacts must also remain private.
static bool read_file(const fs::path &path, size_t limit, FileAccess access,
                       std::string &out) {
  int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    return false;
  }
  struct stat st;
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      static_cast<uint64_t>(st.st_size) > limit ||
      (access == FileAccess::Private &&
       (st.st_uid != geteuid() || (st.st_mode & (S_IRWXG | S_IRWXO))))) {
    close(fd);
    return false;
  }
  out.resize(st.st_size);
  size_t offset = 0;
  while (offset < out.size()) {
    ssize_t n = read(fd, out.data() + offset, out.size() - offset);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      close(fd);
      return false;
    }
    offset += n;
  }

  // Detect growth instead of accepting only the prefix reported by fstat.
  char extra;
  ssize_t remaining;
  do {
    remaining = read(fd, &extra, 1);
  } while (remaining < 0 && errno == EINTR);
  close(fd);
  return remaining == 0;
}

// Image identity changes on rebuild/replacement without rereading LLVM at startup.
static bool hash_image(SHA256 &hash, const char *path) {
  struct stat st;
  if (!path || stat(path, &st)) {
    return false;
  }
#ifdef __APPLE__
  auto changed = st.st_ctimespec;
#else
  auto changed = st.st_ctim;
#endif
  const uint64_t identity[] = {uint64_t(st.st_dev), uint64_t(st.st_ino),
      uint64_t(st.st_size), uint64_t(changed.tv_sec), uint64_t(changed.tv_nsec)};
  hash.update(StringRef(reinterpret_cast<const char *>(identity), sizeof(identity)));
  return true;
}

static std::string build_key() {
  SHA256 hash;
#ifdef __linux__
  int failure = dl_iterate_phdr([](dl_phdr_info *info, size_t, void *ctx) {
    const char *name = info->dlpi_name;
    if (StringRef(name).starts_with("linux-vdso.")) {
      return 0;
    }
    return hash_image(*static_cast<SHA256 *>(ctx),
                      *name ? name : "/proc/self/exe") ? 0 : 1;
  }, &hash);
  if (failure) {
    return {};
  }
#elif defined(__APPLE__)
  for (uint32_t i = 0; i < _dyld_image_count(); i++) {
    if (!hash_image(hash, _dyld_get_image_name(i))) {
      return {};
    }
  }
#else
  return {};
#endif
  auto bytes = hash.final();
  return digest(bytes.data(), bytes.size());
}

static bool private_dir(const fs::path &path) {
  if (mkdir(path.c_str(), PRIVATE_DIR) && errno != EEXIST) {
    return false;
  }
  struct stat st;
  return !lstat(path.c_str(), &st) && S_ISDIR(st.st_mode) &&
         st.st_uid == geteuid() && !(st.st_mode & 0077);
}

static fs::path cache_dir() {
  const char *xdg = getenv("XDG_CACHE_HOME");
  const char *home = getenv("HOME");
  fs::path base;
  if (xdg && *xdg == '/') {
    base = xdg;
  } else if (home && *home == '/') {
    base = fs::path(home) / ".cache";
  } else {
    return {};
  }
  std::error_code ec;
  fs::create_directories(base, ec);
  struct stat st;
  if (ec || stat(base.c_str(), &st) || st.st_uid != geteuid() ||
      (st.st_mode & 0022) || !private_dir(base / "ylc") ||
      !private_dir(base / "ylc/modules")) {
    return {};
  }
  return base / "ylc/modules";
}

// Explicit compiler resources include bitcode, which is not a loaded image.
extern "C" char *module_store_files(const char *const *paths, size_t count) {
  SHA256 hash;
  for (size_t i = 0; i < count; i++) {
    std::string bytes;
    if (!read_file(paths[i], MAX_BYTES, FileAccess::Resource, bytes)) {
      return nullptr;
    }
    hash.update(paths[i]);
    hash.update(digest(bytes.data(), bytes.size()));
  }
  auto result = hash.final();
  return strdup(digest(result.data(), result.size()).c_str());
}

extern "C" char *module_store_key(const char *path, const char *source,
                                   const char *settings) {
  std::string build = build_key();
  if (build.empty() || !source || strlen(source) > MAX_BYTES) {
    return nullptr;
  }
  // Settings include the graph's source-snapshot dependency revisions.
  std::string fields = std::string(FORMAT) + '\n' + build + '\n' +
      digest(path, strlen(path)) + '\n' + digest(source, strlen(source)) +
      '\n' + digest(settings, strlen(settings)) + "\ngraph/core-builtins\n";
  return strdup(digest(fields.data(), fields.size()).c_str());
}

static bool valid_key(const char *key) {
  if (!key || strlen(key) != DIGEST_HEX_SIZE) {
    return false;
  }
  return strspn(key, "0123456789abcdef") == DIGEST_HEX_SIZE;
}

extern "C" int module_store_read(const char *key, unsigned char **mir,
    size_t *mir_size, unsigned char **object, size_t *object_size) {
  *mir = nullptr;
  *object = nullptr;
  *mir_size = *object_size = 0;
  fs::path root = cache_dir();
  if (!valid_key(key) || root.empty()) {
    return 0;
  }
  fs::path entry = root / key;
  struct stat st;
  if (lstat(entry.c_str(), &st) || !S_ISDIR(st.st_mode) ||
      st.st_uid != geteuid() || (st.st_mode & 0077)) {
    return 0;
  }
  std::string manifest, typed, native;
  if (!read_file(entry / "manifest", MAX_MANIFEST, FileAccess::Private, manifest) ||
      !read_file(entry / "module.mir", MAX_BYTES, FileAccess::Private, typed) ||
      !read_file(entry / "module.o", MAX_BYTES, FileAccess::Private, native)) {
    return 0;
  }
  std::string expected = std::string(FORMAT) + '\n' + key + '\n' +
      digest(typed.data(), typed.size()) + '\n' + digest(native.data(), native.size()) + '\n';
  if (typed.empty() || native.empty() || expected != manifest) {
    return 0;
  }
  *mir = static_cast<unsigned char *>(malloc(typed.size()));
  *object = static_cast<unsigned char *>(malloc(native.size()));
  if (!*mir || !*object) {
    free(*mir);
    free(*object);
    *mir = *object = nullptr;
    return 0;
  }
  memcpy(*mir, typed.data(), typed.size());
  memcpy(*object, native.data(), native.size());
  *mir_size = typed.size();
  *object_size = native.size();
  return 1;
}

static bool write_file(const fs::path &path, const void *data, size_t size) {
  int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                PRIVATE_FILE);
  if (fd < 0) {
    return false;
  }
  size_t offset = 0;
  while (offset < size) {
    ssize_t n = write(fd, static_cast<const char *>(data) + offset, size - offset);
    if (n <= 0) {
      close(fd);
      return false;
    }
    offset += n;
  }
  int status = fsync(fd);
  close(fd);
  return status == 0;
}

extern "C" ModuleStoreWrite module_store_write(const char *key, const void *mir,
    size_t mir_size, const void *object, size_t object_size) {
  fs::path root = cache_dir();
  if (!valid_key(key) || root.empty() || !mir_size || !object_size ||
      mir_size > MAX_BYTES || object_size > MAX_BYTES) {
    return MODULE_STORE_FAILED;
  }
  // Keep a valid bundle if another writer has already published it.
  unsigned char *old_mir = nullptr, *old_object = nullptr;
  size_t old_mir_size = 0, old_object_size = 0;
  int exists = module_store_read(key, &old_mir, &old_mir_size,
                                 &old_object, &old_object_size);
  free(old_mir);
  free(old_object);
  if (exists) {
    return MODULE_STORE_RETAINED;
  }
  std::string temporary = (root / ".pending-XXXXXX").string();
  if (!mkdtemp(temporary.data())) {
    return MODULE_STORE_FAILED;
  }
  fs::path pending = temporary;
  std::string manifest = std::string(FORMAT) + '\n' + key + '\n' +
      digest(mir, mir_size) + '\n' + digest(object, object_size) + '\n';
  bool ready = write_file(pending / "module.mir", mir, mir_size) &&
      write_file(pending / "module.o", object, object_size) &&
      write_file(pending / "manifest", manifest.data(), manifest.size());
  std::error_code ec;
  if (ready) {
    int directory = open(pending.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    ready = directory >= 0 && fsync(directory) == 0;
    if (directory >= 0) {
      close(directory);
    }
  }
  if (ready) {
    // Another process may have published since our miss. Moving its bundle
    // aside loses it if the second rename fails and cleanup removes it.
    fs::path old = temporary + ".old";
    fs::rename(root / key, old, ec);
    ec.clear();
    fs::rename(pending, root / key, ec);
    ready = !ec;
    fs::remove_all(old, ec);
  }
  fs::remove_all(pending, ec);
  return ready ? MODULE_STORE_STORED : MODULE_STORE_FAILED;
}

extern "C" void module_store_discard(const char *key) {
  fs::path root = cache_dir();
  if (!valid_key(key) || root.empty()) {
    return;
  }
  std::error_code ec;
  // A stale repair can delete a newer bundle published under the same key.
  fs::remove_all(root / key, ec);
}
