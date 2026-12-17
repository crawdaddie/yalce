#include "jit_cache.h"
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <llvm-c/BitWriter.h>
#include <llvm-c/Core.h>
#include <llvm-c/TargetMachine.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/SHA256.h>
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

struct CacheEntry {
  std::string path;
  std::string source;
  std::string object;
};

static void report(const char *event, const std::string &source,
                   const std::string &detail) {
  if (ylc_config.debug_cache) {
    fprintf(stderr, "cache %s %s: %s\n", event, source.c_str(), detail.c_str());
  }
}

// Never accept executable code from a shared or symlinked cache directory.
static bool private_dir(const fs::path &path) {
  if (mkdir(path.c_str(), 0700) && errno != EEXIST) {
    return false;
  }
  struct stat st;
  return !lstat(path.c_str(), &st) && S_ISDIR(st.st_mode) &&
         st.st_uid == geteuid() && !(st.st_mode & 0077);
}

static fs::path cache_dir() {
  const char *root = getenv("XDG_CACHE_HOME");
  const char *home = getenv("HOME");
  fs::path base;
  if (root && *root == '/') {
    base = root;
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
      !private_dir(base / "ylc/jit")) {
    return {};
  }
  return base / "ylc/jit";
}

// Include the running compiler, LLVM and loaded plugins without reading
// hundreds of megabytes on every launch.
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
  const uint64_t id[] = {uint64_t(st.st_dev), uint64_t(st.st_ino),
                         uint64_t(st.st_size), uint64_t(changed.tv_sec),
                         uint64_t(changed.tv_nsec)};
  hash.update(StringRef(reinterpret_cast<const char *>(id), sizeof(id)));
  return true;
}

static bool hash_images(SHA256 &hash) {
#ifdef __linux__
  return dl_iterate_phdr(
             [](dl_phdr_info *info, size_t, void *ctx) {
               const char *name = info->dlpi_name;
               if (StringRef(name).starts_with("linux-vdso.")) {
                 return 0;
               }
               return hash_image(*static_cast<SHA256 *>(ctx),
                                 *name ? name : "/proc/self/exe")
                          ? 0
                          : 1;
             },
             &hash) == 0;
#elif defined(__APPLE__)
  for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
    if (!hash_image(hash, _dyld_get_image_name(i))) {
      return false;
    }
  }
  return true;
#else
  return false;
#endif
}

// A plugin may bake a live state pointer into a constant expression.
static bool embeds_address(const llvm::Value *value) {
  auto *c = llvm::dyn_cast<llvm::Constant>(value);
  if (!c || llvm::isa<llvm::GlobalValue>(c)) {
    return false;
  }
  auto *expr = llvm::dyn_cast<llvm::ConstantExpr>(c);
  if (expr && expr->getOpcode() == llvm::Instruction::IntToPtr) {
    return true;
  }
  return llvm::any_of(c->operands(), embeds_address);
}

static bool has_addresses(const llvm::Module &module) {
  for (const auto &global : module.globals()) {
    if (global.hasInitializer() && embeds_address(global.getInitializer())) {
      return true;
    }
  }
  for (const auto &fn : module) {
    for (const auto &block : fn) {
      for (const auto &inst : block) {
        if (llvm::any_of(inst.operands(), embeds_address)) {
          return true;
        }
      }
    }
  }
  return false;
}

static std::string cache_key(LLVMModuleRef module) {
  static constexpr char format[] = "ylc-object-v1";
  static constexpr char session[] = "initial-session-script";
  static constexpr char standalone[] = "standalone-script";
  SHA256 hash;
  // Session lowering has different linkage; never share standalone objects.
  hash.update(format);
  hash.update(ylc_config.interactive_mode ? session : standalone);
  if (!hash_images(hash)) {
    return {};
  }
  char *cpu = LLVMGetHostCPUName();
  char *features = LLVMGetHostCPUFeatures();
  hash.update(cpu);
  hash.update(features);
  LLVMDisposeMessage(cpu);
  LLVMDisposeMessage(features);
  hash.update(ylc_config.opt_level ? ylc_config.opt_level : YLC_OPT_O3);

  auto ir = LLVMWriteBitcodeToMemoryBuffer(module);
  hash.update(StringRef(LLVMGetBufferStart(ir), LLVMGetBufferSize(ir)));
  LLVMDisposeMemoryBuffer(ir);
  return llvm::toHex(hash.final(), true);
}

// Bind the checksum to the filename so swapped objects also miss.
static auto checksum(const std::string &path, StringRef object) {
  SHA256 hash;
  hash.update(path);
  hash.update(object);
  return hash.final();
}

static LLVMMemoryBufferRef read_object(const std::string &path) {
  int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) {
    return nullptr;
  }
  struct stat st;
  constexpr off_t max_size = 128 * 1024 * 1024;
  constexpr size_t trailer = sizeof(decltype(checksum(path, {})));
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
      (st.st_mode & 0077) || st.st_size <= off_t(trailer) ||
      st.st_size > max_size) {
    close(fd);
    return nullptr;
  }
  std::string bytes(st.st_size, '\0');
  auto n = read(fd, bytes.data(), bytes.size());
  close(fd);
  if (n != st.st_size) {
    return nullptr;
  }
  StringRef object = StringRef(bytes).drop_back(trailer);
  auto digest = checksum(path, object);
  if (memcmp(bytes.data() + object.size(), digest.data(), digest.size())) {
    return nullptr;
  }
  return LLVMCreateMemoryBufferWithMemoryRangeCopy(object.data(), object.size(),
                                                   path.c_str());
}

static void publish(const CacheEntry &entry) {
  auto temp = entry.path + ".XXXXXX";
  int fd = mkstemp(temp.data());
  if (fd < 0) {
    return;
  }
  auto digest = checksum(entry.path, entry.object);
  bool ok = write(fd, entry.object.data(), entry.object.size()) ==
                ssize_t(entry.object.size()) &&
            write(fd, digest.data(), digest.size()) == ssize_t(digest.size());
  if (close(fd) || !ok || rename(temp.c_str(), entry.path.c_str())) {
    unlink(temp.c_str());
    return;
  }
  report("stored", entry.source, entry.path);
}

static LLVMErrorRef capture(void *ctx, LLVMMemoryBufferRef *buffer) {
  if (ctx) {
    auto &entry = *static_cast<CacheEntry *>(ctx);
    entry.object.assign(LLVMGetBufferStart(*buffer),
                        LLVMGetBufferSize(*buffer));
  }
  return LLVMErrorSuccess;
}

LLVMOrcExecutorAddress jit_cache_probe(LLVMOrcLLJITRef jit,
                                       LLVMModuleRef module, const char *entry,
                                       CacheUnit unit, CacheEntry **pending) {
  *pending = nullptr;
  // Only an initial script has a reproducible environment and global-slot map.
  if (unit != CACHE_SCRIPT || ylc_config.cache == CACHE_OFF ||
      ylc_config.num_input_scripts != 1 || ylc_config.test_mode ||
      ylc_config.object_path || ylc_config.debug_symbols ||
      ylc_config.dump_ir || ylc_config.dump_ir_pre || ylc_config.dump_mir) {
    return 0;
  }
  const auto &source = llvm::unwrap(module)->getSourceFileName();
  if (has_addresses(*llvm::unwrap(module))) {
    report("bypass", source, "constant pointer in IR");
    return 0;
  }
  auto dir = cache_dir();
  auto key = cache_key(module);
  if (dir.empty() || key.empty()) {
    report("bypass", source, "unavailable directory or library identity");
    return 0;
  }
  auto path = (dir / (key + ".o")).string();
  if (auto object = read_object(path)) {
    auto jd = LLVMOrcLLJITGetMainJITDylib(jit);
    auto tracker = LLVMOrcJITDylibCreateResourceTracker(jd);
    auto err = LLVMOrcLLJITAddObjectFileWithRT(jit, tracker, object);
    LLVMOrcExecutorAddress address = 0;
    if (!err) {
      err = LLVMOrcLLJITLookup(jit, &address, entry);
    }
    if (!err) {
      LLVMOrcReleaseResourceTracker(tracker);
      report("hit", source, path);
      return address;
    }
    // Remove any definitions before retrying with the original IR.
    LLVMConsumeError(err);
    if (auto remove = LLVMOrcResourceTrackerRemove(tracker)) {
      LLVMConsumeError(remove);
    }
    LLVMOrcReleaseResourceTracker(tracker);
    unlink(path.c_str());
  }

  report("miss", source, path);
  *pending = new CacheEntry{path, source, {}};
  LLVMOrcObjectTransformLayerSetTransform(LLVMOrcLLJITGetObjTransformLayer(jit),
                                          capture, *pending);
  return 0;
}

void jit_cache_finish(LLVMOrcLLJITRef jit, CacheEntry *pending,
                      LLVMErrorRef err) {
  if (!pending) {
    return;
  }
  LLVMOrcObjectTransformLayerSetTransform(LLVMOrcLLJITGetObjTransformLayer(jit),
                                          capture, nullptr);
  if (!err && !pending->object.empty()) {
    publish(*pending);
  }
  delete pending;
}
