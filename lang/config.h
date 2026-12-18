#ifndef _LANG_CONFIG_H
#define _LANG_CONFIG_H
#include <stdbool.h>

#define YLC_OPT_O3 "default<O3>"

typedef enum { CACHE_OFF, CACHE_ON, CACHE_DEBUG } CacheMode;

typedef struct RTConfig {
  bool interactive_mode;
  bool test_mode;
  bool gui_mode;
  bool debug_codegen;
  bool dump_ir;
  bool dump_ir_pre;
  bool dump_mir;
  bool debug_symbols;
  bool verify_ir;
  bool perceus_rc;
  const char *base_libs_dir;
  const char *import_current_dir;
  const char *opt_level;
  const char **input_scripts;
  int num_input_scripts;
  const char *object_path;
  bool emit_exe;
  char **link_args;
  const char *output_path;
  CacheMode cache;
  bool debug_cache;
  bool lto;
  const char *link_opt;

} RTConfig;
extern RTConfig ylc_config;

void print_config();
#endif
