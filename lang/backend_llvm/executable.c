#include "executable.h"
#include "../config.h"
#include "ht.h"
#include "input.h"
#include "mir/mir_core.h"
#include <llvm-c/BitWriter.h>
#include <llvm-c/Core.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

// Wrap the typed script entry so even aggregate results use the correct ABI.
static void add_main(LLVMModuleRef module) {
  LLVMContextRef context = LLVMGetModuleContext(module);
  LLVMTypeRef integer = LLVMInt32TypeInContext(context);
  LLVMTypeRef pointer = LLVMPointerTypeInContext(context, 0);
  LLVMTypeRef params[] = {integer, pointer};
  LLVMTypeRef type = LLVMFunctionType(integer, params, 2, 0);
  LLVMValueRef main = LLVMAddFunction(module, "main", type);
  LLVMBuilderRef builder = LLVMCreateBuilderInContext(context);
  LLVMPositionBuilderAtEnd(builder,
                          LLVMAppendBasicBlockInContext(context, main, "entry"));

  LLVMTypeRef args_type = LLVMFunctionType(LLVMVoidTypeInContext(context), params, 2, 0);
  LLVMValueRef set_args = LLVMGetNamedFunction(module, "ylc_set_args");
  if (!set_args) {
    set_args = LLVMAddFunction(module, "ylc_set_args", args_type);
  }
  LLVMValueRef one = LLVMConstInt(integer, 1, 0);
  LLVMValueRef args[] = {
      LLVMBuildSub(builder, LLVMGetParam(main, 0), one, "argc"),
      LLVMBuildGEP2(builder, pointer, LLVMGetParam(main, 1), &one, 1, "argv")};
  LLVMBuildCall2(builder, args_type, set_args, args, 2, "");
  LLVMValueRef entry = LLVMGetNamedFunction(module, "__ylc_main");
  LLVMBuildCall2(builder, LLVMGlobalGetValueType(entry), entry, NULL, 0, "");
  LLVMTypeRef wait_type =
      LLVMFunctionType(LLVMVoidTypeInContext(context), NULL, 0, 0);
  LLVMValueRef wait = LLVMGetNamedFunction(module, "ylc_native_main_wait");
  if (!wait) {
    wait = LLVMAddFunction(module, "ylc_native_main_wait", wait_type);
  }
  LLVMBuildCall2(builder, wait_type, wait, NULL, 0, "");
  LLVMBuildRet(builder, LLVMConstInt(integer, 0, 0));
  LLVMDisposeBuilder(builder);
}

static bool executable_tool(const char *path) {
  return path && *path && access(path, X_OK) == 0;
}

static bool tool_in_path(const char *name) {
  const char *path = getenv("PATH");
  if (!path || !*path) {
    return false;
  }
  size_t name_len = strlen(name);
  const char *start = path;
  for (;;) {
    const char *end = strchr(start, ':');
    size_t dir_len = end ? (size_t)(end - start) : strlen(start);
    char candidate[4096];
    if (dir_len + 1 + name_len < sizeof(candidate)) {
      memcpy(candidate, start, dir_len);
      candidate[dir_len] = '/';
      memcpy(candidate + dir_len + 1, name, name_len + 1);
      if (executable_tool(candidate)) {
        return true;
      }
    }
    if (!end) {
      return false;
    }
    start = end + 1;
  }
}

// Only used externs need a runtime library. Compiler plugins may also export
// helpers already provided by the runtime archive.
static void find_library(ht *libraries, LLVMValueRef value) {
  if (!LLVMIsDeclaration(value) || !LLVMGetFirstUse(value)) {
    return;
  }
  const char *path = mir_symbol_library(LLVMGetValueName(value));
  if (!path || ht_get(libraries, path)) {
    return;
  }
  char *absolute = realpath(path, NULL);
  if (!absolute) {
    return;
  }
  if (!ht_get(libraries, absolute)) {
    char *directory = get_dirname(absolute);
    if (directory && !ht_set(libraries, absolute, directory)) {
      free(directory);
    }
  }
  free(absolute);
}

static int link_executable(const char *object, const char *output, ht *libraries) {
  const char *compiler = getenv("CC");
  if (!compiler || !*compiler) {
    compiler = "cc";
  }
  const char *archive = ylc_config.lto ? YLC_LTO_ARCHIVE : YLC_RUNTIME_ARCHIVE;
  if (ylc_config.lto) {
    compiler = YLC_LLVM_BIN "/clang";
    if (access(archive, R_OK)) {
      fprintf(stderr, "Cannot read %s. Run make runtime-lto\n", archive);
      return EXIT_FAILURE;
    }
    if (!executable_tool(compiler) ||
        (!executable_tool(YLC_LLVM_BIN "/ld.lld") &&
         !tool_in_path("ld.lld"))) {
      fprintf(stderr,
              "Install Clang and LLD in %s or add ld.lld to PATH for --lto\n",
              YLC_LLVM_BIN);
      return EXIT_FAILURE;
    }
  }

  // Scan twice: runtime and user libraries may reference each other.
  const char *prefix[] = {compiler, object, archive};
  const char *lto_flags[] = {"-flto=full", "-fuse-ld=lld", "-B" YLC_LLVM_BIN,
                             ylc_config.link_opt ? ylc_config.link_opt : "-O3"};
  const char *suffix[] = {archive, "-lm",
#ifndef __APPLE__
                          "-ldl",
#endif
                          "-o", output, NULL};
  size_t count = 0;
  while (ylc_config.link_args && ylc_config.link_args[count]) {
    count++;
  }
  size_t bytes = count * sizeof(char *);
  // Each library supplies its path and a runtime search directory for its SONAME.
  enum { LIB_ARGS = 5, HOST_ARGS = 2 };
  size_t extra = LIB_ARGS * ht_length(libraries) + HOST_ARGS;
  size_t flags = ylc_config.lto ? sizeof(lto_flags) : 0;
  char **args = malloc(sizeof(prefix) + flags + bytes + sizeof(suffix) +
                       extra * sizeof(char *));
  if (!args) {
    return EXIT_FAILURE;
  }
  memcpy(args, prefix, sizeof(prefix));
  char **libs = args + sizeof(prefix) / sizeof(*prefix);
  if (flags) {
    memcpy(libs, lto_flags, flags);
    libs += flags / sizeof(*libs);
  }
  if (count) {
    memcpy(libs, ylc_config.link_args, bytes);
  }
  char **next = libs + count;
  if (ht_length(libraries)) {
    // Shared libraries can reference host callbacks indirectly.
#ifdef __APPLE__
    *next++ = "-Wl,-u,_ylc_host_loop_register";
    *next++ = "-Wl,-dead_strip_dylibs";
#else
    *next++ = "-Wl,-u,ylc_host_loop_register";
    *next++ = "-Wl,--as-needed";
#endif
  }
  hti it = ht_iterator(libraries);
  while (ht_next(&it)) {
    *next++ = (char *)it.key;
    *next++ = "-Xlinker";
    *next++ = "-rpath";
    *next++ = "-Xlinker";
    *next++ = it.value;
  }
  memcpy(next, suffix, sizeof(suffix));

  pid_t child = fork();
  if (child == 0) {
    execvp(compiler, args);
    perror("Cannot run native linker");
    _exit(EXIT_FAILURE);
  }
  free(args);
  if (child < 0) {
    perror("Cannot start native linker");
    return EXIT_FAILURE;
  }
  int status;
  while (waitpid(child, &status, 0) < 0) {
    if (errno == EINTR) {
      continue;
    }
    perror("Cannot wait for native linker");
    return EXIT_FAILURE;
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    fprintf(stderr, "Native linking failed\n");
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}

static int link_module(LLVMModuleRef module, const char *object, const char *output) {
  ht libraries;
  ht_init(&libraries);
  for (LLVMValueRef fn = LLVMGetFirstFunction(module); fn; fn = LLVMGetNextFunction(fn)) {
    find_library(&libraries, fn);
  }
  for (LLVMValueRef g = LLVMGetFirstGlobal(module); g; g = LLVMGetNextGlobal(g)) {
    find_library(&libraries, g);
  }

  int result = link_executable(object, output, &libraries);
  hti it = ht_iterator(&libraries);
  while (ht_next(&it)) {
    free(it.value);
  }
  ht_destroy(&libraries);
  return result;
}

int emit_executable(LLVMTargetMachineRef target, LLVMModuleRef module,
                    const char *path) {
  char object[] = "/tmp/ylc-object-XXXXXX.o";
  int fd = mkstemps(object, 2);
  if (fd < 0) {
    perror("Cannot create native object");
    return EXIT_FAILURE;
  }
  close(fd);

  // Publish only a successfully linked executable, preserving existing output.
  char *output = malloc(strlen(path) + sizeof(".XXXXXX"));
  if (!output) {
    unlink(object);
    return EXIT_FAILURE;
  }
  sprintf(output, "%s.XXXXXX", path);
  fd = mkstemp(output);
  if (fd < 0) {
    perror("Cannot create executable output");
    free(output);
    unlink(object);
    return EXIT_FAILURE;
  }
  close(fd);
  add_main(module);
  int result;
  if (ylc_config.lto) {
    result = LLVMWriteBitcodeToFile(module, object);
    if (result) {
      fprintf(stderr, "Cannot write executable bitcode to %s\n", object);
    }
  } else {
    char *error = NULL;
    result = LLVMTargetMachineEmitToFile(target, module, object,
                                         LLVMObjectFile, &error);
    if (result) {
      fprintf(stderr, "Cannot emit executable object: %s\n", error);
    }
    LLVMDisposeMessage(error);
  }
  if (!result) {
    result = link_module(module, object, output);
  }
  if (!result && rename(output, path) != 0) {
    perror("Cannot publish executable");
    result = EXIT_FAILURE;
  }
  unlink(output);
  unlink(object);
  free(output);
  return result;
}
