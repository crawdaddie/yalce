#include "executable.h"
#include "../config.h"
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
  LLVMBuildRet(builder, LLVMConstInt(integer, 0, 0));
  LLVMDisposeBuilder(builder);
}

static int link_executable(const char *object, const char *output) {
  const char *compiler = getenv("CC");
  if (!compiler || !*compiler) {
    compiler = "cc";
  }
  // Scan twice: runtime and user libraries may reference each other.
  const char *prefix[] = {compiler, object, YLC_RUNTIME_ARCHIVE};
  const char *suffix[] = {YLC_RUNTIME_ARCHIVE, "-lm",
#ifndef __APPLE__
                          "-ldl",
#endif
                          "-o", output, NULL};
  size_t count = 0;
  while (ylc_config.link_args && ylc_config.link_args[count]) {
    count++;
  }
  size_t bytes = count * sizeof(char *);
  char **args = malloc(sizeof(prefix) + bytes + sizeof(suffix));
  if (!args) {
    return EXIT_FAILURE;
  }
  memcpy(args, prefix, sizeof(prefix));
  char **libs = args + sizeof(prefix) / sizeof(*prefix);
  if (count) {
    memcpy(libs, ylc_config.link_args, bytes);
  }
  memcpy(libs + count, suffix, sizeof(suffix));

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
  char *error = NULL;
  int result = LLVMTargetMachineEmitToFile(target, module, object,
                                          LLVMObjectFile, &error);
  if (result) {
    fprintf(stderr, "Cannot emit executable object: %s\n", error);
  } else {
    result = link_executable(object, output);
  }
  LLVMDisposeMessage(error);
  if (!result && rename(output, path) != 0) {
    perror("Cannot publish executable");
    result = EXIT_FAILURE;
  }
  unlink(output);
  unlink(object);
  free(output);
  return result;
}
