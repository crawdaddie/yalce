#include "../mir/mir_inspect.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SHA256.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
constexpr size_t MAX_BYTES = 64 * 1024 * 1024;
constexpr size_t MAX_MANIFEST = 1024;
constexpr size_t DIGEST_SIZE = 64;
constexpr char FORMAT[] = "ylc-module-bundle-v1";
constexpr char HEX[] = "0123456789abcdef";

std::string digest(const std::string &data) {
  llvm::SHA256 hash;
  hash.update(llvm::StringRef(data));
  return llvm::toHex(hash.final(), true);
}

bool fail(const std::string &message) {
  fprintf(stderr, "inspect: %s\n", message.c_str());
  return false;
}

// Read the actual bounded contents, including detecting concurrent size
// changes.
bool read_file(const fs::path &path, size_t limit, std::string &out) {
  int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    return fail(path.string() + ": " + strerror(errno));
  }
  struct stat st;
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      static_cast<uint64_t>(st.st_size) > limit) {
    close(fd);
    return fail(path.string() + ": expected a bounded regular file");
  }
  out.resize(st.st_size);
  size_t offset = 0;
  while (offset < out.size()) {
    ssize_t count = read(fd, out.data() + offset, out.size() - offset);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      close(fd);
      return fail(path.string() + ": truncated or unreadable file");
    }
    offset += count;
  }
  char extra;
  ssize_t remaining;
  do {
    remaining = read(fd, &extra, 1);
  } while (remaining < 0 && errno == EINTR);
  close(fd);
  if (remaining != 0) {
    return fail(path.string() + ": file changed while reading");
  }
  return true;
}

bool valid_digest(const std::string &text) {
  return text.size() == DIGEST_SIZE &&
         text.find_first_not_of(HEX) == std::string::npos;
}

bool check_manifest(const fs::path &directory, const std::string &manifest,
                    const std::string &mir, const std::string &object) {
  std::string fields[4];
  size_t offset = 0;
  for (auto &field : fields) {
    size_t end = manifest.find('\n', offset);
    if (end == std::string::npos) {
      return fail("manifest: invalid or truncated header");
    }
    field = manifest.substr(offset, end - offset);
    offset = end + 1;
  }
  if (fields[0] != FORMAT) {
    return fail("manifest: unsupported format " + fields[0]);
  }
  if (offset != manifest.size() || !valid_digest(fields[1]) ||
      !valid_digest(fields[2]) || !valid_digest(fields[3])) {
    return fail("manifest: invalid key, checksum or trailing data");
  }
  std::error_code error;
  fs::path normalized = fs::absolute(directory, error).lexically_normal();
  if (error) {
    return fail(directory.string() + ": " + error.message());
  }
  if (normalized.filename().empty()) {
    normalized = normalized.parent_path();
  }
  if (normalized.filename() != fields[1]) {
    return fail("manifest: key does not match bundle directory name");
  }
  if (digest(mir) != fields[2]) {
    return fail("module.mir: SHA256 mismatch");
  }
  if (digest(object) != fields[3]) {
    return fail("module.o: SHA256 mismatch");
  }
  printf("Manifest: %s (valid)\nKey: %s (valid syntax and directory)\n",
         fields[0].c_str(), fields[1].c_str());
  printf(
      "Checksums: module.mir valid (%zu bytes), module.o valid (%zu bytes)\n",
      mir.size(), object.size());
  return true;
}

bool object_error(llvm::Error error) {
  return fail("module.o: " + llvm::toString(std::move(error)));
}

// LLVM inspects the object buffer without creating a JIT or resolving symbols.
bool print_object(const std::string &bytes, MirInspectMode mode) {
  auto parsed = llvm::object::ObjectFile::createObjectFile(
      llvm::MemoryBufferRef(bytes, "module.o"));
  if (!parsed) {
    return object_error(parsed.takeError());
  }
  auto &object = **parsed;
  if (!object.isRelocatableObject()) {
    return fail("module.o: expected a relocatable object");
  }
  printf("Native object: %s\nSections:\n",
         object.getFileFormatName().str().c_str());
  for (const auto &section : object.sections()) {
    auto name = section.getName();
    if (!name) {
      return object_error(name.takeError());
    }
    printf("  %s size=%llu%s\n",
           name->empty() ? "<unnamed>" : name->str().c_str(),
           static_cast<unsigned long long>(section.getSize()),
           section.isText()  ? " text"
           : section.isBSS() ? " bss"
                             : "");
    if (mode != MIR_INSPECT_VERBOSE) {
      continue;
    }
    for (const auto &reloc : section.relocations()) {
      llvm::SmallString<32> type;
      reloc.getTypeName(type);
      auto symbol = reloc.getSymbol();
      std::string target = "<none>";
      if (symbol != object.symbol_end()) {
        auto symbol_name = symbol->getName();
        if (!symbol_name) {
          return object_error(symbol_name.takeError());
        }
        target = symbol_name->str();
      }
      printf("    relocation +0x%llx %s -> %s\n",
             static_cast<unsigned long long>(reloc.getOffset()), type.c_str(),
             target.c_str());
    }
  }
  printf("Symbols:\n");
  for (const auto &symbol : object.symbols()) {
    auto name = symbol.getName();
    if (!name) {
      return object_error(name.takeError());
    }
    auto flags = symbol.getFlags();
    if (!flags) {
      return object_error(flags.takeError());
    }
    auto address = symbol.getValue();
    if (!address) {
      return object_error(address.takeError());
    }
    printf("  %s [%s%s] value=0x%llx\n", name->str().c_str(),
           *flags & llvm::object::SymbolRef::SF_Undefined ? "undefined"
                                                          : "defined",
           *flags & llvm::object::SymbolRef::SF_Global ? ", global" : ", local",
           static_cast<unsigned long long>(*address));
  }
  return true;
}
} // namespace

extern "C" int ylc_inspect_module(const char *path, int verbosity) {
  if (!path || !*path ||
      (verbosity != MIR_INSPECT_SUMMARY && verbosity != MIR_INSPECT_VERBOSE)) {
    fail("invalid path or inspection mode");
    return 1;
  }
  std::string manifest, mir, object;
  fs::path directory(path);
  if (!read_file(directory / "manifest", MAX_MANIFEST, manifest) ||
      !read_file(directory / "module.mir", MAX_BYTES, mir) ||
      !read_file(directory / "module.o", MAX_BYTES, object) ||
      !check_manifest(directory, manifest, mir, object)) {
    return 1;
  }
  auto mode = static_cast<MirInspectMode>(verbosity);
  int mir_status = mir_inspect_data(
      reinterpret_cast<const unsigned char *>(mir.data()), mir.size(), mode);
  bool object_ok = print_object(object, mode);
  return object_ok ? mir_status : 1;
}
