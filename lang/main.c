// #include "backend_llvm/jit.h"
#include "./backend_llvm/orc.h"
#include "config.h"
#include "runtime/ylc_stdlib.h"
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
//
// int main(int argc, char **argv) {
//   pthread_t jit_thread;
//   int jit_result;
//   return jit(argc, argv);
// }
//
//
void parse_args(int argc, char **argv) {
  int arg_counter = 1;
  ylc_config.base_libs_dir = getenv("YLC_BASE_DIR");
  int scripts = 0;
  while (arg_counter < argc) {
    if (strcmp(argv[arg_counter], "-i") == 0) {
      ylc_config.interactive_mode = true;
      arg_counter++;
    } else if (strcmp(argv[arg_counter], "--debug-codegen") == 0) {
      ylc_config.dump_ir = true;
      ylc_config.debug_codegen = true;
      arg_counter++;
    } else if (strcmp(argv[arg_counter], "--dump-ir") == 0) {
      ylc_config.dump_ir = true;
      arg_counter++;
    } else if (strcmp(argv[arg_counter], "--cache") == 0) {
      ylc_config.cache = CACHE_ON;
      arg_counter++;
    } else if (strcmp(argv[arg_counter], "--no-cache") == 0) {
      ylc_config.cache = CACHE_OFF;
      arg_counter++;
    } else if (strcmp(argv[arg_counter], "--debug-cache") == 0 ||
               strcmp(argv[arg_counter], "--cache-debug") == 0) {
      ylc_config.debug_cache = true;
      arg_counter++;
    } else if (strcmp(argv[arg_counter], "--exe") == 0) {
      ylc_config.emit_exe = true;
      arg_counter++;
    } else if (strcmp(argv[arg_counter], "--lto") == 0) {
      ylc_config.lto = true;
      arg_counter++;
    } else if (strcmp(argv[arg_counter], "-o") == 0) {
      arg_counter++;
      ylc_config.output_path = arg_counter < argc ? argv[arg_counter++] : "";
    } else if (strcmp(argv[arg_counter], "--emit-obj") == 0) {
      arg_counter++;
      ylc_config.object_path = arg_counter < argc ? argv[arg_counter++] : "";
    } else if (strcmp(argv[arg_counter], "--dump-ir-pre") == 0) {
      ylc_config.dump_ir_pre = true;
      arg_counter++;
    } else if (strcmp(argv[arg_counter], "--dump-mir") == 0) {
      ylc_config.dump_mir = true;
      arg_counter++;
    } else if (strcmp(argv[arg_counter], "--test") == 0) {
      // run top-level tests for input module
      ylc_config.test_mode = true;
      arg_counter++;
    } else if (strcmp(argv[arg_counter], "--base") == 0) {
      arg_counter++;
      ylc_config.base_libs_dir = argv[arg_counter];
      arg_counter++;
    } else if (strcmp(argv[arg_counter], "-O0") == 0) {
      ylc_config.opt_level = "globaldce,default<O0>";
      ylc_config.link_opt = argv[arg_counter++];
    } else if (strcmp(argv[arg_counter], "-O1") == 0) {
      ylc_config.opt_level = "default<O1>";
      ylc_config.link_opt = argv[arg_counter++];
    } else if (strcmp(argv[arg_counter], "-O2") == 0) {
      ylc_config.opt_level = "default<O2>";
      ylc_config.link_opt = argv[arg_counter++];
    } else if (strcmp(argv[arg_counter], "-O3") == 0) {
      ylc_config.opt_level = YLC_OPT_O3;
      ylc_config.link_opt = argv[arg_counter++];
    } else if (strcmp(argv[arg_counter], "--verify-ir") == 0) {
      ylc_config.verify_ir = true;
      arg_counter++;
    } else if (strcmp(argv[arg_counter], "--perceus-rc") == 0) {
      ylc_config.perceus_rc = true;
      arg_counter++;
    } else if (strcmp(argv[arg_counter], "-g") == 0) {
      ylc_config.debug_symbols = true;
      arg_counter++;
    } else {
      ylc_config.input_scripts = argv + arg_counter;
      // Native builds pass trailing linker arguments directly to CC.
      int end = arg_counter;
      while (end < argc && strcmp(argv[end], "--") != 0 &&
             !(ylc_config.emit_exe && strcmp(argv[end], "--link") == 0)) {
        end++;
      }
      ylc_config.num_input_scripts = end - arg_counter;
      if (end < argc && ylc_config.emit_exe) {
        if (strcmp(argv[end], "--link") != 0 || end + 1 == argc) {
          fprintf(stderr, "Usage: ylc --exe script.ylc [--link flags...]\n");
          exit(EXIT_FAILURE);
        }
        ylc_config.link_args = argv + end + 1;
      } else if (end < argc) {
        ylc_set_args(argc - end - 1, argv + end + 1);
      }
      scripts = 1;
      break;
    }
  }

  if (argc == 1 || !scripts) {
    ylc_config.interactive_mode = true;
  }
}

static bool same_file(const char *a, const char *b) {
  struct stat src, dst;
  return stat(a, &src) == 0 && stat(b, &dst) == 0 &&
         src.st_dev == dst.st_dev && src.st_ino == dst.st_ino;
}

int main(int argc, char **argv) {
  pthread_t jit_thread;
  int jit_result;
  parse_args(argc, argv);
  if (ylc_config.lto && !ylc_config.emit_exe) {
    fprintf(stderr, "--lto requires --exe\n");
    return EXIT_FAILURE;
  }
#ifndef __linux__
  if (ylc_config.lto) {
    fprintf(stderr, "--lto is supported only on Linux\n");
    return EXIT_FAILURE;
  }
#endif
  if (ylc_config.emit_exe) {
    if (ylc_config.object_path || ylc_config.num_input_scripts != 1 ||
        ylc_config.interactive_mode || ylc_config.test_mode ||
        (ylc_config.output_path && !*ylc_config.output_path)) {
      fprintf(stderr, "Usage: ylc --exe [-o output] script.ylc\n");
      return EXIT_FAILURE;
    }
    const char *source = ylc_config.input_scripts[0];
    if (!ylc_config.output_path) {
      size_t length = strlen(source);
      const char *suffix = ".ylc";
      if (length > strlen(suffix) &&
          strcmp(source + length - strlen(suffix), suffix) == 0) {
        ylc_config.output_path = strndup(source, length - strlen(suffix));
      } else {
        char *output = malloc(length + sizeof(".out"));
        if (!output) {
          return EXIT_FAILURE;
        }
        sprintf(output, "%s.out", source);
        ylc_config.output_path = output;
      }
    }
    if (!ylc_config.output_path) {
      return EXIT_FAILURE;
    }
    ylc_config.object_path = ylc_config.output_path;
  } else if (ylc_config.output_path) {
    fprintf(stderr, "-o requires --exe\n");
    return EXIT_FAILURE;
  }
  if (ylc_config.object_path &&
      (!*ylc_config.object_path || ylc_config.num_input_scripts != 1 ||
       ylc_config.interactive_mode || ylc_config.test_mode ||
       same_file(ylc_config.object_path, ylc_config.input_scripts[0]))) {
    fprintf(stderr, "%s", ylc_config.emit_exe
                ? "Executable output must differ from its source\n"
                : "Usage: ylc --emit-obj output.o script.ylc\n");
    return 1;
  }
  // print_config();
  return orcjit(argc, argv);
}
